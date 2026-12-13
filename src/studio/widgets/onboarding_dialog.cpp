#include "widgets/onboarding_dialog.hpp"

#include <QHBoxLayout>
#include <QVBoxLayout>

namespace ciel::studio {

OnboardingDialog::OnboardingDialog(ThemeManager* theme, QWidget* parent)
    : QDialog(parent)
    , theme_(theme) {
    setWindowTitle(QStringLiteral("Welcome to Ciel Studio"));
    setModal(true);
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setMinimumWidth(480);
    resize(520, 560);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(18, 18, 18, 18);

    card_ = new QFrame(this);
    card_->setObjectName(QStringLiteral("onboardingCard"));
    auto* card_lay = new QVBoxLayout(card_);
    card_lay->setContentsMargins(22, 20, 22, 20);
    card_lay->setSpacing(14);

    auto* header_lay = new QVBoxLayout();
    header_lay->setContentsMargins(0, 0, 0, 0);
    header_lay->setSpacing(4);

    title_label_ = new QLabel(QStringLiteral("Welcome to Ciel Studio"), card_);
    title_label_->setStyleSheet(QStringLiteral("font-size: 18px; font-weight: 600;"));
    subtitle_label_ = new QLabel(
        QStringLiteral("Tell Ciel a bit about yourself. Saved locally and shared across models."),
        card_
    );
    subtitle_label_->setWordWrap(true);
    header_lay->addWidget(title_label_);
    header_lay->addWidget(subtitle_label_);
    card_lay->addLayout(header_lay);

    auto addField = [&](const QString& label_text, QWidget* editor) {
        auto* group = new QVBoxLayout();
        group->setContentsMargins(0, 0, 0, 0);
        group->setSpacing(5);
        auto* lbl = new QLabel(label_text, card_);
        field_labels_.push_back(lbl);
        group->addWidget(lbl);
        group->addWidget(editor);
        card_lay->addLayout(group);
    };

    name_edit_ = new QLineEdit(card_);
    name_edit_->setPlaceholderText(QStringLiteral("How should Ciel address you? (e.g. Alex)"));
    addField(QStringLiteral("Name"), name_edit_);

    pronouns_edit_ = new QLineEdit(card_);
    pronouns_edit_->setPlaceholderText(QStringLiteral("e.g. she/her, he/him, they/them"));
    addField(QStringLiteral("Pronouns (optional)"), pronouns_edit_);

    interests_edit_ = new QLineEdit(card_);
    interests_edit_->setPlaceholderText(QStringLiteral("e.g. systems programming, music, design"));
    addField(QStringLiteral("Interests (optional)"), interests_edit_);

    extra_edit_ = new QPlainTextEdit(card_);
    extra_edit_->setPlaceholderText(
        QStringLiteral("Facts or preferences that apply across both local and cloud models")
    );
    extra_edit_->setTabChangesFocus(true);
    extra_edit_->setFixedHeight(78);
    addField(QStringLiteral("Extra information (optional)"), extra_edit_);

    privacy_box_ = new QFrame(card_);
    privacy_box_->setObjectName(QStringLiteral("privacyBox"));
    auto* priv_lay = new QVBoxLayout(privacy_box_);
    priv_lay->setContentsMargins(12, 10, 12, 10);
    privacy_label_ = new QLabel(
        QStringLiteral("Privacy: when you run a local model, your conversations and data never leave "
                       "this device. Cloud model providers receive the data you send them."),
        privacy_box_
    );
    privacy_label_->setWordWrap(true);
    priv_lay->addWidget(privacy_label_);
    card_lay->addWidget(privacy_box_);

    auto* btn_row = new QHBoxLayout();
    btn_row->setContentsMargins(0, 4, 0, 0);
    btn_row->setSpacing(10);
    btn_row->addStretch(1);

    skip_btn_ = new QPushButton(QStringLiteral("Skip"), card_);
    skip_btn_->setCursor(Qt::PointingHandCursor);
    connect(skip_btn_, &QPushButton::clicked, this, &QDialog::reject);

    continue_btn_ = new QPushButton(QStringLiteral("Continue"), card_);
    continue_btn_->setCursor(Qt::PointingHandCursor);
    continue_btn_->setDefault(true);
    connect(continue_btn_, &QPushButton::clicked, this, &QDialog::accept);

    btn_row->addWidget(skip_btn_);
    btn_row->addWidget(continue_btn_);
    card_lay->addLayout(btn_row);

    root->addWidget(card_);

    if (theme_) {
        connect(theme_, &ThemeManager::themeChanged, this, &OnboardingDialog::applyTheme);
        applyTheme();
    }

    name_edit_->setFocus();
}

ciel::UserProfile OnboardingDialog::profile() const {
    ciel::UserProfile out;
    out.name = name_edit_->text().trimmed().toStdString();
    out.pronouns = pronouns_edit_->text().trimmed().toStdString();
    out.interests = interests_edit_->text().trimmed().toStdString();
    out.extra_info = extra_edit_->toPlainText().trimmed().toStdString();
    return out;
}

void OnboardingDialog::applyTheme() {
    if (!theme_) return;
    const auto& pal = theme_->palette();

    setStyleSheet(QStringLiteral(R"(
        OnboardingDialog {
            background-color: %1;
            color: %2;
        }
        #onboardingCard {
            background-color: %3;
            border: 1px solid %4;
            border-radius: 14px;
        }
        QLineEdit, QPlainTextEdit {
            background-color: %1;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 10px;
            font-size: 13px;
        }
        QLineEdit:focus, QPlainTextEdit:focus {
            border-color: %5;
        }
    )").arg(
        pal.windowBg.name(),
        pal.textPrimary.name(),
        pal.surfaceBg.name(),
        pal.border.name(),
        pal.accent.name()
    ));

    title_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-size: 18px; font-weight: 600; color: %1;"
    ).arg(pal.textPrimary.name()));

    subtitle_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-size: 12.5px; color: %1;"
    ).arg(pal.textSecondary.name()));

    for (QLabel* lbl : std::as_const(field_labels_)) {
        lbl->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-size: 12.5px; font-weight: 500; color: %1;"
        ).arg(pal.textPrimary.name()));
    }

    privacy_box_->setStyleSheet(QStringLiteral(R"(
        #privacyBox {
            background-color: %1;
            border: 1px solid %2;
            border-left: 3px solid %3;
            border-radius: 9px;
        }
    )").arg(pal.elevatedBg.name(), pal.border.name(), pal.accent.name()));

    privacy_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-size: 12px; color: %1;"
    ).arg(pal.textSecondary.name()));

    skip_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: none;
            border-radius: 9px;
            padding: 7px 14px;
            font-size: 12.5px;
            font-weight: 500;
        }
        QPushButton:hover { background-color: %3; }
    )").arg(pal.hoverBg.name(), pal.textPrimary.name(), pal.border.name()));

    continue_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: none;
            border-radius: 9px;
            padding: 7px 16px;
            font-size: 12.5px;
            font-weight: 600;
        }
        QPushButton:hover { background-color: %3; }
    )").arg(pal.accent.name(), pal.accentText.name(), pal.accentHover.name()));
}

} // namespace ciel::studio
