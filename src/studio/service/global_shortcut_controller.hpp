#pragma once

#include <QObject>
#include <QString>

#include <memory>

namespace ciel::studio {

/// Platform-independent interface for registering a global Quick Ask hotkey.
/// Linux implements this via xdg-desktop-portal GlobalShortcuts.
/// Windows / macOS currently use a stub backend reporting "not implemented".
class IGlobalShortcutBackend : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    ~IGlobalShortcutBackend() override = default;

    [[nodiscard]] virtual bool isSupported() const = 0;
    [[nodiscard]] virtual bool isRegistered() const = 0;
    [[nodiscard]] virtual QString backendName() const = 0;
    [[nodiscard]] virtual QString statusMessage() const = 0;

    virtual void setShortcut(const QString& preferred_shortcut) = 0;
    virtual void setEnabled(bool enabled) = 0;

signals:
    void activated();
    void registrationChanged(bool registered, const QString& status);
};

/// Creates the platform-appropriate global shortcut backend (Linux portal or non-Linux stub).
[[nodiscard]] std::unique_ptr<IGlobalShortcutBackend> createGlobalShortcutBackend(QObject* parent = nullptr);

/// Converts a Qt-style shortcut string (e.g. "Meta+Shift+Space") into an
/// xdg-desktop-portal `preferred_trigger` string (e.g. "LOGO+SHIFT+space").
[[nodiscard]] QString toPortalShortcutTrigger(const QString& qt_shortcut);

} // namespace ciel::studio
