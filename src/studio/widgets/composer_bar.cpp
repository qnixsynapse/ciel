#include "widgets/composer_bar.hpp"
#include "tui.hpp"

#include <QAbstractTextDocumentLayout>
#include <QAudioFormat>
#include <QAudioSource>
#include <QBuffer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QIcon>
#include <QImage>
#include <QKeyEvent>
#include <QMediaDevices>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QPixmap>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

namespace {

QString modelDisplayLabel(const ModelItem& m) {
    return m.displayName.isEmpty() ? m.id : m.displayName;
}

QIcon makeMicIcon(const QColor& color, bool recording_stop) {
    constexpr int size = 16;
    constexpr qreal dpr = 2.0;
    QPixmap pm(static_cast<int>(size * dpr), static_cast<int>(size * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    if (recording_stop) {
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawRoundedRect(QRectF(4.2, 4.2, 7.6, 7.6), 1.6, 1.6);
        return QIcon(pm);
    }
    QPen pen(color, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(QRectF(5.8, 2.2, 4.4, 7.0), 2.2, 2.2);
    p.drawArc(QRectF(3.8, 4.8, 8.4, 6.6), 180 * 16, 180 * 16);
    p.drawLine(QPointF(8.0, 11.4), QPointF(8.0, 13.8));
    p.drawLine(QPointF(5.6, 13.8), QPointF(10.4, 13.8));
    return QIcon(pm);
}

QByteArray buildWavFromPcm16(const QByteArray& pcm, quint32 sample_rate, quint16 channels) {
    const quint32 data_size = static_cast<quint32>(pcm.size());
    const quint32 byte_rate = sample_rate * channels * 2;
    const quint16 block_align = channels * 2;
    const quint32 riff_size = 36 + data_size;

    QByteArray wav;
    wav.reserve(44 + pcm.size());
    auto appendU16 = [&](quint16 v) {
        wav.append(static_cast<char>(v & 0xFF));
        wav.append(static_cast<char>((v >> 8) & 0xFF));
    };
    auto appendU32 = [&](quint32 v) {
        wav.append(static_cast<char>(v & 0xFF));
        wav.append(static_cast<char>((v >> 8) & 0xFF));
        wav.append(static_cast<char>((v >> 16) & 0xFF));
        wav.append(static_cast<char>((v >> 24) & 0xFF));
    };

    wav.append("RIFF", 4);
    appendU32(riff_size);
    wav.append("WAVE", 4);
    wav.append("fmt ", 4);
    appendU32(16);
    appendU16(1);
    appendU16(channels);
    appendU32(sample_rate);
    appendU32(byte_rate);
    appendU16(block_align);
    appendU16(16);
    wav.append("data", 4);
    appendU32(data_size);
    wav.append(pcm);
    return wav;
}

QIcon makeStatusDotIcon(const QColor& fill, const QColor& stroke = QColor()) {
    constexpr int kSize = 10;
    constexpr int kDpr = 2;
    QPixmap pm(kSize * kDpr, kSize * kDpr);
    pm.setDevicePixelRatio(kDpr);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r(1.5, 1.5, kSize - 3.0, kSize - 3.0);
    if (fill.isValid() && fill.alpha() > 0) {
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawEllipse(r);
    } else if (stroke.isValid()) {
        p.setPen(QPen(stroke, 1.25));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(r);
    }
    return QIcon(pm);
}

} // namespace

ComposerTextEdit::ComposerTextEdit(QWidget* parent)
    : QPlainTextEdit(parent) {
    input_modalities_.unavailable_reason = "No model loaded.";
    setPlaceholderText(QStringLiteral("Message agent"));
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setTabChangesFocus(true);
    setLineWrapMode(QPlainTextEdit::WidgetWidth);
    document()->setDocumentMargin(2.0);
}

void ComposerTextEdit::setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model_name) {
    input_modalities_ = modalities;
    active_model_ = model_name;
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
        if (!input_modalities_.supports(ciel::AttachmentModality::Image)) {
            emit attachmentRejected(QString::fromStdString(
                input_modalities_.rejection_reason(ciel::AttachmentModality::Image, active_model_.toStdString())));
            return;
        }
        const QImage img = qvariant_cast<QImage>(source->imageData());
        if (!img.isNull()) {
            QByteArray bytes;
            QBuffer buf(&bytes);
            buf.open(QIODevice::WriteOnly);
            if (img.save(&buf, "PNG")) {
                const QString uri = QStringLiteral("data:image/png;base64,%1")
                    .arg(QString::fromLatin1(bytes.toBase64()));
                emit mediaPasted(QStringLiteral("pasted.png"), uri, ciel::AttachmentModality::Image);
                return;
            }
        }
    }

    if (source->hasUrls()) {
        bool handled_media = false;
        for (const QUrl& url : source->urls()) {
            if (!url.isLocalFile()) continue;
            const QString path = url.toLocalFile();
            const std::string std_path = path.toStdString();
            const auto mod = ciel::Tui::classify_media_extension(std_path);
            if (!mod.has_value()) continue;

            handled_media = true;
            if (!input_modalities_.supports(*mod)) {
                emit attachmentRejected(QString::fromStdString(
                    input_modalities_.rejection_reason(*mod, active_model_.toStdString())));
                continue;
            }
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) continue;
            const qint64 max_bytes = (*mod == ciel::AttachmentModality::Image)
                ? (10LL * 1024 * 1024)
                : (25LL * 1024 * 1024);
            if (f.size() > max_bytes) {
                emit attachmentRejected(QStringLiteral("%1 exceeds %2 MB attachment limit.")
                    .arg(QFileInfo(path).fileName())
                    .arg(max_bytes / (1024 * 1024)));
                continue;
            }
            const QByteArray raw = f.readAll();
            ciel::AttachmentModality detected_mod = *mod;
            const std::string mime = ciel::Tui::infer_media_mime(
                std::string(raw.constData(), static_cast<size_t>(raw.size())),
                std_path,
                &detected_mod
            );
            if (mime.empty()) continue;
            const QString uri = QStringLiteral("data:%1;base64,%2")
                .arg(QString::fromStdString(mime), QString::fromLatin1(raw.toBase64()));
            emit mediaPasted(QFileInfo(path).fileName(), uri, detected_mod);
        }
        if (handled_media && !source->hasText()) {
            return;
        }
    }

    QPlainTextEdit::insertFromMimeData(source);
}

ComposerBar::ComposerBar(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    input_modalities_.unavailable_reason = "No model loaded.";
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    shell_ = new QFrame(this);
    shell_->setObjectName(QStringLiteral("composerShell"));
    auto* shell_v = new QVBoxLayout(shell_);
    shell_v->setContentsMargins(10, 8, 10, 8);
    shell_v->setSpacing(6);

    auto* row = new QHBoxLayout();
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);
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
    connect(input_, &ComposerTextEdit::mediaPasted, this,
            [this](const QString& name, const QString& uri, ciel::AttachmentModality mod) {
        attached_media_.push_back({name, uri, mod});
        rebuildAttachmentChips();
    });
    connect(input_, &ComposerTextEdit::attachmentRejected, this, &ComposerBar::attachmentRejected);

    mic_btn_ = new QPushButton(shell_);
    mic_btn_->setCursor(Qt::PointingHandCursor);
    mic_btn_->setFixedSize(28, 28);
    mic_btn_->setIconSize(QSize(16, 16));
    mic_btn_->setVisible(false);
    connect(mic_btn_, &QPushButton::clicked, this, &ComposerBar::handleMicClicked);

    send_btn_ = new QPushButton(QStringLiteral("↑"), shell_);
    send_btn_->setCursor(Qt::PointingHandCursor);
    send_btn_->setFixedSize(32, 32);
    send_btn_->setToolTip(QStringLiteral("Send message (Enter)"));
    connect(send_btn_, &QPushButton::clicked, this, &ComposerBar::handleSendOrCancel);

    row->addWidget(attach_btn_, 0, Qt::AlignVCenter);
    row->addWidget(input_, 1, Qt::AlignVCenter);
    row->addWidget(mic_btn_, 0, Qt::AlignVCenter);
    row->addWidget(send_btn_, 0, Qt::AlignVCenter);
    shell_v->addLayout(row);

    // .fig Composer footer chips (inside the card, bottom-left):
    // [model] [reasoning] [jobs] [helpers] [toolsets]
    chips_bar_ = new QWidget(shell_);
    chips_layout_ = new QHBoxLayout(chips_bar_);
    chips_layout_->setContentsMargins(2, 0, 2, 0);
    chips_layout_->setSpacing(8);

    auto makeChip = [this](const QString& text) {
        auto* btn = new QPushButton(text, shell_);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setFixedHeight(24);
        btn->setFlat(true);
        return btn;
    };

    model_btn_ = makeChip(QStringLiteral("Auto"));
    model_btn_->setToolTip(QStringLiteral("Select model"));
    connect(model_btn_, &QPushButton::clicked, this, &ComposerBar::toggleModelPopover);
    chips_layout_->addWidget(model_btn_);

    reasoning_btn_ = makeChip(QStringLiteral("reasoning: Auto"));
    reasoning_btn_->setToolTip(QStringLiteral("Reasoning effort"));
    connect(reasoning_btn_, &QPushButton::clicked, this, &ComposerBar::toggleEffortMenu);
    chips_layout_->addWidget(reasoning_btn_);

    jobs_btn_ = makeChip(QStringLiteral("jobs: 0"));
    jobs_btn_->setToolTip(QStringLiteral("Running background jobs — click to inspect or stop"));
    jobs_btn_->hide();
    connect(jobs_btn_, &QPushButton::clicked, this, &ComposerBar::jobsClicked);
    chips_layout_->addWidget(jobs_btn_);

    helpers_btn_ = makeChip(QStringLiteral("helpers: 0"));
    helpers_btn_->setToolTip(QStringLiteral("Background helpers & agent sessions"));
    helpers_btn_->hide();
    connect(helpers_btn_, &QPushButton::clicked, this, &ComposerBar::toggleHelpersPopover);
    chips_layout_->addWidget(helpers_btn_);

    toolsets_btn_ = makeChip(QStringLiteral("toolsets: 0"));
    toolsets_btn_->setToolTip(QStringLiteral("Enabled toolsets — click to manage in Settings"));
    toolsets_btn_->hide();
    connect(toolsets_btn_, &QPushButton::clicked, this, &ComposerBar::toolsetsClicked);
    chips_layout_->addWidget(toolsets_btn_);

    chips_layout_->addStretch(1);
    shell_v->addWidget(chips_bar_);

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

    changed_files_btn_ = new QPushButton(this);
    changed_files_btn_->setCursor(Qt::PointingHandCursor);
    changed_files_btn_->setToolTip(QStringLiteral("Toggle session changes sidebar"));
    changed_files_btn_->hide();
    connect(changed_files_btn_, &QPushButton::clicked, this, &ComposerBar::sessionDiffsClicked);
    meta_row->addWidget(changed_files_btn_);
    meta_row->addStretch(1);

    outer->addLayout(meta_row);

    model_popover_ = new QFrame(this, Qt::Popup | Qt::FramelessWindowHint);
    model_popover_->setObjectName(QStringLiteral("studioPopover"));
    model_popover_->setMinimumWidth(270);

    helpers_popover_ = new QFrame(this, Qt::Popup | Qt::FramelessWindowHint);
    helpers_popover_->setObjectName(QStringLiteral("studioPopover"));
    helpers_popover_->setMinimumWidth(290);

    connect(theme_, &ThemeManager::themeChanged, this, &ComposerBar::applyTheme);
    updateAttachButtonState();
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
    updateMicButtonVisual();
}

void ComposerBar::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (event && event->size().width() != event->oldSize().width()) {
        QTimer::singleShot(0, this, &ComposerBar::adjustInputHeight);
    }
}

void ComposerBar::showAttachMenu() {
    const auto& pal = theme_->palette();
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background-color: %1; color: %2; border: 1px solid %3; border-radius: 10px; padding: 4px; }"
        "QMenu::item { padding: 6px 14px; border-radius: 6px; font-size: 12.5px; }"
        "QMenu::item:selected { background-color: %4; }"
        "QMenu::item:disabled { color: %5; }"
    ).arg(pal.elevatedBg.name(), pal.textPrimary.name(), pal.border.name(), pal.hoverBg.name(), pal.textMuted.name()));

    auto addMediaAction = [&](const QString& base_label, ciel::AttachmentModality mod) -> QAction* {
        const bool allowed = input_modalities_.supports(mod);
        QString label = base_label;
        QString tip;
        if (!allowed) {
            tip = QString::fromStdString(input_modalities_.rejection_reason(mod, active_model_.toStdString()));
            const QString tag = input_modalities_.known
                ? QStringLiteral("not supported")
                : QStringLiteral("unavailable — no model loaded");
            label = QStringLiteral("%1 (%2)").arg(base_label, tag);
        }
        QAction* act = menu.addAction(label);
        act->setEnabled(allowed);
        if (!tip.isEmpty()) {
            act->setToolTip(tip);
        }
        return act;
    };

    QAction* img_act = addMediaAction(QStringLiteral("Attach Image..."), ciel::AttachmentModality::Image);
    QAction* audio_act = addMediaAction(QStringLiteral("Attach Audio..."), ciel::AttachmentModality::Audio);
    QAction* video_act = addMediaAction(QStringLiteral("Attach Video..."), ciel::AttachmentModality::Video);
    menu.addSeparator();
    QAction* file_act = menu.addAction(QStringLiteral("Attach File..."));
    QAction* dir_act = menu.addAction(QStringLiteral("Attach Working Directory..."));
    QAction* reset_dir_act = nullptr;
    if (!attached_dir_.isEmpty()) {
        reset_dir_act = menu.addAction(QStringLiteral("Reset to Default Workspace"));
    }
    QAction* compact_act = nullptr;
    if (context_max_ > 0 && static_cast<double>(context_used_) / context_max_ >= 0.5) {
        menu.addSeparator();
        compact_act = menu.addAction(QStringLiteral("Compact Context"));
    }

    const QPoint pos = attach_btn_->mapToGlobal(QPoint(0, -menu.sizeHint().height() - 6));
    QAction* chosen = menu.exec(pos);
    if (!chosen) return;
    if (chosen == img_act) {
        attachMedia(ciel::AttachmentModality::Image);
    } else if (chosen == audio_act) {
        attachMedia(ciel::AttachmentModality::Audio);
    } else if (chosen == video_act) {
        attachMedia(ciel::AttachmentModality::Video);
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
    }
}

void ComposerBar::attachMedia(ciel::AttachmentModality modality) {
    if (!input_modalities_.supports(modality)) {
        emit attachmentRejected(QString::fromStdString(
            input_modalities_.rejection_reason(modality, active_model_.toStdString())));
        return;
    }

    QString title;
    QString filter;
    switch (modality) {
        case ciel::AttachmentModality::Image:
            title = QStringLiteral("Attach Images");
            filter = QStringLiteral("Images (*.png *.jpg *.jpeg *.webp *.gif)");
            break;
        case ciel::AttachmentModality::Audio:
            title = QStringLiteral("Attach Audio");
            filter = QStringLiteral("Audio (*.wav *.mp3 *.flac *.ogg *.m4a *.aac *.opus)");
            break;
        case ciel::AttachmentModality::Video:
            title = QStringLiteral("Attach Video");
            filter = QStringLiteral("Video (*.mp4 *.webm *.mkv *.mov *.avi *.m4v)");
            break;
    }

    const QStringList paths = QFileDialog::getOpenFileNames(this, title, attached_dir_, filter);
    const qint64 max_bytes = (modality == ciel::AttachmentModality::Image)
        ? (10LL * 1024 * 1024)
        : (25LL * 1024 * 1024);

    for (const QString& path : paths) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) continue;
        if (f.size() > max_bytes) {
            emit attachmentRejected(QStringLiteral("%1 exceeds %2 MB attachment limit.")
                .arg(QFileInfo(path).fileName())
                .arg(max_bytes / (1024 * 1024)));
            continue;
        }
        const QByteArray raw = f.readAll();
        ciel::AttachmentModality detected = modality;
        const std::string mime = ciel::Tui::infer_media_mime(
            std::string(raw.constData(), static_cast<size_t>(raw.size())),
            path.toStdString(),
            &detected
        );
        if (mime.empty() || detected != modality) {
            emit attachmentRejected(QStringLiteral("Unsupported %1 format: %2")
                .arg(QString::fromLatin1(ciel::Provider::modality_label(modality)), QFileInfo(path).fileName()));
            continue;
        }
        const QString uri = QStringLiteral("data:%1;base64,%2")
            .arg(QString::fromStdString(mime), QString::fromLatin1(raw.toBase64()));
        attached_media_.push_back({QFileInfo(path).fileName(), uri, modality});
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
    // chips_layout_ also hosts the fixed footer chips (model/reasoning/
    // jobs/toolsets) plus a trailing stretch - only sweep the attachment
    // chips, never the footer widgets. Reverse index keeps positions sane.
    for (qsizetype i = chips_layout_->count() - 1; i >= 0; --i) {
        QLayoutItem* item = chips_layout_->itemAt(i);
        QWidget* w = item ? item->widget() : nullptr;
        if (!w || w == model_btn_ || w == reasoning_btn_ || w == jobs_btn_ ||
            w == helpers_btn_ || w == toolsets_btn_) {
            continue;
        }
        chips_layout_->takeAt(i);
        w->deleteLater();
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

    for (qsizetype i = 0; i < attached_media_.size(); ++i) {
        QString icon = QStringLiteral("🖼");
        if (attached_media_[i].modality == ciel::AttachmentModality::Audio) {
            icon = QStringLiteral("🎵");
        } else if (attached_media_[i].modality == ciel::AttachmentModality::Video) {
            icon = QStringLiteral("🎬");
        }
        auto* chip = makeChip(QStringLiteral("%1 %2").arg(icon, attached_media_[i].name),
                              attached_media_[i].name, chips_bar_, [this, i]() {
            if (i < attached_media_.size()) attached_media_.removeAt(i);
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
    updateMicButtonVisual();
}

bool ComposerBar::hasPendingPayload() const {
    return !input_->toPlainText().trimmed().isEmpty()
        || !attached_media_.isEmpty()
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
    if (!read_only_reason_.isEmpty()) return;
    if (!hasPendingPayload()) return;
    dispatchComposerPayload(generating_);
}

void ComposerBar::handleSendOrCancel() {
    if (!read_only_reason_.isEmpty()) return;
    if (generating_ && !hasPendingPayload()) {
        emit cancelRequested();
        return;
    }
    if (!hasPendingPayload()) return;
    dispatchComposerPayload(generating_);
}

void ComposerBar::dispatchComposerPayload(bool as_steering) {
    QString text = input_->toPlainText().trimmed();
    if (text.isEmpty() && attached_media_.isEmpty() && attached_files_.isEmpty()) return;

    const QStringList file_paths = attached_files_;

    QStringList media_uris;
    media_uris.reserve(attached_media_.size());
    for (const auto& item : attached_media_) {
        media_uris.push_back(item.data_uri);
    }

    input_->clear();
    input_->setFixedHeight(26);
    attached_media_.clear();
    attached_files_.clear();
    rebuildAttachmentChips();

    if (as_steering) {
        emit steerMessage(text, media_uris, file_paths);
    } else {
        emit submitMessage(text, media_uris, file_paths);
    }
}

void ComposerBar::setModels(const QVector<ModelItem>& models, const QString& error) {
    const QString trimmed_err = error.trimmed();
    const bool models_unchanged = (models_ == models && model_list_error_ == trimmed_err && !is_refreshing_models_);
    models_ = models;
    model_list_error_ = trimmed_err;
    is_refreshing_models_ = false;
    bool pending_changed = false;
    for (auto it = pending_model_actions_.begin(); it != pending_model_actions_.end(); ) {
        const QString pendingKey = it.key();
        const QString pendingAction = it.value();
        bool resolved = false;
        for (const auto& m : models_) {
            if (m.id == pendingKey || m.displayName == pendingKey) {
                if ((pendingAction == QStringLiteral("load") &&
                     (m.isLoaded || (m.hasStatus && m.status != QStringLiteral("loading")))) ||
                    (pendingAction == QStringLiteral("unload") && !m.isLoaded)) {
                    resolved = true;
                    break;
                }
            }
        }
        if (resolved) {
            it = pending_model_actions_.erase(it);
            pending_changed = true;
        } else {
            ++it;
        }
    }
    if (active_model_.isEmpty() && !models_.isEmpty()) {
        for (const auto& m : models_) {
            if (m.isLoaded) {
                active_model_ = m.id;
                break;
            }
        }
        if (active_model_.isEmpty()) {
            active_model_ = models_.front().id;
        }
    }
    setActiveModel(active_model_);
    if (model_popover_ && model_popover_->isVisible() && (!models_unchanged || pending_changed)) {
        rebuildModelPopover();
    }
}

void ComposerBar::applyModelStatusEvent(const QString& modelId, const QString& status, double loadProgress) {
    bool changed = false;
    for (auto& m : models_) {
        if (m.id == modelId || m.displayName == modelId) {
            const bool next_loaded = (status == QStringLiteral("loaded"));
            if (m.status != status || m.isLoaded != next_loaded ||
                !qFuzzyCompare(m.loadProgress + 2.0, loadProgress + 2.0)) {
                m.hasStatus = true;
                m.status = status;
                m.isLoaded = next_loaded;
                m.loadProgress = loadProgress;
                changed = true;
            }
            if (next_loaded && pending_model_actions_.value(m.id) == QStringLiteral("load")) {
                pending_model_actions_.remove(m.id);
                changed = true;
            } else if (!next_loaded && (status == QStringLiteral("unloaded") || status == QStringLiteral("failed")) &&
                       (pending_model_actions_.value(m.id) == QStringLiteral("unload") ||
                        pending_model_actions_.value(m.id) == QStringLiteral("load"))) {
                pending_model_actions_.remove(m.id);
                changed = true;
            }
        }
    }
    if (changed) {
        setActiveModel(active_model_);
        if (model_popover_ && model_popover_->isVisible()) {
            rebuildModelPopover();
        }
    }
}

void ComposerBar::setActiveModel(const QString& model) {
    active_model_ = model;
    QString display = active_model_;
    bool active_loaded_with_status = false;
    bool active_loading = false;
    double active_progress = -1.0;
    for (const auto& m : models_) {
        const bool is_this_loading = (m.status == QLatin1String("loading") ||
                                      pending_model_actions_.value(m.id) == QLatin1String("load"));
        if (m.id == active_model_ || (!m.displayName.isEmpty() && m.displayName == active_model_)) {
            display = modelDisplayLabel(m);
            active_loaded_with_status = (m.hasStatus && m.isLoaded);
            active_loading = is_this_loading;
            active_progress = m.loadProgress;
            break;
        }
    }
    if (!active_loading) {
        for (const auto& m : models_) {
            if (m.status == QLatin1String("loading") ||
                pending_model_actions_.value(m.id) == QLatin1String("load")) {
                active_loading = true;
                active_progress = m.loadProgress;
                break;
            }
        }
    }
    const QString short_name = display.isEmpty()
        ? QStringLiteral("Auto")
        : (display.size() > 22 ? display.left(21) + QStringLiteral("…") : display);
    if (active_loading) {
        const QString prog = active_progress >= 0.0
            ? QStringLiteral("Loading %1%").arg(qRound(active_progress * 100.0))
            : QStringLiteral("Loading…");
        model_btn_->setText(QStringLiteral("%1  ▾").arg(short_name));
        model_btn_->setIcon(makeStatusDotIcon(theme_->palette().reasoningColor));
        model_btn_->setIconSize(QSize(8, 8));
    } else {
        model_btn_->setText(QStringLiteral("%1  ▾").arg(short_name));
        if (active_loaded_with_status) {
            model_btn_->setIcon(makeStatusDotIcon(theme_->palette().toolColor));
            model_btn_->setIconSize(QSize(8, 8));
        } else {
            model_btn_->setIcon(QIcon());
        }
    }
}

void ComposerBar::updateAttachButtonState() {
    if (!attach_btn_) return;
    if (!input_modalities_.known) {
        const QString reason = QString::fromStdString(
            input_modalities_.unavailable_reason.empty()
                ? std::string("No model loaded.")
                : input_modalities_.unavailable_reason);
        attach_btn_->setToolTip(QStringLiteral("Attach file or workspace directory (Media disabled: %1)").arg(reason));
        return;
    }
    QStringList supported;
    if (input_modalities_.image) supported << QStringLiteral("image");
    if (input_modalities_.audio) supported << QStringLiteral("audio");
    if (input_modalities_.video) supported << QStringLiteral("video");
    if (supported.isEmpty()) {
        attach_btn_->setToolTip(QStringLiteral("Attach file or working directory (Active model is text-only)"));
    } else {
        attach_btn_->setToolTip(QStringLiteral("Attach %1, file, or working directory")
            .arg(supported.join(QStringLiteral("/"))));
    }
}

void ComposerBar::setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model) {
    if (!model.isEmpty()) {
        active_model_ = model;
    }
    input_modalities_ = modalities;
    if (input_) {
        input_->setInputModalities(modalities, active_model_);
    }
    updateAttachButtonState();

    // Remove any pending media chips that are no longer supported after a model/load-state change.
    QString removed_reason;
    bool removed_any = false;
    for (qsizetype i = attached_media_.size(); i > 0; --i) {
        const auto mod = attached_media_[i - 1].modality;
        if (!input_modalities_.supports(mod)) {
            if (removed_reason.isEmpty()) {
                removed_reason = QString::fromStdString(
                    input_modalities_.rejection_reason(mod, active_model_.toStdString()));
            }
            attached_media_.removeAt(i - 1);
            removed_any = true;
        }
    }
    if (removed_any) {
        rebuildAttachmentChips();
        emit attachmentRejected(removed_reason);
    }
}

void ComposerBar::onModelActionFinished(const QString& model, bool is_load, bool ok, const QString& /*error*/) {
    pending_model_actions_.remove(model);
    for (auto& m : models_) {
        if (m.id == model || (!m.displayName.isEmpty() && m.displayName == model)) {
            pending_model_actions_.remove(m.id);
            if (!ok && is_load && m.status == QStringLiteral("loading")) {
                m.status = QStringLiteral("failed");
                m.isLoaded = false;
                m.loadProgress = -1.0;
            }
        }
    }
    setActiveModel(active_model_);
    if (model_popover_ && model_popover_->isVisible()) {
        rebuildModelPopover();
    }
}

void ComposerBar::setReasoningEffort(const QString& effort) {
    effort_ = effort.trimmed().isEmpty() ? QStringLiteral("Auto") : effort;
    if (reasoning_btn_) {
        reasoning_btn_->setText(QStringLiteral("reasoning: %1").arg(formattedEffortLabel(effort_)));
    }
    setActiveModel(active_model_);
}

void ComposerBar::setJobsCount(int running_jobs) {
    jobs_count_ = qMax(0, running_jobs);
    updateFooterChips();
}

void ComposerBar::setHelpersCount(int running_helpers) {
    helpers_count_ = qMax(0, running_helpers);
    updateFooterChips();
}

void ComposerBar::setHelpers(const QVector<HelperSummary>& helpers) {
    helpers_ = helpers;
    int running = 0;
    for (const auto& h : helpers_) {
        if (h.status == QLatin1String("starting") || h.status == QLatin1String("running") ||
            h.status == QLatin1String("steering")) {
            ++running;
        }
    }
    helpers_count_ = running;
    updateFooterChips();
    if (helpers_popover_ && helpers_popover_->isVisible()) {
        rebuildHelpersPopover();
    }
}

void ComposerBar::setHelperProfiles(const std::vector<ciel::AcpAgentProfile>& profiles) {
    helper_profiles_ = profiles;
    updateFooterChips();
    if (helpers_popover_ && helpers_popover_->isVisible()) {
        rebuildHelpersPopover();
    }
}

void ComposerBar::setInteractiveHelperState(bool running, bool connected, const QString& agent_name) {
    interactive_helper_running_ = running;
    interactive_helper_connected_ = connected;
    interactive_helper_name_ = agent_name;
    updateFooterChips();
    if (helpers_popover_ && helpers_popover_->isVisible()) {
        rebuildHelpersPopover();
    }
}

void ComposerBar::setToolsetsCount(int enabled_toolsets) {
    toolsets_count_ = qMax(0, enabled_toolsets);
    updateFooterChips();
}

void ComposerBar::updateFooterChips() {
    if (jobs_btn_) {
        if (jobs_count_ > 0) {
            jobs_btn_->setText(QStringLiteral("jobs: %1 \u25cf").arg(jobs_count_));
            jobs_btn_->setToolTip(QStringLiteral("%1 running background %2 — click to inspect or stop")
                .arg(jobs_count_)
                .arg(jobs_count_ == 1 ? QStringLiteral("job") : QStringLiteral("jobs")));
            jobs_btn_->setVisible(true);
        } else {
            jobs_btn_->setText(QStringLiteral("jobs: 0"));
            jobs_btn_->setVisible(false);
        }
    }
    if (helpers_btn_) {
        int enabled_profiles = 0;
        for (const auto& p : helper_profiles_) {
            if (p.enabled && !p.command.empty()) ++enabled_profiles;
        }
        if (interactive_helper_running_) {
            if (interactive_helper_connected_) {
                const QString name = interactive_helper_name_.isEmpty()
                    ? QStringLiteral("helper")
                    : interactive_helper_name_;
                helpers_btn_->setText(QStringLiteral("helpers: %1 \u25cf").arg(name));
                helpers_btn_->setToolTip(QStringLiteral("Connected to %1 — click to manage helpers").arg(name));
            } else {
                helpers_btn_->setText(QStringLiteral("helpers: connecting\u2026"));
                helpers_btn_->setToolTip(QStringLiteral("Connecting to helper agent — click to cancel"));
            }
            helpers_btn_->setVisible(true);
        } else if (helpers_count_ > 0) {
            helpers_btn_->setText(QStringLiteral("helpers: %1").arg(helpers_count_));
            helpers_btn_->setToolTip(QStringLiteral("%1 running background %2 — click to inspect or manage")
                .arg(helpers_count_)
                .arg(helpers_count_ == 1 ? QStringLiteral("helper") : QStringLiteral("helpers")));
            helpers_btn_->setVisible(true);
        } else if (!helpers_.isEmpty() || enabled_profiles > 0) {
            helpers_btn_->setText(QStringLiteral("helpers"));
            helpers_btn_->setToolTip(QStringLiteral("Background helpers & agent profiles"));
            helpers_btn_->setVisible(true);
        } else {
            helpers_btn_->setText(QStringLiteral("helpers: 0"));
            helpers_btn_->setToolTip(QStringLiteral("Running background helpers"));
            helpers_btn_->setVisible(false);
        }
    }
    if (toolsets_btn_) {
        toolsets_btn_->setText(QStringLiteral("toolsets: %1").arg(toolsets_count_));
        toolsets_btn_->setVisible(toolsets_count_ > 0);
    }
}

void ComposerBar::toggleEffortMenu() {
    const auto& pal = theme_->palette();
    QMenu menu(this);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background-color: %1; color: %2; border: 1px solid %3; border-radius: 10px; padding: 4px; }"
        "QMenu::item { padding: 6px 14px; border-radius: 6px; font-size: 12.5px; }"
        "QMenu::item:selected { background-color: %4; }"
    ).arg(pal.elevatedBg.name(), pal.textPrimary.name(), pal.border.name(), pal.hoverBg.name()));

    struct EffortOpt { const char* label; const char* value; };
    const QVector<EffortOpt> opts = {{
        {"Auto", ""}, {"Off", "none"}, {"Minimal", "minimal"}, {"Low", "low"},
        {"Medium", "medium"}, {"High", "high"}, {"Extra High", "xhigh"}, {"Max", "max"},
    }};
    const QString current = effort_.trimmed().toLower();
    for (const auto& opt : opts) {
        QAction* act = menu.addAction(QString::fromUtf8(opt.label));
        act->setCheckable(true);
        act->setChecked(QString::fromUtf8(opt.value) == current ||
                        (QString::fromUtf8(opt.value).isEmpty() &&
                         (current.isEmpty() || current == QLatin1String("auto") || current == QLatin1String("default"))));
        connect(act, &QAction::triggered, this, [this, v = QString::fromUtf8(opt.value)]() {
            effort_ = v.isEmpty() ? QStringLiteral("Auto") : v;
            if (reasoning_btn_) {
                reasoning_btn_->setText(QStringLiteral("reasoning: %1").arg(formattedEffortLabel(effort_)));
            }
            emit effortSelected(v);
        });
    }
    const QPoint pos = reasoning_btn_->mapToGlobal(QPoint(0, -menu.sizeHint().height() - 6));
    menu.exec(pos);
}

void ComposerBar::setSessionDiffs(const QVector<ToolDiffItem>& diffs) {
    session_diffs_ = diffs;
    updateChangedFilesBadge();
    updateMicButtonVisual();
}

ComposerBar::~ComposerBar() {
    stopSttRecordingAndReset(true);
}

void ComposerBar::setSttSupported(bool supported) {
    stt_supported_ = supported;
    if (!supported) {
        stopSttRecordingAndReset(true);
    }
    if (mic_btn_) {
        mic_btn_->setVisible(supported);
        updateMicButtonVisual();
    }
}

void ComposerBar::stopSttRecordingAndReset(bool cancel_remote) {
    if (cancel_remote && active_stt_request_id_ != 0 && stt_state_ == SttState::Transcribing) {
        emit cancelSttRequested(active_stt_request_id_);
    }
    if (stt_audio_source_) {
        stt_audio_source_->stop();
        stt_audio_source_.reset();
    }
    if (stt_audio_buffer_) {
        stt_audio_buffer_->close();
        stt_audio_buffer_.reset();
    }
    active_stt_request_id_ = 0;
    stt_state_ = SttState::Idle;
    updateMicButtonVisual();
}

void ComposerBar::updateMicButtonVisual() {
    if (!mic_btn_ || !theme_) return;
    const auto& pal = theme_->palette();
    switch (stt_state_) {
    case SttState::Idle:
        mic_btn_->setEnabled(true);
        mic_btn_->setIcon(makeMicIcon(pal.textSecondary, false));
        mic_btn_->setToolTip(QStringLiteral("Dictate message (STT)"));
        mic_btn_->setStyleSheet(QStringLiteral(R"(
            QPushButton {
                background-color: transparent;
                border: none;
                border-radius: 14px;
            }
            QPushButton:hover {
                background-color: %1;
            }
        )").arg(pal.hoverBg.name()));
        break;
    case SttState::Recording:
        mic_btn_->setEnabled(true);
        mic_btn_->setIcon(makeMicIcon(pal.accentText, true));
        mic_btn_->setToolTip(QStringLiteral("Recording… click to stop & transcribe"));
        mic_btn_->setStyleSheet(QStringLiteral(R"(
            QPushButton {
                background-color: %1;
                border: none;
                border-radius: 14px;
            }
            QPushButton:hover {
                background-color: %2;
            }
        )").arg(pal.accent.name(), pal.accentHover.name()));
        break;
    case SttState::Transcribing:
        mic_btn_->setEnabled(true);
        mic_btn_->setIcon(makeMicIcon(pal.accentFg, true));
        mic_btn_->setToolTip(QStringLiteral("Transcribing… (click to cancel)"));
        mic_btn_->setStyleSheet(QStringLiteral(R"(
            QPushButton {
                background-color: %1;
                border: none;
                border-radius: 14px;
            }
            QPushButton:hover {
                background-color: %2;
            }
        )").arg(pal.hoverBg.name(), pal.border.name()));
        break;
    }
}

void ComposerBar::handleMicClicked() {
    if (!stt_supported_) return;
    if (stt_state_ == SttState::Transcribing) {
        stopSttRecordingAndReset(true);
        return;
    }
    if (stt_state_ == SttState::Recording) {
        QByteArray pcm;
        if (stt_audio_source_) {
            stt_audio_source_->stop();
            stt_audio_source_.reset();
        }
        if (stt_audio_buffer_) {
            stt_audio_buffer_->close();
            pcm = stt_audio_buffer_->data();
            stt_audio_buffer_.reset();
        }
        if (pcm.isEmpty()) {
            stt_state_ = SttState::Idle;
            updateMicButtonVisual();
            return;
        }
        const QByteArray wav = buildWavFromPcm16(pcm, stt_sample_rate_, stt_channels_);
        active_stt_request_id_ = ++next_stt_request_id_;
        stt_state_ = SttState::Transcribing;
        updateMicButtonVisual();
        emit sttRequested(active_stt_request_id_, wav);
        return;
    }

    const QAudioDevice dev = QMediaDevices::defaultAudioInput();
    if (dev.isNull()) {
        emit attachmentRejected(QStringLiteral("No microphone input device available."));
        return;
    }

    QAudioFormat fmt;
    fmt.setSampleRate(16000);
    fmt.setChannelCount(1);
    fmt.setSampleFormat(QAudioFormat::Int16);
    if (!dev.isFormatSupported(fmt)) {
        fmt = dev.preferredFormat();
    }
    if (fmt.sampleFormat() != QAudioFormat::Int16) {
        fmt.setSampleFormat(QAudioFormat::Int16);
    }
    stt_sample_rate_ = static_cast<quint32>(std::max(1, fmt.sampleRate()));
    stt_channels_ = static_cast<quint16>(std::max(1, fmt.channelCount()));

    stt_audio_buffer_ = std::make_unique<QBuffer>();
    stt_audio_buffer_->open(QIODevice::WriteOnly);
    stt_audio_source_ = std::make_unique<QAudioSource>(dev, fmt);
    stt_audio_source_->start(stt_audio_buffer_.get());
    if (stt_audio_source_->error() != QAudio::NoError) {
        stopSttRecordingAndReset(false);
        emit attachmentRejected(QStringLiteral("Failed to start microphone recording."));
        return;
    }
    stt_state_ = SttState::Recording;
    updateMicButtonVisual();
}

void ComposerBar::onSttTranscriptionReady(quint64 request_id, const QString& text) {
    if (request_id != active_stt_request_id_) return;
    stopSttRecordingAndReset(false);
    const QString cleaned = text.trimmed();
    if (cleaned.isEmpty()) return;

    QTextCursor cur = input_->textCursor();
    const int pos = cur.position();
    const QString existing = input_->toPlainText();
    QString to_insert = cleaned;
    if (pos > 0 && pos <= existing.size() && !existing[pos - 1].isSpace()) {
        to_insert.prepend(QLatin1Char(' '));
    }
    cur.insertText(to_insert);
    input_->setTextCursor(cur);
    input_->setFocus();
}

void ComposerBar::onSttTranscriptionFailed(quint64 request_id, const QString& error) {
    if (request_id != active_stt_request_id_) return;
    stopSttRecordingAndReset(false);
    if (!error.isEmpty()) {
        emit attachmentRejected(error);
    }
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


void ComposerBar::setContextStats(int used_tokens, int max_tokens) {
    // Stored only; the display lives in the left sidebar session card.
    // These feed the >=50% gate for the "Compact Context" attach-menu item.
    context_used_ = used_tokens;
    context_max_ = max_tokens;
}

void ComposerBar::setGenerating(bool generating) {
    generating_ = generating;
    if (read_only_reason_.isEmpty()) {
        input_->setPlaceholderText(generating_
            ? QStringLiteral("Type to steer...")
            : QStringLiteral("Message agent"));
    }
    updateSendButtonState();
    updateMicButtonVisual();
    applyTheme();
}

void ComposerBar::setReadOnlyReason(const QString& reason) {
    const QString trimmed = reason.trimmed();
    if (read_only_reason_ == trimmed) return;
    read_only_reason_ = trimmed;
    const bool locked = !read_only_reason_.isEmpty();
    input_->setReadOnly(locked);
    if (attach_btn_) attach_btn_->setEnabled(!locked);
    if (send_btn_) send_btn_->setEnabled(!locked);
    if (mic_btn_) mic_btn_->setEnabled(!locked && stt_supported_);
    if (locked) {
        input_->setPlaceholderText(read_only_reason_);
    } else {
        input_->setPlaceholderText(generating_
            ? QStringLiteral("Type to steer...")
            : QStringLiteral("Message agent"));
    }
    updateSendButtonState();
    updateMicButtonVisual();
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
    is_refreshing_models_ = true;
    emit refreshModelsRequested();
    rebuildModelPopover();
    positionPopover(model_popover_, model_btn_, true);
}

void ComposerBar::rebuildModelPopover() {
    int saved_scroll = 0;
    if (auto* old_scroll = model_popover_->findChild<QScrollArea*>()) {
        if (auto* sb = old_scroll->verticalScrollBar()) {
            saved_scroll = sb->value();
        }
    }
    if (model_popover_->layout()) {
        QLayoutItem* child = nullptr;
        while ((child = model_popover_->layout()->takeAt(0)) != nullptr) {
            if (auto* w = child->widget()) {
                w->hide();
                w->setParent(nullptr);
                w->deleteLater();
            }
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
        QString empty_msg;
        if (is_refreshing_models_) {
            empty_msg = QStringLiteral("Refreshing models...");
        } else if (!model_list_error_.isEmpty()) {
            empty_msg = model_list_error_;
        } else if (!active_model_.isEmpty()) {
            empty_msg = active_model_;
        } else {
            empty_msg = QStringLiteral("No models available");
        }
        auto* none_lbl = new QLabel(empty_msg, model_popover_);
        none_lbl->setWordWrap(true);
        none_lbl->setStyleSheet(QStringLiteral("font-size: 12px; padding: 4px 6px; color: %1;").arg(pal.textSecondary.name()));
        layout->addWidget(none_lbl);
    } else {
        auto* scroll = new QScrollArea(model_popover_);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setMaximumHeight(320);
        scroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; border: none; }"));

        auto* list_host = new QWidget(scroll);
        list_host->setStyleSheet(QStringLiteral("background: transparent;"));
        auto* list_lay = new QVBoxLayout(list_host);
        list_lay->setContentsMargins(0, 0, 2, 0);
        list_lay->setSpacing(4);

        // Preserve insertion order of provider groups
        QStringList groups;
        for (const auto& m : models_) {
            const QString g = m.providerGroup.isEmpty() ? QStringLiteral("Models") : m.providerGroup;
            if (!groups.contains(g)) {
                groups.push_back(g);
            }
        }

        for (int gi = 0; gi < groups.size(); ++gi) {
            const QString& groupName = groups[gi];
            if (gi > 0) {
                auto* sep = new QFrame(list_host);
                sep->setFrameShape(QFrame::HLine);
                sep->setStyleSheet(QStringLiteral("color: %1; margin: 4px 0px;").arg(pal.borderSubtle.name()));
                list_lay->addWidget(sep);
            }
            auto* g_hdr = new QLabel(groupName.toUpper(), list_host);
            g_hdr->setStyleSheet(QStringLiteral("font-size: 9px; font-weight: 700; letter-spacing: 0.5px; color: %1; padding: 2px 4px;")
                .arg(pal.textMuted.name()));
            list_lay->addWidget(g_hdr);

            for (const auto& m : models_) {
                const QString mg = m.providerGroup.isEmpty() ? QStringLiteral("Models") : m.providerGroup;
                if (mg != groupName) continue;

                const bool selected = (m.id == active_model_ || (!m.displayName.isEmpty() && m.displayName == active_model_));
                auto* row_w = new QWidget(list_host);
                auto* row_l = new QHBoxLayout(row_w);
                row_l->setContentsMargins(0, 0, 0, 0);
                row_l->setSpacing(6);

                const QString display_name = modelDisplayLabel(m);
                auto* btn = new QPushButton(display_name, row_w);
                if (display_name != m.id) {
                    btn->setToolTip(m.id);
                }
                btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
                btn->setCursor(Qt::PointingHandCursor);
                if (m.hasStatus) {
                    const QString pending = pending_model_actions_.value(m.id);
                    if (m.isLoaded) {
                        btn->setIcon(makeStatusDotIcon(pal.toolColor));
                    } else if (m.status == QStringLiteral("loading") || pending == QStringLiteral("load")) {
                        btn->setIcon(makeStatusDotIcon(pal.reasoningColor));
                    } else {
                        btn->setIcon(makeStatusDotIcon(QColor(), ThemeManager::withAlpha(pal.textMuted, 0.5)));
                    }
                    btn->setIconSize(QSize(10, 10));
                }
                btn->setStyleSheet(QStringLiteral(
                    "QPushButton { text-align: left; padding: 6px 8px; border-radius: 8px; border: none; "
                    "background-color: %1; color: %2; font-size: 12px; font-weight: %3; }"
                    "QPushButton:hover { background-color: %4; }"
                ).arg(
                    selected ? ThemeManager::withAlpha(pal.accent, 0.16).name(QColor::HexArgb) : QStringLiteral("transparent"),
                    selected ? pal.accentFg.name() : pal.textPrimary.name(),
                    selected ? QStringLiteral("600") : QStringLiteral("400"),
                    pal.hoverBg.name()
                ));
                connect(btn, &QPushButton::clicked, this, [this, id = m.id]() {
                    setActiveModel(id);
                    model_popover_->hide();
                    focusInput();
                    emit modelSelected(id);
                });
                row_l->addWidget(btn, 1);

                if (m.canManage) {
                    const QString pending = pending_model_actions_.value(m.id);
                    const bool is_loading = (pending == QStringLiteral("load") || m.status == QStringLiteral("loading"));
                    const bool is_unloading = (pending == QStringLiteral("unload"));

                    QString action_text;
                    bool enabled = true;
                    if (is_loading) {
                        action_text = m.loadProgress >= 0.0
                            ? QStringLiteral("Loading %1%").arg(qRound(m.loadProgress * 100.0))
                            : QStringLiteral("Loading…");
                        enabled = false;
                    } else if (is_unloading) {
                        action_text = QStringLiteral("Unloading…");
                        enabled = false;
                    } else if (m.isLoaded) {
                        action_text = QStringLiteral("Unload");
                    } else {
                        action_text = QStringLiteral("Load");
                    }

                    auto* act_btn = new QPushButton(action_text, row_w);
                    act_btn->setEnabled(enabled);
                    act_btn->setCursor(enabled ? Qt::PointingHandCursor : Qt::ArrowCursor);
                    act_btn->setToolTip(m.isLoaded ? QStringLiteral("Unload model from memory") : QStringLiteral("Load model into memory"));
                    act_btn->setStyleSheet(QStringLiteral(
                        "QPushButton { padding: 3px 8px; border-radius: 6px; border: 1px solid %1; "
                        "background-color: transparent; color: %2; font-size: 10px; font-weight: 500; }"
                        "QPushButton:hover:enabled { background-color: %3; color: %4; border-color: %4; }"
                        "QPushButton:disabled { color: %5; border-color: %6; }"
                    ).arg(
                        pal.borderSubtle.name(),
                        m.isLoaded ? pal.textSecondary.name() : pal.toolColor.name(),
                        pal.hoverBg.name(),
                        m.isLoaded ? pal.textPrimary.name() : pal.toolColor.name(),
                        pal.textMuted.name(),
                        pal.borderSubtle.name()
                    ));
                    const bool do_unload = m.isLoaded;
                    connect(act_btn, &QPushButton::clicked, this, [this, id = m.id, do_unload]() {
                        pending_model_actions_[id] = do_unload ? QStringLiteral("unload") : QStringLiteral("load");
                        setActiveModel(active_model_);
                        rebuildModelPopover();
                        if (do_unload) {
                            emit unloadModelRequested(id);
                        } else {
                            emit loadModelRequested(id);
                        }
                    });
                    row_l->addWidget(act_btn, 0);
                }

                list_lay->addWidget(row_w);
            }
        }

        scroll->setWidget(list_host);
        layout->addWidget(scroll);
        if (saved_scroll > 0) {
            QTimer::singleShot(0, scroll, [scroll, saved_scroll]() {
                if (scroll && scroll->verticalScrollBar()) {
                    scroll->verticalScrollBar()->setValue(saved_scroll);
                }
            });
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

    auto* eff_w = new QWidget(model_popover_);
    auto* eff_row = new QHBoxLayout(eff_w);
    eff_row->setContentsMargins(0, 0, 0, 0);
    eff_row->setSpacing(4);
    const QString curr_eff = formattedEffortLabel(effort_);
    for (const QString& eff : {QStringLiteral("Auto"), QStringLiteral("Off"), QStringLiteral("Low"), QStringLiteral("Medium"), QStringLiteral("High")}) {
        const bool active = (eff == curr_eff);
        auto* ebtn = new QPushButton(eff, eff_w);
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
    layout->addWidget(eff_w);

    if (model_popover_->isVisible()) {
        for (int i = 0; i < layout->count(); ++i) {
            if (auto* w = layout->itemAt(i)->widget()) {
                w->show();
            }
        }
        positionPopover(model_popover_, model_btn_, true);
    }
}

void ComposerBar::toggleHelpersPopover() {
    if (!helpers_popover_) return;
    if (helpers_popover_->isVisible()) {
        helpers_popover_->hide();
        return;
    }
    emit helpersRefreshRequested();
    rebuildHelpersPopover();
    positionPopover(helpers_popover_, helpers_btn_, false);
}

void ComposerBar::rebuildHelpersPopover() {
    if (!helpers_popover_) return;
    if (helpers_popover_->layout()) {
        QLayoutItem* child = nullptr;
        while ((child = helpers_popover_->layout()->takeAt(0)) != nullptr) {
            if (auto* w = child->widget()) {
                w->hide();
                w->setParent(nullptr);
                w->deleteLater();
            }
            delete child;
        }
        delete helpers_popover_->layout();
    }

    const auto& pal = theme_->palette();
    auto* layout = new QVBoxLayout(helpers_popover_);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(6);

    auto is_running = [](const QString& status) {
        return status == QLatin1String("starting") ||
               status == QLatin1String("running") ||
               status == QLatin1String("steering");
    };

    // Header row: HELPERS + refresh button
    auto* hdr_row = new QWidget(helpers_popover_);
    auto* hdr_lay = new QHBoxLayout(hdr_row);
    hdr_lay->setContentsMargins(2, 0, 0, 0);
    hdr_lay->setSpacing(6);
    auto* hdr_lbl = new QLabel(QStringLiteral("HELPERS"), hdr_row);
    hdr_lbl->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: %1;").arg(pal.textMuted.name()));
    hdr_lay->addWidget(hdr_lbl);
    hdr_lay->addStretch(1);
    auto* refresh_btn = new QPushButton(QStringLiteral("Refresh"), hdr_row);
    refresh_btn->setCursor(Qt::PointingHandCursor);
    refresh_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; color: %1; font-size: 11px; padding: 2px 6px; border-radius: 5px; }"
        "QPushButton:hover { background-color: %2; color: %3; }"
    ).arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));
    connect(refresh_btn, &QPushButton::clicked, this, &ComposerBar::helpersRefreshRequested);
    hdr_lay->addWidget(refresh_btn);
    layout->addWidget(hdr_row);

    // Split helpers into running and recent finished
    QVector<HelperSummary> running_list;
    QVector<HelperSummary> finished_list;
    for (const auto& h : helpers_) {
        if (is_running(h.status)) {
            running_list.push_back(h);
        } else {
            finished_list.push_back(h);
        }
    }

    auto add_helper_row = [&](const HelperSummary& h, bool active) {
        auto* row = new QFrame(helpers_popover_);
        row->setProperty("helperPopoverRow", true);
        row->setStyleSheet(QStringLiteral(
            "QFrame { background-color: %1; border: 1px solid %2; border-radius: 8px; }"
        ).arg(pal.surfaceBg.name(), pal.borderSubtle.name()));
        auto* rl = new QHBoxLayout(row);
        rl->setContentsMargins(8, 6, 6, 6);
        rl->setSpacing(6);

        auto* dot = new QLabel(row);
        dot->setFixedSize(8, 8);
        const QColor dot_color = active
            ? pal.toolColor
            : (h.status == QLatin1String("done") ? pal.textMuted : pal.dangerColor);
        dot->setStyleSheet(QStringLiteral("background-color: %1; border-radius: 4px; border: none;").arg(dot_color.name()));
        rl->addWidget(dot, 0, Qt::AlignVCenter);

        auto* info_lay = new QVBoxLayout();
        info_lay->setContentsMargins(0, 0, 0, 0);
        info_lay->setSpacing(1);
        const QString title = h.task.isEmpty()
            ? QStringLiteral("#%1 %2").arg(h.id).arg(h.agentName.isEmpty() ? QStringLiteral("helper") : h.agentName)
            : QStringLiteral("#%1 %2").arg(h.id).arg(h.task);
        auto* title_lbl = new QLabel(title, row);
        title_lbl->setStyleSheet(QStringLiteral("font-size: 12px; font-weight: 500; color: %1; border: none; background: transparent;")
            .arg(pal.textPrimary.name()));
        info_lay->addWidget(title_lbl);

        QString detail = h.status;
        if (active) {
            if (!h.lastTool.isEmpty()) detail = h.lastTool;
            else if (!h.lastThought.isEmpty()) detail = h.lastThought.simplified();
            else if (!h.lastMessage.isEmpty()) detail = h.lastMessage.simplified();
        } else if (!h.error.isEmpty()) {
            detail = h.error.simplified();
        }
        if (detail.size() > 54) detail = detail.left(51) + QStringLiteral("\u2026");
        auto* sub_lbl = new QLabel(detail, row);
        sub_lbl->setStyleSheet(QStringLiteral("font-size: 10.5px; color: %1; border: none; background: transparent;")
            .arg(pal.textMuted.name()));
        info_lay->addWidget(sub_lbl);
        rl->addLayout(info_lay, 1);

        if (active) {
            auto* stop_btn = new QPushButton(QStringLiteral("Stop"), row);
            stop_btn->setProperty("helperPopoverStopBtn", true);
            stop_btn->setCursor(Qt::PointingHandCursor);
            stop_btn->setStyleSheet(QStringLiteral(
                "QPushButton { background: transparent; border: 1px solid %1; border-radius: 5px; padding: 2px 7px; font-size: 11px; color: %2; }"
                "QPushButton:hover { background-color: %3; color: %4; }"
            ).arg(pal.border.name(), pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));
            const int hid = h.id;
            connect(stop_btn, &QPushButton::clicked, this, [this, hid]() {
                emit helperStopRequested(hid);
            });
            rl->addWidget(stop_btn, 0, Qt::AlignVCenter);
        } else {
            auto* status_lbl = new QLabel(h.status, row);
            status_lbl->setStyleSheet(QStringLiteral("font-size: 10.5px; color: %1; border: none; background: transparent;")
                .arg(pal.textMuted.name()));
            rl->addWidget(status_lbl, 0, Qt::AlignVCenter);
        }

        layout->addWidget(row);
    };

    if (running_list.isEmpty() && finished_list.isEmpty()) {
        auto* empty_lbl = new QLabel(QStringLiteral("No active background helpers"), helpers_popover_);
        empty_lbl->setStyleSheet(QStringLiteral("font-size: 12px; padding: 4px 4px; color: %1;").arg(pal.textSecondary.name()));
        layout->addWidget(empty_lbl);
    } else {
        const int run_n = qMin<int>(running_list.size(), 5);
        for (int i = 0; i < run_n; ++i) {
            add_helper_row(running_list[running_list.size() - 1 - i], true);
        }
        const int fin_n = qMin<int>(finished_list.size(), running_list.isEmpty() ? 3 : 2);
        for (int i = 0; i < fin_n; ++i) {
            add_helper_row(finished_list[finished_list.size() - 1 - i], false);
        }
    }

    // Interactive helper session / launchable profiles section
    bool has_enabled_profile = false;
    for (const auto& p : helper_profiles_) {
        if (p.enabled && !p.command.empty()) {
            has_enabled_profile = true;
            break;
        }
    }
    if (interactive_helper_running_ || has_enabled_profile) {
        auto* sep = new QFrame(helpers_popover_);
        sep->setFrameShape(QFrame::HLine);
        sep->setStyleSheet(QStringLiteral("color: %1; margin: 2px 0;").arg(pal.borderSubtle.name()));
        layout->addWidget(sep);

        auto* agents_hdr = new QLabel(
            interactive_helper_running_ ? QStringLiteral("ACTIVE SESSION") : QStringLiteral("LAUNCH AGENT"),
            helpers_popover_);
        agents_hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: %1; padding-left: 2px;")
            .arg(pal.textMuted.name()));
        layout->addWidget(agents_hdr);

        if (interactive_helper_running_) {
            auto* active_btn = new QPushButton(
                QStringLiteral("Disconnect %1").arg(interactive_helper_name_.isEmpty() ? QStringLiteral("helper") : interactive_helper_name_),
                helpers_popover_);
            active_btn->setCursor(Qt::PointingHandCursor);
            active_btn->setStyleSheet(QStringLiteral(
                "QPushButton { text-align: left; padding: 6px 8px; border-radius: 7px; border: 1px solid %1; background-color: %2; color: %3; font-size: 12px; }"
                "QPushButton:hover { background-color: %4; }"
            ).arg(pal.border.name(), pal.surfaceBg.name(), pal.textPrimary.name(), pal.hoverBg.name()));
            connect(active_btn, &QPushButton::clicked, this, [this]() {
                helpers_popover_->hide();
                emit stopInteractiveHelperRequested();
            });
            layout->addWidget(active_btn);
        } else {
            for (const auto& profile : helper_profiles_) {
                if (!profile.enabled || profile.command.empty()) continue;
                auto* launch_btn = new QPushButton(
                    QString::fromStdString(profile.name),
                    helpers_popover_);
                launch_btn->setCursor(Qt::PointingHandCursor);
                launch_btn->setStyleSheet(QStringLiteral(
                    "QPushButton { text-align: left; padding: 6px 8px; border-radius: 7px; border: none; background: transparent; color: %1; font-size: 12px; }"
                    "QPushButton:hover { background-color: %2; }"
                ).arg(pal.textPrimary.name(), pal.hoverBg.name()));
                connect(launch_btn, &QPushButton::clicked, this, [this, profile]() {
                    helpers_popover_->hide();
                    emit launchHelperProfileRequested(profile);
                });
                layout->addWidget(launch_btn);
            }
        }
    }

    // Footer actions
    auto* sep_foot = new QFrame(helpers_popover_);
    sep_foot->setFrameShape(QFrame::HLine);
    sep_foot->setStyleSheet(QStringLiteral("color: %1; margin: 2px 0;").arg(pal.borderSubtle.name()));
    layout->addWidget(sep_foot);

    auto* foot_row = new QWidget(helpers_popover_);
    auto* foot_lay = new QHBoxLayout(foot_row);
    foot_lay->setContentsMargins(0, 0, 0, 0);
    foot_lay->setSpacing(6);

    if (!helpers_.isEmpty()) {
        auto* sidebar_btn = new QPushButton(QStringLiteral("Show in sidebar"), foot_row);
        sidebar_btn->setCursor(Qt::PointingHandCursor);
        sidebar_btn->setStyleSheet(QStringLiteral(
            "QPushButton { background: transparent; border: none; color: %1; font-size: 11.5px; padding: 4px 6px; border-radius: 6px; }"
            "QPushButton:hover { background-color: %2; color: %3; }"
        ).arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));
        connect(sidebar_btn, &QPushButton::clicked, this, [this]() {
            helpers_popover_->hide();
            emit helpersClicked();
        });
        foot_lay->addWidget(sidebar_btn);
    }

    foot_lay->addStretch(1);

    auto* manage_btn = new QPushButton(QStringLiteral("Manage helpers\u2026"), foot_row);
    manage_btn->setCursor(Qt::PointingHandCursor);
    manage_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; color: %1; font-size: 11.5px; padding: 4px 6px; border-radius: 6px; }"
        "QPushButton:hover { background-color: %2; color: %3; }"
    ).arg(pal.accent.name(), pal.hoverBg.name(), pal.accent.name()));
    connect(manage_btn, &QPushButton::clicked, this, [this]() {
        helpers_popover_->hide();
        emit manageHelpersRequested();
    });
    foot_lay->addWidget(manage_btn);
    layout->addWidget(foot_row);

    if (helpers_popover_->isVisible()) {
        for (int i = 0; i < layout->count(); ++i) {
            if (auto* w = layout->itemAt(i)->widget()) {
                w->show();
            }
        }
        positionPopover(helpers_popover_, helpers_btn_, false);
    }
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

    // .fig Attach button: 28x28, radius 8, windowBg fill + subtle border
    attach_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 8px;
            padding-bottom: 2px;
            font-size: 17px;
            font-weight: 500;
        }
        QPushButton:hover {
            background-color: %4;
            color: %5;
        }
    )").arg(pal.windowBg.name(), pal.textSecondary.name(), pal.border.name(),
            pal.hoverBg.name(), pal.textPrimary.name()));

    // .fig footer chips: 24px, radius 6, surfaceBg fill + border, 12px secondary label
    const QString chip_css = QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 6px;
            padding: 0 9px;
            font-size: 12px;
            font-weight: 400;
        }
        QPushButton:hover {
            background-color: %4;
            color: %5;
        }
    )").arg(pal.surfaceBg.name(), pal.textSecondary.name(), pal.border.name(),
            pal.hoverBg.name(), pal.textPrimary.name());
    model_btn_->setStyleSheet(chip_css);
    if (reasoning_btn_) reasoning_btn_->setStyleSheet(chip_css);
    if (jobs_btn_) {
        const QColor job_bg = ThemeManager::withAlpha(pal.accent, 0.14);
        const QColor job_border = ThemeManager::withAlpha(pal.accent, 0.42);
        const QColor job_hover = ThemeManager::withAlpha(pal.accent, 0.24);
        jobs_btn_->setStyleSheet(QStringLiteral(R"(
            QPushButton {
                background-color: %1;
                color: %2;
                border: 1px solid %3;
                border-radius: 6px;
                padding: 0 9px;
                font-size: 12px;
                font-weight: 500;
            }
            QPushButton:hover {
                background-color: %4;
                color: %5;
            }
        )").arg(job_bg.name(QColor::HexArgb), pal.accentFg.name(),
                job_border.name(QColor::HexArgb), job_hover.name(QColor::HexArgb),
                pal.textPrimary.name()));
    }
    if (helpers_btn_) helpers_btn_->setStyleSheet(chip_css);
    if (toolsets_btn_) toolsets_btn_->setStyleSheet(chip_css);

    // .fig Send button: 32x32 circle, accent fill
    send_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: none;
            border-radius: 16px;
            font-size: 15px;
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

    if (changed_files_btn_) {
        changed_files_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: %1; color: %2; border: 1px solid %3; border-radius: 7px; "
            "padding: 2px 8px; font-family: monospace; font-size: 11px; font-weight: 500; }"
            "QPushButton:hover { background-color: %4; }"
        ).arg(pal.hoverBg.name(), pal.textPrimary.name(), pal.borderSubtle.name(), pal.border.name()));
    }

    rebuildAttachmentChips();
}

} // namespace ciel::studio
