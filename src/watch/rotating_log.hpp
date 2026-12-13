#pragma once

#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ciel::watch {

/// Size-capped, rotating file logger for watcher streams and audit logs.
class RotatingLog {
public:
    RotatingLog(std::string path, size_t max_bytes = 512 * 1024, int max_rotations = 3);

    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] size_t max_bytes() const noexcept { return max_bytes_; }
    [[nodiscard]] int max_rotations() const noexcept { return max_rotations_; }

    /// Appends a single line (adding '\n' if missing), rotating or truncating when size exceeds max_bytes_.
    bool append_line(std::string_view line);

    /// Reads up to the last `max_lines` lines from the primary log file.
    [[nodiscard]] std::vector<std::string> tail_lines(size_t max_lines = 50) const;

private:
    void rotate_if_needed_locked(size_t incoming_bytes);

    std::string path_;
    size_t max_bytes_;
    int max_rotations_;
    mutable std::mutex mutex_;
};

} // namespace ciel::watch
