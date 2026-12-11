#include "widgets/sidebar_widget.hpp"

#include <QFrame>
#include <QHBoxLayout>
#include <QMenu>
#include <QProgressBar>
#include <QVBoxLayout>

namespace ciel::studio {

namespace {
constexpr int kMaxVisibleJobs = 6;
}

SidebarWidget::SidebarWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setFixedWidth(264);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    // New chat button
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

    // Session card: model + context usage
    auto* session_card = new QFrame(this);
    session_card->setObjectName(QStringLiteral("sessionCard"));
    auto* session_v = new QVBoxLayout(session_card);
    session_v->setContentsMargins(10, 8, 10, 9);
    session_v->setSpacing(6);

    auto* model_row = new QHBoxLayout();
    model_row->setSpacing(6);
    model_icon_ = new QLabel(QStringLiteral("\u25C6"), session_card); // ◆
    model_icon_->setFixedWidth(14);
    model_icon_->setAlignment(Qt::AlignCenter);
    model_label_ = new QLabel(QStringLiteral("No model"), session_card);
    model_label_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    model_row->addWidget(model_icon_);
    model_row->addWidget(model_label_, 1);
    session_v->addLayout(model_row);

    auto* ctx_row = new QHBoxLayout();
    ctx_row->setSpacing(6);
    ctx_label_ = new QLabel(QStringLiteral("CONTEXT"), session_card);
    ctx_value_ = new QLabel(QString(), session_card);
    ctx_value_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    ctx_row->addWidget(ctx_label_);
    ctx_row->addStretch(1);
    ctx_row->addWidget(ctx_value_);
    session_v->addLayout(ctx_row);

    ctx_bar_ = new QProgressBar(session_card);
    ctx_bar_->setTextVisible(false);
    ctx_bar_->setRange(0, 100);
    ctx_bar_->setValue(0);
    ctx_bar_->setFixedHeight(5);
    session_v->addWidget(ctx_bar_);

    root->addWidget(session_card);

    // Activity: background jobs
    auto* jobs_hdr_row = new QHBoxLayout();
    jobs_hdr_row->setContentsMargins(6, 2, 6, 0);
    jobs_hdr_btn_ = new QPushButton(QStringLiteral("ACTIVITY"), this);
    jobs_hdr_btn_->setFlat(true);
    jobs_hdr_btn_->setCursor(Qt::PointingHandCursor);
    jobs_hdr_btn_->setToolTip(QStringLiteral("Toggle activity & diffs panel"));
    connect(jobs_hdr_btn_, &QPushButton::clicked, this, &SidebarWidget::jobsPanelRequested);
    jobs_count_badge_ = new QLabel(QString(), this);
    jobs_count_badge_->setAlignment(Qt::AlignCenter);
    jobs_count_badge_->hide();
    jobs_hdr_row->addWidget(jobs_hdr_btn_);
    jobs_hdr_row->addStretch(1);
    jobs_hdr_row->addWidget(jobs_count_badge_);
    root->addLayout(jobs_hdr_row);

    jobs_empty_ = new QLabel(QStringLiteral("No background jobs"), this);
    jobs_empty_->setContentsMargins(8, 2, 8, 2);
    root->addWidget(jobs_empty_);

    jobs_container_ = new QWidget(this);
    jobs_layout_ = new QVBoxLayout(jobs_container_);
    jobs_layout_->setContentsMargins(0, 0, 0, 0);
    jobs_layout_->setSpacing(2);
    jobs_container_->hide();
    root->addWidget(jobs_container_);

    // Recent chats: fills remaining space
    auto* recent_hdr = new QLabel(QStringLiteral("RECENT CHATS"), this);
    recent_hdr->setContentsMargins(6, 4, 6, 0);
    recent_hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; letter-spacing: 0.6px;"));
    root->addWidget(recent_hdr);

    chats_list_ = new QListWidget(this);
    chats_list_->setFrameShape(QFrame::NoFrame);
    chats_list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    chats_list_->setTextElideMode(Qt::ElideRight);
    chats_list_->setSpacing(2);
    chats_list_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    chats_list_->setCursor(Qt::PointingHandCursor);
    connect(chats_list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (!item) return;
        const QString tid = item->data(Qt::UserRole).toString();
        if (!tid.isEmpty()) {
            active_thread_id_ = tid;
            emit threadSelected(tid);
        }
    });
    root->addWidget(chats_list_, 1);

    // Footer: settings + theme toggle
    auto* footer_row = new QHBoxLayout();
    footer_row->setSpacing(6);

    settings_btn_ = new QPushButton(this);
    settings_btn_->setCursor(Qt::PointingHandCursor);
    settings_btn_->setFixedHeight(32);
    auto* set_layout = new QHBoxLayout(settings_btn_);
    set_layout->setContentsMargins(8, 4, 8, 4);
    set_layout->setSpacing(9);

    settings_icon_ = new QLabel(QStringLiteral("\u2699"), settings_btn_); // ⚙
    settings_icon_->setFixedSize(22, 22);
    settings_icon_->setAlignment(Qt::AlignCenter);

    auto* set_label = new QLabel(QStringLiteral("Settings"), settings_btn_);
    set_label->setStyleSheet(QStringLiteral("background: transparent; font-size: 13px; font-weight: 500;"));

    set_layout->addWidget(settings_icon_);
    set_layout->addWidget(set_label, 1);
    connect(settings_btn_, &QPushButton::clicked, this, &SidebarWidget::settingsRequested);

    theme_btn_ = new QPushButton(this);
    theme_btn_->setCursor(Qt::PointingHandCursor);
    theme_btn_->setFixedSize(32, 32);
    theme_btn_->setToolTip(QStringLiteral("Toggle light/dark theme"));
    connect(theme_btn_, &QPushButton::clicked, this, &SidebarWidget::themeToggleRequested);

    footer_row->addWidget(settings_btn_, 1);
    footer_row->addWidget(theme_btn_);
    root->addLayout(footer_row);

    connect(theme_, &ThemeManager::themeChanged, this, &SidebarWidget::applyTheme);
    applyTheme();
}

void SidebarWidget::setModel(const QString& model) {
    model_label_->setText(model.isEmpty() ? QStringLiteral("No model") : model);
    model_label_->setToolTip(model_label_->text());
}

void SidebarWidget::setContextStats(int used_tokens, int max_tokens) {
    context_max_ = max_tokens;
    if (max_tokens <= 0) {
        ctx_bar_->setValue(0);
        ctx_value_->setText(QString());
        return;
    }
    ctx_bar_->setRange(0, max_tokens);
    ctx_bar_->setValue(qBound(0, used_tokens, max_tokens));
    const QLocale loc;
    ctx_value_->setText(QStringLiteral("%1 / %2")
                            .arg(loc.toString(used_tokens), loc.toString(max_tokens)));
}

void SidebarWidget::setJobs(const QVector<JobSummary>& jobs) {
    jobs_ = jobs;
    rebuildJobs();
}

void SidebarWidget::rebuildJobs() {
    QLayoutItem* item = nullptr;
    while ((item = jobs_layout_->takeAt(0)) != nullptr) {
        if (auto* w = item->widget()) w->deleteLater();
        delete item;
    }

    int running = 0;
    for (const auto& j : jobs_) {
        if (j.status == QStringLiteral("running")) ++running;
    }

    if (jobs_.isEmpty()) {
        jobs_container_->hide();
        jobs_empty_->show();
        jobs_count_badge_->hide();
        return;
    }

    jobs_empty_->hide();
    jobs_container_->show();

    if (running > 0) {
        jobs_count_badge_->setText(QString::number(running));
        jobs_count_badge_->show();
    } else {
        jobs_count_badge_->hide();
    }

    const int show_n = qMin<int>(jobs_.size(), kMaxVisibleJobs);
    for (int i = 0; i < show_n; ++i) {
        addJobRow(jobs_[i]);
    }
    if (jobs_.size() > show_n) {
        auto* more = new QLabel(QStringLiteral("+%1 more").arg(jobs_.size() - show_n), jobs_container_);
        more->setContentsMargins(8, 1, 8, 1);
        more->setStyleSheet(QStringLiteral("background: transparent;"));
        jobs_layout_->addWidget(more);
    }
    applyJobsTheme();
}

void SidebarWidget::addJobRow(const JobSummary& job) {
    auto* row = new QPushButton(jobs_container_);
    row->setCursor(Qt::PointingHandCursor);
    row->setToolTip(job.command.isEmpty() ? job.description : job.description + QStringLiteral("\n") + job.command);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(8, 4, 8, 4);
    h->setSpacing(8);

    auto* dot = new QLabel(QStringLiteral("\u25CF"), row); // ●
    dot->setObjectName(QStringLiteral("jobDot"));
    dot->setFixedWidth(12);
    dot->setAlignment(Qt::AlignCenter);

    auto* text = new QLabel(row);
    const QFontMetrics fm(text->font());
    text->setText(fm.elidedText(job.description.isEmpty() ? job.command : job.description,
                                Qt::ElideRight, 170));
    text->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px;"));
    text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    auto* status = new QLabel(row);
    status->setObjectName(QStringLiteral("jobStatus"));
    status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status->setStyleSheet(QStringLiteral("background: transparent; font-size: 10px; font-weight: 600;"));
    const QString st = job.status;
    QColor st_color;
    if (st == QStringLiteral("running")) st_color = theme_->palette().accent;
    else if (st == QStringLiteral("success")) st_color = theme_->palette().toolColor;
    else if (st == QStringLiteral("failed") || st == QStringLiteral("error")) st_color = QColor(239, 68, 68);
    else st_color = theme_->palette().textMuted;
    status->setText(st.toUpper());
    status->setProperty("jobColor", st_color.name());
    dot->setProperty("jobColor", st_color.name());

    connect(row, &QPushButton::clicked, this, &SidebarWidget::jobsPanelRequested);

    h->addWidget(dot);
    h->addWidget(text, 1);
    h->addWidget(status);
    jobs_layout_->addWidget(row);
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
        lbl->setText(lbl->fontMetrics().elidedText(th.displayLabel, Qt::ElideRight, 190));
        lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;").arg(pal.textSecondary.name()));

        auto* menu_btn = new QPushButton(QStringLiteral("\u22EE"), row_w); // ⋮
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
        QFrame#sessionCard {
            background-color: %4;
            border: 1px solid %2;
            border-radius: 10px;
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

    theme_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            border: none;
            border-radius: 9px;
            font-size: 17px;
            color: %1;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textPrimary.name(), pal.hoverBg.name(), pal.textPrimary.name()));
    theme_btn_->setText(theme_->isDark() ? QStringLiteral("\u263E") : QStringLiteral("\u2600")); // ☾ / ☀

    model_icon_->setStyleSheet(QStringLiteral("background: transparent; color: %1; font-size: 11px;").arg(pal.accentFg.name()));
    model_label_->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; font-weight: 500; color: %1;").arg(pal.textPrimary.name()));

    const QString caps_css = QStringLiteral("background: transparent; font-size: 10px; font-weight: 600; letter-spacing: 0.6px; color: %1;").arg(pal.textMuted.name());
    ctx_label_->setStyleSheet(caps_css);
    jobs_hdr_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background: transparent;
            border: none;
            padding: 0;
            text-align: left;
            font-size: 10px;
            font-weight: 600;
            letter-spacing: 0.6px;
            color: %1;
        }
        QPushButton:hover {
            color: %2;
        }
    )").arg(pal.textMuted.name(), pal.textPrimary.name()));
    jobs_empty_->setStyleSheet(QStringLiteral("background: transparent; font-size: 11.5px; color: %1;").arg(pal.textMuted.name()));

    ctx_value_->setStyleSheet(QStringLiteral("background: transparent; font-size: 10px; font-family: monospace; color: %1;").arg(pal.textSecondary.name()));
    ctx_bar_->setStyleSheet(QStringLiteral(R"(
        QProgressBar {
            background-color: %1;
            border: none;
            border-radius: 2px;
        }
        QProgressBar::chunk {
            background-color: %2;
            border-radius: 2px;
        }
    )").arg(pal.border.name(), pal.accent.name()));

    jobs_count_badge_->setStyleSheet(QStringLiteral(R"(
        QLabel {
            background-color: %1;
            color: %2;
            border-radius: 7px;
            padding: 1px 6px;
            font-size: 10px;
            font-weight: 700;
        }
    )").arg(pal.accent.name(), pal.accentText.name()));

    applyJobsTheme();
}

void SidebarWidget::applyJobsTheme() {
    const auto& pal = theme_->palette();
    const QString row_css = QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            border: none;
            border-radius: 8px;
            text-align: left;
        }
        QPushButton:hover {
            background-color: %1;
        }
    )").arg(pal.hoverBg.name());
    for (int i = 0; i < jobs_layout_->count(); ++i) {
        auto* w = jobs_layout_->itemAt(i)->widget();
        if (!w) continue;
        w->setStyleSheet(row_css);
        const auto labels = w->findChildren<QLabel*>();
        for (auto* lbl : labels) {
            if (lbl->objectName() == QLatin1String("jobDot")) {
                lbl->setStyleSheet(QStringLiteral("background: transparent; color: %1; font-size: 9px;")
                                        .arg(lbl->property("jobColor").toString()));
            } else if (lbl->objectName() == QLatin1String("jobStatus")) {
                lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 10px; font-weight: 600; color: %1;")
                                        .arg(lbl->property("jobColor").toString()));
            } else if (lbl->objectName().isEmpty()) {
                lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;")
                                        .arg(pal.textPrimary.name()));
            }
        }
    }
}

} // namespace ciel::studio
