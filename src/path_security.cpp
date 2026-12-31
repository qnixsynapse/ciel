#include "path_security.hpp"

#include <vector>

namespace ciel {

namespace fs = std::filesystem;

namespace {

std::vector<fs::path> normalized_components(const fs::path& p) {
    std::vector<fs::path> comps;
    for (const auto& part : p) {
        if (part.empty() || part == ".") {
            continue;
        }
        comps.push_back(part);
    }
    return comps;
}

} // namespace

std::optional<fs::path> canonicalize_path(const fs::path& p) {
    if (p.empty() || has_embedded_null(p.native())) {
        return std::nullopt;
    }
    std::error_code ec;
    fs::path abs_p = p.is_absolute() ? p : fs::absolute(p, ec);
    if (ec) {
        return std::nullopt;
    }
    // Resolve dangling leaf symlinks explicitly because weakly_canonical
    // may leave a symlink component unresolved when its target does not exist yet.
    fs::path cur = abs_p;
    constexpr int kMaxSymlinkDepth = 40;
    int depth = 0;
    while (depth < kMaxSymlinkDepth) {
        ec.clear();
        if (!fs::is_symlink(cur, ec)) {
            break;
        }
        if (ec) {
            return std::nullopt;
        }
        ec.clear();
        fs::path target = fs::read_symlink(cur, ec);
        if (ec || target.empty()) {
            return std::nullopt;
        }
        cur = target.is_absolute() ? target : (cur.parent_path() / target);
        ++depth;
    }
    if (depth >= kMaxSymlinkDepth) {
        return std::nullopt;
    }
    ec.clear();
    fs::path canon = fs::weakly_canonical(cur, ec);
    if (ec) {
        canon = cur.lexically_normal();
    }
    return canon;
}

bool has_embedded_null(std::string_view raw_path) {
    return raw_path.find('\0') != std::string_view::npos;
}

std::optional<fs::path> resolve_safe_workspace_path(
    const fs::path& workspace_root,
    const fs::path& target_path
) {
    if (workspace_root.empty() || target_path.empty()) {
        return std::nullopt;
    }
    if (has_embedded_null(workspace_root.native()) || has_embedded_null(target_path.native())) {
        return std::nullopt;
    }

    auto norm_ws_opt = canonicalize_path(workspace_root);
    if (!norm_ws_opt) {
        return std::nullopt;
    }
    const fs::path& norm_ws = *norm_ws_opt;

    fs::path combined = target_path.is_absolute() ? target_path : (norm_ws / target_path);
    auto norm_target_opt = canonicalize_path(combined);
    if (!norm_target_opt) {
        return std::nullopt;
    }
    const fs::path& norm_target = *norm_target_opt;

    const auto ws_comps = normalized_components(norm_ws);
    const auto target_comps = normalized_components(norm_target);
    if (ws_comps.empty() || target_comps.size() < ws_comps.size()) {
        return std::nullopt;
    }

    for (size_t i = 0; i < ws_comps.size(); ++i) {
        if (ws_comps[i] != target_comps[i]) {
            return std::nullopt;
        }
    }
    return norm_target;
}

bool is_path_within_workspace(
    const fs::path& workspace_root,
    const fs::path& target_path
) {
    return resolve_safe_workspace_path(workspace_root, target_path).has_value();
}

bool has_directory_escape(
    const fs::path& workspace_root,
    const fs::path& target_path
) {
    return !is_path_within_workspace(workspace_root, target_path);
}

} // namespace ciel
