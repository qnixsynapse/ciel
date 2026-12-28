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

    // Standalone Header (hidden when embedded inside SettingsPage)
    hdr_bar_ = new QWidget(this);
    auto* hdr_outer = new QHBoxLayout(hdr_bar_);
    hdr_outer->setContentsMargins(24, 14, 24, 12);

    back_btn_ = new QPushButton(QStringLiteral("← Back to chat"), hdr_bar_);
    back_btn_->setCursor(Qt::PointingHandCursor);
    connect(back_btn_, &QPushButton::clicked, this, &ToolsetsPage::backRequested);

    auto* standalone_title = new QLabel(QStringLiteral("Settings"), hdr_bar_);
    standalone_title->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 600;"));

    hdr_outer->addWidget(back_btn_);
    hdr_outer->addSpacing(12);
    hdr_outer->addWidget(standalone_title, 1);
    root->addWidget(hdr_bar_);

    auto* scroll = new QScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* body = new QWidget(scroll);
    auto* col_layout = new QVBoxLayout(body);
    col_layout->setContentsMargins(0, 0, 0, 24);
    col_layout->setSpacing(12);

    // Section heading + hint (matching .fig)
    auto* section_title = new QLabel(QStringLiteral("Toolsets & MCP"), body);
    section_title->setObjectName(QStringLiteral("toolsetsTitle"));
    col_layout->addWidget(section_title);

    auto* subtitle = new QLabel(
        QStringLiteral("MCP servers add tools to the agent. Enabled sets connect at session start; OAuth tokens re-auth on expiry."),
        body
    );
    subtitle->setObjectName(QStringLiteral("toolsetsHint"));
    subtitle->setWordWrap(true);
    col_layout->addWidget(subtitle);

    // Attention banner (shown only when a server needs attention)
    attention_banner_ = new QFrame(body);
    attention_banner_->setObjectName(QStringLiteral("attentionBanner"));
    auto* att_row = new QHBoxLayout(attention_banner_);
    att_row->setContentsMargins(14, 8, 14, 8);
    att_row->setSpacing(8);

    attention_dot_ = new QLabel(attention_banner_);
    attention_dot_->setFixedSize(7, 7);

    attention_text_ = new QLabel(attention_banner_);
    attention_text_->setObjectName(QStringLiteral("attentionText"));

    attention_action_btn_ = new QPushButton(QStringLiteral("Re-authenticate"), attention_banner_);
    attention_action_btn_->setObjectName(QStringLiteral("attentionLink"));
    attention_action_btn_->setCursor(Qt::PointingHandCursor);
    connect(attention_action_btn_, &QPushButton::clicked, this, [this]() {
        if (!attention_toolset_name_.isEmpty()) {
            emit authenticateRequested(attention_toolset_name_);
        }
    });

    att_row->addWidget(attention_dot_);
    att_row->addWidget(attention_text_, 1);
    att_row->addWidget(attention_action_btn_);
    attention_banner_->hide();
    col_layout->addWidget(attention_banner_);

    // OAuth / transient status banner
    status_banner_ = new QLabel(body);
    status_banner_->setWordWrap(true);
    status_banner_->hide();
    col_layout->addWidget(status_banner_);

    // Toolbar row: Refresh + Add server (right-aligned, matching .fig)
    auto* toolbar = new QHBoxLayout();
    toolbar->setSpacing(8);
    toolbar->addStretch(1);

    refresh_btn_ = new QPushButton(QStringLiteral("↻"), body);
    refresh_btn_->setObjectName(QStringLiteral("toolsetsIconBtn"));
    refresh_btn_->setFixedSize(32, 32);
    refresh_btn_->setToolTip(QStringLiteral("Refresh toolsets"));
    refresh_btn_->setCursor(Qt::PointingHandCursor);
    connect(refresh_btn_, &QPushButton::clicked, this, &ToolsetsPage::refreshRequested);

    toggle_add_btn_ = new QPushButton(QStringLiteral("Add server"), body);
    toggle_add_btn_->setObjectName(QStringLiteral("toolsetsPrimaryBtn"));
    toggle_add_btn_->setFixedHeight(32);
    toggle_add_btn_->setCursor(Qt::PointingHandCursor);
    connect(toggle_add_btn_, &QPushButton::clicked, this, [this]() {
        const bool next = !add_card_->isVisible();
        add_card_->setVisible(next);
        if (next) name_edit_->setFocus();
    });

    toolbar->addWidget(refresh_btn_);
    toolbar->addWidget(toggle_add_btn_);
    col_layout->addLayout(toolbar);

    // Collapsible Add Toolset card
    add_card_ = new QFrame(body);
    add_card_->setObjectName(QStringLiteral("toolsetAddCard"));
    add_card_->hide();
    auto* add_vbox = new QVBoxLayout(add_card_);
    add_vbox->setContentsMargins(18, 14, 18, 14);
    add_vbox->setSpacing(10);

    auto* add_hdr = new QLabel(QStringLiteral("Add Remote MCP Server"), add_card_);
    add_hdr->setObjectName(QStringLiteral("toolsetsCardTitle"));
    add_vbox->addWidget(add_hdr);

    auto* form = new QFormLayout();
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(8);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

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
    add_btn_row->setSpacing(8);
    add_btn_row->addStretch(1);

    auto* cancel_add_btn = new QPushButton(QStringLiteral("Cancel"), add_card_);
    cancel_add_btn->setObjectName(QStringLiteral("toolsetsSecondaryBtn"));
    cancel_add_btn->setCursor(Qt::PointingHandCursor);
    connect(cancel_add_btn, &QPushButton::clicked, this, [this]() { add_card_->hide(); });

    add_btn_ = new QPushButton(QStringLiteral("Add server"), add_card_);
    add_btn_->setObjectName(QStringLiteral("toolsetsPrimaryBtn"));
    add_btn_->setCursor(Qt::PointingHandCursor);
    connect(add_btn_, &QPushButton::clicked, this, &ToolsetsPage::handleAddClicked);

    add_btn_row->addWidget(cancel_add_btn);
    add_btn_row->addWidget(add_btn_);
    add_vbox->addLayout(add_btn_row);

    col_layout->addWidget(add_card_);

    list_container_ = new QWidget(body);
    list_layout_ = new QVBoxLayout(list_container_);
    list_layout_->setContentsMargins(0, 0, 0, 0);
    list_layout_->setSpacing(8);
    col_layout->addWidget(list_container_);
    col_layout->addStretch(1);

    scroll->setWidget(body);
    root->addWidget(scroll, 1);

    if (theme_) {
        connect(theme_, &ThemeManager::themeChanged, this, &ToolsetsPage::applyTheme);
    }
    applyTheme();
    rebuildList();
}

void ToolsetsPage::setEmbedded(bool embedded) {
    embedded_ = embedded;
    if (hdr_bar_) {
        hdr_bar_->setVisible(!embedded);
    }
}

void ToolsetsPage::setToolsets(const QVector<ToolsetItem>& items) {
    items_ = items;
    rebuildList();
}

void ToolsetsPage::setOAuthStatus(const QString& name, const QString& status, bool done, bool ok) {
    status_banner_->setText(QStringLiteral("[%1] %2").arg(name, status));
    const auto p = theme_ ? theme_->palette() : ThemePalette{};
    const QColor border = done ? (ok ? p.toolColor : p.reasoningColor) : p.accent;
    status_banner_->setStyleSheet(QStringLiteral(
        "padding: 8px 12px; border-radius: 8px; border: 1px solid %1; background: %2; color: %3; font-size: 12px;")
        .arg(border.name(), p.surfaceBg.name(), p.textPrimary.name()));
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
    add_card_->hide();
}

void ToolsetsPage::rebuildList() {
    while (QLayoutItem* child = list_layout_->takeAt(0)) {
        if (child->widget()) child->widget()->deleteLater();
        delete child;
    }

    const auto p = theme_ ? theme_->palette() : ThemePalette{};

    // Update attention banner
    QVector<const ToolsetItem*> needing_attention;
    for (const auto& item : items_) {
        // Auth is only "needed" if the server is not connected without it: many free
        // MCP servers work unauthenticated, and connected servers never nag.
        const bool needs_auth = (item.enabled && !item.connected && item.authMode == QStringLiteral("oauth") && !item.authenticated);
        const bool has_err = (item.enabled && !item.lastError.isEmpty());
        if (needs_auth || has_err) {
            needing_attention.push_back(&item);
        }
    }
    if (!needing_attention.isEmpty()) {
        const auto* first = needing_attention.first();
        attention_toolset_name_ = first->name;
        const QString reason = !first->lastError.isEmpty()
            ? first->lastError
            : QStringLiteral("OAuth authorization required");
        const QString prefix = needing_attention.size() == 1
            ? QStringLiteral("1 server needs attention: %1 · %2").arg(first->name, reason)
            : QStringLiteral("%1 servers need attention: %2 · %3")
                  .arg(needing_attention.size())
                  .arg(first->name, reason);
        attention_text_->setText(prefix);
        attention_action_btn_->setVisible(first->authMode == QStringLiteral("oauth"));
        attention_banner_->show();
    } else {
        attention_toolset_name_.clear();
        attention_banner_->hide();
    }

    if (items_.isEmpty()) {
        auto* empty = new QLabel(QStringLiteral("No remote MCP toolsets configured yet."), list_container_);
        empty->setStyleSheet(QStringLiteral("font-size: 12px; color: %1; padding: 14px 2px;").arg(p.textMuted.name()));
        list_layout_->addWidget(empty);
        return;
    }

    for (const auto& item : items_) {
        auto* card = new QFrame(list_container_);
        card->setObjectName(QStringLiteral("toolsetRowCard"));
        card->setMinimumHeight(56);
        card->setStyleSheet(QStringLiteral(
            "QFrame#toolsetRowCard { background: %1; border: 1px solid %2; border-radius: 12px; }")
            .arg(p.surfaceBg.name(), p.border.name()));
        auto* row = new QHBoxLayout(card);
        row->setContentsMargins(16, 10, 14, 10);
        row->setSpacing(10);

        // Status dot
        const bool needs_attention = !item.lastError.isEmpty() ||
            (item.enabled && !item.connected && item.authMode == QStringLiteral("oauth") && !item.authenticated);
        const QColor dot_color = item.connected
            ? p.toolColor
            : (needs_attention ? p.reasoningColor : p.textMuted);
        auto* dot = new QLabel(card);
        dot->setFixedSize(8, 8);
        dot->setStyleSheet(QStringLiteral("background: %1; border-radius: 4px; border: none;").arg(dot_color.name()));
        row->addWidget(dot);

        // Name
        auto* name_lbl = new QLabel(item.name, card);
        name_lbl->setStyleSheet(QStringLiteral("font-size: 13px; font-weight: 600; color: %1; background: transparent; border: none;")
                                    .arg(p.textPrimary.name()));
        name_lbl->setToolTip(item.description.isEmpty() ? item.url : QStringLiteral("%1\n%2").arg(item.url, item.description));
        row->addWidget(name_lbl);

        // Chips: "mcp" + auth mode
        auto makeChip = [&](const QString& text) {
            auto* chip = new QLabel(text, card);
            chip->setStyleSheet(QStringLiteral(
                "background: %1; color: %2; border-radius: 6px; padding: 2px 8px; font-size: 11px; border: none;")
                .arg(p.hoverBg.name(), p.textMuted.name()));
            return chip;
        };
        row->addWidget(makeChip(QStringLiteral("mcp")));
        row->addWidget(makeChip(item.authMode == QStringLiteral("oauth") ? QStringLiteral("OAuth") : item.authMode));

        // Status text
        QString status_text;
        QColor status_color = p.textMuted;
        if (item.connected) {
            status_text = QStringLiteral("connected");
            status_color = p.toolColor;
        } else if (!item.lastError.isEmpty()) {
            status_text = item.lastError;
            status_color = p.reasoningColor;
        } else if (item.enabled && item.authMode == QStringLiteral("oauth") && !item.authenticated) {
            status_text = QStringLiteral("auth required");
            status_color = p.reasoningColor;
        } else {
            status_text = QStringLiteral("disconnected");
        }
        auto* status_lbl = new QLabel(status_text, card);
        status_lbl->setStyleSheet(QStringLiteral("font-size: 12px; color: %1; background: transparent; border: none;")
                                      .arg(status_color.name()));
        row->addWidget(status_lbl, 1);

        // Tool count
        const QString count_text = item.connected
            ? QStringLiteral("%1 %2").arg(item.toolCount).arg(item.toolCount == 1 ? QStringLiteral("tool") : QStringLiteral("tools"))
            : QStringLiteral("—");
        auto* count_lbl = new QLabel(count_text, card);
        count_lbl->setStyleSheet(QStringLiteral("font-size: 12px; color: %1; background: transparent; border: none;")
                                     .arg(p.textMuted.name()));
        row->addWidget(count_lbl);

        // Contextual action button (only if disconnected or needs OAuth)
        if (item.authMode == QStringLiteral("oauth") && !item.authenticated && !item.connected) {
            auto* auth_btn = new QPushButton(QStringLiteral("Authorize"), card);
            auth_btn->setObjectName(QStringLiteral("toolsetsSecondaryBtn"));
            auth_btn->setCursor(Qt::PointingHandCursor);
            connect(auth_btn, &QPushButton::clicked, this, [this, n = item.name]() {
                emit authenticateRequested(n);
            });
            row->addWidget(auth_btn);
        } else if (!item.connected && item.enabled) {
            auto* conn_btn = new QPushButton(QStringLiteral("Connect"), card);
            conn_btn->setObjectName(QStringLiteral("toolsetsSecondaryBtn"));
            conn_btn->setCursor(Qt::PointingHandCursor);
            connect(conn_btn, &QPushButton::clicked, this, [this, n = item.name]() {
                emit connectRequested(n);
            });
            row->addWidget(conn_btn);
        }

        // Toggle switch (styled QCheckBox pill)
        auto* toggle = new QCheckBox(card);
        toggle->setChecked(item.enabled);
        toggle->setCursor(Qt::PointingHandCursor);
        toggle->setToolTip(item.enabled ? QStringLiteral("Disable toolset") : QStringLiteral("Enable toolset"));
        toggle->setStyleSheet(QStringLiteral(
            "QCheckBox { background: transparent; border: none; spacing: 0px; }"
            "QCheckBox::indicator { width: 36px; height: 20px; border-radius: 10px; background: %1; border: 1px solid %2; }"
            "QCheckBox::indicator:checked { background: %3; border: 1px solid %3; }")
            .arg(p.hoverBg.name(), p.border.name(), p.accent.name()));
        connect(toggle, &QCheckBox::toggled, this, [this, n = item.name](bool checked) {
            emit toggleEnabledRequested(n, checked);
        });
        row->addWidget(toggle);

        // Remove icon button
        auto* rm_btn = new QPushButton(QStringLiteral("×"), card);
        rm_btn->setFixedSize(26, 26);
        rm_btn->setCursor(Qt::PointingHandCursor);
        rm_btn->setToolTip(QStringLiteral("Remove %1").arg(item.name));
        rm_btn->setStyleSheet(QStringLiteral(
            "QPushButton { background: transparent; color: %1; border: none; border-radius: 6px; font-size: 16px; }"
            "QPushButton:hover { background: %2; color: %3; }")
            .arg(p.textMuted.name(), p.hoverBg.name(), p.textPrimary.name()));
        connect(rm_btn, &QPushButton::clicked, this, [this, n = item.name]() {
            emit removeRequested(n);
        });
        row->addWidget(rm_btn);

        list_layout_->addWidget(card);
    }
}

void ToolsetsPage::applyTheme() {
    const auto p = theme_ ? theme_->palette() : ThemePalette{};
    setStyleSheet(QStringLiteral(R"(
        ToolsetsPage, QScrollArea, QScrollArea > QWidget > QWidget {
            background-color: %1;
            color: %2;
        }
        #toolsetsTitle { font-size: 15px; font-weight: 600; color: %2; }
        #toolsetsHint { font-size: 12px; color: %6; }
        #toolsetsCardTitle { font-size: 13px; font-weight: 600; color: %2; }
        #toolsetAddCard {
            background-color: %3;
            border: 1px solid %4;
            border-radius: 12px;
        }
        #attentionBanner {
            background-color: %7;
            border: 1px solid %4;
            border-radius: 8px;
        }
        #attentionText { font-size: 12px; color: %8; background: transparent; border: none; }
        #attentionLink {
            background: transparent;
            color: %5;
            border: none;
            font-size: 12px;
            font-weight: 500;
            padding: 0 4px;
        }
        #attentionLink:hover { text-decoration: underline; }
        QLineEdit, QComboBox {
            background-color: %1;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 10px;
            font-size: 12px;
        }
        QLineEdit:focus, QComboBox:focus { border-color: %5; }
        #toolsetsIconBtn, #toolsetsSecondaryBtn {
            background-color: %1;
            color: %8;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 4px 10px;
            font-size: 12px;
            font-weight: 500;
        }
        #toolsetsIconBtn:hover, #toolsetsSecondaryBtn:hover {
            background-color: %7;
            color: %2;
        }
        #toolsetsPrimaryBtn {
            background-color: %5;
            color: %9;
            border: none;
            border-radius: 8px;
            padding: 6px 16px;
            font-size: 12px;
            font-weight: 600;
        }
        #toolsetsPrimaryBtn:hover { background-color: %10; }
    )").arg(
        p.windowBg.name(),
        p.textPrimary.name(),
        p.surfaceBg.name(),
        p.border.name(),
        p.accent.name(),
        p.textMuted.name(),
        p.hoverBg.name(),
        p.textSecondary.name(),
        p.accentText.name(),
        p.accentHover.name()
    ));

    if (attention_dot_) {
        attention_dot_->setStyleSheet(QStringLiteral(
            "background: %1; border-radius: 3px; border: none;").arg(p.reasoningColor.name()));
    }
    if (back_btn_) {
        back_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: 1px solid %3; border-radius: 8px; padding: 5px 12px; font-size: 12px; }"
            "QPushButton:hover { background: %4; }")
            .arg(p.windowBg.name(), p.textSecondary.name(), p.border.name(), p.hoverBg.name()));
    }
    rebuildList();
}

} // namespace ciel::studio
