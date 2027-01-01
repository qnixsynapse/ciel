#include "widgets/sidebar_widget.hpp"

#include <QApplication>
#include <QClipboard>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QMenu>
#include <QPointer>
#include <QProgressBar>
#include <QResizeEvent>
#include <QSet>
#include <QTimer>
#include <QShowEvent>
#include <QVBoxLayout>

#include <algorithm>

namespace ciel::studio {

namespace {
constexpr int kMaxVisibleJobs = 6;

// Single-line label that elides dynamically against its actual laid-out width.
class ElidedJobLabel final : public QLabel {
public:
    explicit ElidedJobLabel(QWidget* parent = nullptr)
        : QLabel(parent) {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }

    void setFullText(const QString& text) {
        full_text_ = text;
        reElide();
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QLabel::resizeEvent(event);
        reElide();
    }

    void showEvent(QShowEvent* event) override {
        QLabel::showEvent(event);
        reElide();
    }

    void changeEvent(QEvent* event) override {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::FontChange ||
            event->type() == QEvent::StyleChange ||
            event->type() == QEvent::ContentsRectChange) {
            reElide();
        }
    }

private:
    void reElide() {
        if (full_text_.isEmpty()) {
            QLabel::setText(QString());
            return;
        }
        const int avail = contentsRect().width();
        if (avail <= 0) {
            QLabel::setText(full_text_);
            return;
        }
        QLabel::setText(fontMetrics().elidedText(full_text_, Qt::ElideRight, avail));
    }

    QString full_text_;
};

[[nodiscard]] bool isRunningStatus(const QString& st) {
    return st == QLatin1String("running");
}

[[nodiscard]] bool isSuccessStatus(const QString& st) {
    return st == QLatin1String("done") || st == QLatin1String("success");
}

[[nodiscard]] bool isFailedStatus(const QString& st) {
    return st == QLatin1String("failed") || st == QLatin1String("error");
}

[[nodiscard]] bool isKilledStatus(const QString& st) {
    return st == QLatin1String("killed");
}

// Helper lifecycle: starting/steering count as live work alongside running.
[[nodiscard]] bool isHelperRunningStatus(const QString& st) {
    return st == QLatin1String("starting") || st == QLatin1String("running") ||
           st == QLatin1String("steering");
}

// Maps a helper status onto the existing job visual-style keys so helpers
// reuse the same dot glyphs / status colors (cancelled reads as stopped).
[[nodiscard]] QString helperStatusStyleKey(const QString& st) {
    if (isHelperRunningStatus(st)) return QStringLiteral("running");
    if (st == QLatin1String("cancelled")) return QStringLiteral("killed");
    return st; // done/failed map directly; anything else resolves neutral
}

struct JobVisualStyle {
    QString glyph;
    QColor statusColor;
    QColor textColor;
    bool hasStatusPill = false;
};

[[nodiscard]] JobVisualStyle resolveJobVisualStyle(const QString& st, const ThemePalette& pal) {
    const bool is_dark = (pal.mode == ThemeMode::Dark);
    if (isRunningStatus(st)) {
        return {QStringLiteral("\u25CF"), pal.accentFg, pal.textPrimary, false}; // ●
    }
    if (isSuccessStatus(st)) {
        const QColor done_fg = is_dark ? QColor(52, 211, 153) : QColor(5, 150, 105);
        return {QStringLiteral("\u2713"), done_fg, pal.textMuted, false}; // ✓
    }
    if (isFailedStatus(st)) {
        const QColor fail_fg = is_dark ? QColor(248, 113, 113) : QColor(220, 38, 38);
        return {QStringLiteral("\u2715"), fail_fg, pal.textMuted, false}; // ✕
    }
    if (isKilledStatus(st)) {
        // Warm amber stop indicator so KILLED reads clearly distinct from live (running),
        // failed (red), done (emerald), and unknown (neutral textMuted).
        const QColor killed_fg = is_dark ? QColor(245, 158, 11) : QColor(180, 83, 9);
        return {QStringLiteral("\u25A0"), killed_fg, pal.textMuted, true}; // ■
    }
    return {QStringLiteral("\u25CB"), pal.textMuted, pal.textMuted, false}; // ○
}
} // namespace

SidebarWidget::SidebarWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setAttribute(Qt::WA_StyledBackground, true);
    setFixedWidth(260);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(14, 14, 14, 12);
    root->setSpacing(10);

    // .fig Brand Header: ● Ciel   [+ New chat]
    auto* brand_row = new QHBoxLayout();
    brand_row->setContentsMargins(4, 2, 0, 2);
    brand_row->setSpacing(8);

    brand_dot_ = new QWidget(this);
    brand_dot_->setFixedSize(8, 8);
    brand_title_ = new QLabel(QStringLiteral("Ciel"), this);
    brand_title_->setStyleSheet(QStringLiteral("background: transparent; font-size: 16px; font-weight: 600;"));

    new_chat_btn_ = new QPushButton(QStringLiteral("+  New chat"), this);
    new_chat_btn_->setObjectName(QStringLiteral("sidebarNewChatBtn"));
    new_chat_btn_->setCursor(Qt::PointingHandCursor);
    new_chat_btn_->setFixedHeight(30);
    new_chat_btn_->setToolTip(QStringLiteral("New chat (Ctrl+N)"));
    new_chat_badge_ = new QLabel(this);
    new_chat_badge_->hide();
    new_chat_shortcut_ = new QLabel(this);
    new_chat_shortcut_->hide();

    connect(new_chat_btn_, &QPushButton::clicked, this, &SidebarWidget::newChatRequested);
    brand_row->addWidget(brand_dot_, 0, Qt::AlignVCenter);
    brand_row->addWidget(brand_title_, 1, Qt::AlignVCenter);
    brand_row->addWidget(new_chat_btn_, 0, Qt::AlignVCenter);
    root->addLayout(brand_row);

    // .fig Search field: Search chats   Ctrl+K
    search_edit_ = new QLineEdit(this);
    search_edit_->setObjectName(QStringLiteral("sidebarSearchEdit"));
    search_edit_->setPlaceholderText(QStringLiteral("Search chats  (Ctrl+K)"));
    search_edit_->setClearButtonEnabled(true);
    search_edit_->setFixedHeight(32);
    connect(search_edit_, &QLineEdit::textChanged, this, [this](const QString&) {
        setThreads(last_threads_, active_thread_id_);
    });
    root->addWidget(search_edit_);

    // Hidden legacy controls preserved so MainWindow signals/shortcuts remain valid
    telemetry_btn_ = new QPushButton(this);
    telemetry_btn_->hide();
    telemetry_badge_ = new QLabel(this);
    telemetry_badge_->hide();
    telemetry_shortcut_ = new QLabel(this);
    telemetry_shortcut_->hide();
    connect(telemetry_btn_, &QPushButton::toggled, this, &SidebarWidget::telemetryToggled);

    auto* session_card = new QFrame(this);
    session_card->setObjectName(QStringLiteral("sessionCard"));
    session_card->hide();
    model_icon_ = new QLabel(session_card);
    model_label_ = new QLabel(session_card);
    ctx_label_ = new QLabel(session_card);
    ctx_value_ = new QLabel(session_card);
    ctx_bar_ = new QProgressBar(session_card);
    model_load_label_ = new QLabel(session_card);
    model_load_bar_ = new QProgressBar(session_card);

    // Background Jobs section: mirrors HELPERS; hidden while no jobs exist.
    auto* jobs_row = new QHBoxLayout();
    jobs_row->setContentsMargins(6, 4, 6, 0);
    jobs_row->setSpacing(6);
    jobs_hdr_btn_ = new QPushButton(QStringLiteral("JOBS"), this);
    jobs_hdr_btn_->setCursor(Qt::PointingHandCursor);
    jobs_hdr_btn_->setToolTip(QStringLiteral("Open background jobs & session activity panel"));
    jobs_hdr_btn_->hide();
    connect(jobs_hdr_btn_, &QPushButton::clicked, this, &SidebarWidget::jobsPanelRequested);
    jobs_clear_btn_ = new QPushButton(QStringLiteral("Clear"), this);
    jobs_clear_btn_->setCursor(Qt::PointingHandCursor);
    jobs_clear_btn_->setToolTip(QStringLiteral("Dismiss finished jobs"));
    jobs_clear_btn_->hide();
    connect(jobs_clear_btn_, &QPushButton::clicked, this, &SidebarWidget::clearFinishedJobs);
    jobs_count_badge_ = new QLabel(this);
    jobs_count_badge_->hide();
    jobs_row->addWidget(jobs_hdr_btn_);
    jobs_row->addStretch(1);
    jobs_row->addWidget(jobs_clear_btn_, 0, Qt::AlignVCenter);
    jobs_row->addWidget(jobs_count_badge_, 0, Qt::AlignVCenter);
    root->addLayout(jobs_row);

    jobs_empty_ = new QLabel(this);
    jobs_empty_->hide();
    jobs_container_ = new QWidget(this);
    jobs_layout_ = new QVBoxLayout(jobs_container_);
    jobs_layout_->setContentsMargins(0, 0, 0, 0);
    jobs_layout_->setSpacing(2);
    jobs_container_->hide();
    root->addWidget(jobs_container_);

    // Helpers section: background ACP helpers; hidden while no helpers exist.
    auto* helpers_row = new QHBoxLayout();
    helpers_row->setContentsMargins(6, 4, 6, 0);
    helpers_row->setSpacing(8);
    helpers_hdr_label_ = new QLabel(QStringLiteral("HELPERS"), this);
    helpers_hdr_label_->hide();
    helpers_count_badge_ = new QLabel(this);
    helpers_count_badge_->hide();
    helpers_row->addWidget(helpers_hdr_label_);
    helpers_row->addStretch(1);
    helpers_row->addWidget(helpers_count_badge_, 0, Qt::AlignVCenter);
    root->addLayout(helpers_row);

    helpers_section_ = new QWidget(this);
    helpers_section_->hide();
    helpers_layout_ = new QVBoxLayout(helpers_section_);
    helpers_layout_->setContentsMargins(0, 0, 0, 0);
    helpers_layout_->setSpacing(2);
    root->addWidget(helpers_section_);

    helpers_refresh_timer_ = new QTimer(this);
    helpers_refresh_timer_->setInterval(2000);
    connect(helpers_refresh_timer_, &QTimer::timeout, this, &SidebarWidget::helpersRefreshRequested);

    // Recent chats header with subtle loading progress bar (matches .fig)
    auto* recent_row = new QHBoxLayout();
    recent_row->setContentsMargins(6, 4, 6, 0);
    recent_row->setSpacing(8);
    auto* recent_hdr = new QLabel(QStringLiteral("RECENT"), this);
    recent_hdr->setStyleSheet(QStringLiteral("font-size: 11px; font-weight: 600; letter-spacing: 0.6px;"));
    recent_row->addWidget(recent_hdr);
    recent_row->addStretch(1);

    threads_loading_bar_ = new QProgressBar(this);
    threads_loading_bar_->setObjectName(QStringLiteral("threadsLoadingBar"));
    threads_loading_bar_->setFixedSize(64, 2);
    threads_loading_bar_->setTextVisible(false);
    threads_loading_bar_->setRange(0, 0); // indeterminate progress while loading
    threads_loading_bar_->show();
    recent_row->addWidget(threads_loading_bar_);
    root->addLayout(recent_row);

    chats_list_ = new QListWidget(this);
    chats_list_->setFrameShape(QFrame::NoFrame);
    chats_list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    chats_list_->setTextElideMode(Qt::ElideRight);
    chats_list_->setSpacing(2);
    chats_list_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    chats_list_->setCursor(Qt::PointingHandCursor);
    chats_list_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(chats_list_, &QListWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QListWidgetItem* item = chats_list_->itemAt(pos);
        if (!item) return;
        const QString tid = item->data(Qt::UserRole).toString();
        if (!tid.isEmpty()) {
            showThreadContextMenu(tid, chats_list_->viewport()->mapToGlobal(pos));
        }
    });
    connect(chats_list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (!item) return;
        const QString tid = item->data(Qt::UserRole).toString();
        if (!tid.isEmpty()) {
            setActiveThreadId(tid);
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
    theme_btn_->setFixedSize(32, 32); // icon-only toggle; menu carries Auto/Dark/Light
    theme_btn_->setToolTip(QStringLiteral("Theme: Auto (System) / Dark / Light"));
    theme_menu_ = new QMenu(this);
    const std::pair<ThemePreference, QString> theme_entries[] = {
        {ThemePreference::Auto, QStringLiteral("Auto (System)")},
        {ThemePreference::Dark, QStringLiteral("Dark")},
        {ThemePreference::Light, QStringLiteral("Light")},
    };
    for (const auto& entry : theme_entries) {
        auto* act = theme_menu_->addAction(entry.second, this, [this, pref = entry.first]() {
            theme_->setPreference(pref);
        });
        act->setData(static_cast<int>(entry.first));
        act->setCheckable(true);
    }
    theme_btn_->setMenu(theme_menu_);

    quit_btn_ = new QPushButton(QStringLiteral("Quit"), this);
    quit_btn_->hide();
    connect(quit_btn_, &QPushButton::clicked, this, &SidebarWidget::quitRequested);

    toolsets_btn_ = new QPushButton(this);
    toolsets_btn_->hide();
    toolsets_icon_ = new QLabel(this);
    toolsets_icon_->hide();
    connect(toolsets_btn_, &QPushButton::clicked, this, &SidebarWidget::toolsetsRequested);

    footer_row->addWidget(settings_btn_, 1);
    footer_row->addWidget(theme_btn_);
    root->addLayout(footer_row);

    connect(theme_, &ThemeManager::themeChanged, this, &SidebarWidget::applyTheme);
    applyTheme();

    // Show .fig "View - threads loading" skeleton rows until first setThreads() arrives
    const auto& init_pal = theme_->palette();
    for (int i = 0; i < 2; ++i) {
        auto* sk_item = new QListWidgetItem(chats_list_);
        sk_item->setFlags(Qt::NoItemFlags);
        sk_item->setSizeHint(QSize(0, 34));
        auto* sk_row = new QWidget(chats_list_);
        auto* sk_h = new QHBoxLayout(sk_row);
        sk_h->setContentsMargins(12, 13, 12, 13);
        auto* bar = new QWidget(sk_row);
        bar->setFixedSize(i == 0 ? 150 : 112, 8);
        bar->setStyleSheet(QStringLiteral("background-color: %1; border-radius: 4px;")
            .arg(ThemeManager::withAlpha(init_pal.hoverBg, i == 0 ? 1.0 : 0.65).name(QColor::HexArgb)));
        sk_h->addWidget(bar);
        sk_h->addStretch(1);
        chats_list_->setItemWidget(sk_item, sk_row);
    }
}

void SidebarWidget::setModel(const QString& model) {
    model_label_->setText(model.isEmpty() ? QStringLiteral("No model") : model);
    model_label_->setToolTip(model_label_->text());
}

void SidebarWidget::setModelLoadingState(const QString& modelName, bool loading, double progress) {
    if (!model_load_label_ || !model_load_bar_) return;
    if (!loading) {
        model_load_label_->hide();
        model_load_bar_->hide();
        return;
    }
    const QString name = modelName.isEmpty() ? QStringLiteral("model") : modelName;
    if (progress >= 0.0) {
        const int pct = std::clamp(qRound(progress * 100.0), 0, 100);
        model_load_label_->setText(QStringLiteral("Loading %1… %2%").arg(name).arg(pct));
        model_load_bar_->setRange(0, 100);
        model_load_bar_->setValue(pct);
    } else {
        model_load_label_->setText(QStringLiteral("Loading %1…").arg(name));
        model_load_bar_->setRange(0, 0);
    }
    model_load_label_->show();
    model_load_bar_->show();
}

void SidebarWidget::setTelemetryChecked(bool checked) {
    if (telemetry_btn_ && telemetry_btn_->isChecked() != checked) {
        telemetry_btn_->setChecked(checked);
    }
}

void SidebarWidget::setTelemetryVisible(bool visible) {
    if (telemetry_btn_) {
        telemetry_btn_->setVisible(visible);
        if (!visible && telemetry_btn_->isChecked()) {
            telemetry_btn_->setChecked(false);
        }
    }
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
    const bool same = (jobs_.size() == jobs.size()) && [&]() {
        for (int i = 0; i < jobs_.size(); ++i) {
            if (jobs_[i].id != jobs[i].id ||
                jobs_[i].status != jobs[i].status ||
                jobs_[i].description != jobs[i].description ||
                jobs_[i].command != jobs[i].command) {
                return false;
            }
        }
        return true;
    }();
    jobs_ = jobs;
    if (!same) {
        rebuildJobs();
    }
}

void SidebarWidget::clearFinishedJobs() {
    for (const auto& j : jobs_) {
        if (!isRunningStatus(j.status)) {
            dismissed_terminal_jobs_.insert(j.id, qMakePair(j.status, j.description));
        }
    }
    finished_jobs_expanded_ = false;
    rebuildJobs();
}

void SidebarWidget::rebuildJobs() {
    QLayoutItem* item = nullptr;
    while ((item = jobs_layout_->takeAt(0)) != nullptr) {
        if (auto* w = item->widget()) w->deleteLater();
        delete item;
    }

    QVector<JobSummary> running_jobs;
    QVector<JobSummary> terminal_jobs;
    int killed_cnt = 0;
    int failed_cnt = 0;
    int done_cnt = 0;

    for (const auto& j : jobs_) {
        if (isRunningStatus(j.status)) {
            dismissed_terminal_jobs_.remove(j.id);
            running_jobs.push_back(j);
            continue;
        }
        const auto it = dismissed_terminal_jobs_.constFind(j.id);
        if (it != dismissed_terminal_jobs_.constEnd() &&
            it.value().first == j.status &&
            it.value().second == j.description) {
            continue;
        }
        if (it != dismissed_terminal_jobs_.constEnd()) {
            dismissed_terminal_jobs_.remove(j.id);
        }
        terminal_jobs.push_back(j);
        if (isKilledStatus(j.status)) {
            ++killed_cnt;
        } else if (isFailedStatus(j.status)) {
            ++failed_cnt;
        } else if (isSuccessStatus(j.status)) {
            ++done_cnt;
        }
    }

    if (!running_jobs.isEmpty()) {
        jobs_count_badge_->setText(QString::number(running_jobs.size()));
        jobs_count_badge_->show();
    } else {
        jobs_count_badge_->hide();
    }

    jobs_clear_btn_->setVisible(!terminal_jobs.isEmpty());

    if (running_jobs.isEmpty() && terminal_jobs.isEmpty()) {
        jobs_hdr_btn_->hide();
        jobs_container_->hide();
        jobs_empty_->hide();
        return;
    }

    jobs_hdr_btn_->show();
    jobs_empty_->hide();
    jobs_container_->show();

    // Show newest running jobs first so live work is never pushed out by older finished jobs.
    const int running_n = qMin<int>(running_jobs.size(), kMaxVisibleJobs);
    for (int i = 0; i < running_n; ++i) {
        addJobRow(running_jobs[running_jobs.size() - 1 - i]);
    }
    if (running_jobs.size() > running_n) {
        auto* more = new QLabel(
            QStringLiteral("+%1 more running").arg(running_jobs.size() - running_n),
            jobs_container_
        );
        more->setContentsMargins(8, 1, 8, 1);
        more->setStyleSheet(QStringLiteral("background: transparent;"));
        jobs_layout_->addWidget(more);
    }

    if (!terminal_jobs.isEmpty()) {
        addFinishedToggleRow(static_cast<int>(terminal_jobs.size()), killed_cnt, failed_cnt, done_cnt);
        if (finished_jobs_expanded_) {
            const int term_n = qMin<int>(terminal_jobs.size(), kMaxVisibleJobs);
            for (int i = 0; i < term_n; ++i) {
                addJobRow(terminal_jobs[terminal_jobs.size() - 1 - i]);
            }
            if (terminal_jobs.size() > term_n) {
                auto* more = new QLabel(
                    QStringLiteral("+%1 more finished").arg(terminal_jobs.size() - term_n),
                    jobs_container_
                );
                more->setContentsMargins(8, 1, 8, 1);
                more->setStyleSheet(QStringLiteral("background: transparent;"));
                jobs_layout_->addWidget(more);
            }
        }
    }
    applyJobsTheme();
}

void SidebarWidget::addFinishedToggleRow(int total, int killed, int failed, int done) {
    QStringList parts;
    if (killed > 0) parts.push_back(QStringLiteral("%1 killed").arg(killed));
    if (failed > 0) parts.push_back(QStringLiteral("%1 failed").arg(failed));
    if (done > 0) parts.push_back(QStringLiteral("%1 done").arg(done));
    const int other = total - (killed + failed + done);
    if (other > 0) parts.push_back(QStringLiteral("%1 other").arg(other));

    const QString summary = parts.isEmpty()
        ? QStringLiteral("%1 finished").arg(total)
        : QStringLiteral("%1 finished (%2)").arg(total).arg(parts.join(QStringLiteral(", ")));

    auto* row = new QPushButton(jobs_container_);
    row->setCursor(Qt::PointingHandCursor);
    row->setProperty("finishedToggle", true);
    row->setProperty("hasFailed", failed > 0);
    row->setProperty("hasKilled", killed > 0);
    row->setToolTip(summary + QStringLiteral("\nClick to expand or collapse finished jobs"));

    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(8, 3, 8, 3);
    h->setSpacing(6);

    auto* arrow = new QLabel(
        finished_jobs_expanded_ ? QStringLiteral("\u25BE") : QStringLiteral("\u25B8"), // ▾ / ▸
        row
    );
    arrow->setObjectName(QStringLiteral("finishedArrow"));
    arrow->setFixedWidth(12);
    arrow->setAlignment(Qt::AlignCenter);

    auto* text = new ElidedJobLabel(row);
    text->setObjectName(QStringLiteral("finishedText"));
    text->setFullText(summary);

    connect(row, &QPushButton::clicked, this, [this]() {
        finished_jobs_expanded_ = !finished_jobs_expanded_;
        rebuildJobs();
    });

    h->addWidget(arrow);
    h->addWidget(text, 1);
    jobs_layout_->addWidget(row);
}

void SidebarWidget::addJobRow(const JobSummary& job) {
    auto* row = new QPushButton(jobs_container_);
    row->setCursor(Qt::PointingHandCursor);
    row->setProperty("jobRow", true);
    row->setProperty("jobStatus", job.status);

    QString tooltip;
    if (!job.description.isEmpty() && !job.command.isEmpty() && job.description != job.command) {
        tooltip = job.description + QStringLiteral("\n") + job.command;
    } else {
        tooltip = job.description.isEmpty() ? job.command : job.description;
    }
    row->setToolTip(tooltip);

    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(8, 4, 8, 4);
    h->setSpacing(6);

    const auto style = resolveJobVisualStyle(job.status, theme_->palette());

    auto* dot = new QLabel(style.glyph, row);
    dot->setObjectName(QStringLiteral("jobDot"));
    dot->setFixedWidth(12);
    dot->setAlignment(Qt::AlignCenter);
    dot->setProperty("jobStatus", job.status);

    auto* text = new ElidedJobLabel(row);
    text->setObjectName(QStringLiteral("jobText"));
    const QString raw_desc = (job.description.isEmpty() ? job.command : job.description).simplified();
    text->setFullText(raw_desc);
    text->setProperty("jobStatus", job.status);

    auto* status = new QLabel(job.status.toUpper(), row);
    status->setObjectName(QStringLiteral("jobStatus"));
    status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    status->setProperty("jobStatus", job.status);

    connect(row, &QPushButton::clicked, this, &SidebarWidget::jobsPanelRequested);

    h->addWidget(dot);
    h->addWidget(text, 1);
    h->addWidget(status);
    jobs_layout_->addWidget(row);
}

void SidebarWidget::setHelpers(const QVector<HelperSummary>& helpers) {
    const bool same = (helpers_.size() == helpers.size()) && [&]() {
        for (int i = 0; i < helpers_.size(); ++i) {
            if (helpers_[i].id != helpers[i].id ||
                helpers_[i].status != helpers[i].status ||
                helpers_[i].agentName != helpers[i].agentName ||
                helpers_[i].task != helpers[i].task ||
                helpers_[i].lastTool != helpers[i].lastTool ||
                helpers_[i].lastThought != helpers[i].lastThought ||
                helpers_[i].lastMessage != helpers[i].lastMessage ||
                helpers_[i].error != helpers[i].error) {
                return false;
            }
        }
        return true;
    }();
    helpers_ = helpers;
    syncHelpersRefreshTimer();
    if (!same) {
        rebuildHelpers();
    }
}

void SidebarWidget::syncHelpersRefreshTimer() {
    const bool any_running = std::any_of(helpers_.cbegin(), helpers_.cend(),
                                         [](const HelperSummary& h) { return isHelperRunningStatus(h.status); });
    if (any_running && !helpers_refresh_timer_->isActive()) {
        helpers_refresh_timer_->start();
    } else if (!any_running && helpers_refresh_timer_->isActive()) {
        helpers_refresh_timer_->stop();
    }
}

void SidebarWidget::rebuildHelpers() {
    QLayoutItem* item = nullptr;
    while ((item = helpers_layout_->takeAt(0)) != nullptr) {
        if (auto* w = item->widget()) w->deleteLater();
        delete item;
    }

    if (helpers_.isEmpty()) {
        helpers_hdr_label_->hide();
        helpers_count_badge_->hide();
        helpers_section_->hide();
        return;
    }

    helpers_hdr_label_->show();
    helpers_section_->show();

    QVector<HelperSummary> running_helpers;
    QVector<HelperSummary> terminal_helpers;
    int failed_cnt = 0;
    int cancelled_cnt = 0;
    int done_cnt = 0;
    for (const auto& h : helpers_) {
        if (isHelperRunningStatus(h.status)) {
            running_helpers.push_back(h);
            continue;
        }
        terminal_helpers.push_back(h);
        if (h.status == QLatin1String("failed")) {
            ++failed_cnt;
        } else if (h.status == QLatin1String("cancelled")) {
            ++cancelled_cnt;
        } else if (h.status == QLatin1String("done")) {
            ++done_cnt;
        }
    }

    if (!running_helpers.isEmpty()) {
        helpers_count_badge_->setText(QString::number(running_helpers.size()));
        helpers_count_badge_->show();
    } else {
        helpers_count_badge_->hide();
    }

    // Show newest running helpers first so live work is never pushed out by older finished helpers.
    const int running_n = qMin<int>(running_helpers.size(), kMaxVisibleJobs);
    for (int i = 0; i < running_n; ++i) {
        addHelperRow(running_helpers[running_helpers.size() - 1 - i]);
    }
    if (running_helpers.size() > running_n) {
        auto* more = new QLabel(
            QStringLiteral("+%1 more running").arg(running_helpers.size() - running_n),
            helpers_section_
        );
        more->setContentsMargins(8, 1, 8, 1);
        more->setStyleSheet(QStringLiteral("background: transparent;"));
        helpers_layout_->addWidget(more);
    }

    if (!terminal_helpers.isEmpty()) {
        addHelpersFinishedToggleRow(static_cast<int>(terminal_helpers.size()), failed_cnt, cancelled_cnt, done_cnt);
        if (helpers_finished_expanded_) {
            const int term_n = qMin<int>(terminal_helpers.size(), kMaxVisibleJobs);
            for (int i = 0; i < term_n; ++i) {
                addHelperRow(terminal_helpers[terminal_helpers.size() - 1 - i]);
            }
            if (terminal_helpers.size() > term_n) {
                auto* more = new QLabel(
                    QStringLiteral("+%1 more finished").arg(terminal_helpers.size() - term_n),
                    helpers_section_
                );
                more->setContentsMargins(8, 1, 8, 1);
                more->setStyleSheet(QStringLiteral("background: transparent;"));
                helpers_layout_->addWidget(more);
            }
        }
    }
    applyJobsTheme();
}

void SidebarWidget::addHelpersFinishedToggleRow(int total, int failed, int cancelled, int done) {
    QStringList parts;
    if (failed > 0) parts.push_back(QStringLiteral("%1 failed").arg(failed));
    if (cancelled > 0) parts.push_back(QStringLiteral("%1 cancelled").arg(cancelled));
    if (done > 0) parts.push_back(QStringLiteral("%1 done").arg(done));
    const int other = total - (failed + cancelled + done);
    if (other > 0) parts.push_back(QStringLiteral("%1 other").arg(other));

    const QString summary = parts.isEmpty()
        ? QStringLiteral("%1 finished").arg(total)
        : QStringLiteral("%1 finished (%2)").arg(total).arg(parts.join(QStringLiteral(", ")));

    auto* row = new QPushButton(helpers_section_);
    row->setCursor(Qt::PointingHandCursor);
    row->setProperty("finishedToggle", true);
    row->setProperty("hasFailed", failed > 0);
    row->setProperty("hasKilled", cancelled > 0);
    row->setToolTip(summary + QStringLiteral("\nClick to expand or collapse finished helpers"));

    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(8, 3, 8, 3);
    h->setSpacing(6);

    auto* arrow = new QLabel(
        helpers_finished_expanded_ ? QStringLiteral("\u25BE") : QStringLiteral("\u25B8"), // ▾ / ▸
        row
    );
    arrow->setObjectName(QStringLiteral("finishedArrow"));
    arrow->setFixedWidth(12);
    arrow->setAlignment(Qt::AlignCenter);

    auto* text = new ElidedJobLabel(row);
    text->setObjectName(QStringLiteral("finishedText"));
    text->setFullText(summary);

    connect(row, &QPushButton::clicked, this, [this]() {
        helpers_finished_expanded_ = !helpers_finished_expanded_;
        rebuildHelpers();
    });

    h->addWidget(arrow);
    h->addWidget(text, 1);
    helpers_layout_->addWidget(row);
}

void SidebarWidget::addHelperRow(const HelperSummary& helper) {
    auto* row = new QWidget(helpers_section_);
    row->setObjectName(QStringLiteral("helperRowWidget"));
    row->setAttribute(Qt::WA_StyledBackground, true);
    row->setProperty("helperRow", true);

    const QString style_key = helperStatusStyleKey(helper.status);

    QString tooltip = helper.task.isEmpty() ? helper.agentName
                                            : helper.agentName + QStringLiteral(" \u00B7 ") + helper.task;
    tooltip += QStringLiteral("\n%1 \u00B7 %2s \u00B7 %3 events")
                   .arg(helper.status)
                   .arg(static_cast<int>(helper.elapsedSeconds))
                   .arg(helper.totalEvents);
    if (!helper.logPath.isEmpty()) {
        tooltip += QStringLiteral("\n") + helper.logPath;
    }
    row->setToolTip(tooltip);

    auto* v = new QVBoxLayout(row);
    v->setContentsMargins(8, 4, 8, 4);
    v->setSpacing(2);

    auto* h = new QHBoxLayout();
    h->setSpacing(6);

    auto* dot = new QLabel(row);
    dot->setObjectName(QStringLiteral("jobDot"));
    dot->setFixedWidth(12);
    dot->setAlignment(Qt::AlignCenter);
    dot->setProperty("jobStatus", style_key);

    auto* text = new ElidedJobLabel(row);
    text->setObjectName(QStringLiteral("jobText"));
    const QString raw_desc = (helper.task.isEmpty() ? helper.agentName
                                                     : helper.agentName + QStringLiteral(" \u00B7 ") + helper.task)
                                 .simplified();
    text->setFullText(raw_desc);
    text->setProperty("jobStatus", style_key);

    auto* status = new QLabel(helper.status.toUpper(), row);
    status->setObjectName(QStringLiteral("jobStatus"));
    status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    status->setProperty("jobStatus", style_key);

    h->addWidget(dot);
    h->addWidget(text, 1);
    h->addWidget(status);

    if (isHelperRunningStatus(helper.status)) {
        auto* stop = new QPushButton(QStringLiteral("Stop"), row);
        stop->setCursor(Qt::PointingHandCursor);
        stop->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        stop->setProperty("helperStopBtn", true);
        connect(stop, &QPushButton::clicked, this, [this, id = helper.id]() {
            emit helperStopRequested(id);
        });
        h->addWidget(stop);
    }

    v->addLayout(h);

    // Latest live activity snippet: error > tool > thought > message.
    QString activity = helper.error;
    if (activity.trimmed().isEmpty()) activity = helper.lastTool;
    if (activity.trimmed().isEmpty()) activity = helper.lastThought;
    if (activity.trimmed().isEmpty()) activity = helper.lastMessage;
    if (!activity.trimmed().isEmpty()) {
        auto* act = new QLabel(activity.trimmed(), row);
        act->setObjectName(QStringLiteral("jobActivity"));
        act->setContentsMargins(18, 0, 0, 0);
        v->addWidget(act);
    }

    helpers_layout_->addWidget(row);
}

void SidebarWidget::setCliOwnedThreads(const QStringList& thread_ids) {
    if (cli_owned_thread_ids_ == thread_ids) return;
    cli_owned_thread_ids_ = thread_ids;
    if (!last_threads_.isEmpty()) {
        setThreads(last_threads_, active_thread_id_);
    }
}

bool SidebarWidget::eventFilter(QObject* watched, QEvent* event) {
    auto* row = qobject_cast<QWidget*>(watched);
    if (event && row && row_menu_buttons_.contains(row)) {
        QPushButton* btn = row_menu_buttons_.value(row);
        if (event->type() == QEvent::Enter) {
            btn->show();
        } else if (event->type() == QEvent::Leave) {
            // Qt sends Leave to the parent when the cursor moves onto a child,
            // so defer and re-check: hide only if the cursor left row and button.
            // QPointer guards: the row can be deleted by a setThreads() refresh
            // inside the 120ms window (dangling raw pointers caused a SIGSEGV).
            QPointer<QWidget> row_g(row);
            QPointer<QPushButton> btn_g(btn);
            QTimer::singleShot(120, this, [this, row_g, btn_g]() {
                if (row_g && btn_g && !row_g->underMouse() && !btn_g->underMouse()) {
                    btn_g->hide();
                }
            });
        }
    }
    return QWidget::eventFilter(watched, event);
}

namespace {
constexpr int kWorkPulseIntervalMs = 600;
} // namespace

void SidebarWidget::setThreads(const QVector<ThreadSummary>& threads, const QString& active_id) {
    threads_loaded_ = true;
    if (threads_loading_bar_) {
        threads_loading_bar_->hide();
    }
    const QString prev_active = active_thread_id_;
    last_threads_ = threads;
    if (!active_id.isEmpty()) {
        active_thread_id_ = active_id;
    }

    // Desired rows after search filtering.
    QVector<ThreadSummary> desired;
    desired.reserve(threads.size());
    const QString query = search_edit_ ? search_edit_->text().trimmed() : QString();
    QSet<QString> wanted;
    for (const auto& th : threads) {
        if (!query.isEmpty() && !th.displayLabel.contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        desired.push_back(th);
        wanted.insert(th.id);
    }

    // Drop list items that are no longer desired (also sweeps the startup
    // skeleton rows, whose UserRole id is empty).
    for (int i = chats_list_->count() - 1; i >= 0; --i) {
        auto* item = chats_list_->item(i);
        if (!item || wanted.contains(item->data(Qt::UserRole).toString())) continue;
        QWidget* row_w = chats_list_->itemWidget(item);
        delete chats_list_->takeItem(i);
        if (row_w) row_w->deleteLater();
    }
    for (auto it = thread_rows_.begin(); it != thread_rows_.end();) {
        if (!wanted.contains(it.key())) {
            row_menu_buttons_.remove(it->root);
            it = thread_rows_.erase(it);
        } else {
            ++it;
        }
    }

    // Sync rows in place: move existing rows into position, build only new ones.
    for (int i = 0; i < desired.size(); ++i) {
        const auto& th = desired[i];
        QListWidgetItem* cur = chats_list_->item(i);
        if (cur && cur->data(Qt::UserRole).toString() == th.id) {
            syncRowContent(thread_rows_[th.id], th);
            continue;
        }
        auto it = thread_rows_.find(th.id);
        if (it != thread_rows_.end()) {
            // QListWidget::takeItem() destroys the attached itemWidget in Qt 6,
            // so rebuild moved rows instead of re-inserting the bare item.
            const int from = chats_list_->row(it->item);
            QPointer<QWidget> old_root(it->root);
            row_menu_buttons_.remove(it->root);
            if (from >= 0) {
                delete chats_list_->takeItem(from);
            } else {
                delete it->item;
            }
            if (old_root) {
                old_root->deleteLater();
            }
            thread_rows_.erase(it);
        }
        buildRow(th, i);
    }

    if (prev_active != active_thread_id_) {
        restyleRowById(prev_active);
        restyleRowById(active_thread_id_);
    }
    const auto active_it = thread_rows_.find(active_thread_id_);
    if (active_it != thread_rows_.end()) {
        chats_list_->setCurrentItem(active_it->item);
    }
}

void SidebarWidget::buildRow(const ThreadSummary& th, int index) {
    ThreadRow row;
    row.id = th.id;
    auto* item = new QListWidgetItem();
    item->setData(Qt::UserRole, th.id);
    item->setSizeHint(QSize(0, 32));
    chats_list_->insertItem(index, item);

    auto* row_w = new QWidget(chats_list_);
    auto* row_h = new QHBoxLayout(row_w);
    row_h->setContentsMargins(6, 2, 4, 2);
    row_h->setSpacing(6);

    row.accent = new QWidget(row_w);
    row.accent->setFixedSize(3, 16);

    row.label = new QLabel(row_w);

    // Working indicator: hidden unless this thread is the one being worked on.
    row.work_dot = new QLabel(row_w);
    row.work_dot->setFixedSize(7, 7);
    row.work_dot->hide();

    row.cli_badge = new QLabel(QStringLiteral("CLI"), row_w);
    row.cli_badge->setToolTip(QStringLiteral("Owned by CLI (read-only)"));
    row.cli_badge->hide();

    row.menu_btn = new QPushButton(QStringLiteral("\u22EE"), row_w); // \u22EE
    row.menu_btn->setCursor(Qt::PointingHandCursor);
    row.menu_btn->setFixedSize(20, 22);
    row.menu_btn->setToolTip(QStringLiteral("Chat options"));
    row.menu_btn->hide(); // revealed on row hover (see eventFilter)
    row_w->installEventFilter(this);

    const QString tid = th.id;
    QPushButton* menu_btn = row.menu_btn;
    connect(menu_btn, &QPushButton::clicked, this, [this, tid, menu_btn]() {
        const QPoint pos = menu_btn->mapToGlobal(QPoint(0, menu_btn->height() + 2));
        showThreadContextMenu(tid, pos);
    });

    row_h->addWidget(row.accent);
    row_h->addWidget(row.label, 1);
    row_h->addWidget(row.work_dot);
    row_h->addWidget(row.cli_badge);
    row_h->addWidget(row.menu_btn);
    chats_list_->setItemWidget(item, row_w);

    row.item = item;
    row.root = row_w;
    row.styled.label = th.displayLabel;
    row_menu_buttons_.insert(row_w, row.menu_btn);
    thread_rows_.insert(th.id, row);
    applyRowStyles(thread_rows_[th.id]);
}

void SidebarWidget::showThreadContextMenu(const QString& tid, const QPoint& global_pos) {
    const auto& p = theme_->palette();
    const bool is_cli = cli_owned_thread_ids_.contains(tid);
    QMenu menu(this);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background-color: %1; color: %2; border: 1px solid %3; border-radius: 10px; padding: 5px; }"
        "QMenu::item { padding: 6px 24px 6px 16px; border-radius: 6px; font-size: 12px; }"
        "QMenu::item:selected { background-color: %4; }"
        "QMenu::item:disabled { color: %5; }"
        "QMenu::separator { height: 1px; background: %3; margin: 4px 6px; }"
    ).arg(p.elevatedBg.name(), p.textPrimary.name(), p.border.name(), p.hoverBg.name(), p.textMuted.name()));

    QAction* open_act = menu.addAction(QStringLiteral("Open\t\u21B5"));
    QAction* rename_act = menu.addAction(QStringLiteral("Rename\u2026"));
    rename_act->setEnabled(!is_cli);
    QAction* copy_act = menu.addAction(QStringLiteral("Copy thread ID"));
    menu.addSeparator();
    QAction* del_act = menu.addAction(QStringLiteral("Delete thread\tDel"));

    // Theme-matched danger styling via font/data hint
    QFont del_font = del_act->font();
    del_font.setWeight(QFont::Medium);
    del_act->setFont(del_font);

    QAction* chosen = menu.exec(global_pos);
    if (chosen == open_act) {
        setActiveThreadId(tid);
        emit threadSelected(tid);
    } else if (chosen == rename_act) {
        promptRenameThread(tid);
    } else if (chosen == copy_act) {
        if (auto* cb = QApplication::clipboard()) {
            cb->setText(tid);
        }
    } else if (chosen == del_act) {
        emit threadDeleteRequested(tid);
    }
}

void SidebarWidget::promptRenameThread(const QString& tid) {
    QString current_title;
    for (const auto& th : last_threads_) {
        if (th.id == tid) {
            current_title = th.firstMessage;
            break;
        }
    }

    const auto& p = theme_->palette();
    QInputDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Rename thread"));
    dlg.setLabelText(QStringLiteral("Thread name:"));
    dlg.setTextValue(current_title);
    dlg.setOkButtonText(QStringLiteral("Rename"));
    dlg.setCancelButtonText(QStringLiteral("Cancel"));
    dlg.resize(360, dlg.sizeHint().height());
    dlg.setStyleSheet(QStringLiteral(
        "QInputDialog { background-color: %1; color: %2; }"
        "QLabel { color: %2; font-size: 13px; }"
        "QLineEdit { background-color: %3; color: %2; border: 1px solid %4; border-radius: 8px; padding: 6px 10px; font-size: 13px; }"
        "QLineEdit:focus { border-color: %5; }"
        "QPushButton { background-color: %3; color: %2; border: 1px solid %4; border-radius: 7px; padding: 5px 14px; font-size: 12px; }"
        "QPushButton:hover { background-color: %6; }"
    ).arg(p.elevatedBg.name(), p.textPrimary.name(), p.surfaceBg.name(),
          p.border.name(), p.accent.name(), p.hoverBg.name()));

    if (dlg.exec() != QDialog::Accepted) return;
    const QString next_title = dlg.textValue().simplified();
    if (next_title.isEmpty() || next_title == current_title) return;
    emit threadRenameRequested(tid, next_title);
}

void SidebarWidget::applyRowStyles(ThreadRow& row) {
    const auto& pal = theme_->palette();
    const bool is_active = (row.id == active_thread_id_);
    const bool is_working = (!working_thread_id_.isEmpty() && row.id == working_thread_id_);
    const bool is_cli = cli_owned_thread_ids_.contains(row.id);

    int elide_w = is_cli ? 142 : 182;
    if (is_working) elide_w -= 13; // room for the pulse dot
    row.label->setText(row.label->fontMetrics().elidedText(
        row.styled.label, Qt::ElideRight, elide_w));

    QString tooltip = row.styled.label;
    if (is_cli) tooltip += QStringLiteral("\nOwned by CLI (read-only)");
    if (is_working) tooltip += QStringLiteral("\nWorking\u2026");
    if (row.item) row.item->setToolTip(tooltip);

    row.label->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;")
        .arg(is_active ? pal.textPrimary.name() : pal.textSecondary.name()));
    row.accent->setStyleSheet(QStringLiteral("background-color: %1; border-radius: 1px;")
        .arg(is_active ? pal.accent.name() : QStringLiteral("transparent")));
    row.cli_badge->setVisible(is_cli);
    if (is_cli) {
        row.cli_badge->setStyleSheet(QStringLiteral(
            "background: %1; color: %2; border: 1px solid %3; "
            "border-radius: 4px; padding: 1px 4px; font-size: 9px; font-weight: 700;"
        ).arg(pal.hoverBg.name(), pal.accent.name(), pal.border.name()));
    }
    row.menu_btn->setStyleSheet(QStringLiteral(R"(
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
    row.work_dot->setVisible(is_working);
    if (is_working) {
        row.work_dot->setStyleSheet(workDotCss());
    }

    row.styled = ThreadRowStyleState{row.styled.label, is_active, is_working, is_cli};
}

void SidebarWidget::syncRowContent(ThreadRow& row, const ThreadSummary& th) {
    const bool label_changed = (row.styled.label != th.displayLabel);
    if (label_changed) {
        row.styled.label = th.displayLabel;
    }
    if (label_changed || row.styled.active != (th.id == active_thread_id_)
        || row.styled.working != (!working_thread_id_.isEmpty() && th.id == working_thread_id_)
        || row.styled.cli != cli_owned_thread_ids_.contains(th.id)) {
        applyRowStyles(row);
    }
}

void SidebarWidget::restyleRowById(const QString& id) {
    if (id.isEmpty()) return;
    const auto it = thread_rows_.find(id);
    if (it != thread_rows_.end()) {
        applyRowStyles(*it);
    }
}

void SidebarWidget::setWorkingThreadId(const QString& thread_id) {
    if (working_thread_id_ == thread_id) return;
    const QString prev = working_thread_id_;
    working_thread_id_ = thread_id;
    if (thread_id.isEmpty()) {
        stopWorkPulse();
    } else {
        startWorkPulse();
    }
    restyleRowById(prev);
    restyleRowById(thread_id);
}

QString SidebarWidget::workDotCss() const {
    const auto& pal = theme_->palette();
    const QColor c = work_pulse_on_ ? pal.accent : ThemeManager::withAlpha(pal.accent, 0.30);
    return QStringLiteral("background-color: %1; border-radius: 3px; border: none;")
        .arg(c.name(QColor::HexRgb));
}

void SidebarWidget::startWorkPulse() {
    if (!work_pulse_timer_) {
        work_pulse_timer_ = new QTimer(this);
        work_pulse_timer_->setInterval(kWorkPulseIntervalMs);
        connect(work_pulse_timer_, &QTimer::timeout, this, [this]() {
            work_pulse_on_ = !work_pulse_on_;
            const auto it = thread_rows_.find(working_thread_id_);
            if (it != thread_rows_.end() && it->work_dot && it->work_dot->isVisible()) {
                it->work_dot->setStyleSheet(workDotCss());
            }
        });
    }
    work_pulse_on_ = true;
    work_pulse_timer_->start();
}

void SidebarWidget::stopWorkPulse() {
    if (work_pulse_timer_) work_pulse_timer_->stop();
}

void SidebarWidget::setActiveThreadId(const QString& id) {
    const QString prev = active_thread_id_;
    active_thread_id_ = id;
    const auto it = thread_rows_.find(id);
    if (it != thread_rows_.end()) {
        chats_list_->setCurrentItem(it->item);
    }
    if (prev != id) {
        restyleRowById(prev);
        restyleRowById(id);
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
            padding: 4px 4px;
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
            font-weight: 500;
        }
        QFrame#sessionCard {
            background-color: %4;
            border: 1px solid %2;
            border-radius: 10px;
        }
        QProgressBar#threadsLoadingBar {
            background-color: %2;
            border: none;
            border-radius: 1px;
        }
        QProgressBar#threadsLoadingBar::chunk {
            background-color: %6;
            border-radius: 1px;
        }
    )").arg(
        pal.sidebarBg.name(),
        pal.border.name(),
        pal.textSecondary.name(),
        pal.hoverBg.name(),
        pal.textPrimary.name(),
        pal.accent.name()
    ));

    if (brand_dot_) {
        brand_dot_->setStyleSheet(QStringLiteral(
            "background-color: %1; border-radius: 4px; border: none;").arg(pal.accent.name()));
    }
    if (brand_title_) {
        brand_title_->setStyleSheet(QStringLiteral(
            "background: transparent; font-size: 16px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
    }
    if (search_edit_) {
        search_edit_->setStyleSheet(QStringLiteral(R"(
            QLineEdit#sidebarSearchEdit {
                background-color: %1;
                color: %2;
                border: 1px solid %3;
                border-radius: 8px;
                padding: 4px 10px;
                font-size: 12px;
            }
            QLineEdit#sidebarSearchEdit:focus {
                border-color: %4;
            }
        )").arg(pal.windowBg.name(), pal.textPrimary.name(), pal.border.name(), pal.accent.name()));
    }

    new_chat_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton#sidebarNewChatBtn {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 8px;
            padding: 0 10px;
            font-size: 12px;
            font-weight: 500;
        }
        QPushButton#sidebarNewChatBtn:hover {
            background-color: %4;
            color: %5;
        }
    )").arg(pal.windowBg.name(), pal.textSecondary.name(), pal.border.name(), pal.hoverBg.name(), pal.textPrimary.name()));

    const QString icon_css = QStringLiteral(
        "background: transparent; color: %1; font-size: 15px; font-weight: 500;"
    ).arg(pal.textSecondary.name());

    new_chat_badge_->setStyleSheet(icon_css);

    const QString shortcut_css = QStringLiteral(
        "background-color: %1; color: %2; border-radius: 5px; padding: 2px 5px; font-family: monospace; font-size: 10px;"
    ).arg(pal.hoverBg.name(), pal.textMuted.name());

    new_chat_shortcut_->setStyleSheet(shortcut_css);

    telemetry_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            border: none;
            border-radius: 10px;
            text-align: left;
        }
        QPushButton:hover {
            background-color: %1;
        }
        QPushButton:checked {
            background-color: %2;
        }
    )").arg(pal.hoverBg.name(), ThemeManager::withAlpha(pal.accent, 0.14).name(QColor::HexArgb)));
    telemetry_badge_->setStyleSheet(icon_css);
    telemetry_shortcut_->setStyleSheet(shortcut_css);

    toolsets_icon_->setStyleSheet(icon_css);
    toolsets_btn_->setStyleSheet(QStringLiteral(R"(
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
            font-size: 16px;
            color: %1;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));
    for (QAction* act : theme_menu_->actions()) {
        act->setChecked(act->data().toInt() == static_cast<int>(theme_->preference()));
    }
    const auto pref = theme_->preference();
    if (pref == ThemePreference::Auto) {
        theme_btn_->setText(QStringLiteral("\u25D0")); // ◐
    } else if (theme_->isDark()) {
        theme_btn_->setText(QStringLiteral("\u263E")); // ☾
    } else {
        theme_btn_->setText(QStringLiteral("\u2600")); // ☀
    }

    quit_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            border: none;
            border-radius: 9px;
            padding: 0 9px;
            font-size: 12px;
            font-weight: 500;
            color: %1;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));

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
    jobs_clear_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background: transparent;
            border: none;
            border-radius: 4px;
            padding: 1px 5px;
            font-size: 10px;
            font-weight: 600;
            color: %1;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textMuted.name(), pal.hoverBg.name(), pal.textPrimary.name()));
    helpers_hdr_label_->setStyleSheet(QStringLiteral(
        "background: transparent; font-size: 11px; font-weight: 600; letter-spacing: 0.6px; color: %1;"
    ).arg(pal.textMuted.name()));
    helpers_count_badge_->setStyleSheet(QStringLiteral(R"(
        QLabel {
            background-color: %1;
            color: %2;
            border-radius: 7px;
            padding: 1px 6px;
            font-size: 10px;
            font-weight: 700;
        }
    )").arg(pal.accent.name(), pal.accentText.name()));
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
    model_load_label_->setStyleSheet(QStringLiteral("background: transparent; font-size: 10.5px; font-weight: 600; color: %1;")
        .arg(pal.reasoningColor.name()));
    model_load_bar_->setStyleSheet(QStringLiteral(R"(
        QProgressBar {
            background-color: %1;
            border: none;
            border-radius: 2px;
        }
        QProgressBar::chunk {
            background-color: %2;
            border-radius: 2px;
        }
    )").arg(pal.border.name(), pal.reasoningColor.name()));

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

    // Re-style existing thread rows (accent, label, CLI badge, work dot).
    for (auto it = thread_rows_.begin(); it != thread_rows_.end(); ++it) {
        applyRowStyles(*it);
    }
}

void SidebarWidget::applyJobsTheme() {
    applyJobListTheme(jobs_layout_);
    applyJobListTheme(helpers_layout_);
}

void SidebarWidget::applyJobListTheme(QVBoxLayout* layout) {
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
    const QString row_widget_css = QStringLiteral(R"(
        #helperRowWidget {
            background-color: transparent;
            border: none;
            border-radius: 8px;
        }
        #helperRowWidget:hover {
            background-color: %1;
        }
    )").arg(pal.hoverBg.name());
    for (int i = 0; i < layout->count(); ++i) {
        auto* w = layout->itemAt(i)->widget();
        if (!w) continue;

        if (w->property("finishedToggle").toBool()) {
            w->setStyleSheet(row_css);
            const bool has_failed = w->property("hasFailed").toBool();
            const bool has_killed = w->property("hasKilled").toBool();
            QColor arrow_col = pal.textMuted;
            if (has_failed) {
                arrow_col = resolveJobVisualStyle(QStringLiteral("failed"), pal).statusColor;
            } else if (has_killed) {
                arrow_col = resolveJobVisualStyle(QStringLiteral("killed"), pal).statusColor;
            }
            for (auto* lbl : w->findChildren<QLabel*>()) {
                if (lbl->objectName() == QLatin1String("finishedArrow")) {
                    lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 10px; color: %1;")
                                           .arg(arrow_col.name()));
                } else if (lbl->objectName() == QLatin1String("finishedText")) {
                    lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 11px; color: %1;")
                                           .arg(pal.textMuted.name()));
                }
            }
            continue;
        }

        if (w->property("jobRow").toBool()) {
            w->setStyleSheet(row_css);
            const auto labels = w->findChildren<QLabel*>();
            for (auto* lbl : labels) {
                const auto style = resolveJobVisualStyle(lbl->property("jobStatus").toString(), pal);
                if (lbl->objectName() == QLatin1String("jobDot")) {
                    lbl->setText(style.glyph);
                    lbl->setStyleSheet(QStringLiteral("background: transparent; color: %1; font-size: 9px;")
                                           .arg(style.statusColor.name()));
                } else if (lbl->objectName() == QLatin1String("jobStatus")) {
                    if (style.hasStatusPill) {
                        const QColor pill_bg = ThemeManager::withAlpha(style.statusColor, 0.14);
                        lbl->setStyleSheet(QStringLiteral(
                            "background-color: %1; border-radius: 4px; padding: 1px 4px; "
                            "font-size: 9.5px; font-weight: 700; color: %2;"
                        ).arg(pill_bg.name(QColor::HexArgb), style.statusColor.name()));
                    } else {
                        lbl->setStyleSheet(QStringLiteral(
                            "background: transparent; font-size: 10px; font-weight: 600; color: %1;"
                        ).arg(style.statusColor.name()));
                    }
                } else if (lbl->objectName() == QLatin1String("jobText")) {
                    lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;")
                                           .arg(style.textColor.name()));
                }
            }
            continue;
        }

        if (w->property("helperRow").toBool()) {
            w->setStyleSheet(row_widget_css);
            for (auto* lbl : w->findChildren<QLabel*>()) {
                const auto style = resolveJobVisualStyle(lbl->property("jobStatus").toString(), pal);
                if (lbl->objectName() == QLatin1String("jobDot")) {
                    lbl->setText(style.glyph);
                    lbl->setStyleSheet(QStringLiteral("background: transparent; color: %1; font-size: 9px;")
                                           .arg(style.statusColor.name()));
                } else if (lbl->objectName() == QLatin1String("jobStatus")) {
                    if (style.hasStatusPill) {
                        const QColor pill_bg = ThemeManager::withAlpha(style.statusColor, 0.14);
                        lbl->setStyleSheet(QStringLiteral(
                            "background-color: %1; border-radius: 4px; padding: 1px 4px; "
                            "font-size: 9.5px; font-weight: 700; color: %2;"
                        ).arg(pill_bg.name(QColor::HexArgb), style.statusColor.name()));
                    } else {
                        lbl->setStyleSheet(QStringLiteral(
                            "background: transparent; font-size: 10px; font-weight: 600; color: %1;"
                        ).arg(style.statusColor.name()));
                    }
                } else if (lbl->objectName() == QLatin1String("jobText")) {
                    lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;")
                                           .arg(style.textColor.name()));
                } else if (lbl->objectName() == QLatin1String("jobActivity")) {
                    lbl->setStyleSheet(QStringLiteral(
                        "background: transparent; font-family: monospace; font-size: 10px; color: %1;"
                    ).arg(pal.textMuted.name()));
                }
            }
            for (auto* btn : w->findChildren<QPushButton*>()) {
                if (btn->property("helperStopBtn").toBool()) {
                    btn->setStyleSheet(QStringLiteral(
                        "QPushButton { border: none; border-radius: 6px; padding: 2px 8px; font-size: 10.5px; "
                        "font-weight: 600; background-color: %1; color: %2; }"
                        "QPushButton:hover { background-color: %3; }"
                    ).arg(pal.hoverBg.name(), pal.textPrimary.name(), pal.border.name()));
                }
            }
            continue;
        }

        if (auto* more = qobject_cast<QLabel*>(w)) {
            more->setStyleSheet(QStringLiteral("background: transparent; font-size: 11px; color: %1;")
                                    .arg(pal.textMuted.name()));
        }
    }
}

} // namespace ciel::studio
