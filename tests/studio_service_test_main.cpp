#include "config.hpp"
#include "service/autostart_manager.hpp"
#include "service/global_shortcut_controller.hpp"
#include "service/tray_fallback_controller.hpp"
#include "service/watch_daemon_manager.hpp"
#include "service/web_server.hpp"
#include "watch/watch_daemon.hpp"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>
#include <QTimer>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

fs::path make_temp_dir(const std::string& prefix) {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() /
        (prefix + "_" + std::to_string(::getpid()) + "_" + std::to_string(ts));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void write_executable_stub(const fs::path& p) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream ofs(p);
        ofs << "#!/bin/sh\nexit 0\n";
    }
    ::chmod(p.c_str(), 0755);
}

void write_non_executable_stub(const fs::path& p) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream ofs(p);
        ofs << "not executable\n";
    }
    ::chmod(p.c_str(), 0644);
}

bool pumpUntil(const std::function<bool()>& pred, int timeout_ms = 5000) {
    if (pred()) return true;
    QEventLoop loop;
    QTimer check;
    QTimer timeout;
    bool ok = false;
    check.setInterval(5);
    timeout.setSingleShot(true);
    QObject::connect(&check, &QTimer::timeout, [&]() {
        if (pred()) {
            ok = true;
            loop.quit();
        }
    });
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    check.start();
    timeout.start(timeout_ms);
    loop.exec();
    return ok;
}

struct MockProcessLog {
    struct Launch {
        QString program;
        QStringList arguments;
        bool terminated = false;
        bool killed = false;
        bool waited = false;
        int wait_msecs = 0;
    };
    std::vector<Launch> launches;
    bool wait_returns = true;
    std::vector<class MockWatchProcess*> live_instances;
};

class MockWatchProcess final : public ciel::studio::IWatchProcess {
    Q_OBJECT

public:
    explicit MockWatchProcess(MockProcessLog* log, QObject* parent = nullptr)
        : IWatchProcess(parent)
        , log_(log) {}

    ~MockWatchProcess() override {
        auto it = std::find(log_->live_instances.begin(), log_->live_instances.end(), this);
        if (it != log_->live_instances.end()) {
            log_->live_instances.erase(it);
        }
    }

    void start(const QString& program, const QStringList& arguments) override {
        launch_idx_ = log_->launches.size();
        log_->launches.push_back({program, arguments, false, false, false, 0});
        log_->live_instances.push_back(this);
        if (!fail_on_start) {
            running_ = true;
            pid_ = 10000 + static_cast<qint64>(launch_idx_);
            emit started();
        } else {
            running_ = false;
            emit errorOccurred(QProcess::FailedToStart);
        }
    }

    void terminate() override {
        if (launch_idx_ < log_->launches.size()) {
            log_->launches[launch_idx_].terminated = true;
        }
    }

    void kill() override {
        if (launch_idx_ < log_->launches.size()) {
            log_->launches[launch_idx_].killed = true;
        }
        running_ = false;
    }

    bool waitForFinished(int msecs) override {
        if (launch_idx_ < log_->launches.size()) {
            log_->launches[launch_idx_].waited = true;
            log_->launches[launch_idx_].wait_msecs = msecs;
        }
        if (log_->wait_returns) {
            running_ = false;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool isRunning() const override { return running_; }
    [[nodiscard]] qint64 processId() const override { return pid_; }

    void simulateExit(int code, QProcess::ExitStatus status) {
        running_ = false;
        emit finished(code, status);
    }

    bool fail_on_start = false;

private:
    MockProcessLog* log_ = nullptr;
    size_t launch_idx_ = 0;
    bool running_ = false;
    qint64 pid_ = 0;
};

void test_autostart_temp_home() {
    const fs::path tmp = make_temp_dir("ciel_autostart_test");
    const fs::path fake_home = tmp / "home";
    fs::create_directories(fake_home);

    // Point HOME and clear XDG_CONFIG_HOME so default resolution targets temp HOME
    const std::string prev_home = std::getenv("HOME") ? std::getenv("HOME") : "";
    const char* prev_xdg_ptr = std::getenv("XDG_CONFIG_HOME");
    const bool had_xdg = (prev_xdg_ptr != nullptr);
    const std::string prev_xdg = had_xdg ? prev_xdg_ptr : "";

    ::unsetenv("XDG_CONFIG_HOME");
    ::setenv("HOME", fake_home.c_str(), 1);

    ciel::studio::AutostartManager::Options opts;
    opts.exec_path_override = QStringLiteral("/opt/ciel/bin/ciel-studio");

    const QString expected_path = QString::fromStdString(
        (fake_home / ".config" / "autostart" / "ciel-studio.desktop").string());
    assert(ciel::studio::AutostartManager::desktopFilePath(opts) == expected_path);
    assert(!ciel::studio::AutostartManager::isEnabled(opts));

    QString err;
    assert(ciel::studio::AutostartManager::setEnabled(true, opts, &err));
    assert(err.isEmpty());
    assert(fs::exists(expected_path.toStdString()));
    assert(ciel::studio::AutostartManager::isEnabled(opts));

    {
        std::ifstream ifs(expected_path.toStdString());
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(content.find("[Desktop Entry]") != std::string::npos);
        assert(content.find("Type=Application") != std::string::npos);
        assert(content.find("Exec=/opt/ciel/bin/ciel-studio\n") != std::string::npos);
        assert(content.find("Comment=") != std::string::npos);
        assert(content.find("Icon=ciel-studio\n") != std::string::npos);
        assert(content.find("X-GNOME-Autostart-enabled=true\n") != std::string::npos);
    }

    // Uninstall removes the file
    assert(ciel::studio::AutostartManager::setEnabled(false, opts, &err));
    assert(!fs::exists(expected_path.toStdString()));
    assert(!ciel::studio::AutostartManager::isEnabled(opts));
    // Removing when already absent stays idempotent
    assert(ciel::studio::AutostartManager::setEnabled(false, opts, &err));

    // Spaces in Exec path are quoted properly
    opts.exec_path_override = QStringLiteral("/tmp/Ciel Studio/bin/ciel-studio");
    assert(ciel::studio::AutostartManager::setEnabled(true, opts, &err));
    {
        std::ifstream ifs(expected_path.toStdString());
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(content.find("Exec=\"/tmp/Ciel Studio/bin/ciel-studio\"\n") != std::string::npos);
    }

    // Respects XDG_CONFIG_HOME when set
    const fs::path custom_xdg = tmp / "xdg_cfg";
    ::setenv("XDG_CONFIG_HOME", custom_xdg.c_str(), 1);
    assert(ciel::studio::AutostartManager::setEnabled(true, opts, &err));
    assert(fs::exists(custom_xdg / "autostart" / "ciel-studio.desktop"));

    // Restore environment
    if (!prev_home.empty()) {
        ::setenv("HOME", prev_home.c_str(), 1);
    }
    if (had_xdg) {
        ::setenv("XDG_CONFIG_HOME", prev_xdg.c_str(), 1);
    } else {
        ::unsetenv("XDG_CONFIG_HOME");
    }
    fs::remove_all(tmp);
}

void test_watch_binary_resolution() {
    const fs::path tmp = make_temp_dir("ciel_watch_resolve");
    const fs::path studio_dir = tmp / "studio_bin";
    const fs::path path_dir = tmp / "path_bin";
    const fs::path sibling_watch = studio_dir / "ciel-watch";
    const fs::path path_watch = path_dir / "ciel-watch";

    write_executable_stub(path_watch);
    auto fake_path_finder = [&](const QString& name) -> QString {
        if (name == QLatin1String("ciel-watch") && fs::exists(path_watch)) {
            return QString::fromStdString(path_watch.string());
        }
        return {};
    };

    // Sibling absent -> falls back to PATH
    assert(ciel::studio::WatchDaemonManager::resolveBinary(
               QString::fromStdString(studio_dir.string()), fake_path_finder) ==
           QString::fromStdString(path_watch.string()));

    // Non-executable sibling -> still falls back to PATH
    write_non_executable_stub(sibling_watch);
    assert(ciel::studio::WatchDaemonManager::resolveBinary(
               QString::fromStdString(studio_dir.string()), fake_path_finder) ==
           QString::fromStdString(path_watch.string()));

    // Executable sibling present -> preferred over PATH
    write_executable_stub(sibling_watch);
    assert(ciel::studio::WatchDaemonManager::resolveBinary(
               QString::fromStdString(studio_dir.string()), fake_path_finder) ==
           fs::canonical(sibling_watch).string().c_str());

    // Neither present -> empty
    fs::remove(sibling_watch);
    fs::remove(path_watch);
    assert(ciel::studio::WatchDaemonManager::resolveBinary(
               QString::fromStdString(studio_dir.string()), fake_path_finder).isEmpty());

    fs::remove_all(tmp);
}

void test_watch_daemon_lifecycle_with_mock_runner() {
    const fs::path tmp = make_temp_dir("ciel_watch_mgr");
    const fs::path studio_dir = tmp / "bin";
    const fs::path watch_bin = studio_dir / "ciel-watch";
    write_executable_stub(watch_bin);

    MockProcessLog log;
    bool next_fail_start = false;

    ciel::studio::WatchDaemonManager::Options opts;
    opts.studio_dir_override = QString::fromStdString(studio_dir.string());
    opts.pidfile_path_override = QString::fromStdString((tmp / "daemon.pid").string());
    opts.path_finder = [](const QString&) { return QString(); };
    opts.process_factory = [&](QObject* parent) -> std::unique_ptr<ciel::studio::IWatchProcess> {
        auto p = std::make_unique<MockWatchProcess>(&log, parent);
        p->fail_on_start = next_fail_start;
        return p;
    };
    opts.initial_backoff_ms = 20;
    opts.max_backoff_ms = 60;
    opts.stable_run_ms = 80;
    opts.shutdown_timeout_ms = 50;

    {
        ciel::studio::WatchDaemonManager mgr(opts);
        std::vector<int> scheduled_delays;
        QObject::connect(&mgr, &ciel::studio::WatchDaemonManager::restartScheduled,
                         &mgr, [&](int delay_ms, int /*attempt*/) {
            scheduled_delays.push_back(delay_ms);
        });

        // Default off
        assert(!mgr.isEnabled());
        assert(!mgr.isRunning());
        assert(log.launches.empty());

        // Enable -> spawns `ciel-watch run`
        mgr.setEnabled(true);
        assert(mgr.isEnabled());
        assert(mgr.isRunning());
        assert(log.launches.size() == 1);
        assert(log.launches[0].program == QString::fromStdString(watch_bin.string()));
        assert(log.launches[0].arguments == QStringList{QStringLiteral("run")});

        // Idempotent enable does not spawn duplicate
        mgr.setEnabled(true);
        assert(log.launches.size() == 1);

        // Unexpected exit #1 -> backoff 20ms -> restarts
        assert(log.live_instances.size() == 1);
        log.live_instances.back()->simulateExit(1, QProcess::NormalExit);
        assert(!mgr.isRunning());
        assert(mgr.isRestartScheduled());
        assert(pumpUntil([&]() { return log.launches.size() == 2; }, 2000));
        assert(scheduled_delays.size() == 1 && scheduled_delays[0] == 20);

        // Unexpected exit #2 -> backoff 40ms -> restarts
        log.live_instances.back()->simulateExit(2, QProcess::CrashExit);
        assert(pumpUntil([&]() { return log.launches.size() == 3; }, 2000));
        assert(scheduled_delays.size() == 2 && scheduled_delays[1] == 40);

        // Unexpected exit #3 -> capped at max_backoff_ms (60ms)
        log.live_instances.back()->simulateExit(1, QProcess::NormalExit);
        assert(pumpUntil([&]() { return log.launches.size() == 4; }, 2000));
        assert(scheduled_delays.size() == 3 && scheduled_delays[2] == 60);

        // Wait >= stable_run_ms -> unexpected exit resets backoff back to initial (20ms)
        std::this_thread::sleep_for(std::chrono::milliseconds(95));
        log.live_instances.back()->simulateExit(1, QProcess::NormalExit);
        assert(pumpUntil([&]() { return log.launches.size() == 5; }, 2000));
        assert(scheduled_delays.size() == 4 && scheduled_delays[3] == 20);

        // Disable while running -> SIGTERM (terminate) + wait, NO SIGKILL when clean exit
        mgr.setEnabled(false);
        assert(!mgr.isEnabled());
        assert(!mgr.isRunning());
        assert(log.launches[4].terminated);
        assert(log.launches[4].waited);
        assert(!log.launches[4].killed);

        // Ensure no restart happens after explicit disable
        pumpUntil([]() { return false; }, 100);
        assert(log.launches.size() == 5);

        // Re-enable, then simulate unresponsive child -> escalates from SIGTERM to SIGKILL
        log.wait_returns = false;
        mgr.setEnabled(true);
        assert(log.launches.size() == 6);
        mgr.stop();
        assert(log.launches[5].terminated);
        assert(log.launches[5].waited);
        assert(log.launches[5].killed);

        // FailedToStart triggers backoff, and setEnabled(false) cancels pending restart
        log.wait_returns = true;
        next_fail_start = true;
        mgr.setEnabled(true);
        assert(log.launches.size() == 7);
        assert(mgr.isRestartScheduled());
        mgr.setEnabled(false);
        assert(!mgr.isRestartScheduled());
        pumpUntil([]() { return false; }, 80);
        assert(log.launches.size() == 7);
    }

    fs::remove_all(tmp);
}

void test_config_run_watch_daemon_persistence() {
    const fs::path tmp = make_temp_dir("ciel_watch_cfg_persist");
    const std::string settings_path = (tmp / "settings.json").string();

    ciel::Config def_cfg;
    assert(def_cfg.run_watch_daemon == false);

    def_cfg.run_watch_daemon = true;
    assert(ciel::save_settings(def_cfg, settings_path));

    ciel::Config reloaded;
    assert(reloaded.run_watch_daemon == false);
    assert(ciel::load_settings(reloaded, settings_path));
    assert(reloaded.run_watch_daemon == true);

    reloaded.run_watch_daemon = false;
    assert(ciel::save_settings(reloaded, settings_path));
    ciel::Config reloaded2;
    reloaded2.run_watch_daemon = true;
    assert(ciel::load_settings(reloaded2, settings_path));
    assert(reloaded2.run_watch_daemon == false);

    fs::remove_all(tmp);
}

class MockTrayBackend final : public ciel::studio::ITrayFallbackBackend {
    Q_OBJECT

public:
    explicit MockTrayBackend(QObject* parent = nullptr)
        : ITrayFallbackBackend(parent) {}

    [[nodiscard]] bool isAvailable() const override { return available; }
    void setVisible(bool v) override {
        visibility_calls.push_back(v);
        visible = v;
    }
    [[nodiscard]] bool isVisible() const override { return visible; }

    void emitRaise() { emit raiseRequested(); }
    void emitQuit() { emit quitRequested(); }

    bool available = true;
    bool visible = false;
    std::vector<bool> visibility_calls;
};

void test_tray_fallback_visibility_and_live_toggle() {
    auto backend_owned = std::make_unique<MockTrayBackend>();
    MockTrayBackend* backend = backend_owned.get();
    ciel::studio::TrayFallbackController ctrl(std::move(backend_owned));

    std::vector<bool> visibility_events;
    int raise_count = 0;
    int quit_count = 0;
    QObject::connect(&ctrl, &ciel::studio::TrayFallbackController::visibilityChanged,
                     [&](bool vis) { visibility_events.push_back(vis); });
    QObject::connect(&ctrl, &ciel::studio::TrayFallbackController::raiseRequested,
                     [&]() { ++raise_count; });
    QObject::connect(&ctrl, &ciel::studio::TrayFallbackController::quitRequested,
                     [&]() { ++quit_count; });

    // Initial state: daemon OFF -> fallback tray should be shown
    assert(ctrl.shouldShowFallbackTray());
    ctrl.setWatchDaemonEnabled(false);
    assert(ctrl.isFallbackTrayVisible());
    assert((backend->visibility_calls == std::vector<bool>{true}));
    assert((visibility_events == std::vector<bool>{true}));

    // Live toggle ON -> hides/removes studio fallback tray (no duplicate with watch SNI)
    ctrl.setWatchDaemonEnabled(true);
    assert(!ctrl.shouldShowFallbackTray());
    assert(!ctrl.isFallbackTrayVisible());
    assert((backend->visibility_calls == std::vector<bool>{true, false}));
    assert((visibility_events == std::vector<bool>{true, false}));

    // Idempotent ON -> no redundant setVisible call
    ctrl.setWatchDaemonEnabled(true);
    assert((backend->visibility_calls == std::vector<bool>{true, false}));

    // Live toggle OFF -> restores studio fallback tray
    ctrl.setWatchDaemonEnabled(false);
    assert(ctrl.shouldShowFallbackTray());
    assert(ctrl.isFallbackTrayVisible());
    assert((backend->visibility_calls == std::vector<bool>{true, false, true}));
    assert((visibility_events == std::vector<bool>{true, false, true}));

    // Raise & Quit forwarding
    backend->emitRaise();
    backend->emitQuit();
    assert(raise_count == 1);
    assert(quit_count == 1);

    // Model unloaded suppresses tray icon even when watch daemon is OFF
    ctrl.setModelLoaded(false);
    assert(!ctrl.shouldShowFallbackTray());
    assert(!ctrl.isFallbackTrayVisible());
    ctrl.setModelLoaded(true);
    assert(ctrl.shouldShowFallbackTray());
    assert(ctrl.isFallbackTrayVisible());

    // Shutdown suppresses fallback tray even when watch daemon is OFF
    ctrl.setShuttingDown(true);
    assert(!ctrl.shouldShowFallbackTray());
    assert(!ctrl.isFallbackTrayVisible());
    assert((backend->visibility_calls == std::vector<bool>{true, false, true, false, true, false}));
    ctrl.setWatchDaemonEnabled(false);
    assert(!ctrl.isFallbackTrayVisible());

    // Unavailable system tray: does not attempt to show
    auto unavail_owned = std::make_unique<MockTrayBackend>();
    MockTrayBackend* unavail = unavail_owned.get();
    unavail->available = false;
    ciel::studio::TrayFallbackController unavail_ctrl(std::move(unavail_owned));
    unavail_ctrl.setWatchDaemonEnabled(false);
    assert(!unavail_ctrl.isFallbackTrayVisible());
    assert(unavail->visibility_calls.empty());
}

void test_watch_daemon_manager_pidfile_guard() {
    const fs::path tmp = make_temp_dir("ciel_watch_pid_guard");
    const fs::path studio_dir = tmp / "bin";
    const fs::path watch_bin = studio_dir / "ciel-watch";
    const std::string pidfile = (tmp / "daemon.pid").string();
    write_executable_stub(watch_bin);

    // 1. Alive daemon + alive parent -> adopt without spawning duplicate
    {
        assert(ciel::watch::write_daemon_pidfile(pidfile, {4242, 4200, 1700000000}));
        MockProcessLog log;
        std::unordered_set<int64_t> alive{4242, 4200};
        std::vector<int64_t> terminated_pids;

        ciel::studio::WatchDaemonManager::Options opts;
        opts.studio_dir_override = QString::fromStdString(studio_dir.string());
        opts.pidfile_path_override = QString::fromStdString(pidfile);
        opts.path_finder = [](const QString&) { return QString(); };
        opts.process_factory = [&](QObject* parent) {
            return std::make_unique<MockWatchProcess>(&log, parent);
        };
        opts.pid_alive_fn = [&](int64_t pid) { return alive.count(pid) > 0; };
        opts.pid_terminate_fn = [&](int64_t pid) {
            terminated_pids.push_back(pid);
            alive.erase(pid);
            return true;
        };

        ciel::studio::WatchDaemonManager mgr(opts);
        std::vector<bool> running_events;
        QObject::connect(&mgr, &ciel::studio::WatchDaemonManager::runningChanged,
                         &mgr, [&](bool r) { running_events.push_back(r); });

        mgr.setEnabled(true);
        assert(log.launches.empty());
        assert(terminated_pids.empty());
        assert(mgr.isRunning());
        assert(mgr.childPid() == 4242);
        assert((running_events == std::vector<bool>{true}));

        // Idempotent enable does not spawn duplicate
        mgr.setEnabled(true);
        assert(log.launches.empty());
        assert(mgr.childPid() == 4242);

        // Detaches without killing another parent's daemon
        mgr.stop();
        assert(terminated_pids.empty());
        assert(!mgr.isRunning());
        assert(mgr.childPid() == 0);
        assert((running_events == std::vector<bool>{true, false}));
        assert(fs::exists(pidfile));
    }

    // 2. Alive daemon + dead parent (orphan) -> terminate orphan and spawn fresh
    {
        assert(ciel::watch::write_daemon_pidfile(pidfile, {5151, 5100, 1700000000}));
        MockProcessLog log;
        std::unordered_set<int64_t> alive{5151};
        std::vector<int64_t> terminated_pids;

        ciel::studio::WatchDaemonManager::Options opts;
        opts.studio_dir_override = QString::fromStdString(studio_dir.string());
        opts.pidfile_path_override = QString::fromStdString(pidfile);
        opts.path_finder = [](const QString&) { return QString(); };
        opts.process_factory = [&](QObject* parent) {
            return std::make_unique<MockWatchProcess>(&log, parent);
        };
        opts.pid_alive_fn = [&](int64_t pid) { return alive.count(pid) > 0; };
        opts.pid_terminate_fn = [&](int64_t pid) {
            terminated_pids.push_back(pid);
            alive.erase(pid);
            return true;
        };

        ciel::studio::WatchDaemonManager mgr(opts);
        mgr.setEnabled(true);
        assert((terminated_pids == std::vector<int64_t>{5151}));
        assert(!fs::exists(pidfile));
        assert(log.launches.size() == 1);
        assert(mgr.isRunning());
        mgr.stop();
    }

    // 3. Dead daemon pid in pidfile -> spawn fresh without termination
    {
        assert(ciel::watch::write_daemon_pidfile(pidfile, {6161, 6100, 1700000000}));
        MockProcessLog log;
        std::vector<int64_t> terminated_pids;

        ciel::studio::WatchDaemonManager::Options opts;
        opts.studio_dir_override = QString::fromStdString(studio_dir.string());
        opts.pidfile_path_override = QString::fromStdString(pidfile);
        opts.path_finder = [](const QString&) { return QString(); };
        opts.process_factory = [&](QObject* parent) {
            return std::make_unique<MockWatchProcess>(&log, parent);
        };
        opts.pid_alive_fn = [](int64_t) { return false; };
        opts.pid_terminate_fn = [&](int64_t pid) {
            terminated_pids.push_back(pid);
            return true;
        };

        ciel::studio::WatchDaemonManager mgr(opts);
        mgr.setEnabled(true);
        assert(terminated_pids.empty());
        assert(log.launches.size() == 1);
        assert(mgr.isRunning());
        mgr.stop();
    }

    fs::remove_all(tmp);
}

} // namespace

void test_quick_ask_shortcut_and_config_persistence() {
    assert(ciel::studio::toPortalShortcutTrigger(QStringLiteral("Meta+Shift+Space")) ==
           QStringLiteral("LOGO+SHIFT+space"));
    assert(ciel::studio::toPortalShortcutTrigger(QStringLiteral("Ctrl+Alt+K")) ==
           QStringLiteral("CTRL+ALT+K"));
    assert(ciel::studio::toPortalShortcutTrigger(QStringLiteral("Super+Shift+A")) ==
           QStringLiteral("LOGO+SHIFT+A"));

    const fs::path tmp = make_temp_dir("ciel_quick_ask_cfg");
    const std::string settings_path = (tmp / "settings.json").string();

    ciel::Config out;
    out.quick_ask_enabled = false;
    out.quick_ask_shortcut = "Ctrl+Shift+Space";
    out.quick_ask_auto_attach_screen = true;
    out.quick_ask_pinned = true;
    out.quick_ask_position = "bottom-right";
    assert(ciel::save_settings(out, settings_path));

    ciel::Config loaded;
    assert(ciel::load_settings(loaded, settings_path));
    assert(loaded.quick_ask_enabled == false);
    assert(loaded.quick_ask_shortcut == "Ctrl+Shift+Space");
    assert(loaded.quick_ask_auto_attach_screen == true);
    assert(loaded.quick_ask_pinned == true);
    assert(loaded.quick_ask_position == "bottom-right");

    // Invalid position strings fall back to the default "center".
    {
        const fs::path tmp2 = make_temp_dir("ciel_quick_ask_cfg_invalid");
        const std::string settings_path2 = (tmp2 / "settings.json").string();
        {
            std::ofstream ofs(settings_path2);
            ofs << "{ \"quick_ask_position\": \"definitely-not-a-position\" }";
        }
        ciel::Config loaded2;
        assert(ciel::load_settings(loaded2, settings_path2));
        assert(loaded2.quick_ask_position == "center");
        fs::remove_all(tmp2);
    }

    fs::remove_all(tmp);
}

struct SimpleHttpResponse {
    int statusCode = 0;
    QByteArray rawHeaders;
    QByteArray body;
};

SimpleHttpResponse httpRequest(quint16 port,
                               const QByteArray& method,
                               const QByteArray& path,
                               const QByteArray& body = {},
                               const QVector<QPair<QByteArray, QByteArray>>& headers = {}) {
    SimpleHttpResponse res;
    QTcpSocket sock;
    sock.connectToHost(QStringLiteral("127.0.0.1"), port);
    assert(pumpUntil([&]() { return sock.state() == QAbstractSocket::ConnectedState; }, 2000));

    QByteArray req;
    req.append(method + " " + path + " HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1:" + QByteArray::number(port) + "\r\n");
    for (const auto& [k, v] : headers) {
        req.append(k + ": " + v + "\r\n");
    }
    if (!body.isEmpty()) {
        req.append("Content-Type: application/json\r\n");
        req.append("Content-Length: " + QByteArray::number(body.size()) + "\r\n");
    }
    req.append("Connection: close\r\n\r\n");
    req.append(body);
    sock.write(req);
    sock.flush();

    QByteArray raw;
    QObject::connect(&sock, &QTcpSocket::readyRead, [&]() { raw.append(sock.readAll()); });
    assert(pumpUntil([&]() { return sock.state() == QAbstractSocket::UnconnectedState; }, 3000));
    raw.append(sock.readAll());

    const qsizetype sep = raw.indexOf("\r\n\r\n");
    assert(sep > 0);
    res.rawHeaders = raw.left(sep);
    res.body = raw.mid(sep + 4);
    const QList<QByteArray> parts = res.rawHeaders.split('\n')[0].trimmed().split(' ');
    assert(parts.size() >= 2);
    res.statusCode = parts[1].toInt();
    return res;
}

void test_web_server_pin_auth_and_remote_control() {
    const fs::path sess_tmp = make_temp_dir("ciel_web_sess_test");
    const QString sess_path = QString::fromStdString((sess_tmp / "web_sessions.json").string());

    ciel::studio::WebServer server;
    server.setSessionStorePath(sess_path);
    assert(!server.isRunning());

    // Refuse to start without a PIN.
    QString err;
    assert(!server.start(0, QString(), &err));
    assert(!server.isRunning());

    QString sent_text;
    QStringList sent_images;
    bool sent_steer = false;
    bool cancelled = false;
    ciel::studio::WebServerHandlers h;
    h.sendMessage = [&](const QString& text, bool steer, const QStringList& images) {
        sent_text = text;
        sent_steer = steer;
        sent_images = images;
    };
    h.cancelTurn = [&]() { cancelled = true; };
    int edited_turn = -1;
    QString edited_text;
    QStringList edited_images;
    h.editUserTurn = [&](int turnIdx, const QString& text, const QStringList& images) {
        edited_turn = turnIdx;
        edited_text = text;
        edited_images = images;
    };
    server.setHandlers(std::move(h));
    server.setIndexHtml(QByteArrayLiteral("<!doctype html><html><body>Ciel Remote Test</body></html>"));
    server.setInitialized(QStringLiteral("test-model"), QStringLiteral("high"), 100, 4096, 42.5);

    assert(server.start(0, QStringLiteral("246810"), &err));
    assert(server.isRunning());
    const quint16 port = server.boundPort();
    assert(port > 0);

    // Public UI route works without auth.
    const auto index_res = httpRequest(port, "GET", "/");
    assert(index_res.statusCode == 200);
    assert(index_res.body.contains("Ciel Remote Test"));

    // Protected route rejects unauthenticated calls.
    assert(httpRequest(port, "GET", "/api/state").statusCode == 401);

    // Wrong PIN fails with 401.
    const auto bad_auth = httpRequest(port, "POST", "/api/auth", R"({"pin":"000000"})");
    assert(bad_auth.statusCode == 401);

    // Valid PIN succeeds and returns session token + cookie.
    const auto good_auth = httpRequest(port, "POST", "/api/auth", R"({"pin":"246810"})");
    assert(good_auth.statusCode == 200);
    assert(good_auth.rawHeaders.contains("Set-Cookie: ciel_session="));
    const QJsonObject auth_json = QJsonDocument::fromJson(good_auth.body).object();
    const QByteArray token = auth_json.value(QStringLiteral("token")).toString().toLatin1();
    assert(!token.isEmpty());

    const QVector<QPair<QByteArray, QByteArray>> auth_hdr{
        {"Authorization", "Bearer " + token}
    };

    // Authorized state read returns mirrored state.
    const auto state_res = httpRequest(port, "GET", "/api/state", {}, auth_hdr);
    assert(state_res.statusCode == 200);
    const QJsonObject st = QJsonDocument::fromJson(state_res.body).object();
    assert(st.value(QStringLiteral("activeModel")).toString() == QStringLiteral("test-model"));
    assert(st.value(QStringLiteral("reasoningEffort")).toString() == QStringLiteral("high"));

    // Authorized send/cancel invoke handlers (including inline image attachments & steer).
    const auto send_res = httpRequest(port, "POST", "/api/send", R"({"text":"hello from phone"})", auth_hdr);
    assert(send_res.statusCode == 200);
    assert(sent_text == QStringLiteral("hello from phone"));
    assert(!sent_steer);
    assert(sent_images.isEmpty());

    const auto bad_img_res = httpRequest(port, "POST", "/api/send", R"({"text":"hi","images":["/etc/passwd"]})", auth_hdr);
    assert(bad_img_res.statusCode == 400);

    const auto img_res = httpRequest(
        port, "POST", "/api/send",
        R"({"text":"","steer":true,"images":["data:image/png;base64,iVBORw0KGgo="]})",
        auth_hdr);
    assert(img_res.statusCode == 200);
    assert(sent_steer);
    assert(sent_images.size() == 1);
    assert(sent_images[0] == QStringLiteral("data:image/png;base64,iVBORw0KGgo="));

    // Message actions parity: /api/edit_user_turn rewinds + resends a user turn.
    const auto edit_ok = httpRequest(
        port, "POST", "/api/edit_user_turn",
        R"({"turn_idx":1,"text":"revised prompt","images":["data:image/png;base64,iVBORw0KGgo="]})",
        auth_hdr);
    assert(edit_ok.statusCode == 200);
    assert(edited_turn == 1);
    assert(edited_text == QStringLiteral("revised prompt"));
    assert(edited_images.size() == 1);

    // Local file paths are rejected; malformed body is rejected.
    assert(httpRequest(port, "POST", "/api/edit_user_turn",
                       R"({"turn_idx":0,"text":"hi","images":["/etc/passwd"]})", auth_hdr).statusCode == 400);
    assert(httpRequest(port, "POST", "/api/edit_user_turn",
                       "{\"text\": }", auth_hdr).statusCode == 400);

    // Editing while busy is refused.
    server.setBusy(true);
    assert(httpRequest(port, "POST", "/api/edit_user_turn",
                       R"({"turn_idx":0,"text":"hi"})", auth_hdr).statusCode == 409);
    server.setBusy(false);

    // User turns are tagged with turn indices in the mirror; truncation drops
    // everything from the given turn onward.
    server.setThreadLoaded(QStringLiteral("t_edit"), QStringLiteral("Edit test"), QJsonArray{
        QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                    {QStringLiteral("text"), QStringLiteral("first")}},
        QJsonObject{{QStringLiteral("role"), QStringLiteral("assistant")},
                    {QStringLiteral("text"), QStringLiteral("answer")}},
        QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                    {QStringLiteral("text"), QStringLiteral("second")}},
        QJsonObject{{QStringLiteral("role"), QStringLiteral("assistant")},
                    {QStringLiteral("text"), QStringLiteral("answer 2")}}
    });
    {
        const auto tag_res = httpRequest(port, "GET", "/api/state", {}, auth_hdr);
        const QJsonArray tag_msgs = QJsonDocument::fromJson(tag_res.body).object().value(QStringLiteral("messages")).toArray();
        assert(tag_msgs.size() == 4);
        assert(tag_msgs[0].toObject().value(QStringLiteral("turnIdx")).toInt(-1) == 0);
        assert(tag_msgs[2].toObject().value(QStringLiteral("turnIdx")).toInt(-1) == 1);
        assert(!tag_msgs[1].toObject().contains(QStringLiteral("turnIdx")));
    }
    server.truncateFromUserTurn(1);
    {
        const auto trunc_res = httpRequest(port, "GET", "/api/state", {}, auth_hdr);
        const QJsonArray trunc_msgs = QJsonDocument::fromJson(trunc_res.body).object().value(QStringLiteral("messages")).toArray();
        assert(trunc_msgs.size() == 2);
        assert(trunc_msgs[1].toObject().value(QStringLiteral("text")).toString() == QStringLiteral("answer"));
    }
    // Restore a clean mirror for the segment tests that follow.
    server.setThreadLoaded(QString(), QString(), QJsonArray{});

    // Interleaved prose -> tool -> prose produces separate segments with briefs.
    server.noteTurnStarted();
    server.noteReasoningDelta(QStringLiteral("Checking files"));
    server.noteProseStarted();
    server.noteProseDelta(QStringLiteral("Let me inspect that."));
    server.noteToolStarted(1, QStringLiteral("List directory"), QStringLiteral("ls -la"));
    server.noteToolOutput(1, QStringLiteral("file.txt\n"));
    server.noteToolEnded(1, true);
    server.noteProseStarted();
    server.noteProseDelta(QStringLiteral("Found file.txt."));
    server.noteTurnFinished(35.0);

    const auto seg_res = httpRequest(port, "GET", "/api/state", {}, auth_hdr);
    assert(seg_res.statusCode == 200);
    const QJsonArray seg_msgs = QJsonDocument::fromJson(seg_res.body).object().value(QStringLiteral("messages")).toArray();
    assert(seg_msgs.size() == 2);
    assert(seg_msgs[0].toObject().value(QStringLiteral("text")).toString() == QStringLiteral("Let me inspect that."));
    assert(seg_msgs[0].toObject().value(QStringLiteral("summaryEvent")).toString() == QStringLiteral("Thought"));
    assert(seg_msgs[1].toObject().value(QStringLiteral("text")).toString() == QStringLiteral("Found file.txt."));
    assert(seg_msgs[1].toObject().value(QStringLiteral("summaryEvent")).toString() == QStringLiteral("1 tool call"));

    // Dream events: /api/state reflects active dream, raw tool calls are suppressed,
    // consecutive dream starts collapse, and SSE clients receive dream_* events.
    QTcpSocket sse_sock;
    QByteArray sse_buf;
    QObject::connect(&sse_sock, &QTcpSocket::readyRead, [&]() { sse_buf.append(sse_sock.readAll()); });
    sse_sock.connectToHost(QStringLiteral("127.0.0.1"), port);
    assert(pumpUntil([&]() { return sse_sock.state() == QAbstractSocket::ConnectedState; }, 2000));
    sse_sock.write(
        "GET /api/events HTTP/1.1\r\n"
        "Host: 127.0.0.1:" + QByteArray::number(port) + "\r\n"
        "Authorization: Bearer " + token + "\r\n\r\n");
    sse_sock.flush();
    assert(pumpUntil([&]() { return sse_buf.contains("event: state\n"); }, 2000));

    server.noteDreamStarted();
    server.noteDreamStatus(QStringLiteral("Consolidating episodic memories..."));
    server.noteToolStarted(99, QStringLiteral("Read memory"), QStringLiteral("cat memory.md"));
    server.noteToolOutput(99, QStringLiteral("secret dream tool output"));
    server.noteToolEnded(99, true);

    const auto dream_mid_res = httpRequest(port, "GET", "/api/state", {}, auth_hdr);
    assert(dream_mid_res.statusCode == 200);
    const QJsonObject dm = QJsonDocument::fromJson(dream_mid_res.body).object();
    assert(dm.value(QStringLiteral("dreaming")).toBool() == true);
    assert(dm.value(QStringLiteral("dreamStatus")).toString() == QStringLiteral("Consolidating episodic memories..."));
    assert(!dm.value(QStringLiteral("dreamStartedAt")).toString().isEmpty());
    assert(dm.value(QStringLiteral("dreamStartedMs")).toDouble() > 0);
    const QJsonArray dm_msgs = dm.value(QStringLiteral("messages")).toArray();
    assert(dm_msgs.size() == 3); // 2 prior assistant segments + 1 dream row (no raw tool message)
    assert(dm_msgs[2].toObject().value(QStringLiteral("role")).toString() == QStringLiteral("dream"));
    assert(dm_msgs[2].toObject().value(QStringLiteral("active")).toBool() == true);
    assert(dm_msgs[2].toObject().value(QStringLiteral("status")).toString() ==
           QStringLiteral("Consolidating episodic memories..."));

    // Consecutive dream start collapses into the single dream row.
    server.noteDreamStarted();
    assert(server.stateSnapshot().value(QStringLiteral("messages")).toArray().size() == 3);
    server.noteDreamEnded();

    const auto dream_end_res = httpRequest(port, "GET", "/api/state", {}, auth_hdr);
    assert(dream_end_res.statusCode == 200);
    const QJsonObject de = QJsonDocument::fromJson(dream_end_res.body).object();
    assert(de.value(QStringLiteral("dreaming")).toBool() == false);
    assert(de.value(QStringLiteral("dreamStatus")).toString().isEmpty());
    const QJsonArray de_msgs = de.value(QStringLiteral("messages")).toArray();
    assert(de_msgs.size() == 3);
    assert(de_msgs[2].toObject().value(QStringLiteral("active")).toBool() == false);
    assert(de_msgs[2].toObject().value(QStringLiteral("text")).toString().startsWith(QStringLiteral("Dreamed · ")));

    assert(pumpUntil([&]() { return sse_buf.contains("event: dream_ended\n"); }, 2000));
    assert(sse_buf.contains("event: dream_started\n"));
    assert(sse_buf.contains("event: dream_status\n"));
    assert(sse_buf.contains("event: dream_ended\n"));
    assert(!sse_buf.contains("event: tool_started\n"));
    assert(!sse_buf.contains("event: tool_output\n"));
    assert(!sse_buf.contains("event: tool_ended\n"));

    // Confirm request deduplication and bidirectional resolution event.
    server.noteConfirmRequested(42, QStringLiteral("modify"), QStringLiteral("/tmp/a.txt"), QStringLiteral("/ws"));
    server.noteConfirmRequested(42, QStringLiteral("modify"), QStringLiteral("/tmp/a.txt"), QStringLiteral("/ws"));
    assert(server.stateSnapshot().value(QStringLiteral("pendingConfirms")).toArray().size() == 1);
    server.noteConfirmResolved(42);
    assert(server.stateSnapshot().value(QStringLiteral("pendingConfirms")).toArray().isEmpty());
    assert(pumpUntil([&]() { return sse_buf.contains("event: confirm_resolved\n"); }, 2000));

    // Client background state tracking + push notification SSE delivery.
    assert(server.hasConnectedClient());
    assert(!server.hasBackgroundClient());
    const auto bg_res = httpRequest(port, "POST", "/api/client-state", R"({"visible":false})", auth_hdr);
    assert(bg_res.statusCode == 200);
    assert(server.hasBackgroundClient());
    server.sendPushNotification(QStringLiteral("Ciel Studio"), QStringLiteral("Done!"), QStringLiteral("turn"), QStringLiteral("t1"));
    assert(pumpUntil([&]() { return sse_buf.contains("event: push_notification\n"); }, 2000));
    const auto fg_res = httpRequest(port, "POST", "/api/client-state", R"({"visible":true})", auth_hdr);
    assert(fg_res.statusCode == 200);
    assert(!server.hasBackgroundClient());
    sse_sock.disconnectFromHost();

    // Thread switch while dreaming keeps top-level dreaming state alive for /api/state.
    server.noteDreamStarted();
    server.setThreadLoaded(QStringLiteral("t1"), QStringLiteral("Loaded"), QJsonArray{});
    const QJsonObject after_load = server.stateSnapshot();
    assert(after_load.value(QStringLiteral("dreaming")).toBool() == true);
    server.noteDreamStatus(QStringLiteral("Pruning stale items..."));
    server.noteDreamEnded();
    assert(server.stateSnapshot().value(QStringLiteral("dreaming")).toBool() == false);

    const auto cancel_res = httpRequest(port, "POST", "/api/cancel", {}, auth_hdr);
    assert(cancel_res.statusCode == 200);
    assert(cancelled);

    // Logout invalidates token.
    assert(httpRequest(port, "POST", "/api/logout", {}, auth_hdr).statusCode == 200);
    assert(httpRequest(port, "GET", "/api/state", {}, auth_hdr).statusCode == 401);

    // Re-auth, restart with SAME PIN -> persisted session cookie stays valid.
    const auto auth2 = httpRequest(port, "POST", "/api/auth", R"({"pin":"246810"})");
    assert(auth2.statusCode == 200);
    const QByteArray token2 = QJsonDocument::fromJson(auth2.body).object().value(QStringLiteral("token")).toString().toLatin1();
    server.stop();
    assert(server.start(port, QStringLiteral("246810"), &err));
    assert(httpRequest(port, "GET", "/api/state", {}, {{"Authorization", "Bearer " + token2}}).statusCode == 200);

    // Change PIN -> invalidates existing sessions (including on disk).
    assert(server.start(port, QStringLiteral("135791"), &err));
    assert(httpRequest(port, "GET", "/api/state", {}, {{"Authorization", "Bearer " + token2}}).statusCode == 401);

    // Brute-force lockout after 5 wrong attempts.
    for (int i = 0; i < 4; ++i) {
        assert(httpRequest(port, "POST", "/api/auth", R"({"pin":"999999"})").statusCode == 401);
    }
    assert(httpRequest(port, "POST", "/api/auth", R"({"pin":"999999"})").statusCode == 429);
    // Even correct PIN is rejected while locked out.
    assert(httpRequest(port, "POST", "/api/auth", R"({"pin":"135791"})").statusCode == 429);

    // KaTeX static asset serving + path traversal protection.
    const fs::path katex_tmp = make_temp_dir("ciel_katex_test");
    const fs::path katex_css = katex_tmp / "dist" / "katex.min.css";
    fs::create_directories(katex_css.parent_path());
    {
        std::ofstream ofs(katex_css);
        ofs << ".katex { display: inline; }";
    }
    server.setKatexDir(QString::fromStdString(katex_tmp.string()));
    const auto katex_ok = httpRequest(port, "GET", "/katex/dist/katex.min.css");
    assert(katex_ok.statusCode == 200);
    assert(katex_ok.rawHeaders.contains("Content-Type: text/css"));
    assert(katex_ok.body.contains(".katex"));
    assert(httpRequest(port, "GET", "/katex/../secret.txt").statusCode == 403);
    fs::remove_all(katex_tmp);

    server.stop();
    assert(!server.isRunning());
    fs::remove_all(sess_tmp);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    test_autostart_temp_home();
    test_watch_binary_resolution();
    test_watch_daemon_lifecycle_with_mock_runner();
    test_config_run_watch_daemon_persistence();
    test_tray_fallback_visibility_and_live_toggle();
    test_watch_daemon_manager_pidfile_guard();
    test_quick_ask_shortcut_and_config_persistence();
    test_web_server_pin_auth_and_remote_control();

    std::cout << "All ciel_studio_service tests passed!\n";
    return 0;
}

#include "studio_service_test_main.moc"
