#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"

#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QVector>
#include <QWidget>

namespace ciel::studio {

class SessionDiffSidebarWidget final : public QWidget {
    Q_OBJECT

public:
    explicit SessionDiffSidebarWidget(ThemeManager* theme, QWidget* parent = nullptr);

    void setDiffs(const QVector<ToolDiffItem>& diffs);
    [[nodiscard]] const QVector<ToolDiffItem>& diffs() const { return diffs_; }

signals:
    void closeRequested();

private slots:
    void applyTheme();

private:
    void rebuildList();

    ThemeManager* theme_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* summary_label_ = nullptr;
    QPushButton* close_btn_ = nullptr;
    QScrollArea* scroll_ = nullptr;
    QWidget* list_container_ = nullptr;
    QVBoxLayout* list_layout_ = nullptr;
    QVector<ToolDiffItem> diffs_;
};

} // namespace ciel::studio
