#pragma once

#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ciel::studio {

/// Abstract child-process handle used by WatchDaemonManager so tests can inject a mock runner.
class IWatchProcess : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    ~IWatchProcess() override = default;

    virtual void start(const QString& program, const QStringList& arguments) = 0;
    virtual void terminate() = 0; // Sends SIGTERM on POSIX
    virtual void kill() = 0;      // Sends SIGKILL on POSIX
    virtual bool waitForFinished(int msecs) = 0;
    [[nodiscard]] virtual bool isRunning() const = 0;
    [[nodiscard]] virtual qint64 processId() const = 0;

signals:
    void started();
    void finished(int exitCode, QProcess::ExitStatus exitStatus);
    void errorOccurred(QProcess::ProcessError error);
};

/// Production IWatchProcess backed by QProcess.
class QtWatchProcess final : public IWatchProcess {
    Q_OBJECT

public:
    explicit QtWatchProcess(QObject* parent = nullptr);
    ~QtWatchProcess() override = default;

    void start(const QString& program, const QStringList& arguments) override;
    void terminate() override;
    void kill() override;
    bool waitForFinished(int msecs) override;
    [[nodiscard]] bool isRunning() const override;
    [[nodiscard]] qint64 processId() const override;

private:
    QProcess* proc_ = nullptr;
};

/// Owns the lifecycle of `ciel-watch run` as an application-managed child process.
class WatchDaemonManager final : public QObject {
    Q_OBJECT

public:
    using PathFinder = std::function<QString(const QString& executable_name)>;
    using ProcessFactory = std::function<std::unique_ptr<IWatchProcess>(QObject* parent)>;

    struct Options {
        QString studio_dir_override;
        PathFinder path_finder;
        ProcessFactory process_factory;
        QString pidfile_path_override;
        std::function<bool(int64_t pid)> pid_alive_fn;
        std::function<bool(int64_t pid)> pid_terminate_fn;
        int initial_backoff_ms = 1000;
        int max_backoff_ms = 30000;
        int stable_run_ms = 30000;
        int shutdown_timeout_ms = 3000;
        int orphan_shutdown_timeout_ms = 2000;
    };

    explicit WatchDaemonManager(QObject* parent = nullptr);
    explicit WatchDaemonManager(Options options, QObject* parent = nullptr);
    ~WatchDaemonManager() override;

    /// Locates `ciel-watch` next to the studio executable first, then falls back to PATH.
    [[nodiscard]] static QString resolveBinary(
        const QString& studio_dir = {},
        const PathFinder& path_finder = {}
    );

    void setEnabled(bool enabled);
    void stop();

    [[nodiscard]] bool isEnabled() const noexcept { return enabled_; }
    [[nodiscard]] bool isRunning() const;
    [[nodiscard]] bool isRestartScheduled() const;
    [[nodiscard]] int restartAttempt() const noexcept { return restart_attempt_; }
    [[nodiscard]] qint64 childPid() const;

signals:
    void runningChanged(bool running);
    void restartScheduled(int delay_ms, int attempt);
    void errorOccurred(const QString& message);

private slots:
    void onChildStarted();
    void onChildFinished(int exit_code, QProcess::ExitStatus exit_status);
    void onChildError(QProcess::ProcessError error);

private:
    void startProcess();
    void stopProcess();
    void scheduleRestart();
    void releaseChildDeferred();
    [[nodiscard]] int computeBackoffMs() const noexcept;
    [[nodiscard]] std::string resolvedPidfilePath() const;
    [[nodiscard]] bool checkPidAlive(int64_t pid) const;
    bool terminateOrphan(int64_t pid);

    Options opts_;
    bool enabled_ = false;
    bool stopping_ = false;
    bool child_running_ = false;
    int restart_attempt_ = 0;
    int64_t adopted_pid_ = 0;
    std::chrono::steady_clock::time_point last_start_tp_{};
    QTimer* restart_timer_ = nullptr;
    std::unique_ptr<IWatchProcess> proc_;
};

} // namespace ciel::studio
