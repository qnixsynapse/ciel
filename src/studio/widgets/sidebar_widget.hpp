#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"

#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QVector>
#include <QWidget>
#include <array>

namespace ciel::studio {

class SidebarWidget final : public QWidget {
    Q_OBJECT

public:
    explicit SidebarWidget(ThemeManager* theme, QWidget* parent = nullptr);

    void setThreads(const QVector<ThreadSummary>& threads, const QString& active_id = {});
    void setActiveThreadId(const QString& id);

signals:
    void newChatRequested();
    void threadSelected(const QString& thread_id);
    void threadDeleteRequested(const QString& thread_id);
    void settingsRequested();

private slots:
    void applyTheme();

private:
    ThemeManager* theme_ = nullptr;
    QPushButton* new_chat_btn_ = nullptr;
    QLabel* new_chat_badge_ = nullptr;
    QLabel* new_chat_shortcut_ = nullptr;
    QListWidget* chats_list_ = nullptr;
    QPushButton* settings_btn_ = nullptr;
    QLabel* settings_icon_ = nullptr;

    QString active_thread_id_;
};

} // namespace ciel::studio
