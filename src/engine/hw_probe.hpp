#pragma once

#include <cstdint>
#include <string>

namespace ciel::engine {

struct HardwareSnapshot {
    // GPU / VRAM
    bool has_gpu = false;
    std::string gpu_name;
    std::string gpu_vendor;
    uint64_t vram_total_bytes = 0;
    uint64_t vram_used_bytes = 0;
    uint64_t vram_free_bytes = 0;

    // System RAM & Swap
    uint64_t ram_total_bytes = 0;
    uint64_t ram_available_bytes = 0;
    uint64_t ram_free_bytes = 0;
    uint64_t swap_total_bytes = 0;
    uint64_t swap_free_bytes = 0;

    // Disk (at target model directory)
    uint64_t disk_total_bytes = 0;
    uint64_t disk_free_bytes = 0;
    bool disk_is_rotational = false;

    // CPU & Process
    int cpu_logical_cores = 1;
    int cpu_physical_cores = 1;
    int numa_nodes = 1;
    double cpu_usage_pct = 0.0;
    uint64_t process_rss_bytes = 0;
};

/// Probes current Linux hardware metrics (DRM/sysfs VRAM, /proc/meminfo, statvfs, CPU topology).
[[nodiscard]] HardwareSnapshot probe_hardware(const std::string& disk_path = "");

} // namespace ciel::engine
