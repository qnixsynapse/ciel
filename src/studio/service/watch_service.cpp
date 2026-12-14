#include "service/watch_service.hpp"

#include "watch/watch_config.hpp"
#include "watch/watch_daemon.hpp"

#include <QMetaObject>

#include <chrono>
#include <csignal>
#include <unistd.h>

namespace ciel::studio {

WatchService::WatchService(QObject* parent)
    : QObject(parent) {}

WatchService::~WatchService() {
    stop();
}

void WatchService::setEnabled(bool enabled) {
    if (enabled_ == enabled) {
        if (enabled_ && !running_.load()) {
            startWorker();
        }
        return;
    }
    enabled_ = enabled;
    if (enabled_) {
        startWorker();
    } else {
        stopWorker();
    }
}

void WatchService::stop() {
    enabled_ = false;
    stopWorker();
}

void WatchService::startWorker() {
    if (running_.load() || worker_.joinable()) {
        return;
    }

    stop_flag_.store(false);
    running_.store(true);
    emit runningChanged(true);

    worker_ = std::thread([this]() {
        ciel::watch::WatchConfig cfg;
        (void)ciel::watch::load_watch_config(cfg);

        // If an external `ciel-watch` process is still alive from an earlier run,
        // stop it cleanly so we never run duplicate watchers or duplicate tray icons.
        const std::string pidfile = ciel::watch::daemon_pidfile_path(cfg);
        if (const auto pid_info = ciel::watch::read_daemon_pidfile(pidfile)) {
            const int64_t self_pid = static_cast<int64_t>(::getpid());
            if (pid_info->pid > 0 && pid_info->pid != self_pid && ::kill(static_cast<pid_t>(pid_info->pid), 0) == 0) {
                (void)::kill(static_cast<pid_t>(pid_info->pid), SIGTERM);
                for (int waited = 0; waited < 2000; waited += 100) {
                    if (::kill(static_cast<pid_t>(pid_info->pid), 0) != 0) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        }

        try {
            ciel::watch::WatchDaemon daemon(cfg);
            daemon.set_state_observer([this](ciel::watch::TrayState st, const std::string& detail) {
                const QString qdetail = QString::fromStdString(detail);
                QMetaObject::invokeMethod(this, [this, st, qdetail]() {
                    emit stateChanged(st, qdetail);
                }, Qt::QueuedConnection);
            });
            daemon.run_loop(stop_flag_, nullptr, 0);
        } catch (const std::exception& ex) {
            const QString msg = QString::fromUtf8(ex.what());
            QMetaObject::invokeMethod(this, [this, msg]() {
                emit errorOccurred(msg);
            }, Qt::QueuedConnection);
        }

        running_.store(false);
        QMetaObject::invokeMethod(this, [this]() {
            emit runningChanged(false);
        }, Qt::QueuedConnection);
    });
}

void WatchService::stopWorker() {
    stop_flag_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
    if (running_.exchange(false)) {
        emit runningChanged(false);
    }
}

} // namespace ciel::studio
