#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"

#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPair>
#include <QTimer>
#include <QProgressBar>
#include <QPushButton>
#include <QVector>
#include <QVBoxLayout>
#include <QWidget>

namespace ciel::studio {

class SidebarWidget final : public QWidget {
    Q_OBJECT

public:
    explicit SidebarWidget(ThemeManager* theme, QWidget* parent = nullptr);

    void setThreads(const QVector<ThreadSummary>& threads, const QString& active_id = {});
    // Live working-thread indicator: shows a pulsing dot on the given
    // thread's row (empty id clears it).
    void setWorkingThreadId(const QString& thread_id);
    void setCliOwnedThreads(const QStringList& thread_ids);
    void setActiveThreadId(const QString& id);
    void setModel(const QString& model);
    void setModelLoadingState(const QString& modelName, bool loading, double progress = -1.0);
    void setContextStats(int used_tokens, int max_tokens);
    void setJobs(const QVector<JobSummary>& jobs);
    void setHelpers(const QVector<HelperSummary>& helpers);
    void setTelemetryChecked(bool checked);
    void setTelemetryVisible(bool visible);

protected:
    // .fig: chat-row actions (⋮) appear only on row hover
    bool eventFilter(QObject* watched, QEvent* event) override;

signals:
    void newChatRequested();
    void telemetryToggled(bool checked);
    void threadSelected(const QString& thread_id);
    void threadRenameRequested(const QString& thread_id, const QString& new_title);
    void threadDeleteRequested(const QString& thread_id);
    void toolsetsRequested();
    void settingsRequested();
    void jobsPanelRequested();
    void helperStopRequested(int helper_id);
    // Periodic re-snapshot while helpers are running (live activity snippets).
    void helpersRefreshRequested();
    void quitRequested();

private slots:
    void applyTheme();
    void clearFinishedJobs();

private:
    // Stable per-thread row handles so setThreads() can update rows in place.
    struct ThreadRowStyleState {
        QString label;
        bool active = false;
        bool working = false;
        bool cli = false;
    };
    struct ThreadRow {
        QString id;
        QListWidgetItem* item = nullptr;
        QWidget* root = nullptr;
        QLabel* label = nullptr;
        QWidget* accent = nullptr;
        QLabel* work_dot = nullptr;
        QLabel* cli_badge = nullptr;
        QPushButton* menu_btn = nullptr;
        ThreadRowStyleState styled;
    };

    void buildRow(const ThreadSummary& th, int index);
    void showThreadContextMenu(const QString& tid, const QPoint& global_pos);
    void promptRenameThread(const QString& tid);
    void applyRowStyles(ThreadRow& row);
    void syncRowContent(ThreadRow& row, const ThreadSummary& th);
    void restyleRowById(const QString& id);
    [[nodiscard]] QString workDotCss() const;
    void startWorkPulse();
    void stopWorkPulse();

    void rebuildJobs();
    void applyJobsTheme();
    void addJobRow(const JobSummary& job);
    void addFinishedToggleRow(int total, int killed, int failed, int done);

    void rebuildHelpers();
    void addHelperRow(const HelperSummary& helper);
    void addHelpersFinishedToggleRow(int total, int failed, int cancelled, int done);
    void syncHelpersRefreshTimer();
    // Shared job/helper row theming loop (applied to a row container layout).
    void applyJobListTheme(QVBoxLayout* layout);

    ThemeManager* theme_ = nullptr;
    QMenu* theme_menu_ = nullptr;
    QWidget* brand_dot_ = nullptr;
    QLabel* brand_title_ = nullptr;
    QLineEdit* search_edit_ = nullptr;
    QPushButton* new_chat_btn_ = nullptr;
    QLabel* new_chat_badge_ = nullptr;
    QLabel* new_chat_shortcut_ = nullptr;

    QPushButton* telemetry_btn_ = nullptr;
    QLabel* telemetry_badge_ = nullptr;
    QLabel* telemetry_shortcut_ = nullptr;

    QLabel* model_icon_ = nullptr;
    QLabel* model_label_ = nullptr;
    QLabel* ctx_label_ = nullptr;
    QLabel* ctx_value_ = nullptr;
    QProgressBar* ctx_bar_ = nullptr;
    QLabel* model_load_label_ = nullptr;
    QProgressBar* model_load_bar_ = nullptr;

    QPushButton* jobs_hdr_btn_ = nullptr;
    QPushButton* jobs_clear_btn_ = nullptr;
    QLabel* jobs_count_badge_ = nullptr;
    QLabel* jobs_empty_ = nullptr;
    QWidget* jobs_container_ = nullptr;
    QVBoxLayout* jobs_layout_ = nullptr;

    QLabel* helpers_hdr_label_ = nullptr;
    QLabel* helpers_count_badge_ = nullptr;
    QWidget* helpers_section_ = nullptr;
    QVBoxLayout* helpers_layout_ = nullptr;
    QTimer* helpers_refresh_timer_ = nullptr;

    QListWidget* chats_list_ = nullptr;
    QProgressBar* threads_loading_bar_ = nullptr;
    bool threads_loaded_ = false;
    QHash<QString, ThreadRow> thread_rows_;
    QString working_thread_id_;
    QTimer* work_pulse_timer_ = nullptr;
    bool work_pulse_on_ = true;
    QPushButton* toolsets_btn_ = nullptr;
    QLabel* toolsets_icon_ = nullptr;
    QPushButton* settings_btn_ = nullptr;
    QLabel* settings_icon_ = nullptr;
    QPushButton* theme_btn_ = nullptr;
    QPushButton* quit_btn_ = nullptr;

    QString active_thread_id_;
    QVector<ThreadSummary> last_threads_;
    QHash<QWidget*, QPushButton*> row_menu_buttons_;
    QStringList cli_owned_thread_ids_;
    QVector<JobSummary> jobs_;
    QHash<int, QPair<QString, QString>> dismissed_terminal_jobs_;
    bool finished_jobs_expanded_ = false;
    QVector<HelperSummary> helpers_;
    bool helpers_finished_expanded_ = false;
    int context_max_ = 0;
};

} // namespace ciel::studio
