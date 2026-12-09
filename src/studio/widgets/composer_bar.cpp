#include "widgets/composer_bar.hpp"

#include <QAbstractTextDocumentLayout>
#include <QBuffer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QScrollArea>
#include <QScrollBar>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

ComposerTextEdit::ComposerTextEdit(QWidget* parent)
    : QPlainTextEdit(parent) {
    setPlaceholderText(QStringLiteral("Write a message..."));
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setTabChangesFocus(true);
    setLineWrapMode(QPlainTextEdit::WidgetWidth);
    document()->setDocumentMargin(2.0);
}

void ComposerTextEdit::keyPressEvent(QKeyEvent* event) {
    if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) &&
        !(event->modifiers() & Qt::ShiftModifier)) {
        event->accept();
        emit submitRequested();
        return;
    }
    QPlainTextEdit::keyPressEvent(event);
}

bool ComposerTextEdit::canInsertFromMimeData(const QMimeData* source) const {
    if (source && (source->hasImage() || source->hasUrls())) {
        return true;
    }
    return QPlainTextEdit::canInsertFromMimeData(source);
}

void ComposerTextEdit::insertFromMimeData(const QMimeData* source) {
    if (!source) return;

    if (source->hasImage()) {
        const QImage img = qvariant_cast<QImage>(source->imageData());
        if (!img.isNull()) {
            QByteArray bytes;
            QBuffer buf(&bytes);
            buf.open(QIODevice::WriteOnly);
            if (img.save(&buf, "PNG")) {
                const QString uri = QStringLiteral("data:image/png;base64,%1")
                    .arg(QString::fromLatin1(bytes.toBase64()));
                emit imagePasted(QStringLiteral("pasted.png"), uri);
                return;
            }
        }
    }

    if (source->hasUrls()) {
        bool handled_image = false;
        for (const QUrl& url : source->urls()) {
            if (!url.isLocalFile()) continue;
            const QString path = url.toLocalFile();
            QString ext = QFileInfo(path).suffix().toLower();
            if (ext == QStringLiteral("png") || ext == QStringLiteral("jpg") ||
                ext == QStringLiteral("jpeg") || ext == QStringLiteral("webp") ||
                ext == QStringLiteral("gif")) {
                QFile f(path);
                if (f.open(QIODevice::ReadOnly)) {
                    if (ext == QStringLiteral("jpg")) ext = QStringLiteral("jpeg");
                    const QString uri = QStringLiteral("data:image/%1;base64,%2")
                        .arg(ext, QString::fromLatin1(f.readAll().toBase64()));
                    emit imagePasted(QFileInfo(path).fileName(), uri);
                    handled_image = true;
                }
            }
        }
        if (handled_image && !source->hasText()) {
            return;
        }
    }

    QPlainTextEdit::insertFromMimeData(source);
}

ComposerBar::ComposerBar(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    shell_ = new QFrame(this);
    shell_->setObjectName(QStringLiteral("composerShell"));
    auto* shell_v = new QVBoxLayout(shell_);
    shell_v->setContentsMargins(8, 6, 8, 6);
    shell_v->setSpacing(4);

    chips_bar_ = new QWidget(shell_);
    chips_layout_ = new QHBoxLayout(chips_bar_);
    chips_layout_->setContentsMargins(4, 2, 4, 2);
    chips_layout_->setSpacing(6);
    chips_layout_->addStretch(1);
    chips_bar_->hide();
    shell_v->addWidget(chips_bar_);

    auto* row = new QHBoxLayout();
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);
    row->setAlignment(Qt::AlignVCenter);

    attach_btn_ = new QPushButton(QStringLiteral("+"), shell_);
    attach_btn_->setCursor(Qt::PointingHandCursor);
    attach_btn_->setFixedSize(28, 28);
    attach_btn_->setToolTip(QStringLiteral("Attach image, file, or working directory"));
    connect(attach_btn_, &QPushButton::clicked, this, &ComposerBar::showAttachMenu);

    input_ = new ComposerTextEdit(shell_);
    input_->setFixedHeight(26);
    connect(input_, &QPlainTextEdit::textChanged, this, &ComposerBar::adjustInputHeight);
    connect(input_->document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged,
            this, &ComposerBar::adjustInputHeight);
    connect(input_, &ComposerTextEdit::submitRequested, this, &ComposerBar::handleSubmitKey);
    connect(input_, &ComposerTextEdit::imagePasted, this, [this](const QString& name, const QString& uri) {
        attached_images_.push_back({name, uri});
        rebuildAttachmentChips();
    });

    model_btn_ = new QPushButton(QStringLiteral("Model  Auto ▾"), shell_);
    model_btn_->setCursor(Qt::PointingHandCursor);
    model_btn_->setFixedHeight(28);
    connect(model_btn_, &QPushButton::clicked, this, &ComposerBar::toggleModelPopover);

    send_btn_ = new QPushButton(QStringLiteral("↑"), shell_);
    send_btn_->setCursor(Qt::PointingHandCursor);
    send_btn_->setFixedSize(28, 28);
    send_btn_->setToolTip(QStringLiteral("Send message (Enter)"));
    connect(send_btn_, &QPushButton::clicked, this, &ComposerBar::handleSendOrCancel);

    row->addWidget(attach_btn_, 0, Qt::AlignBottom);
    row->addWidget(input_, 1, Qt::AlignVCenter);
    row->addWidget(model_btn_, 0, Qt::AlignBottom);
    row->addWidget(send_btn_, 0, Qt::AlignBottom);
    shell_v->addLayout(row);

    outer->addWidget(shell_);

    auto* meta_row = new QHBoxLayout();
    meta_row->setContentsMargins(6, 4, 6, 0);
    meta_row->setSpacing(6);

    dir_chip_slot_ = new QWidget(this);
    dir_chip_layout_ = new QHBoxLayout(dir_chip_slot_);
    dir_chip_layout_->setContentsMargins(0, 0, 0, 0);
    dir_chip_layout_->setSpacing(4);
    dir_chip_slot_->hide();
    meta_row->addWidget(dir_chip_slot_);

    jobs_btn_ = new QPushButton(this);
    jobs_btn_->setCursor(Qt::PointingHandCursor);
    jobs_btn_->setToolTip(QStringLiteral("Inspect and manage background Python jobs"));
    jobs_btn_->hide();
    connect(jobs_btn_, &QPushButton::clicked, this, &ComposerBar::toggleJobsPopover);
    meta_row->addWidget(jobs_btn_);

    changed_files_btn_ = new QPushButton(this);
    changed_files_btn_->setCursor(Qt::PointingHandCursor);
    changed_files_btn_->setToolTip(QStringLiteral("Toggle session changes sidebar"));
    changed_files_btn_->hide();
    connect(changed_files_btn_, &QPushButton::clicked, this, &ComposerBar::sessionDiffsClicked);
    meta_row->addWidget(changed_files_btn_);

    meta_row->addStretch(1);
    context_label_ = new QLabel(QStringLiteral("0/32768"), this);
    context_label_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    meta_row->addWidget(context_label_);
    outer->addLayout(meta_row);

    model_popover_ = new QFrame(this, Qt::Popup | Qt::FramelessWindowHint);
    model_popover_->setObjectName(QStringLiteral("studioPopover"));
    model_popover_->setMinimumWidth(270);

    jobs_popover_ = new QFrame(this, Qt::Popup | Qt::FramelessWindowHint);
    jobs_popover_->setObjectName(QStringLiteral("studioPopover"));
    jobs_popover_->setMinimumWidth(360);
    jobs_popover_->setMaximumWidth(460);

    jobs_refresh_timer_ = new QTimer(this);
    jobs_refresh_timer_->setInterval(2000);
    connect(jobs_refresh_timer_, &QTimer::timeout, this, [this]() {
        if (!jobs_popover_->isVisible()) {
            jobs_refresh_timer_->stop();
            return;
        }
        const bool any_running = std::any_of(jobs_.cbegin(), jobs_.cend(), [](const JobSummary& j) {
            return j.status == QStringLiteral("running");
        });
        if (any_running) {
            emit refreshJobsRequested();
        } else {
            jobs_refresh_timer_->stop();
        }
    });

    connect(theme_, &ThemeManager::themeChanged, this, &ComposerBar::applyTheme);
    applyTheme();
}

void ComposerBar::adjustInputHeight() {
    // QPlainTextDocumentLayout::documentSize().height() returns visual line count, not pixels.
    const int visual_lines = std::max(
        1, static_cast<int>(std::ceil(input_->document()->documentLayout()->documentSize().height())));
    const int block_lines = std::max(1, input_->document()->blockCount());
    const int lines = std::max(visual_lines, block_lines);

    const int line_h = std::max(18, input_->fontMetrics().lineSpacing());
    const int doc_margin = static_cast<int>(std::ceil(input_->document()->documentMargin() * 2.0));
    const int padding = input_->contentsMargins().top() + input_->contentsMargins().bottom() + 4;

    int target_h = 26;
    if (lines > 1) {
        target_h = std::clamp(lines * line_h + doc_margin + padding, 26, 160);
    }
    if (input_->height() != target_h) {
        input_->setFixedHeight(target_h);
        input_->updateGeometry();
        shell_->updateGeometry();
        updateGeometry();
    }
    updateSendButtonState();
}

void ComposerBar::showAttachMenu() {
    const auto& pal = theme_->palette();
    QMenu menu(this);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background-color: %1; color: %2; border: 1px solid %3; border-radius: 10px; padding: 4px; }"
        "QMenu::item { padding: 6px 14px; border-radius: 6px; font-size: 12.5px; }"
        "QMenu::item:selected { background-color: %4; }"
    ).arg(pal.elevatedBg.name(), pal.textPrimary.name(), pal.border.name(), pal.hoverBg.name()));

    QAction* img_act = menu.addAction(QStringLiteral("Attach Image..."));
    QAction* file_act = menu.addAction(QStringLiteral("Attach File..."));
    menu.addSeparator();
    QAction* dir_act = menu.addAction(QStringLiteral("Attach Working Directory..."));
    QAction* reset_dir_act = nullptr;
    if (!attached_dir_.isEmpty()) {
        reset_dir_act = menu.addAction(QStringLiteral("Reset to Default Workspace"));
    }
    menu.addSeparator();
    QAction* compact_act = menu.addAction(QStringLiteral("Compact Context"));
    QAction* jobs_act = nullptr;
    if (!jobs_.isEmpty()) {
        jobs_act = menu.addAction(QStringLiteral("Background Jobs (%1)").arg(jobs_.size()));
    }

    const QPoint pos = attach_btn_->mapToGlobal(QPoint(0, -menu.sizeHint().height() - 6));
    QAction* chosen = menu.exec(pos);
    if (!chosen) return;
    if (chosen == img_act) {
        attachImages();
    } else if (chosen == file_act) {
        attachFiles();
    } else if (chosen == dir_act) {
        attachDirectory();
    } else if (reset_dir_act && chosen == reset_dir_act) {
        attached_dir_.clear();
        rebuildAttachmentChips();
        emit workingDirectoryChanged(QString());
    } else if (chosen == compact_act) {
        emit compactRequested();
    } else if (jobs_act && chosen == jobs_act) {
        toggleJobsPopover();
    }
}

void ComposerBar::attachImages() {
    const QStringList paths = QFileDialog::getOpenFileNames(
        this,
        QStringLiteral("Attach Images"),
        attached_dir_,
        QStringLiteral("Images (*.png *.jpg *.jpeg *.webp *.gif)")
    );
    for (const QString& path : paths) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) continue;
        const QByteArray raw = f.readAll();
        QString ext = QFileInfo(path).suffix().toLower();
        if (ext == QStringLiteral("jpg")) ext = QStringLiteral("jpeg");
        if (ext.isEmpty()) ext = QStringLiteral("png");
        const QString uri = QStringLiteral("data:image/%1;base64,%2")
            .arg(ext, QString::fromLatin1(raw.toBase64()));
        attached_images_.push_back({QFileInfo(path).fileName(), uri});
    }
    rebuildAttachmentChips();
}

void ComposerBar::attachFiles() {
    const QStringList paths = QFileDialog::getOpenFileNames(
        this,
        QStringLiteral("Attach Files"),
        attached_dir_
    );
    for (const QString& path : paths) {
        if (!attached_files_.contains(path)) {
            attached_files_.push_back(path);
        }
    }
    rebuildAttachmentChips();
}

void ComposerBar::attachDirectory() {
    const QString dir = QFileDialog::getExistingDirectory(
        this,
        QStringLiteral("Select Working Directory"),
        attached_dir_
    );
    if (dir.isEmpty()) return;
    attached_dir_ = QDir::cleanPath(dir);
    rebuildAttachmentChips();
    emit workingDirectoryChanged(attached_dir_);
}

void ComposerBar::setWorkingDirectory(const QString& dir) {
    const QString cleaned = dir.trimmed().isEmpty() ? QString() : QDir::cleanPath(dir.trimmed());
    if (attached_dir_ == cleaned) return;
    attached_dir_ = cleaned;
    rebuildAttachmentChips();
}

void ComposerBar::rebuildAttachmentChips() {
    while (chips_layout_->count() > 1) {
        QLayoutItem* item = chips_layout_->takeAt(0);
        if (item->widget()) item->widget()->deleteLater();
        delete item;
    }
    while (dir_chip_layout_->count() > 0) {
        QLayoutItem* item = dir_chip_layout_->takeAt(0);
        if (item->widget()) item->widget()->deleteLater();
        delete item;
    }

    const auto& pal = theme_->palette();
    auto makeChip = [&](const QString& label, const QString& tooltip, QWidget* parent_w, std::function<void()> on_remove) {
        auto* chip = new QFrame(parent_w);
        chip->setToolTip(tooltip);
        chip->setStyleSheet(QStringLiteral(
            "QFrame { background-color: %1; border: 1px solid %2; border-radius: 8px; }"
        ).arg(pal.hoverBg.name(), pal.borderSubtle.name()));
        auto* h = new QHBoxLayout(chip);
        h->setContentsMargins(8, 2, 6, 2);
        h->setSpacing(4);

        auto* txt = new QLabel(label, chip);
        txt->setStyleSheet(QStringLiteral("background: transparent; border: none; font-size: 11px; color: %1;").arg(pal.textSecondary.name()));
        auto* rm = new QPushButton(QStringLiteral("×"), chip);
        rm->setCursor(Qt::PointingHandCursor);
        rm->setFixedSize(14, 14);
        rm->setStyleSheet(QStringLiteral(
            "QPushButton { background: transparent; border: none; font-size: 12px; color: %1; }"
            "QPushButton:hover { color: %2; }"
        ).arg(pal.textMuted.name(), pal.textPrimary.name()));
        connect(rm, &QPushButton::clicked, this, std::move(on_remove));

        h->addWidget(txt);
        h->addWidget(rm);
        return chip;
    };

    if (!attached_dir_.isEmpty()) {
        const QString clean_dir = QDir::cleanPath(attached_dir_);
        QString dir_name = QDir(clean_dir).dirName();
        if (dir_name.isEmpty()) {
            dir_name = clean_dir;
        }
        auto* dir_chip = makeChip(QStringLiteral("📁 %1").arg(dir_name), clean_dir, dir_chip_slot_, [this]() {
            attached_dir_.clear();
            rebuildAttachmentChips();
            emit workingDirectoryChanged(QString());
        });
        dir_chip_layout_->addWidget(dir_chip);
        dir_chip_slot_->show();
    } else {
        dir_chip_slot_->hide();
    }

    for (qsizetype i = 0; i < attached_images_.size(); ++i) {
        auto* chip = makeChip(QStringLiteral("🖼 %1").arg(attached_images_[i].name), attached_images_[i].name, chips_bar_, [this, i]() {
            if (i < attached_images_.size()) attached_images_.removeAt(i);
            rebuildAttachmentChips();
        });
        chips_layout_->insertWidget(chips_layout_->count() - 1, chip);
    }
    for (qsizetype i = 0; i < attached_files_.size(); ++i) {
        const QString p = attached_files_[i];
        auto* chip = makeChip(QStringLiteral("📄 %1").arg(QFileInfo(p).fileName()), p, chips_bar_, [this, i]() {
            if (i < attached_files_.size()) attached_files_.removeAt(i);
            rebuildAttachmentChips();
        });
        chips_layout_->insertWidget(chips_layout_->count() - 1, chip);
    }

    chips_bar_->setVisible(chips_layout_->count() > 1);
    updateSendButtonState();
}

bool ComposerBar::hasPendingPayload() const {
    return !input_->toPlainText().trimmed().isEmpty()
        || !attached_images_.isEmpty()
        || !attached_files_.isEmpty();
}

void ComposerBar::updateSendButtonState() {
    const bool show_stop = generating_ && !hasPendingPayload();
    send_btn_->setText(show_stop ? QStringLiteral("■") : QStringLiteral("↑"));
    if (show_stop) {
        send_btn_->setToolTip(QStringLiteral("Stop generation"));
    } else if (generating_) {
        send_btn_->setToolTip(QStringLiteral("Queue steering message (Enter)"));
    } else {
        send_btn_->setToolTip(QStringLiteral("Send message (Enter)"));
    }
}

void ComposerBar::handleSubmitKey() {
    if (!hasPendingPayload()) return;
    dispatchComposerPayload(generating_);
}

void ComposerBar::handleSendOrCancel() {
    if (generating_ && !hasPendingPayload()) {
        emit cancelRequested();
        return;
    }
    if (!hasPendingPayload()) return;
    dispatchComposerPayload(generating_);
}

void ComposerBar::dispatchComposerPayload(bool as_steering) {
    QString text = input_->toPlainText().trimmed();
    if (text.isEmpty() && attached_images_.isEmpty() && attached_files_.isEmpty()) return;

    const QStringList file_paths = attached_files_;

    QStringList image_uris;
    image_uris.reserve(attached_images_.size());
    for (const auto& img : attached_images_) {
        image_uris.push_back(img.data_uri);
    }

    input_->clear();
    input_->setFixedHeight(26);
    attached_images_.clear();
    attached_files_.clear();
    rebuildAttachmentChips();

    if (as_steering) {
        emit steerMessage(text, image_uris, file_paths);
    } else {
        emit submitMessage(text, image_uris, file_paths);
    }
}

void ComposerBar::setModels(const QVector<ModelItem>& models) {
    models_ = models;
    if (active_model_.isEmpty() && !models_.isEmpty()) {
        active_model_ = models_.front().id;
    }
    setActiveModel(active_model_);
}

void ComposerBar::setActiveModel(const QString& model) {
    active_model_ = model;
    const QString short_name = active_model_.isEmpty()
        ? QStringLiteral("Auto")
        : (active_model_.size() > 22 ? active_model_.left(21) + QStringLiteral("…") : active_model_);
    model_btn_->setText(QStringLiteral("%1  %2 ▾").arg(short_name, formattedEffortLabel(effort_)));
}

void ComposerBar::setReasoningEffort(const QString& effort) {
    effort_ = effort.trimmed().isEmpty() ? QStringLiteral("Auto") : effort;
    setActiveModel(active_model_);
}

void ComposerBar::setJobs(const QVector<JobSummary>& jobs) {
    jobs_ = jobs;
    updateJobsBadge();
    if (jobs_popover_->isVisible()) {
        rebuildJobsPopover();
        QWidget* anchor = jobs_btn_->isVisible() ? static_cast<QWidget*>(jobs_btn_) : static_cast<QWidget*>(attach_btn_);
        positionPopover(jobs_popover_, anchor, false);
    }
}

void ComposerBar::setSessionDiffs(const QVector<ToolDiffItem>& diffs) {
    session_diffs_ = diffs;
    updateChangedFilesBadge();
}

void ComposerBar::updateChangedFilesBadge() {
    if (!changed_files_btn_) return;
    if (session_diffs_.isEmpty()) {
        changed_files_btn_->hide();
        return;
    }
    int total_added = 0;
    int total_removed = 0;
    for (const auto& d : session_diffs_) {
        total_added += d.addedLines;
        total_removed += d.removedLines;
    }
    const qsizetype file_count = session_diffs_.size();
    changed_files_btn_->setText(QStringLiteral("+%1, -%2, %3 %4")
        .arg(total_added)
        .arg(total_removed)
        .arg(file_count)
        .arg(file_count == 1 ? QStringLiteral("file") : QStringLiteral("files")));
    changed_files_btn_->show();
}

void ComposerBar::updateJobsBadge() {
    if (!jobs_btn_) return;
    int running = 0;
    for (const auto& j : jobs_) {
        if (j.status == QStringLiteral("running")) {
            ++running;
        }
    }
    if (running == 0) {
        jobs_btn_->hide();
        return;
    }
    jobs_btn_->setText(QStringLiteral("● %1 bg %2").arg(running).arg(running == 1 ? QStringLiteral("job") : QStringLiteral("jobs")));
    jobs_btn_->show();
    applyTheme();
}

void ComposerBar::toggleJobsPopover() {
    if (jobs_popover_->isVisible()) {
        jobs_popover_->hide();
        jobs_refresh_timer_->stop();
        return;
    }
    emit refreshJobsRequested();
    rebuildJobsPopover();
    QWidget* anchor = jobs_btn_->isVisible() ? static_cast<QWidget*>(jobs_btn_) : static_cast<QWidget*>(attach_btn_);
    positionPopover(jobs_popover_, anchor, false);
    const bool any_running = std::any_of(jobs_.cbegin(), jobs_.cend(), [](const JobSummary& j) {
        return j.status == QStringLiteral("running");
    });
    if (any_running) {
        jobs_refresh_timer_->start();
    }
}

void ComposerBar::rebuildJobsPopover() {
    if (jobs_popover_->layout()) {
        QLayoutItem* child = nullptr;
        while ((child = jobs_popover_->layout()->takeAt(0)) != nullptr) {
            delete child->widget();
            delete child;
        }
        delete jobs_popover_->layout();
    }

    const auto& pal = theme_->palette();
    auto* root = new QVBoxLayout(jobs_popover_);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(6);

    auto* hdr = new QLabel(QStringLiteral("BACKGROUND PYTHON JOBS"), jobs_popover_);
    hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: %1; padding-left: 4px;").arg(pal.textMuted.name()));
    root->addWidget(hdr);

    if (jobs_.isEmpty()) {
        auto* empty_lbl = new QLabel(QStringLiteral("No background jobs."), jobs_popover_);
        empty_lbl->setStyleSheet(QStringLiteral("font-size: 12px; padding: 6px; color: %1;").arg(pal.textSecondary.name()));
        root->addWidget(empty_lbl);
        return;
    }

    auto* scroll = new QScrollArea(jobs_popover_);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMaximumHeight(320);
    scroll->setStyleSheet(QStringLiteral("background: transparent; border: none;"));

    auto* list_w = new QWidget(scroll);
    list_w->setStyleSheet(QStringLiteral("background: transparent;"));
    auto* list_lay = new QVBoxLayout(list_w);
    list_lay->setContentsMargins(0, 0, 0, 0);
    list_lay->setSpacing(6);

    for (auto it = jobs_.crbegin(); it != jobs_.crend(); ++it) {
        const JobSummary& job = *it;
        const bool is_running = (job.status == QStringLiteral("running"));
        const QColor status_col = is_running
            ? pal.accent
            : (job.ok ? pal.toolColor : pal.textMuted);

        auto* card = new QFrame(list_w);
        card->setStyleSheet(QStringLiteral(
            "QFrame { background-color: %1; border: 1px solid %2; border-radius: 10px; }"
        ).arg(pal.surfaceBg.name(), pal.borderSubtle.name()));
        auto* card_v = new QVBoxLayout(card);
        card_v->setContentsMargins(8, 7, 8, 7);
        card_v->setSpacing(4);

        auto* top = new QHBoxLayout();
        top->setSpacing(6);
        const QString title = job.description.trimmed().isEmpty()
            ? job.command.simplified().left(40)
            : job.description.trimmed();
        auto* title_lbl = new QLabel(QStringLiteral("#%1 · %2").arg(job.id).arg(title), card);
        title_lbl->setWordWrap(true);
        title_lbl->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        title_lbl->setStyleSheet(QStringLiteral("border: none; background: transparent; font-size: 12px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
        top->addWidget(title_lbl, 1, Qt::AlignTop);

        auto* status_lbl = new QLabel(
            QStringLiteral("%1 · %2s").arg(job.status).arg(static_cast<int>(job.elapsedSeconds)),
            card
        );
        status_lbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        status_lbl->setStyleSheet(QStringLiteral(
            "border: none; border-radius: 6px; padding: 2px 6px; font-size: 10.5px; font-weight: 600; "
            "background-color: %1; color: %2;"
        ).arg(ThemeManager::withAlpha(status_col, 0.16).name(QColor::HexArgb), status_col.name()));
        top->addWidget(status_lbl, 0, Qt::AlignTop);

        if (is_running) {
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
        }
        card_v->addLayout(top);

        if (job.totalLines > 0 || !job.logPath.isEmpty()) {
            QString meta = QStringLiteral("%1 lines").arg(job.totalLines);
            if (!job.logPath.isEmpty()) {
                meta += QStringLiteral(" · log: %1").arg(job.logPath);
            }
            auto* meta_lbl = new QLabel(meta, card);
            meta_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
            meta_lbl->setStyleSheet(QStringLiteral("border: none; background: transparent; font-family: monospace; font-size: 10px; color: %1;").arg(pal.textMuted.name()));
            card_v->addWidget(meta_lbl);
        }

        if (!job.outputTail.trimmed().isEmpty()) {
            auto* tail_lbl = new QLabel(job.outputTail.trimmed(), card);
            tail_lbl->setWordWrap(true);
            tail_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
            tail_lbl->setStyleSheet(QStringLiteral(
                "border: none; border-radius: 6px; padding: 5px 6px; background-color: %1; "
                "font-family: monospace; font-size: 10.5px; color: %2;"
            ).arg(pal.elevatedBg.name(), pal.textSecondary.name()));
            card_v->addWidget(tail_lbl);
        }

        list_lay->addWidget(card);
    }

    scroll->setWidget(list_w);
    const int inner_w = std::max(320, jobs_popover_->minimumWidth() - 24);
    const int content_h = list_lay->hasHeightForWidth()
        ? list_lay->totalHeightForWidth(inner_w)
        : list_w->sizeHint().height();
    scroll->setFixedHeight(std::clamp(content_h + 2, 48, 320));
    root->addWidget(scroll);
}

void ComposerBar::setContextStats(int used_tokens, int max_tokens) {
    context_label_->setText(QStringLiteral("%1/%2").arg(used_tokens).arg(max_tokens));
}

void ComposerBar::setGenerating(bool generating) {
    generating_ = generating;
    input_->setPlaceholderText(generating_
        ? QStringLiteral("Type to steer...")
        : QStringLiteral("Write a message..."));
    updateSendButtonState();
    applyTheme();
}

void ComposerBar::focusInput() {
    input_->setFocus(Qt::OtherFocusReason);
}

void ComposerBar::forwardKeyPress(QKeyEvent* event) {
    if (!event) return;
    focusInput();
    QCoreApplication::sendEvent(input_, event);
}

QString ComposerBar::formattedEffortLabel(const QString& raw) const {
    const QString low = raw.trimmed().toLower();
    if (low.isEmpty() || low == QStringLiteral("auto") || low == QStringLiteral("default") || low == QStringLiteral("unset")) {
        return QStringLiteral("Auto");
    }
    if (low == QStringLiteral("none") || low == QStringLiteral("off")) return QStringLiteral("Off");
    if (low == QStringLiteral("low") || low == QStringLiteral("minimal")) return QStringLiteral("Low");
    if (low == QStringLiteral("high") || low == QStringLiteral("xhigh") || low == QStringLiteral("max")) return QStringLiteral("High");
    return QStringLiteral("Medium");
}

void ComposerBar::positionPopover(QFrame* popup, QWidget* anchor, bool align_right) {
    popup->adjustSize();
    const QPoint global_pos = anchor->mapToGlobal(QPoint(0, 0));
    const int x = align_right
        ? (global_pos.x() + anchor->width() - popup->width())
        : global_pos.x();
    const int y = global_pos.y() - popup->height() - 8;
    popup->move(x, y);
    popup->show();
}

void ComposerBar::toggleModelPopover() {
    if (model_popover_->isVisible()) {
        model_popover_->hide();
        return;
    }
    rebuildModelPopover();
    positionPopover(model_popover_, model_btn_, true);
}

void ComposerBar::rebuildModelPopover() {
    if (model_popover_->layout()) {
        QLayoutItem* child = nullptr;
        while ((child = model_popover_->layout()->takeAt(0)) != nullptr) {
            delete child->widget();
            delete child;
        }
        delete model_popover_->layout();
    }

    const auto& pal = theme_->palette();
    auto* layout = new QVBoxLayout(model_popover_);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(6);

    auto* m_hdr = new QLabel(QStringLiteral("MODEL"), model_popover_);
    m_hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: %1; padding-left: 4px;").arg(pal.textMuted.name()));
    layout->addWidget(m_hdr);

    if (models_.isEmpty()) {
        auto* none_lbl = new QLabel(active_model_.isEmpty() ? QStringLiteral("Connecting to server...") : active_model_, model_popover_);
        none_lbl->setStyleSheet(QStringLiteral("font-size: 12px; padding: 4px 6px; color: %1;").arg(pal.textSecondary.name()));
        layout->addWidget(none_lbl);
    } else {
        for (const auto& m : models_) {
            const bool selected = (m.id == active_model_);
            auto* btn = new QPushButton(m.id, model_popover_);
            btn->setCursor(Qt::PointingHandCursor);
            btn->setStyleSheet(QStringLiteral(
                "QPushButton { text-align: left; padding: 6px 8px; border-radius: 8px; border: none; "
                "background-color: %1; color: %2; font-size: 12px; font-weight: %3; }"
                "QPushButton:hover { background-color: %4; }"
            ).arg(
                selected ? ThemeManager::withAlpha(pal.accent, 0.16).name(QColor::HexArgb) : QStringLiteral("transparent"),
                selected ? pal.accent.name() : pal.textPrimary.name(),
                selected ? QStringLiteral("600") : QStringLiteral("400"),
                pal.hoverBg.name()
            ));
            connect(btn, &QPushButton::clicked, this, [this, id = m.id]() {
                setActiveModel(id);
                model_popover_->hide();
                focusInput();
                emit modelSelected(id);
            });
            layout->addWidget(btn);
        }
    }

    auto* sep = new QFrame(model_popover_);
    sep->setFrameShape(QFrame::HLine);
    sep->setFixedHeight(1);
    sep->setStyleSheet(QStringLiteral("background-color: %1; border: none;").arg(pal.borderSubtle.name()));
    layout->addWidget(sep);

    auto* e_hdr = new QLabel(QStringLiteral("REASONING EFFORT"), model_popover_);
    e_hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: %1; padding-left: 4px;").arg(pal.textMuted.name()));
    layout->addWidget(e_hdr);

    auto* eff_row = new QHBoxLayout();
    eff_row->setSpacing(4);
    const QString curr_eff = formattedEffortLabel(effort_);
    for (const QString& eff : {QStringLiteral("Auto"), QStringLiteral("Off"), QStringLiteral("Low"), QStringLiteral("Medium"), QStringLiteral("High")}) {
        const bool active = (eff == curr_eff);
        auto* ebtn = new QPushButton(eff, model_popover_);
        ebtn->setCursor(Qt::PointingHandCursor);
        ebtn->setStyleSheet(QStringLiteral(
            "QPushButton { padding: 5px 8px; border-radius: 7px; border: none; font-size: 11px; font-weight: %1; "
            "background-color: %2; color: %3; }"
            "QPushButton:hover { background-color: %4; }"
        ).arg(
            active ? QStringLiteral("600") : QStringLiteral("500"),
            active ? pal.accent.name() : pal.hoverBg.name(),
            active ? pal.accentText.name() : pal.textSecondary.name(),
            active ? pal.accentHover.name() : pal.border.name()
        ));
        connect(ebtn, &QPushButton::clicked, this, [this, eff]() {
            setReasoningEffort(eff);
            model_popover_->hide();
            focusInput();
            emit effortSelected(eff);
        });
        eff_row->addWidget(ebtn);
    }
    layout->addLayout(eff_row);
}

void ComposerBar::applyTheme() {
    const auto& pal = theme_->palette();

    shell_->setStyleSheet(QStringLiteral(R"(
        #composerShell {
            background-color: %1;
            border: 1px solid %2;
            border-radius: 16px;
        }
    )").arg(pal.surfaceBg.name(), pal.border.name()));

    input_->setStyleSheet(QStringLiteral(R"(
        QPlainTextEdit {
            background: transparent;
            color: %1;
            font-size: 14px;
            padding-top: 1px;
            selection-background-color: %2;
        }
    )").arg(pal.textPrimary.name(), pal.accent.name()));

    attach_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            color: %1;
            border: none;
            border-radius: 14px;
            padding-bottom: 2px;
            font-size: 18px;
            font-weight: 500;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));

    model_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: transparent;
            color: %1;
            border: none;
            border-radius: 9px;
            padding: 0 8px;
            font-size: 12px;
            font-weight: 500;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));

    send_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: none;
            border-radius: 14px;
            font-size: 14px;
            font-weight: 700;
        }
        QPushButton:hover {
            background-color: %3;
        }
    )").arg(
        generating_ ? pal.hoverBg.name() : pal.accent.name(),
        generating_ ? pal.textPrimary.name() : pal.accentText.name(),
        generating_ ? pal.border.name() : pal.accentHover.name()
    ));

    const QString popover_css = QStringLiteral(R"(
        #studioPopover {
            background-color: %1;
            border: 1px solid %2;
            border-radius: 14px;
        }
    )").arg(pal.elevatedBg.name(), pal.border.name());
    model_popover_->setStyleSheet(popover_css);
    jobs_popover_->setStyleSheet(popover_css);

    if (jobs_btn_) {
        const bool any_running = std::any_of(jobs_.cbegin(), jobs_.cend(), [](const JobSummary& j) {
            return j.status == QStringLiteral("running");
        });
        const QColor fg = any_running ? pal.accent : pal.textSecondary;
        const QColor bg = any_running ? ThemeManager::withAlpha(pal.accent, 0.14) : pal.hoverBg;
        jobs_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: %1; color: %2; border: none; border-radius: 7px; "
            "padding: 2px 8px; font-size: 11px; font-weight: 500; }"
            "QPushButton:hover { background-color: %3; }"
        ).arg(bg.name(QColor::HexArgb), fg.name(), pal.border.name()));
    }

    if (changed_files_btn_) {
        changed_files_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: %1; color: %2; border: 1px solid %3; border-radius: 7px; "
            "padding: 2px 8px; font-family: monospace; font-size: 11px; font-weight: 500; }"
            "QPushButton:hover { background-color: %4; }"
        ).arg(pal.hoverBg.name(), pal.textPrimary.name(), pal.borderSubtle.name(), pal.border.name()));
    }

    context_label_->setStyleSheet(QStringLiteral(
        "font-family: monospace; font-size: 11px; color: %1;"
    ).arg(pal.textMuted.name()));

    rebuildAttachmentChips();
}

} // namespace ciel::studio
