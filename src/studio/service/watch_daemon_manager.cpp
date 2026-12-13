#include "service/watch_daemon_manager.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#include <algorithm>

namespace ciel::studio {

QtWatchProcess::QtWatchProcess(QObject* parent)
    : IWatchProcess(parent)
    , proc_(new QProcess(this)) {
    connect(proc_, &QProcess::started, this, &IWatchProcess::started);
    connect(proc_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this, &IWatchProcess::finished);
    connect(proc_, &QProcess::errorOccurred, this, &IWatchProcess::errorOccurred);
}

void QtWatchProcess::start(const QString& program, const QStringList& arguments) {
    proc_->start(program, arguments);
}

void QtWatchProcess::terminate() {
    proc_->terminate();
}

void QtWatchProcess::kill() {
    proc_->kill();
}

bool QtWatchProcess::waitForFinished(int msecs) {
    return proc_->waitForFinished(msecs);
}

bool QtWatchProcess::isRunning() const {
    return proc_->state() != QProcess::NotRunning;
}

qint64 QtWatchProcess::processId() const {
    return proc_->processId();
}

WatchDaemonManager::WatchDaemonManager(QObject* parent)
    : WatchDaemonManager(Options{}, parent) {}

WatchDaemonManager::WatchDaemonManager(Options options, QObject* parent)
    : QObject(parent)
    , opts_(std::move(options))
    , restart_timer_(new QTimer(this)) {
    restart_timer_->setSingleShot(true);
    connect(restart_timer_, &QTimer::timeout, this, &WatchDaemonManager::startProcess);
}

WatchDaemonManager::~WatchDaemonManager() {
    stop();
}

QString WatchDaemonManager::resolveBinary(const QString& studio_dir, const PathFinder& path_finder) {
    const QString effective_dir = studio_dir.isEmpty()
        ? QCoreApplication::applicationDirPath()
        : studio_dir;

    if (!effective_dir.isEmpty()) {
        const QString sibling = QDir(effective_dir).filePath(QStringLiteral("ciel-watch"));
        const QFileInfo fi(sibling);
        if (fi.exists() && fi.isFile() && fi.isExecutable()) {
            return fi.absoluteFilePath();
        }
    }

    const QString from_path = path_finder
        ? path_finder(QStringLiteral("ciel-watch"))
        : QStandardPaths::findExecutable(QStringLiteral("ciel-watch"));
    return from_path;
}

void WatchDaemonManager::setEnabled(bool enabled) {
    if (enabled) {
        if (enabled_ && (isRunning() || restart_timer_->isActive())) {
            return;
        }
        enabled_ = true;
        stopping_ = false;
        restart_attempt_ = 0;
        startProcess();
        return;
    }

    enabled_ = false;
    stopProcess();
}

void WatchDaemonManager::stop() {
    enabled_ = false;
    stopProcess();
}

bool WatchDaemonManager::isRunning() const {
    return proc_ && proc_->isRunning();
}

bool WatchDaemonManager::isRestartScheduled() const {
    return restart_timer_ && restart_timer_->isActive();
}

qint64 WatchDaemonManager::childPid() const {
    return proc_ ? proc_->processId() : 0;
}

void WatchDaemonManager::startProcess() {
    if (!enabled_ || stopping_) {
        return;
    }
    if (proc_ && proc_->isRunning()) {
        return;
    }

    const QString bin = resolveBinary(opts_.studio_dir_override, opts_.path_finder);
    if (bin.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "Unable to start ciel-watch: executable not found next to Ciel Studio or in PATH."));
        return;
    }

    proc_ = opts_.process_factory
        ? opts_.process_factory(this)
        : std::make_unique<QtWatchProcess>(this);

    connect(proc_.get(), &IWatchProcess::started, this, &WatchDaemonManager::onChildStarted);
    connect(proc_.get(), &IWatchProcess::finished, this, &WatchDaemonManager::onChildFinished);
    connect(proc_.get(), &IWatchProcess::errorOccurred, this, &WatchDaemonManager::onChildError);

    last_start_tp_ = std::chrono::steady_clock::now();
    proc_->start(bin, {QStringLiteral("run")});
}

void WatchDaemonManager::stopProcess() {
    stopping_ = true;
    if (restart_timer_) {
        restart_timer_->stop();
    }

    if (proc_) {
        proc_->disconnect(this);
        if (proc_->isRunning()) {
            proc_->terminate();
            if (!proc_->waitForFinished(std::max(0, opts_.shutdown_timeout_ms))) {
                proc_->kill();
                (void)proc_->waitForFinished(1000);
            }
        }
        proc_.reset();
    }

    const bool was_running = child_running_;
    child_running_ = false;
    restart_attempt_ = 0;
    stopping_ = false;
    if (was_running) {
        emit runningChanged(false);
    }
}

void WatchDaemonManager::onChildStarted() {
    last_start_tp_ = std::chrono::steady_clock::now();
    if (!child_running_) {
        child_running_ = true;
        emit runningChanged(true);
    }
}

void WatchDaemonManager::onChildFinished(int /*exit_code*/, QProcess::ExitStatus /*exit_status*/) {
    const bool was_running = child_running_;
    child_running_ = false;
    if (was_running) {
        emit runningChanged(false);
    }

    releaseChildDeferred();

    if (stopping_ || !enabled_) {
        return;
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - last_start_tp_).count();
    if (elapsed_ms >= opts_.stable_run_ms) {
        restart_attempt_ = 0;
    }
    scheduleRestart();
}

void WatchDaemonManager::onChildError(QProcess::ProcessError error) {
    if (stopping_ || !enabled_) {
        return;
    }
    if (error == QProcess::FailedToStart) {
        const bool was_running = child_running_;
        child_running_ = false;
        if (was_running) {
            emit runningChanged(false);
        }
        releaseChildDeferred();
        emit errorOccurred(QStringLiteral("Failed to start ciel-watch daemon."));
        scheduleRestart();
    }
}

void WatchDaemonManager::scheduleRestart() {
    if (!enabled_ || stopping_) {
        return;
    }
    const int delay_ms = computeBackoffMs();
    ++restart_attempt_;
    restart_timer_->start(delay_ms);
    emit restartScheduled(delay_ms, restart_attempt_);
}

void WatchDaemonManager::releaseChildDeferred() {
    if (!proc_) {
        return;
    }
    proc_->disconnect(this);
    proc_.release()->deleteLater();
}

int WatchDaemonManager::computeBackoffMs() const noexcept {
    const int base = std::max(1, opts_.initial_backoff_ms);
    const int max_ms = std::max(base, opts_.max_backoff_ms);
    const int shift = std::clamp(restart_attempt_, 0, 15);
    const qint64 scaled = static_cast<qint64>(base) << shift;
    return static_cast<int>(std::min<qint64>(scaled, max_ms));
}

} // namespace ciel::studio
