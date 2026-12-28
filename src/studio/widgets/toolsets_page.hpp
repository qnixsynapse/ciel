#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"

#include <QComboBox>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QVector>
#include <QWidget>

namespace ciel::studio {

class ToolsetsPage final : public QWidget {
    Q_OBJECT

public:
    explicit ToolsetsPage(ThemeManager* theme, QWidget* parent = nullptr);

    void setEmbedded(bool embedded);
    void setToolsets(const QVector<ToolsetItem>& items);
    void setOAuthStatus(const QString& name, const QString& status, bool done, bool ok);

signals:
    void backRequested();
    void refreshRequested();
    void addRequested(const ciel::ToolsetConfig& cfg);
    void removeRequested(const QString& name);
    void toggleEnabledRequested(const QString& name, bool enabled);
    void authenticateRequested(const QString& name);
    void connectRequested(const QString& name);

private slots:
    void applyTheme();
    void handleAddClicked();

private:
    void rebuildList();

    ThemeManager* theme_ = nullptr;
    QVector<ToolsetItem> items_;
    bool embedded_ = false;

    QWidget* hdr_bar_ = nullptr;
    QPushButton* back_btn_ = nullptr;
    QPushButton* refresh_btn_ = nullptr;
    QPushButton* toggle_add_btn_ = nullptr;

    QFrame* attention_banner_ = nullptr;
    QLabel* attention_dot_ = nullptr;
    QLabel* attention_text_ = nullptr;
    QPushButton* attention_action_btn_ = nullptr;
    QString attention_toolset_name_;

    QLabel* status_banner_ = nullptr;

    QFrame* add_card_ = nullptr;
    QLineEdit* name_edit_ = nullptr;
    QLineEdit* url_edit_ = nullptr;
    QLineEdit* desc_edit_ = nullptr;
    QComboBox* auth_combo_ = nullptr;
    QLineEdit* bearer_edit_ = nullptr;
    QPushButton* add_btn_ = nullptr;

    QWidget* list_container_ = nullptr;
    QVBoxLayout* list_layout_ = nullptr;
};

} // namespace ciel::studio
