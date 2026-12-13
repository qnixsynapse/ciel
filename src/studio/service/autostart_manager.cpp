#include "service/autostart_manager.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTextStream>

namespace ciel::studio {

namespace {

[[nodiscard]] QString quoteDesktopExec(const QString& path) {
    bool needs_quotes = false;
    for (const QChar ch : path) {
        if (ch.isSpace() || ch == QLatin1Char('"') || ch == QLatin1Char('\'') ||
            ch == QLatin1Char('\\') || ch == QLatin1Char('$') || ch == QLatin1Char('`')) {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        return path;
    }
    QString out;
    out.reserve(path.size() + 4);
    out.append(QLatin1Char('"'));
    for (const QChar ch : path) {
        if (ch == QLatin1Char('"') || ch == QLatin1Char('$') ||
            ch == QLatin1Char('`') || ch == QLatin1Char('\\')) {
            out.append(QLatin1Char('\\'));
        }
        out.append(ch);
    }
    out.append(QLatin1Char('"'));
    return out;
}

} // namespace

QString AutostartManager::resolveConfigHome(const Options& opts) {
    if (!opts.config_home_override.isEmpty()) {
        return opts.config_home_override;
    }
    const QString xdg = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (!xdg.isEmpty()) {
        return xdg;
    }
    const QString home = qEnvironmentVariable("HOME");
    if (!home.isEmpty()) {
        return QDir(home).filePath(QStringLiteral(".config"));
    }
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
}

QString AutostartManager::desktopFilePath(const Options& opts) {
    const QString config_home = resolveConfigHome(opts);
    return QDir(config_home).filePath(QStringLiteral("autostart/ciel-studio.desktop"));
}

QString AutostartManager::resolveExecPath(const Options& opts) {
    if (!opts.exec_path_override.isEmpty()) {
        return opts.exec_path_override;
    }
#ifdef CIEL_STUDIO_INSTALL_BIN
    const QString installed = QStringLiteral(CIEL_STUDIO_INSTALL_BIN);
    const QFileInfo inst_fi(installed);
    if (inst_fi.exists() && inst_fi.isFile() && inst_fi.isExecutable()) {
        return inst_fi.absoluteFilePath();
    }
#endif
    const QString app_bin = QCoreApplication::applicationFilePath();
    if (!app_bin.isEmpty()) {
        const QFileInfo app_fi(app_bin);
        if (app_fi.exists() && app_fi.isFile() && app_fi.isExecutable()) {
            return app_fi.absoluteFilePath();
        }
    }
    const QString in_path = QStandardPaths::findExecutable(QStringLiteral("ciel-studio"));
    if (!in_path.isEmpty()) {
        return in_path;
    }
#ifdef CIEL_STUDIO_INSTALL_BIN
    return installed;
#else
    return QStringLiteral("ciel-studio");
#endif
}

QString AutostartManager::generateDesktopEntry(const QString& exec_path) {
    const QString escaped_exec = quoteDesktopExec(exec_path);
    return QStringLiteral(
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=Ciel Studio\n"
        "GenericName=AI Agent Client\n"
        "Comment=Native desktop companion for the Ciel agent\n"
        "Exec=%1\n"
        "Icon=ciel-studio\n"
        "Terminal=false\n"
        "Categories=Qt;KDE;Office;TextTools;\n"
        "StartupWMClass=ciel-studio\n"
        "X-GNOME-Autostart-enabled=true\n"
    ).arg(escaped_exec);
}

bool AutostartManager::isEnabled(const Options& opts) {
    const QString path = desktopFilePath(opts);
    QFile f(path);
    if (!f.exists() || !f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    QTextStream in(&f);
    while (!in.atEnd()) {
        const QString line = in.readLine().trimmed();
        if (line == QLatin1String("Hidden=true") ||
            line == QLatin1String("X-GNOME-Autostart-enabled=false")) {
            return false;
        }
    }
    return true;
}

bool AutostartManager::setEnabled(bool enabled, const Options& opts, QString* error_out) {
    const QString path = desktopFilePath(opts);
    if (!enabled) {
        QFile f(path);
        if (!f.exists()) {
            return true;
        }
        if (!f.remove()) {
            if (error_out) {
                *error_out = QStringLiteral("Failed to remove autostart file %1: %2")
                    .arg(path, f.errorString());
            }
            return false;
        }
        return true;
    }

    const QFileInfo fi(path);
    QDir dir;
    if (!dir.mkpath(fi.absolutePath())) {
        if (error_out) {
            *error_out = QStringLiteral("Failed to create autostart directory: %1")
                .arg(fi.absolutePath());
        }
        return false;
    }

    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        if (error_out) {
            *error_out = QStringLiteral("Failed to open autostart file %1: %2")
                .arg(path, out.errorString());
        }
        return false;
    }

    const QByteArray data = generateDesktopEntry(resolveExecPath(opts)).toUtf8();
    if (out.write(data) != data.size() || !out.commit()) {
        if (error_out) {
            *error_out = QStringLiteral("Failed to write autostart file %1: %2")
                .arg(path, out.errorString());
        }
        return false;
    }
    return true;
}

} // namespace ciel::studio
