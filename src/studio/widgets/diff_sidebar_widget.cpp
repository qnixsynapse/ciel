#include "widgets/diff_sidebar_widget.hpp"

#include <QFrame>
#include <QHBoxLayout>
#include <QPlainTextEdit>
#include <QResizeEvent>
#include <QTextDocument>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <algorithm>

namespace ciel::studio {

namespace {

// Single-line path label that middle-elides to fit the available width.
class ElidedPathLabel final : public QLabel {
public:
    explicit ElidedPathLabel(QWidget* parent = nullptr) : QLabel(parent) {}

    void setFullPath(const QString& path) {
        full_path_ = path;
        reElide();
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QLabel::resizeEvent(event);
        reElide();
    }

private:
    void reElide() {
        if (full_path_.isEmpty()) {
            return;
        }
        setText(fontMetrics().elidedText(full_path_, Qt::ElideMiddle, width()));
    }

    QString full_path_;
};

} // namespace

SessionDiffSidebarWidget::SessionDiffSidebarWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setObjectName(QStringLiteral("diffSidebarRoot"));
    setMinimumWidth(320);
    setMaximumWidth(460);
    resize(380, height());
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);

    auto* root_v = new QVBoxLayout(this);
    root_v->setContentsMargins(0, 0, 0, 0);
    root_v->setSpacing(0);

    auto* header_w = new QWidget(this);
    header_w->setFixedHeight(42);
    auto* header_h = new QHBoxLayout(header_w);
    header_h->setContentsMargins(14, 6, 10, 6);
    header_h->setSpacing(8);

    title_label_ = new QLabel(QStringLiteral("Session Changes"), header_w);
    summary_label_ = new QLabel(header_w);
    summary_label_->setTextFormat(Qt::RichText);

    close_btn_ = new QPushButton(QStringLiteral("✕"), header_w);
    close_btn_->setCursor(Qt::PointingHandCursor);
    close_btn_->setFixedSize(26, 26);
    close_btn_->setToolTip(QStringLiteral("Close Changes Sidebar"));
    connect(close_btn_, &QPushButton::clicked, this, &SessionDiffSidebarWidget::closeRequested);

    header_h->addWidget(title_label_);
    header_h->addWidget(summary_label_, 1);
    header_h->addWidget(close_btn_);
    root_v->addWidget(header_w);

    scroll_ = new QScrollArea(this);
    scroll_->setWidgetResizable(true);
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    list_container_ = new QWidget(scroll_);
    list_layout_ = new QVBoxLayout(list_container_);
    list_layout_->setContentsMargins(10, 8, 10, 14);
    list_layout_->setSpacing(10);
    list_layout_->addStretch(1);

    scroll_->setWidget(list_container_);
    root_v->addWidget(scroll_, 1);

    jobs_refresh_timer_ = new QTimer(this);
    jobs_refresh_timer_->setInterval(2000);
    connect(jobs_refresh_timer_, &QTimer::timeout, this, [this]() {
        if (!isVisible() || !hasRunningJobs()) {
            jobs_refresh_timer_->stop();
            return;
        }
        emit refreshJobsRequested();
    });

    connect(theme_, &ThemeManager::themeChanged, this, &SessionDiffSidebarWidget::applyTheme);
    applyTheme();
}

void SessionDiffSidebarWidget::setDiffs(const QVector<ToolDiffItem>& diffs) {
    diffs_ = diffs;
    rebuildList();
}

void SessionDiffSidebarWidget::setJobs(const QVector<JobSummary>& jobs) {
    jobs_ = jobs;
    if (isVisible() && hasRunningJobs()) {
        if (!jobs_refresh_timer_->isActive()) {
            jobs_refresh_timer_->start();
        }
    } else {
        jobs_refresh_timer_->stop();
    }
    rebuildList();
}

void SessionDiffSidebarWidget::rebuildList() {
    if (!isVisible()) {
        // Rebuilding destroys and recreates every card; while hidden there is
        // nothing to paint, so defer until the sidebar is shown again.
        list_dirty_ = true;
        return;
    }
    list_dirty_ = false;

    while (list_layout_->count() > 0) {
        QLayoutItem* item = list_layout_->takeAt(0);
        if (item->widget()) {
            delete item->widget();
        }
        delete item;
    }

    const auto& pal = theme_->palette();
    const bool is_dark = theme_->isDark();
    const QString add_fg = is_dark ? QStringLiteral("#4ade80") : QStringLiteral("#15803d");
    const QString del_fg = is_dark ? QStringLiteral("#f87171") : QStringLiteral("#b91c1c");

    QVector<JobSummary> running_jobs;
    for (const auto& j : jobs_) {
        if (j.status == QStringLiteral("running")) {
            running_jobs.push_back(j);
        }
    }

    int total_add = 0;
    int total_del = 0;
    for (const auto& d : diffs_) {
        total_add += d.addedLines;
        total_del += d.removedLines;
    }

    const bool has_jobs = !running_jobs.isEmpty();
    const bool has_diffs = !diffs_.isEmpty();

    if (!has_jobs && !has_diffs) {
        title_label_->setText(QStringLiteral("Session Changes"));
        summary_label_->setText(QString());
        auto* empty_lbl = new QLabel(QStringLiteral("No running background jobs or file changes in this session."), list_container_);
        empty_lbl->setAlignment(Qt::AlignCenter);
        empty_lbl->setWordWrap(true);
        empty_lbl->setStyleSheet(QStringLiteral(
            "font-size: 12px; color: %1; padding: 24px 12px;"
        ).arg(pal.textMuted.name()));
        list_layout_->addWidget(empty_lbl);
        list_layout_->addStretch(1);
        return;
    }

    const QString jobs_summary = QStringLiteral("<span style='color:%1;'>%2 running</span>")
        .arg(pal.accent.name())
        .arg(running_jobs.size());
    const QString diffs_summary = QStringLiteral(
        "<span style='color:%1;'>+%2</span> <span style='color:%3;'>-%4</span>"
        " <span style='color:%5;'>· %6 %7</span>")
        .arg(add_fg).arg(total_add)
        .arg(del_fg).arg(total_del)
        .arg(pal.textMuted.name())
        .arg(diffs_.size())
        .arg(diffs_.size() == 1 ? QStringLiteral("file") : QStringLiteral("files"));

    if (has_jobs && has_diffs) {
        title_label_->setText(QStringLiteral("Session Activity"));
        summary_label_->setText(QStringLiteral("%1 <span style='color:%2;'>·</span> %3")
            .arg(jobs_summary, pal.textMuted.name(), diffs_summary));
    } else if (has_jobs) {
        title_label_->setText(QStringLiteral("Background Jobs"));
        summary_label_->setText(jobs_summary);
    } else {
        title_label_->setText(QStringLiteral("Session Changes"));
        summary_label_->setText(diffs_summary);
    }
    summary_label_->setStyleSheet(QStringLiteral("font-family: monospace; font-size: 11px; font-weight: 600;"));

    if (has_jobs) {
        addSectionHeader(QStringLiteral("RUNNING JOBS"), jobs_summary);
        for (auto it = running_jobs.crbegin(); it != running_jobs.crend(); ++it) {
            addJobCard(*it);
        }
    }

    if (has_jobs && has_diffs) {
        list_layout_->addSpacing(4);
        auto* divider = new QFrame(list_container_);
        divider->setFrameShape(QFrame::NoFrame);
        divider->setFixedHeight(1);
        divider->setStyleSheet(QStringLiteral("background-color: %1; border: none;").arg(pal.border.name()));
        list_layout_->addWidget(divider);
        list_layout_->addSpacing(4);
    }

    if (has_diffs) {
        if (has_jobs) {
            addSectionHeader(QStringLiteral("EDITED & NEW FILES"), diffs_summary);
        }
        for (const auto& d : diffs_) {
            addDiffCard(d, diffs_.size() == 1);
        }
    }

    list_layout_->addStretch(1);
}

bool SessionDiffSidebarWidget::hasRunningJobs() const {
    return std::any_of(jobs_.cbegin(), jobs_.cend(), [](const JobSummary& j) {
        return j.status == QStringLiteral("running");
    });
}

void SessionDiffSidebarWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (list_dirty_) {
        rebuildList();
    }
    emit refreshJobsRequested();
    if (hasRunningJobs() && !jobs_refresh_timer_->isActive()) {
        jobs_refresh_timer_->start();
    }
}

void SessionDiffSidebarWidget::hideEvent(QHideEvent* event) {
    jobs_refresh_timer_->stop();
    QWidget::hideEvent(event);
}

void SessionDiffSidebarWidget::applyTheme() {
    const auto& pal = theme_->palette();
    setStyleSheet(QStringLiteral(
        "#diffSidebarRoot { background-color: %1; border-left: 1px solid %2; }"
    ).arg(pal.sidebarBg.name(), pal.border.name()));

    title_label_->setStyleSheet(QStringLiteral(
        "font-size: 13px; font-weight: 600; color: %1; background: transparent;"
    ).arg(pal.textPrimary.name()));

    close_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; border-radius: 6px; "
        "font-size: 13px; color: %1; }"
        "QPushButton:hover { background-color: %2; color: %3; }"
    ).arg(pal.textMuted.name(), pal.hoverBg.name(), pal.textPrimary.name()));

    scroll_->setStyleSheet(QStringLiteral(
        "QScrollArea { background: transparent; border: none; }"
    ));
    list_container_->setStyleSheet(QStringLiteral("background: transparent;"));

    // Card colors are baked in at build time; a hidden sidebar rebuilds on show.
    if (isVisible()) {
        rebuildList();
    } else {
        list_dirty_ = true;
    }
}

void SessionDiffSidebarWidget::addSectionHeader(const QString& title, const QString& right_rich_text) {
    const auto& pal = theme_->palette();
    auto* hdr_w = new QWidget(list_container_);
    hdr_w->setStyleSheet(QStringLiteral("background: transparent;"));
    auto* hdr_h = new QHBoxLayout(hdr_w);
    hdr_h->setContentsMargins(2, 2, 2, 0);
    hdr_h->setSpacing(6);

    auto* title_lbl = new QLabel(title, hdr_w);
    title_lbl->setStyleSheet(QStringLiteral(
        "font-size: 10.5px; font-weight: 700; letter-spacing: 0.5px; color: %1; background: transparent;"
    ).arg(pal.textMuted.name()));
    hdr_h->addWidget(title_lbl);

    hdr_h->addStretch(1);

    if (!right_rich_text.isEmpty()) {
        auto* right_lbl = new QLabel(right_rich_text, hdr_w);
        right_lbl->setTextFormat(Qt::RichText);
        right_lbl->setStyleSheet(QStringLiteral(
            "font-family: monospace; font-size: 10.5px; font-weight: 600; background: transparent;"
        ));
        hdr_h->addWidget(right_lbl);
    }

    list_layout_->addWidget(hdr_w);
}

void SessionDiffSidebarWidget::addJobCard(const JobSummary& job) {
    const auto& pal = theme_->palette();

    auto* card = new QFrame(list_container_);
    card->setStyleSheet(QStringLiteral(
        "QFrame { background-color: %1; border: 1px solid %2; border-radius: 10px; }"
    ).arg(pal.windowBg.name(), pal.borderSubtle.name()));
    auto* card_v = new QVBoxLayout(card);
    card_v->setContentsMargins(10, 8, 10, 8);
    card_v->setSpacing(5);

    auto* top = new QHBoxLayout();
    top->setSpacing(6);
    const QString title = job.description.trimmed().isEmpty()
        ? job.command.simplified().left(48)
        : job.description.trimmed();
    auto* title_lbl = new QLabel(QStringLiteral("#%1 · %2").arg(job.id).arg(title), card);
    title_lbl->setWordWrap(true);
    title_lbl->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    title_lbl->setStyleSheet(QStringLiteral(
        "border: none; background: transparent; font-size: 12px; font-weight: 600; color: %1;"
    ).arg(pal.textPrimary.name()));
    top->addWidget(title_lbl, 1, Qt::AlignTop);

    auto* status_lbl = new QLabel(
        QStringLiteral("%1 · %2s").arg(job.status).arg(static_cast<int>(job.elapsedSeconds)),
        card
    );
    status_lbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    status_lbl->setStyleSheet(QStringLiteral(
        "border: none; border-radius: 6px; padding: 2px 6px; font-size: 10.5px; font-weight: 600; "
        "background-color: %1; color: %2;"
    ).arg(ThemeManager::withAlpha(pal.accent, 0.16).name(QColor::HexArgb), pal.accent.name()));
    top->addWidget(status_lbl, 0, Qt::AlignTop);

    auto* kill_btn = new QPushButton(QStringLiteral("Kill"), card);
    kill_btn->setCursor(Qt::PointingHandCursor);
    kill_btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    kill_btn->setStyleSheet(QStringLiteral(
        "QPushButton { border: none; border-radius: 6px; padding: 2px 8px; font-size: 10.5px; font-weight: 600; "
        "background-color: %1; color: %2; }"
        "QPushButton:hover { background-color: %3; }"
    ).arg(pal.hoverBg.name(), pal.textPrimary.name(), pal.border.name()));
    connect(kill_btn, &QPushButton::clicked, this, [this, id = job.id]() {
        emit killJobRequested(id);
    });
    top->addWidget(kill_btn, 0, Qt::AlignTop);
    card_v->addLayout(top);

    if (job.totalLines > 0 || !job.logPath.isEmpty()) {
        QString meta = QStringLiteral("%1 lines").arg(job.totalLines);
        if (!job.logPath.isEmpty()) {
            meta += QStringLiteral(" · log: %1").arg(job.logPath);
        }
        auto* meta_lbl = new QLabel(meta, card);
        meta_lbl->setWordWrap(true);
        meta_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        meta_lbl->setStyleSheet(QStringLiteral(
            "border: none; background: transparent; font-family: monospace; font-size: 10px; color: %1;"
        ).arg(pal.textMuted.name()));
        card_v->addWidget(meta_lbl);
    }

    if (!job.outputTail.trimmed().isEmpty()) {
        auto* tail_lbl = new QLabel(job.outputTail.trimmed(), card);
        tail_lbl->setWordWrap(true);
        tail_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        tail_lbl->setStyleSheet(QStringLiteral(
            "border: none; border-radius: 6px; padding: 6px 8px; background-color: %1; "
            "font-family: monospace; font-size: 10.5px; color: %2;"
        ).arg(pal.elevatedBg.name(), pal.textSecondary.name()));
        card_v->addWidget(tail_lbl);
    }

    list_layout_->addWidget(card);
}

void SessionDiffSidebarWidget::addDiffCard(const ToolDiffItem& d, bool expanded) {
    const auto& pal = theme_->palette();
    const bool is_dark = theme_->isDark();
    const QString add_fg = is_dark ? QStringLiteral("#4ade80") : QStringLiteral("#15803d");
    const QString del_fg = is_dark ? QStringLiteral("#f87171") : QStringLiteral("#b91c1c");
    const QString warn_fg = is_dark ? QStringLiteral("#fbbf24") : QStringLiteral("#b45309");

    auto* card = new QFrame(list_container_);
    card->setStyleSheet(QStringLiteral(
        "QFrame { background-color: %1; border: 1px solid %2; border-radius: 10px; }"
    ).arg(pal.windowBg.name(), pal.borderSubtle.name()));
    auto* cl = new QVBoxLayout(card);
    cl->setContentsMargins(0, 0, 0, 0);
    cl->setSpacing(0);

    auto* hdr_btn = new QPushButton(card);
    hdr_btn->setCursor(Qt::PointingHandCursor);
    hdr_btn->setFlat(true);
    hdr_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: %1; border: none; border-bottom: 1px solid %2; "
        "border-top-left-radius: 10px; border-top-right-radius: 10px; padding: 7px 10px; text-align: left; }"
        "QPushButton:hover { background-color: %3; }"
    ).arg(pal.surfaceBg.name(), pal.borderSubtle.name(), pal.hoverBg.name()));

    auto* hl = new QHBoxLayout(hdr_btn);
    hl->setContentsMargins(5, 0, 0, 0); // QSS padding does not apply to button content; keep pills off the rounded border
    hl->setSpacing(8);

    auto* badge = new QLabel(d.isNew ? QStringLiteral("NEW")
        : (d.isDeleted ? QStringLiteral("DEL") : QStringLiteral("MOD")), hdr_btn);
    badge->setAttribute(Qt::WA_TransparentForMouseEvents);
    badge->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: monospace; font-size: 10px; font-weight: 700; color: %1;"
    ).arg(d.isNew ? add_fg : (d.isDeleted ? del_fg : pal.accent.name())));
    hl->addWidget(badge);

    if (d.isOutsideWorkspace) {
        auto* out_badge = new QLabel(QStringLiteral("OUT"), hdr_btn);
        out_badge->setAttribute(Qt::WA_TransparentForMouseEvents);
        out_badge->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-family: monospace; font-size: 10px; font-weight: 700; color: %1;"
        ).arg(warn_fg));
        hl->addWidget(out_badge);
    }

    auto* path_lbl = new ElidedPathLabel(hdr_btn);
    path_lbl->setAttribute(Qt::WA_TransparentForMouseEvents);
    path_lbl->setToolTip(d.path);
    path_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: \"JetBrains Mono\", \"Fira Code\", monospace; "
        "font-size: 11px; font-weight: 600; color: %1;"
    ).arg(pal.textPrimary.name()));
    path_lbl->setFullPath(d.path);
    hl->addWidget(path_lbl, 1);

    auto* counts_lbl = new QLabel(
        QStringLiteral("<span style='color:%1;'>+%2</span> <span style='color:%3;'>-%4</span>")
            .arg(add_fg).arg(d.addedLines).arg(del_fg).arg(d.removedLines),
        hdr_btn
    );
    counts_lbl->setAttribute(Qt::WA_TransparentForMouseEvents);
    counts_lbl->setTextFormat(Qt::RichText);
    counts_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: monospace; font-size: 11px; font-weight: 600;"
    ));
    hl->addWidget(counts_lbl);

    auto* chev_lbl = new QLabel(expanded ? QStringLiteral("▾") : QStringLiteral("▸"), hdr_btn);
    chev_lbl->setAttribute(Qt::WA_TransparentForMouseEvents);
    chev_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-size: 11px; color: %1;"
    ).arg(pal.textMuted.name()));
    hl->addWidget(chev_lbl);

    cl->addWidget(hdr_btn);

    auto* diff_view = new QPlainTextEdit(card);
    diff_view->setReadOnly(true);
    diff_view->setFrameShape(QFrame::NoFrame);
    // NoWrap: WidgetWidth relayout churns CPU on every width change.
    diff_view->setLineWrapMode(QPlainTextEdit::NoWrap);
    diff_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    diff_view->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    diff_view->setStyleSheet(QStringLiteral(
        "QPlainTextEdit { background: transparent; border: none; padding: 6px 8px; "
        "font-family: \"JetBrains Mono\", \"Fira Code\", monospace; font-size: 11px; color: %1; }"
    ).arg(pal.textSecondary.name()));
    cl->addWidget(diff_view);

    // Fit the view to its content height so cards never clip text and the panel
    // stays scannable; long diffs cap out and scroll internally.
    auto fit_height = [diff_view]() {
        const int lines = qMax(1, diff_view->document()->blockCount());
        const int line_h = qMax(1, diff_view->fontMetrics().lineSpacing());
        const int h = lines * line_h + 16;
        const int clamped = std::clamp(h, 40, 340);
        if (diff_view->height() != clamped) {
            diff_view->setFixedHeight(clamped);
        }
    };

    // Populate lazily: building the document for every collapsed card is wasted
    // GUI work; the header badge already shows path and +/- counts.
    auto populate = [this, diff_view, d, fit_height]() {
        if (diff_view->property("diff_populated").toBool()) {
            return;
        }
        diff_view->setProperty("diff_populated", true);
        populateDiffView(diff_view, d, theme_);
        fit_height();
    };

    diff_view->setVisible(expanded);
    if (expanded) {
        populate();
    }

    connect(hdr_btn, &QPushButton::clicked, this, [diff_view, chev_lbl, populate, fit_height]() {
        const bool next_vis = !diff_view->isVisible();
        if (next_vis) {
            populate();
        }
        diff_view->setVisible(next_vis);
        chev_lbl->setText(next_vis ? QStringLiteral("▾") : QStringLiteral("▸"));
        if (next_vis) {
            fit_height();
        }
    });

    list_layout_->addWidget(card);
}

void SessionDiffSidebarWidget::populateDiffView(QPlainTextEdit* view, const ToolDiffItem& d, ThemeManager* theme) {
    const auto& pal = theme->palette();
    const bool is_dark = theme->isDark();
    const QString add_fg = is_dark ? QStringLiteral("#4ade80") : QStringLiteral("#15803d");
    const QString del_fg = is_dark ? QStringLiteral("#f87171") : QStringLiteral("#b91c1c");
    const QColor add_bg = is_dark ? QColor(34, 197, 94, 28) : QColor(22, 163, 74, 22);
    const QColor del_bg = is_dark ? QColor(239, 68, 68, 28) : QColor(220, 38, 38, 22);
    const QColor hunk_bg = ThemeManager::withAlpha(pal.accent, is_dark ? 0.14 : 0.10);
    const QColor hunk_fg = pal.accent;

    if (d.isBinary) {
        view->setPlainText(QStringLiteral("(binary file modified)"));
        return;
    }
    if (d.diff.trimmed().isEmpty()) {
        view->setPlainText(QStringLiteral("(no textual diff)"));
        return;
    }

    // Cap rendered lines so one huge diff cannot churn the GUI thread; the
    // header counts always reflect the full diff.
    QStringList lines = d.diff.split(QLatin1Char('\n'));
    bool truncated = false;
    if (lines.size() > static_cast<qsizetype>(kMaxDiffLines)) {
        truncated = true;
        lines.erase(lines.begin() + kMaxDiffLines, lines.end());
        lines << QStringLiteral("[... diff truncated: showing first %1 lines ...]").arg(kMaxDiffLines);
    }

    QTextCursor cur(view->document());
    cur.beginEditBlock();
    for (int i = 0; i < lines.size(); ++i) {
        const QString& ln = lines[i];
        if (i > 0) cur.insertBlock();
        QTextBlockFormat bf;
        QTextCharFormat cf;
        if (ln.startsWith(QLatin1String("@@"))) {
            bf.setBackground(hunk_bg);
            cf.setForeground(hunk_fg);
            cf.setFontWeight(QFont::DemiBold);
        } else if (ln.startsWith(QLatin1Char('+')) && !ln.startsWith(QLatin1String("+++"))) {
            bf.setBackground(add_bg);
            cf.setForeground(QColor(add_fg));
        } else if (ln.startsWith(QLatin1Char('-')) && !ln.startsWith(QLatin1String("---"))) {
            bf.setBackground(del_bg);
            cf.setForeground(QColor(del_fg));
        } else if (ln.startsWith(QLatin1String("+++")) || ln.startsWith(QLatin1String("---"))
                   || (truncated && ln.startsWith(QLatin1String("[...")))) {
            cf.setForeground(pal.textMuted);
        } else {
            cf.setForeground(pal.textSecondary);
        }
        cur.setBlockFormat(bf);
        cur.setCharFormat(cf);
        cur.insertText(ln);
    }
    cur.endEditBlock();
}

} // namespace ciel::studio
