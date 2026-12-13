#pragma once

#include "bridge/agent_bridge.hpp"
#include "service/tray_fallback_controller.hpp"
#include "service/watch_daemon_manager.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/chat_view.hpp"
#include "widgets/diff_sidebar_widget.hpp"
#include "widgets/dream_view.hpp"
#include "widgets/settings_page.hpp"
#include "widgets/sidebar_widget.hpp"

#include <QEvent>
#include <QFrame>
#include <QLabel>
#include <QMainWindow>
#include <QPushButton>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>
#include <chrono>

namespace ciel::studio {

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(ThemeManager* theme, QWidget* parent = nullptr);
    ~MainWindow() override;
    void openThreadById(const QString& thread_id);
    void raiseAndActivate();

public slots:
    void shutdownBeforeQuit();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private slots:
    void handleNewChat();
    void handleOpenSettings();
    void handleBackFromSettings();
    void handleToggleSidebar();
    void handleConfigApplied(const ciel::Config& cfg);
    void applyWatchDaemonSetting(bool enabled);
    void handleQuitRequested();
    void applyTheme();
    void enterDreamView(bool trigger_if_due = false);
    void exitDreamView();

private:
    void wireSignals();
    void runFirstLaunchOnboardingIfNeeded();
    void showToast(const QString& text, int duration_ms = 3500);
    void repositionToast();
    void dismissToast(QFrame* card);

    ThemeManager* theme_ = nullptr;
    AgentBridge* bridge_ = nullptr;
    WatchDaemonManager* watch_daemon_mgr_ = nullptr;
    TrayFallbackController* tray_fallback_ctrl_ = nullptr;

    SidebarWidget* sidebar_ = nullptr;
    SessionDiffSidebarWidget* diff_sidebar_ = nullptr;
    QPushButton* sidebar_toggle_btn_ = nullptr;
    QLabel* title_label_ = nullptr;
    QWidget* top_bar_ = nullptr;

    QStackedWidget* window_stack_ = nullptr;
    QWidget* main_shell_ = nullptr;
    DreamView* dream_view_ = nullptr;

    QStackedWidget* stack_ = nullptr;
    ChatView* chat_view_ = nullptr;
    SettingsPage* settings_page_ = nullptr;

    QWidget* toast_layer_ = nullptr;
    QVBoxLayout* toast_layout_ = nullptr;
    QVector<QFrame*> toast_cards_;

    QTimer* dream_idle_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_ui_activity_tp_{std::chrono::steady_clock::now()};
    bool in_dream_view_ = false;

    bool user_collapsed_sidebar_ = false;
    bool auto_collapsed_ = false;
    bool force_quit_ = false;
};

} // namespace ciel::studio
