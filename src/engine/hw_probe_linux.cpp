#include "hw_probe.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace ciel::engine {

namespace {

bool read_uint64_file(const std::filesystem::path& p, uint64_t& out) {
    std::ifstream f(p);
    if (!f) return false;
    uint64_t v = 0;
    f >> v;
    if (!f) return false;
    out = v;
    return true;
}

std::string read_trimmed_file(const std::filesystem::path& p) {
    std::ifstream f(p);
    if (!f) return {};
    std::string s;
    std::getline(f, s);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

void probe_proc_meminfo(HardwareSnapshot& snap) {
    std::ifstream f("/proc/meminfo");
    if (!f) {
        struct sysinfo si{};
        if (::sysinfo(&si) == 0) {
            const uint64_t unit = si.mem_unit ? si.mem_unit : 1;
            snap.ram_total_bytes = uint64_t(si.totalram) * unit;
            snap.ram_free_bytes = uint64_t(si.freeram) * unit;
            snap.ram_available_bytes = snap.ram_free_bytes;
            snap.swap_total_bytes = uint64_t(si.totalswap) * unit;
            snap.swap_free_bytes = uint64_t(si.freeswap) * unit;
        }
        return;
    }

    std::string key;
    uint64_t val_kb = 0;
    std::string unit;
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream iss(line);
        if (!(iss >> key >> val_kb)) continue;
        const uint64_t bytes = val_kb * 1024ULL;
        if (key == "MemTotal:") {
            snap.ram_total_bytes = bytes;
        } else if (key == "MemFree:") {
            snap.ram_free_bytes = bytes;
        } else if (key == "MemAvailable:") {
            snap.ram_available_bytes = bytes;
        } else if (key == "SwapTotal:") {
            snap.swap_total_bytes = bytes;
        } else if (key == "SwapFree:") {
            snap.swap_free_bytes = bytes;
        }
    }
    if (snap.ram_available_bytes == 0) {
        snap.ram_available_bytes = snap.ram_free_bytes;
    }
}

void probe_drm_vram(HardwareSnapshot& snap) {
    std::error_code ec;
    const std::filesystem::path drm_dir("/sys/class/drm");
    if (!std::filesystem::exists(drm_dir, ec)) return;

    uint64_t best_total = 0;
    for (const auto& entry : std::filesystem::directory_iterator(drm_dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) {
            continue;
        }
        const auto dev_dir = entry.path() / "device";
        uint64_t total = 0;
        uint64_t used = 0;
        if (!read_uint64_file(dev_dir / "mem_info_vram_total", total) || total == 0) {
            continue;
        }
        (void)read_uint64_file(dev_dir / "mem_info_vram_used", used);
        if (total > best_total) {
            best_total = total;
            snap.has_gpu = true;
            snap.vram_total_bytes = total;
            snap.vram_used_bytes = std::min(used, total);
            snap.vram_free_bytes = total - snap.vram_used_bytes;
            snap.gpu_vendor = read_trimmed_file(dev_dir / "mem_info_vram_vendor");
            if (snap.gpu_vendor.empty()) {
                const std::string vendor_hex = read_trimmed_file(dev_dir / "vendor");
                if (vendor_hex == "0x1002") snap.gpu_vendor = "AMD";
                else if (vendor_hex == "0x10de") snap.gpu_vendor = "NVIDIA";
                else if (vendor_hex == "0x8086") snap.gpu_vendor = "Intel";
            }
            snap.gpu_name = read_trimmed_file(dev_dir / "product_name");
            if (snap.gpu_name.empty()) {
                snap.gpu_name = snap.gpu_vendor.empty() ? "DRM GPU" : (snap.gpu_vendor + " GPU");
            }
        }
    }
}

void probe_cpu_topology(HardwareSnapshot& snap) {
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    snap.cpu_logical_cores = online > 0 ? static_cast<int>(online)
                                        : static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));

    std::ifstream f("/proc/cpuinfo");
    if (f) {
        std::set<std::pair<int, int>> physical_ids;
        int cur_phys = 0;
        int cur_core = -1;
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty()) {
                if (cur_core >= 0) {
                    physical_ids.emplace(cur_phys, cur_core);
                }
                cur_phys = 0;
                cur_core = -1;
                continue;
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string k = line.substr(0, colon);
            const std::string v = line.substr(colon + 1);
            if (k.rfind("physical id", 0) == 0) {
                cur_phys = std::atoi(v.c_str());
            } else if (k.rfind("core id", 0) == 0) {
                cur_core = std::atoi(v.c_str());
            }
        }
        if (cur_core >= 0) {
            physical_ids.emplace(cur_phys, cur_core);
        }
        if (!physical_ids.empty()) {
            snap.cpu_physical_cores = static_cast<int>(physical_ids.size());
        } else {
            snap.cpu_physical_cores = std::max(1, snap.cpu_logical_cores / 2);
        }
    } else {
        snap.cpu_physical_cores = std::max(1, snap.cpu_logical_cores / 2);
    }

    std::error_code ec;
    const std::filesystem::path node_dir("/sys/devices/system/node");
    if (std::filesystem::exists(node_dir, ec)) {
        int nodes = 0;
        for (const auto& entry : std::filesystem::directory_iterator(node_dir, ec)) {
            const std::string n = entry.path().filename().string();
            if (n.rfind("node", 0) == 0 && n.size() > 4 && std::isdigit(static_cast<unsigned char>(n[4]))) {
                ++nodes;
            }
        }
        snap.numa_nodes = std::max(1, nodes);
    }
}

void probe_disk(HardwareSnapshot& snap, const std::string& disk_path) {
    std::string target = disk_path;
    if (target.empty()) {
        if (const char* home = std::getenv("HOME")) {
            target = home;
        } else {
            target = "/";
        }
    }
    std::error_code ec;
    std::filesystem::path p(target);
    while (!p.empty() && !std::filesystem::exists(p, ec)) {
        p = p.parent_path();
    }
    if (p.empty()) p = "/";

    struct statvfs sv{};
    if (::statvfs(p.c_str(), &sv) == 0) {
        snap.disk_total_bytes = uint64_t(sv.f_blocks) * uint64_t(sv.f_frsize);
        snap.disk_free_bytes = uint64_t(sv.f_bavail) * uint64_t(sv.f_frsize);
    }
}

void probe_process_rss(HardwareSnapshot& snap) {
    std::ifstream f("/proc/self/statm");
    if (!f) return;
    uint64_t size_pages = 0;
    uint64_t rss_pages = 0;
    if (f >> size_pages >> rss_pages) {
        const long page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size > 0) {
            snap.process_rss_bytes = rss_pages * static_cast<uint64_t>(page_size);
        }
    }
}

} // namespace

HardwareSnapshot probe_hardware(const std::string& disk_path) {
    HardwareSnapshot snap;
    probe_proc_meminfo(snap);
    probe_drm_vram(snap);
    probe_cpu_topology(snap);
    probe_disk(snap, disk_path);
    probe_process_rss(snap);
    return snap;
}

} // namespace ciel::engine
