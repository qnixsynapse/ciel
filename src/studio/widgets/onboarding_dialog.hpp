#pragma once

#include "config.hpp"
#include "ui/theme_manager.hpp"

#include <QDialog>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVector>

namespace ciel::studio {

class OnboardingDialog final : public QDialog {
    Q_OBJECT

public:
    explicit OnboardingDialog(ThemeManager* theme, QWidget* parent = nullptr);

    [[nodiscard]] ciel::UserProfile profile() const;

private slots:
    void applyTheme();

private:
    ThemeManager* theme_ = nullptr;

    QFrame* card_ = nullptr;
    QFrame* privacy_box_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* subtitle_label_ = nullptr;
    QLabel* privacy_label_ = nullptr;
    QVector<QLabel*> field_labels_;

    QLineEdit* name_edit_ = nullptr;
    QLineEdit* pronouns_edit_ = nullptr;
    QLineEdit* interests_edit_ = nullptr;
    QPlainTextEdit* extra_edit_ = nullptr;

    QPushButton* skip_btn_ = nullptr;
    QPushButton* continue_btn_ = nullptr;
};

} // namespace ciel::studio
