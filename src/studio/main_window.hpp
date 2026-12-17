#pragma once

#include "bridge/agent_bridge.hpp"
#include "service/llama_host_manager.hpp"
#include "service/tray_fallback_controller.hpp"
#include "service/watch_service.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/chat_view.hpp"
#include "widgets/diff_sidebar_widget.hpp"
#include "widgets/dream_view.hpp"
#include "widgets/model_hub_page.hpp"
#include "widgets/model_settings_page.hpp"
#include "widgets/settings_page.hpp"
#include "widgets/sidebar_widget.hpp"
#include "widgets/telemetry_dashboard.hpp"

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

class QtTrayFallbackBackend;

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
    void showEvent(QShowEvent* event) override;
    void changeEvent(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private slots:
    void handleNewChat();
    void handleOpenSettings();
    void handleOpenModelHub();
    void handleOpenModelSettings();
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
    void updateTrayActivity(OrbState state, const QString& label, const QString& detail = QString());
    void updateModelLoadedState(bool loaded);
    void recomputeSelectedModelLoaded();
    void ensureLlamaRouterStarted(const ciel::Config& cfg);
    void loadLocalModelInRouter(const QString& modelPath);
    void runFirstLaunchOnboardingIfNeeded();
    void showToast(const QString& text, int duration_ms = 3500);
    void repositionToast();
    void dismissToast(QFrame* card);
    void syncWindowLayoutForSize(int width);

    ThemeManager* theme_ = nullptr;
    AgentBridge* bridge_ = nullptr;
    WatchService* watch_service_ = nullptr;
    LlamaHostManager* llama_host_ = nullptr;
    QtTrayFallbackBackend* tray_backend_ = nullptr;
    TrayFallbackController* tray_fallback_ctrl_ = nullptr;
    bool watch_daemon_enabled_ = false;
    bool model_loaded_ = false;
    QString active_model_;
    QVector<ModelItem> last_models_;
    bool tray_turn_active_ = false;
    OrbState tray_state_ = OrbState::Resting;
    QTimer* model_poll_timer_ = nullptr;

    SidebarWidget* sidebar_ = nullptr;
    SessionDiffSidebarWidget* diff_sidebar_ = nullptr;
    TelemetryDashboard* telemetry_panel_ = nullptr;
    QPushButton* sidebar_toggle_btn_ = nullptr;
    QLabel* title_label_ = nullptr;
    QWidget* top_bar_ = nullptr;

    QStackedWidget* window_stack_ = nullptr;
    QWidget* main_shell_ = nullptr;
    DreamView* dream_view_ = nullptr;

    QStackedWidget* stack_ = nullptr;
    ChatView* chat_view_ = nullptr;
    SettingsPage* settings_page_ = nullptr;
    ModelHubPage* model_hub_page_ = nullptr;
    ModelSettingsPage* model_settings_page_ = nullptr;

    QWidget* toast_layer_ = nullptr;
    QVBoxLayout* toast_layout_ = nullptr;
    QVector<QFrame*> toast_cards_;

    QTimer* dream_idle_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_ui_activity_tp_{std::chrono::steady_clock::now()};
    bool in_dream_view_ = false;

    bool user_collapsed_sidebar_ = false;
    bool auto_collapsed_ = false;
    QString pending_router_load_model_;
    bool force_quit_ = false;
};

} // namespace ciel::studio
