#pragma once

#include <QString>

namespace ciel::studio {

/// Manages the XDG autostart desktop entry (`~/.config/autostart/ciel-studio.desktop`).
/// Uninstalling removes the `.desktop` file so no stale entry remains.
class AutostartManager final {
public:
    struct Options {
        QString config_home_override;
        QString exec_path_override;
    };

    [[nodiscard]] static QString resolveConfigHome(const Options& opts = {});
    [[nodiscard]] static QString desktopFilePath(const Options& opts = {});
    [[nodiscard]] static QString resolveExecPath(const Options& opts = {});
    [[nodiscard]] static QString generateDesktopEntry(const QString& exec_path);

    [[nodiscard]] static bool isEnabled(const Options& opts = {});
    static bool setEnabled(bool enabled, const Options& opts = {}, QString* error_out = nullptr);
};

} // namespace ciel::studio
