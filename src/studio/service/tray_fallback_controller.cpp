#include "service/tray_fallback_controller.hpp"

namespace ciel::studio {

TrayFallbackController::TrayFallbackController(std::unique_ptr<ITrayFallbackBackend> backend,
                                               QObject* parent)
    : QObject(parent)
    , backend_(std::move(backend)) {
    if (backend_) {
        connect(backend_.get(), &ITrayFallbackBackend::raiseRequested,
                this, &TrayFallbackController::raiseRequested);
        connect(backend_.get(), &ITrayFallbackBackend::popupRequested,
                this, &TrayFallbackController::popupRequested);
        connect(backend_.get(), &ITrayFallbackBackend::quitRequested,
                this, &TrayFallbackController::quitRequested);
    }
}

void TrayFallbackController::setWatchDaemonEnabled(bool enabled) {
    watch_daemon_enabled_ = enabled;
    sync();
}

void TrayFallbackController::setModelLoaded(bool loaded) {
    model_loaded_ = loaded;
    sync();
}

void TrayFallbackController::setShuttingDown(bool shutting_down) {
    shutting_down_ = shutting_down;
    sync();
}

bool TrayFallbackController::shouldShowFallbackTray() const noexcept {
    return !watch_daemon_enabled_ && !shutting_down_ && model_loaded_;
}

bool TrayFallbackController::isFallbackTrayVisible() const {
    return backend_ && backend_->isVisible();
}

void TrayFallbackController::sync() {
    if (!backend_) {
        return;
    }

    const bool was_visible = backend_->isVisible();
    const bool want_visible = shouldShowFallbackTray() && backend_->isAvailable();
    if (want_visible != was_visible) {
        backend_->setVisible(want_visible);
    }

    const bool now_visible = backend_->isVisible();
    if (now_visible != was_visible) {
        emit visibilityChanged(now_visible);
    }
}

} // namespace ciel::studio
