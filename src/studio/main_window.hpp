#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/chat_view.hpp"
#include "widgets/diff_sidebar_widget.hpp"
#include "widgets/settings_page.hpp"
#include "widgets/sidebar_widget.hpp"

#include <QLabel>
#include <QMainWindow>
#include <QPushButton>
#include <QStackedWidget>
#include <QTimer>

namespace ciel::studio {

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(ThemeManager* theme, QWidget* parent = nullptr);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private slots:
    void handleNewChat();
    void handleOpenSettings();
    void handleBackFromSettings();
    void handleToggleSidebar();
    void handleConfigApplied(const ciel::Config& cfg);
    void applyTheme();

private:
    void wireSignals();
    void showToast(const QString& text, int duration_ms = 3500);
    void repositionToast();

    ThemeManager* theme_ = nullptr;
    AgentBridge* bridge_ = nullptr;

    SidebarWidget* sidebar_ = nullptr;
    SessionDiffSidebarWidget* diff_sidebar_ = nullptr;
    QPushButton* sidebar_toggle_btn_ = nullptr;
    QLabel* title_label_ = nullptr;
    QWidget* top_bar_ = nullptr;

    QStackedWidget* stack_ = nullptr;
    ChatView* chat_view_ = nullptr;
    SettingsPage* settings_page_ = nullptr;

    QLabel* toast_label_ = nullptr;
    QTimer* toast_timer_ = nullptr;

    bool user_collapsed_sidebar_ = false;
    bool auto_collapsed_ = false;
};

} // namespace ciel::studio
