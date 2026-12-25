#pragma once

#include <QObject>

#include <memory>

namespace ciel::studio {

/// Abstract tray icon backend so TrayFallbackController can be unit-tested without QtWidgets.
class ITrayFallbackBackend : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    ~ITrayFallbackBackend() override = default;

    [[nodiscard]] virtual bool isAvailable() const = 0;
    virtual void setVisible(bool visible) = 0;
    [[nodiscard]] virtual bool isVisible() const = 0;

signals:
    void raiseRequested();
    void popupRequested();
    void quitRequested();
};

/// Shows Studio's minimal fallback tray icon when `run_watch_daemon` is OFF,
/// and hides/removes it when `run_watch_daemon` is ON (covered by `ciel-watch` SNI tray).
class TrayFallbackController final : public QObject {
    Q_OBJECT

public:
    explicit TrayFallbackController(std::unique_ptr<ITrayFallbackBackend> backend,
                                    QObject* parent = nullptr);
    ~TrayFallbackController() override = default;

    void setWatchDaemonEnabled(bool enabled);
    void setModelLoaded(bool loaded);
    void setShuttingDown(bool shutting_down);
    void sync();

    [[nodiscard]] bool isWatchDaemonEnabled() const noexcept { return watch_daemon_enabled_; }
    [[nodiscard]] bool isModelLoaded() const noexcept { return model_loaded_; }
    [[nodiscard]] bool isShuttingDown() const noexcept { return shutting_down_; }
    [[nodiscard]] bool shouldShowFallbackTray() const noexcept;
    [[nodiscard]] bool isFallbackTrayVisible() const;

signals:
    void raiseRequested();
    void popupRequested();
    void quitRequested();
    void visibilityChanged(bool visible);

private:
    std::unique_ptr<ITrayFallbackBackend> backend_;
    bool watch_daemon_enabled_ = false;
    bool model_loaded_ = true;
    bool shutting_down_ = false;
};

} // namespace ciel::studio
