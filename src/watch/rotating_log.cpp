#include "watch/rotating_log.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace ciel::watch {

namespace fs = std::filesystem;

RotatingLog::RotatingLog(std::string path, size_t max_bytes, int max_rotations)
    : path_(std::move(path))
    , max_bytes_(max_bytes > 0 ? max_bytes : 4096)
    , max_rotations_(std::max(0, max_rotations)) {}

void RotatingLog::rotate_if_needed_locked(size_t incoming_bytes) {
    if (path_.empty()) return;
    std::error_code ec;
    if (!fs::exists(path_, ec)) return;
    const auto sz = fs::file_size(path_, ec);
    if (ec || sz + incoming_bytes <= max_bytes_) return;

    if (max_rotations_ == 0) {
        // Truncate in place when rotations are disabled.
        std::ofstream trunc_ofs(path_, std::ios::binary | std::ios::trunc);
        return;
    }

    for (int i = max_rotations_; i >= 1; --i) {
        fs::path dst = path_ + "." + std::to_string(i);
        fs::path src = (i == 1) ? fs::path(path_) : fs::path(path_ + "." + std::to_string(i - 1));
        if (fs::exists(src, ec)) {
            if (i == max_rotations_) {
                fs::remove(dst, ec);
            }
            fs::rename(src, dst, ec);
        }
    }
}

bool RotatingLog::append_line(std::string_view line) {
    if (path_.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        fs::path p(path_);
        if (p.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
        }
        const bool needs_nl = line.empty() || line.back() != '\n';
        const size_t incoming = line.size() + (needs_nl ? 1 : 0);
        rotate_if_needed_locked(incoming);

        std::ofstream ofs(path_, std::ios::binary | std::ios::app);
        if (!ofs.is_open()) return false;
        ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
        if (needs_nl) {
            ofs.put('\n');
        }
        ofs.flush();
        return ofs.good();
    } catch (...) {
        return false;
    }
}

std::vector<std::string> RotatingLog::tail_lines(size_t max_lines) const {
    std::vector<std::string> out;
    if (path_.empty() || max_lines == 0) return out;
    std::lock_guard<std::mutex> lock(mutex_);
    std::ifstream ifs(path_);
    if (!ifs.is_open()) return out;

    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
        if (out.size() > max_lines) {
            out.erase(out.begin());
        }
    }
    return out;
}

} // namespace ciel::watch
