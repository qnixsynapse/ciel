#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"

#include <QHideEvent>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>
#include <QWidget>

class QPlainTextEdit;

namespace ciel::studio {

class SessionDiffSidebarWidget final : public QWidget {
    Q_OBJECT

public:
    explicit SessionDiffSidebarWidget(ThemeManager* theme, QWidget* parent = nullptr);

    void setDiffs(const QVector<ToolDiffItem>& diffs);
    void setJobs(const QVector<JobSummary>& jobs);
    [[nodiscard]] const QVector<ToolDiffItem>& diffs() const { return diffs_; }
    [[nodiscard]] const QVector<JobSummary>& jobs() const { return jobs_; }
    [[nodiscard]] bool hasRunningJobs() const;

signals:
    void closeRequested();
    void killJobRequested(int job_id);
    void refreshJobsRequested();

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private slots:
    void applyTheme();

private:
    void rebuildList();
    void addSectionHeader(const QString& title, const QString& right_rich_text);
    void addJobCard(const JobSummary& job);
    void addDiffCard(const ToolDiffItem& d, bool expanded = false);
    static void populateDiffView(QPlainTextEdit* view, const ToolDiffItem& d, ThemeManager* theme);

    ThemeManager* theme_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* summary_label_ = nullptr;
    QPushButton* close_btn_ = nullptr;
    QScrollArea* scroll_ = nullptr;
    QWidget* list_container_ = nullptr;
    QVBoxLayout* list_layout_ = nullptr;
    QTimer* jobs_refresh_timer_ = nullptr;
    bool list_dirty_ = false;
    QVector<ToolDiffItem> diffs_;
    QVector<JobSummary> jobs_;
};

} // namespace ciel::studio
