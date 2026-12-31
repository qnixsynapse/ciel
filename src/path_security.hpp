#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace ciel {

// Returns true if the raw path string contains embedded NUL bytes.
[[nodiscard]] bool has_embedded_null(std::string_view raw_path);

// Canonicalizes `target_path` (resolving `.`, `..`, existing symlinks, and dangling leaf symlinks).
// Returns std::nullopt on empty path, embedded NUL, symlink loop, or filesystem error.
[[nodiscard]] std::optional<std::filesystem::path> canonicalize_path(
    const std::filesystem::path& target_path
);

// Normalizes `workspace_root` and `target_path` (resolving `.`, `..`, and existing symlinks)
// and returns true iff `target_path` resides within `workspace_root` (or equals it).
// Rejects `..` directory escapes, symlink escapes, and prefix-collision paths (e.g. /ws2 vs /ws).
[[nodiscard]] bool is_path_within_workspace(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& target_path
);

// Returns true if `target_path` attempts to escape `workspace_root` (via `..` traversal,
// symlink escape, or absolute path outside `workspace_root`).
[[nodiscard]] bool has_directory_escape(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& target_path
);

// Resolves `target_path` relative to `workspace_root` and returns the canonicalized path
// iff it is strictly within `workspace_root`. Returns std::nullopt on escape or invalid input.
[[nodiscard]] std::optional<std::filesystem::path> resolve_safe_workspace_path(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& target_path
);

} // namespace ciel
