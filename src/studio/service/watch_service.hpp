#pragma once

#include "watch/tray_sni.hpp"

#include <QObject>
#include <QString>

#include <atomic>
#include <thread>

namespace ciel::studio {

/// Runs `ciel::watch::WatchDaemon` in-process as an application service inside Ciel Studio.
/// Forwards watcher state changes to Studio's unified tray icon instead of spawning a separate
/// `ciel-watch` process with its own StatusNotifierItem icon.
class WatchService final : public QObject {
    Q_OBJECT

public:
    explicit WatchService(QObject* parent = nullptr);
    ~WatchService() override;

    void setEnabled(bool enabled);
    void stop();

    [[nodiscard]] bool isEnabled() const noexcept { return enabled_; }
    [[nodiscard]] bool isRunning() const noexcept { return running_.load(); }

signals:
    void runningChanged(bool running);
    void stateChanged(ciel::watch::TrayState state, const QString& detail);
    void errorOccurred(const QString& message);

private:
    void startWorker();
    void stopWorker();

    bool enabled_ = false;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace ciel::studio
