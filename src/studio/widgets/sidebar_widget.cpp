#include "widgets/sidebar_widget.hpp"

#include <QFrame>
#include <QHBoxLayout>
#include <QMenu>
#include <QVBoxLayout>

namespace ciel::studio {

SidebarWidget::SidebarWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setFixedWidth(256);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    // Top: New chat button
    new_chat_btn_ = new QPushButton(this);
    new_chat_btn_->setCursor(Qt::PointingHandCursor);
    new_chat_btn_->setFixedHeight(34);
    auto* new_layout = new QHBoxLayout(new_chat_btn_);
    new_layout->setContentsMargins(8, 4, 8, 4);
    new_layout->setSpacing(9);

    new_chat_badge_ = new QLabel(QStringLiteral("+"), new_chat_btn_);
    new_chat_badge_->setFixedSize(22, 22);
    new_chat_badge_->setAlignment(Qt::AlignCenter);

    auto* new_text = new QLabel(QStringLiteral("New chat"), new_chat_btn_);
    new_text->setStyleSheet(QStringLiteral("background: transparent; font-size: 13px; font-weight: 500;"));

    new_chat_shortcut_ = new QLabel(QStringLiteral("Ctrl+N"), new_chat_btn_);
    new_chat_shortcut_->setAlignment(Qt::AlignCenter);

    new_layout->addWidget(new_chat_badge_);
    new_layout->addWidget(new_text, 1);
    new_layout->addWidget(new_chat_shortcut_);

    connect(new_chat_btn_, &QPushButton::clicked, this, &SidebarWidget::newChatRequested);
    root->addWidget(new_chat_btn_);

    // Top: Settings button (directly below New chat)
    settings_btn_ = new QPushButton(this);
    settings_btn_->setCursor(Qt::PointingHandCursor);
    settings_btn_->setFixedHeight(34);
    auto* set_layout = new QHBoxLayout(settings_btn_);
    set_layout->setContentsMargins(8, 4, 8, 4);
    set_layout->setSpacing(9);

    settings_icon_ = new QLabel(QStringLiteral("⚙"), settings_btn_);
    settings_icon_->setFixedSize(22, 22);
    settings_icon_->setAlignment(Qt::AlignCenter);

    auto* set_label = new QLabel(QStringLiteral("Settings"), settings_btn_);
    set_label->setStyleSheet(QStringLiteral("background: transparent; font-size: 13px; font-weight: 500;"));

    set_layout->addWidget(settings_icon_);
    set_layout->addWidget(set_label, 1);

    connect(settings_btn_, &QPushButton::clicked, this, &SidebarWidget::settingsRequested);
    root->addWidget(settings_btn_);

    root->addStretch(1);

    // Section label
    auto* recent_hdr = new QLabel(QStringLiteral("RECENT CHATS"), this);
    recent_hdr->setContentsMargins(6, 4, 6, 0);
    recent_hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; letter-spacing: 0.6px; opacity: 0.6;"));
    root->addWidget(recent_hdr);

    // Middle: Scrollable Recent chats
    chats_list_ = new QListWidget(this);
    chats_list_->setFrameShape(QFrame::NoFrame);
    chats_list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    chats_list_->setTextElideMode(Qt::ElideRight);
    chats_list_->setSpacing(2);
    chats_list_->setMaximumHeight(172); // At most 5 visible recent chats (5 * 32px + spacing)
    chats_list_->setCursor(Qt::PointingHandCursor);
    connect(chats_list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (!item) return;
        const QString tid = item->data(Qt::UserRole).toString();
        if (!tid.isEmpty()) {
            active_thread_id_ = tid;
            emit threadSelected(tid);
        }
    });
    root->addWidget(chats_list_);

    connect(theme_, &ThemeManager::themeChanged, this, &SidebarWidget::applyTheme);
    applyTheme();
}

void SidebarWidget::setThreads(const QVector<ThreadSummary>& threads, const QString& active_id) {
    if (!active_id.isEmpty()) {
        active_thread_id_ = active_id;
    }
    const auto& pal = theme_->palette();
    chats_list_->clear();
    for (const auto& th : threads) {
        auto* item = new QListWidgetItem(chats_list_);
        item->setData(Qt::UserRole, th.id);
        item->setToolTip(th.displayLabel);
        item->setSizeHint(QSize(0, 32));

        auto* row_w = new QWidget(chats_list_);
        auto* row_h = new QHBoxLayout(row_w);
        row_h->setContentsMargins(8, 2, 4, 2);
        row_h->setSpacing(4);

        auto* lbl = new QLabel(row_w);
        lbl->setText(lbl->fontMetrics().elidedText(th.displayLabel, Qt::ElideRight, 184));
        lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;").arg(pal.textSecondary.name()));

        auto* menu_btn = new QPushButton(QStringLiteral("⋮"), row_w);
        menu_btn->setCursor(Qt::PointingHandCursor);
        menu_btn->setFixedSize(20, 22);
        menu_btn->setToolTip(QStringLiteral("Chat options"));
        menu_btn->setStyleSheet(QStringLiteral(R"(
            QPushButton {
                background: transparent;
                border: none;
                border-radius: 5px;
                color: %1;
                font-size: 13px;
                font-weight: 600;
            }
            QPushButton:hover {
                background-color: %2;
                color: %3;
            }
        )").arg(pal.textMuted.name(), pal.border.name(), pal.textPrimary.name()));

        connect(menu_btn, &QPushButton::clicked, this, [this, menu_btn, tid = th.id]() {
            const auto& p = theme_->palette();
            QMenu menu(this);
            menu.setStyleSheet(QStringLiteral(
                "QMenu { background-color: %1; color: %2; border: 1px solid %3; border-radius: 8px; padding: 4px; }"
                "QMenu::item { padding: 5px 14px; border-radius: 5px; font-size: 12px; }"
                "QMenu::item:selected { background-color: %4; }"
            ).arg(p.elevatedBg.name(), p.textPrimary.name(), p.border.name(), p.hoverBg.name()));
            QAction* del_act = menu.addAction(QStringLiteral("Delete"));
            const QPoint pos = menu_btn->mapToGlobal(QPoint(0, menu_btn->height() + 2));
            if (menu.exec(pos) == del_act) {
                emit threadDeleteRequested(tid);
            }
        });

        row_h->addWidget(lbl, 1);
        row_h->addWidget(menu_btn);
        chats_list_->setItemWidget(item, row_w);

        if (th.id == active_thread_id_) {
            chats_list_->setCurrentItem(item);
        }
    }
}

void SidebarWidget::setActiveThreadId(const QString& id) {
    active_thread_id_ = id;
    for (int i = 0; i < chats_list_->count(); ++i) {
        auto* item = chats_list_->item(i);
        if (item->data(Qt::UserRole).toString() == id) {
            chats_list_->setCurrentItem(item);
            break;
        }
    }
}

void SidebarWidget::applyTheme() {
    const auto& pal = theme_->palette();

    setStyleSheet(QStringLiteral(R"(
        SidebarWidget {
            background-color: %1;
            border-right: 1px solid %2;
        }
        #sidebarSep {
            background-color: %2;
            border: none;
        }
        QListWidget {
            background: transparent;
            outline: none;
        }
        QListWidget::item {
            padding: 6px 8px;
            border-radius: 8px;
            color: %3;
            font-size: 12px;
        }
        QListWidget::item:hover {
            background-color: %4;
            color: %5;
        }
        QListWidget::item:selected {
            background-color: %4;
            color: %5;
            font-weight: 600;
        }
    )").arg(
        pal.sidebarBg.name(),
        pal.borderSubtle.name(),
        pal.textSecondary.name(),
        pal.hoverBg.name(),
        pal.textPrimary.name()
    ));

    new_chat_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            border: none;
            border-radius: 10px;
            text-align: left;
        }
        QPushButton:hover {
            background-color: %1;
        }
    )").arg(pal.hoverBg.name()));

    const QString icon_css = QStringLiteral(
        "background: transparent; color: %1; font-size: 15px; font-weight: 500;"
    ).arg(pal.textSecondary.name());

    new_chat_badge_->setStyleSheet(icon_css);

    new_chat_shortcut_->setStyleSheet(QStringLiteral(
        "background-color: %1; color: %2; border-radius: 5px; padding: 2px 5px; font-family: monospace; font-size: 10px;"
    ).arg(pal.hoverBg.name(), pal.textMuted.name()));

    settings_icon_->setStyleSheet(icon_css);

    settings_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            border: none;
            border-radius: 9px;
            text-align: left;
        }
        QPushButton:hover {
            background-color: %1;
        }
    )").arg(pal.hoverBg.name()));
}

} // namespace ciel::studio
