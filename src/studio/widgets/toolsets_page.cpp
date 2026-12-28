#include "widgets/toolsets_page.hpp"

#include <QCheckBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QScrollArea>

namespace ciel::studio {

ToolsetsPage::ToolsetsPage(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Sticky Header
    auto* hdr_bar = new QWidget(this);
    auto* hdr_outer = new QHBoxLayout(hdr_bar);
    hdr_outer->setContentsMargins(24, 18, 24, 12);
    hdr_outer->addStretch(0);

    auto* hdr_col = new QWidget(hdr_bar);
    hdr_col->setMaximumWidth(680);
    hdr_col->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto* hdr_row = new QHBoxLayout(hdr_col);
    hdr_row->setContentsMargins(0, 0, 0, 0);

    back_btn_ = new QPushButton(QStringLiteral("← Back to chat"), hdr_col);
    back_btn_->setCursor(Qt::PointingHandCursor);
    connect(back_btn_, &QPushButton::clicked, this, &ToolsetsPage::backRequested);

    auto* title = new QLabel(QStringLiteral("Toolsets"), hdr_col);
    title->setStyleSheet(QStringLiteral("font-size: 20px; font-weight: 600;"));

    refresh_btn_ = new QPushButton(QStringLiteral("Refresh"), hdr_col);
    refresh_btn_->setCursor(Qt::PointingHandCursor);
    connect(refresh_btn_, &QPushButton::clicked, this, &ToolsetsPage::refreshRequested);

    hdr_row->addWidget(back_btn_);
    hdr_row->addSpacing(12);
    hdr_row->addWidget(title, 1);
    hdr_row->addWidget(refresh_btn_);
    hdr_outer->addWidget(hdr_col, 1);
    hdr_outer->addStretch(0);
    root->addWidget(hdr_bar);

    auto* scroll = new QScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* body = new QWidget(scroll);
    auto* body_outer = new QHBoxLayout(body);
    body_outer->setContentsMargins(24, 8, 24, 32);
    body_outer->addStretch(0);

    auto* col = new QWidget(body);
    col->setMaximumWidth(680);
    col->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto* col_layout = new QVBoxLayout(col);
    col_layout->setContentsMargins(0, 0, 0, 0);
    col_layout->setSpacing(14);

    auto* subtitle = new QLabel(
        QStringLiteral("Connect remote MCP servers (Streamable HTTP) with OAuth 2.1 or bearer tokens. "
                       "Enabled toolsets are exposed directly as native function tools."),
        col
    );
    subtitle->setWordWrap(true);
    subtitle->setStyleSheet(QStringLiteral("font-size: 13px; opacity: 0.78;"));
    col_layout->addWidget(subtitle);

    status_banner_ = new QLabel(col);
    status_banner_->setWordWrap(true);
    status_banner_->hide();
    col_layout->addWidget(status_banner_);

    // Add Toolset card
    add_card_ = new QFrame(col);
    add_card_->setObjectName(QStringLiteral("toolsetAddCard"));
    auto* add_vbox = new QVBoxLayout(add_card_);
    add_vbox->setContentsMargins(16, 14, 16, 14);
    add_vbox->setSpacing(10);

    auto* add_hdr = new QLabel(QStringLiteral("Add Remote Toolset"), add_card_);
    add_hdr->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600;"));
    add_vbox->addWidget(add_hdr);

    auto* form = new QFormLayout();
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(8);

    name_edit_ = new QLineEdit(add_card_);
    name_edit_->setPlaceholderText(QStringLiteral("e.g. github"));
    url_edit_ = new QLineEdit(add_card_);
    url_edit_->setPlaceholderText(QStringLiteral("https://mcp.example.com/mcp"));
    desc_edit_ = new QLineEdit(add_card_);
    desc_edit_->setPlaceholderText(QStringLiteral("Optional short description"));

    auth_combo_ = new QComboBox(add_card_);
    auth_combo_->addItem(QStringLiteral("OAuth 2.1 (PKCE + Discovery)"), QStringLiteral("oauth"));
    auth_combo_->addItem(QStringLiteral("Bearer Token"), QStringLiteral("bearer"));
    auth_combo_->addItem(QStringLiteral("None"), QStringLiteral("none"));

    bearer_edit_ = new QLineEdit(add_card_);
    bearer_edit_->setPlaceholderText(QStringLiteral("Optional static bearer token"));
    bearer_edit_->setEchoMode(QLineEdit::Password);
    bearer_edit_->setEnabled(false);

    connect(auth_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        bearer_edit_->setEnabled(auth_combo_->currentData().toString() == QStringLiteral("bearer"));
    });

    form->addRow(QStringLiteral("Name"), name_edit_);
    form->addRow(QStringLiteral("MCP URL"), url_edit_);
    form->addRow(QStringLiteral("Description"), desc_edit_);
    form->addRow(QStringLiteral("Auth"), auth_combo_);
    form->addRow(QStringLiteral("Token"), bearer_edit_);
    add_vbox->addLayout(form);

    auto* add_btn_row = new QHBoxLayout();
    add_btn_row->addStretch(1);
    add_btn_ = new QPushButton(QStringLiteral("Add Toolset"), add_card_);
    add_btn_->setCursor(Qt::PointingHandCursor);
    connect(add_btn_, &QPushButton::clicked, this, &ToolsetsPage::handleAddClicked);
    add_btn_row->addWidget(add_btn_);
    add_vbox->addLayout(add_btn_row);

    col_layout->addWidget(add_card_);

    list_container_ = new QWidget(col);
    list_layout_ = new QVBoxLayout(list_container_);
    list_layout_->setContentsMargins(0, 0, 0, 0);
    list_layout_->setSpacing(10);
    col_layout->addWidget(list_container_);
    col_layout->addStretch(1);

    body_outer->addWidget(col, 1);
    body_outer->addStretch(0);
    scroll->setWidget(body);
    root->addWidget(scroll, 1);

    if (theme_) {
        connect(theme_, &ThemeManager::themeChanged, this, &ToolsetsPage::applyTheme);
    }
    applyTheme();
    rebuildList();
}

void ToolsetsPage::setToolsets(const QVector<ToolsetItem>& items) {
    items_ = items;
    rebuildList();
}

void ToolsetsPage::setOAuthStatus(const QString& name, const QString& status, bool done, bool ok) {
    status_banner_->setText(QStringLiteral("[%1] %2").arg(name, status));
    const auto p = theme_ ? theme_->palette() : ThemePalette{};
    const QColor border = done ? (ok ? QColor(0x2e, 0xa0, 0x43) : QColor(0xd9, 0x53, 0x4f)) : p.accent;
    status_banner_->setStyleSheet(QStringLiteral(
        "padding: 8px 12px; border-radius: 8px; border: 1px solid %1; background: %2; font-size: 12px;")
        .arg(border.name(), p.surfaceBg.name()));
    status_banner_->show();
}

void ToolsetsPage::handleAddClicked() {
    const QString name = name_edit_->text().trimmed();
    const QString url = url_edit_->text().trimmed();
    if (name.isEmpty() || url.isEmpty()) {
        setOAuthStatus(QStringLiteral("toolsets"), QStringLiteral("Name and MCP URL are required."), true, false);
        return;
    }
    ciel::ToolsetConfig cfg;
    cfg.name = name.toStdString();
    cfg.url = url.toStdString();
    cfg.description = desc_edit_->text().trimmed().toStdString();
    cfg.enabled = true;
    cfg.auth_mode = ciel::toolset_auth_mode_from_string(auth_combo_->currentData().toString().toStdString());
    if (cfg.auth_mode == ciel::ToolsetAuthMode::Bearer) {
        cfg.bearer_token = bearer_edit_->text().trimmed().toStdString();
    }
    emit addRequested(cfg);
    name_edit_->clear();
    url_edit_->clear();
    desc_edit_->clear();
    bearer_edit_->clear();
}

void ToolsetsPage::rebuildList() {
    while (QLayoutItem* child = list_layout_->takeAt(0)) {
        if (child->widget()) child->widget()->deleteLater();
        delete child;
    }

    const auto p = theme_ ? theme_->palette() : ThemePalette{};
    if (items_.isEmpty()) {
        auto* empty = new QLabel(QStringLiteral("No remote toolsets configured yet."), list_container_);
        empty->setStyleSheet(QStringLiteral("font-size: 13px; color: %1; padding: 12px 0;").arg(p.textMuted.name()));
        list_layout_->addWidget(empty);
        return;
    }

    for (const auto& item : items_) {
        auto* card = new QFrame(list_container_);
        card->setStyleSheet(QStringLiteral(
            "QFrame { background: %1; border: 1px solid %2; border-radius: 10px; }")
            .arg(p.surfaceBg.name(), p.border.name()));
        auto* vbox = new QVBoxLayout(card);
        vbox->setContentsMargins(14, 12, 14, 12);
        vbox->setSpacing(8);

        auto* top = new QHBoxLayout();
        auto* toggle = new QCheckBox(item.name, card);
        toggle->setChecked(item.enabled);
        toggle->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; border: none;"));
        connect(toggle, &QCheckBox::toggled, this, [this, n = item.name](bool checked) {
            emit toggleEnabledRequested(n, checked);
        });
        top->addWidget(toggle);

        QString badge_text;
        QString badge_color = p.textMuted.name();
        if (item.connected) {
            badge_text = QStringLiteral("connected · %1 %2")
                             .arg(item.toolCount)
                             .arg(item.toolCount == 1 ? QStringLiteral("tool") : QStringLiteral("tools"));
            if (item.authMode == QStringLiteral("oauth") && item.authenticated) {
                badge_text += QStringLiteral(" · oauth");
            } else if (item.authMode == QStringLiteral("bearer")) {
                badge_text += QStringLiteral(" · bearer");
            }
            badge_color = (p.mode == ThemeMode::Dark) ? QStringLiteral("#34d399") : QStringLiteral("#059669");
        } else {
            badge_text = QStringLiteral("%1 · disconnected").arg(item.authMode);
        }
        auto* badge = new QLabel(badge_text, card);
        badge->setStyleSheet(QStringLiteral("font-size: 11px; color: %1; background: transparent; border: none;").arg(badge_color));
        top->addStretch(1);
        top->addWidget(badge);
        vbox->addLayout(top);

        auto* url_lbl = new QLabel(item.url, card);
        url_lbl->setStyleSheet(QStringLiteral("font-size: 12px; color: %1; background: transparent; border: none;").arg(p.textMuted.name()));
        url_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        vbox->addWidget(url_lbl);

        if (!item.description.isEmpty()) {
            auto* desc_lbl = new QLabel(item.description, card);
            desc_lbl->setWordWrap(true);
            desc_lbl->setStyleSheet(QStringLiteral("font-size: 12px; background: transparent; border: none;"));
            vbox->addWidget(desc_lbl);
        }
        if (!item.lastError.isEmpty()) {
            auto* err_lbl = new QLabel(item.lastError, card);
            err_lbl->setWordWrap(true);
            err_lbl->setStyleSheet(QStringLiteral("font-size: 11px; color: #d9534f; background: transparent; border: none;"));
            vbox->addWidget(err_lbl);
        }

        auto* actions = new QHBoxLayout();
        actions->addStretch(1);

        if (item.authMode == QStringLiteral("oauth")) {
            auto* auth_btn = new QPushButton(item.authenticated ? QStringLiteral("Re-auth") : QStringLiteral("Authorize"), card);
            auth_btn->setCursor(Qt::PointingHandCursor);
            connect(auth_btn, &QPushButton::clicked, this, [this, n = item.name]() {
                emit authenticateRequested(n);
            });
            actions->addWidget(auth_btn);
        }

        auto* conn_btn = new QPushButton(item.connected ? QStringLiteral("Refresh") : QStringLiteral("Connect"), card);
        conn_btn->setCursor(Qt::PointingHandCursor);
        connect(conn_btn, &QPushButton::clicked, this, [this, n = item.name]() {
            emit connectRequested(n);
        });
        actions->addWidget(conn_btn);

        auto* rm_btn = new QPushButton(QStringLiteral("Remove"), card);
        rm_btn->setCursor(Qt::PointingHandCursor);
        connect(rm_btn, &QPushButton::clicked, this, [this, n = item.name]() {
            emit removeRequested(n);
        });
        actions->addWidget(rm_btn);

        vbox->addLayout(actions);
        list_layout_->addWidget(card);
    }
}

void ToolsetsPage::applyTheme() {
    const auto p = theme_ ? theme_->palette() : ThemePalette{};
    setStyleSheet(QStringLiteral("background: %1; color: %2;").arg(p.windowBg.name(), p.textPrimary.name()));
    add_card_->setStyleSheet(QStringLiteral(
        "QFrame#toolsetAddCard { background: %1; border: 1px solid %2; border-radius: 10px; }")
        .arg(p.surfaceBg.name(), p.border.name()));
    add_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 8px; padding: 7px 16px; font-weight: 600; }")
        .arg(p.accent.name(), p.accentFg.isValid() ? p.accentFg.name() : p.accentText.name()));
    rebuildList();
}

} // namespace ciel::studio
