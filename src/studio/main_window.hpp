#pragma once

#include "bridge/acp_client.hpp"
#include "bridge/agent_bridge.hpp"
#include "service/global_shortcut_controller.hpp"
#include "service/screen_capture_service.hpp"
#include "service/tray_fallback_controller.hpp"
#include "service/watch_service.hpp"
#include "service/web_server.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/chat_view.hpp"
#include "widgets/diff_sidebar_widget.hpp"
#include "widgets/dream_view.hpp"
#include "widgets/quick_ask_popup.hpp"
#include "widgets/settings_page.hpp"
#include "widgets/sidebar_widget.hpp"
#include "widgets/telemetry_dashboard.hpp"
#include "widgets/toolsets_page.hpp"

#include <QEvent>
#include <QFrame>
#include <QHash>
#include <QLabel>
#include <QMainWindow>
#include <QPushButton>
#include <QStackedWidget>
#include <QTimer>
#include <QProgressBar>
#include <QVBoxLayout>
#include <QVector>
#include <chrono>
#include <functional>
#include <vector>

namespace ciel::studio {

class QtTrayFallbackBackend;

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(ThemeManager* theme, QWidget* parent = nullptr);
    ~MainWindow() override;
    void openThreadById(const QString& thread_id);
    void raiseAndActivate();
    void toggleQuickAsk();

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
    void handleBackFromSettings();
    void handleToggleSidebar();
    void handleConfigApplied(const ciel::Config& cfg);
    void applyWatchDaemonSetting(bool enabled);
    void applyQuickAskSettings(const ciel::Config& cfg);
    void applyWebServerSettings(const ciel::Config& cfg);
    void openQuickAskInThread(const QString& prompt,
                              const QStringList& image_data_uris,
                              const QStringList& attached_files,
                              const QString& response_text);
    void handleQuitRequested();
    void handleAcpButton();
    void applyTheme();
    void enterDreamView(bool trigger_if_due = false);
    void exitDreamView();

private:
    void wireSignals();
    void wireWebServer();
    void updateTrayActivity(OrbState state, const QString& label, const QString& detail = QString());
    void syncTrayWithCliIfIdle();
    void updateCliOwnershipReadOnly();
    void restoreTrayAfterQuickAsk();
    void updateModelLoadedState(bool loaded);
    void recomputeSelectedModelLoaded();
    void runFirstLaunchOnboardingIfNeeded();
    void showToast(const QString& text, int duration_ms = 3500);
    void sendDesktopNotification(const QString& title,
                                 const QString& body,
                                 const QString& urgency,
                                 const QVector<QPair<QString, QString>>& actions,
                                 std::function<void(const QString& action_id)> on_action);
    void updateTopBarContext(int used_tokens, int max_tokens);
    void repositionToast();
    void dismissToast(QFrame* card);
    void syncWindowLayoutForSize(int width);
    void startAcpAgent(const ciel::AcpAgentProfile& profile);
    void stopAcpAgent();
    void updateAcpChip();
    void wireAcpClient(AcpClient* client);
    [[nodiscard]] bool acpActive() const;

    ThemeManager* theme_ = nullptr;
    AgentBridge* bridge_ = nullptr;
    AcpClient* acp_client_ = nullptr;
    std::vector<ciel::AcpAgentProfile> acp_profiles_;
    QHash<QString, qulonglong> acp_tool_index_;
    qulonglong acp_tool_counter_ = 0;
    WatchService* watch_service_ = nullptr;
    WebServer* web_server_ = nullptr;
    std::unique_ptr<IGlobalShortcutBackend> global_shortcut_;
    std::unique_ptr<IScreenCaptureBackend> screen_capture_;
    QuickAskPopup* quick_ask_popup_ = nullptr;
    QtTrayFallbackBackend* tray_backend_ = nullptr;
    TrayFallbackController* tray_fallback_ctrl_ = nullptr;
    bool watch_daemon_enabled_ = false;
    bool model_loaded_ = false;
    QString active_model_;
    QVector<ModelItem> last_models_;
    bool tray_turn_active_ = false;
    bool quick_ask_active_ = false;
    quint64 quick_ask_request_id_ = 0;
    OrbState tray_state_ = OrbState::Resting;
    QTimer* model_poll_timer_ = nullptr;

    SidebarWidget* sidebar_ = nullptr;
    SessionDiffSidebarWidget* diff_sidebar_ = nullptr;
    TelemetryDashboard* telemetry_panel_ = nullptr;
    QPushButton* sidebar_toggle_btn_ = nullptr;
    QLabel* title_label_ = nullptr;
    QWidget* top_bar_ = nullptr;
    QWidget* ctx_readout_ = nullptr;
    QLabel* ctx_prefix_label_ = nullptr;
    QProgressBar* ctx_bar_ = nullptr;
    QLabel* ctx_pct_label_ = nullptr;
    int ctx_used_ = 0;
    int ctx_max_ = 0;

    QStackedWidget* window_stack_ = nullptr;
    QWidget* main_shell_ = nullptr;
    DreamView* dream_view_ = nullptr;

    QStackedWidget* stack_ = nullptr;
    ChatView* chat_view_ = nullptr;
    SettingsPage* settings_page_ = nullptr;
    ToolsetsPage* toolsets_page_ = nullptr;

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
