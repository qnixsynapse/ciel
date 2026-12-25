#include "widgets/quick_ask_popup.hpp"
#include "tui.hpp"
#include "ui/markdown_renderer.hpp"

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QCursor>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QImage>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyle>
#include <QTextDocument>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#ifdef CIEL_HAVE_LAYER_SHELL_QT
#include <LayerShellQt/Window>
#endif
#include <algorithm>
#include <cmath>
#include <functional>

namespace ciel::studio {

namespace {

constexpr int kPopupWidth = 620;
constexpr int kOuterMargin = 14; // breathing room for soft drop shadow
constexpr int kEdgeMargin = 60;  // preferred distance between popup edges and screen edges
constexpr int kCornerRadius = 18;
constexpr qint64 kMaxImageBytes = 10LL * 1024 * 1024;
constexpr int kChipThumbW = 36;
constexpr int kChipThumbH = 22;

QPixmap makePreviewThumb(const QImage& img) {
    if (img.isNull()) {
        return {};
    }
    return QPixmap::fromImage(
        img.scaled(kChipThumbW * 2, kChipThumbH * 2, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation));
}

bool isWaylandPlatform() {
    return QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
}

QIcon makePinIcon(bool pinned, const QColor& color) {
    constexpr int kLogical = 16;
    constexpr qreal kDpr = 2.0;
    QPixmap pm(static_cast<int>(kLogical * kDpr), static_cast<int>(kLogical * kDpr));
    pm.setDevicePixelRatio(kDpr);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.translate(kLogical / 2.0, kLogical / 2.0);
    if (!pinned) {
        p.rotate(45.0);
    }

    QPen pen(color, 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(pinned ? color : Qt::NoBrush);

    // Pushpin head & tapered body
    QPainterPath body;
    body.moveTo(-3.2, -5.2);
    body.lineTo(3.2, -5.2);
    body.lineTo(2.1, -1.0);
    body.lineTo(4.0, 1.6);
    body.lineTo(-4.0, 1.6);
    body.lineTo(-2.1, -1.0);
    body.closeSubpath();
    p.drawPath(body);

    // Needle
    p.drawLine(QPointF(0.0, 1.6), QPointF(0.0, 5.8));
    return QIcon(pm);
}

} // namespace

QuickAskInputEdit::QuickAskInputEdit(QWidget* parent)
    : QPlainTextEdit(parent) {}

bool QuickAskInputEdit::canInsertFromMimeData(const QMimeData* source) const {
    if (source && (source->hasImage() || source->hasUrls())) {
        return true;
    }
    return QPlainTextEdit::canInsertFromMimeData(source);
}

void QuickAskInputEdit::insertFromMimeData(const QMimeData* source) {
    if (!source) {
        return;
    }

    if (source->hasImage()) {
        if (!image_supported_) {
            emit attachmentRejected(QStringLiteral("%1 does not support image inputs.")
                .arg(model_name_.isEmpty() ? QStringLiteral("Active model") : model_name_));
            return;
        }
        const QImage img = qvariant_cast<QImage>(source->imageData());
        if (!img.isNull()) {
            QByteArray bytes;
            QBuffer buf(&bytes);
            buf.open(QIODevice::WriteOnly);
            if (img.save(&buf, "PNG")) {
                if (bytes.size() > kMaxImageBytes) {
                    emit attachmentRejected(QStringLiteral("Pasted image exceeds 10 MB attachment limit."));
                    return;
                }
                const QString uri = QStringLiteral("data:image/png;base64,%1")
                    .arg(QString::fromLatin1(bytes.toBase64()));
                emit imagePasted(QStringLiteral("pasted.png"), uri, makePreviewThumb(img), img.width(), img.height());
                return;
            }
        }
    }

    if (source->hasUrls()) {
        bool handled_any = false;
        for (const QUrl& url : source->urls()) {
            if (!url.isLocalFile()) {
                continue;
            }
            const QString path = url.toLocalFile();
            if (path.isEmpty() || !QFileInfo(path).isFile()) {
                continue;
            }
            handled_any = true;
            emit filePasted(path);
        }
        if (handled_any && !source->hasText()) {
            return;
        }
    }

    QPlainTextEdit::insertFromMimeData(source);
}

QuickAskPopup::QuickAskPopup(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setAcceptDrops(true);
    setFixedWidth(kPopupWidth + kOuterMargin * 2);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(kOuterMargin + 14, kOuterMargin + 12, kOuterMargin + 14, kOuterMargin + 12);
    outer->setSpacing(8);

    // Top input row
    auto* top_row = new QHBoxLayout();
    top_row->setContentsMargins(0, 0, 0, 0);
    top_row->setSpacing(8);

    orb_slot_ = new QWidget(this);
    orb_slot_->setFixedSize(36, 36);
    orb_ = new TransformerOrbWidget(theme_, orb_slot_);
    orb_->setCustomRadius(11.0);
    orb_->setGeometry(0, 0, 36, 36);
    orb_->setTargetPosition(QPointF(18.0, 18.0), true);
    orb_->setState(OrbState::Resting);
    top_row->addWidget(orb_slot_, 0, Qt::AlignTop);

    input_ = new QuickAskInputEdit(this);
    input_->setPlaceholderText(QStringLiteral("Ask anything…"));
    input_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    input_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    input_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    input_->setFrameShape(QFrame::NoFrame);
    input_->setTabChangesFocus(true);
    input_->setFixedHeight(34);
    input_->installEventFilter(this);
    top_row->addWidget(input_, 1, Qt::AlignVCenter);

    attach_btn_ = new QPushButton(QStringLiteral("+"), this);
    attach_btn_->setCursor(Qt::PointingHandCursor);
    attach_btn_->setFixedSize(30, 30);
    attach_btn_->setToolTip(QStringLiteral("Attach image or file (or paste / drop)"));
    top_row->addWidget(attach_btn_, 0, Qt::AlignTop);

    capture_btn_ = new QPushButton(QStringLiteral("Screen"), this);
    capture_btn_->setCursor(Qt::PointingHandCursor);
    capture_btn_->setFixedHeight(30);
    capture_btn_->setToolTip(QStringLiteral("Attach current screen screenshot"));
    top_row->addWidget(capture_btn_, 0, Qt::AlignTop);

    pin_btn_ = new QPushButton(this);
    pin_btn_->setCheckable(true);
    pin_btn_->setCursor(Qt::PointingHandCursor);
    pin_btn_->setFixedSize(30, 30);
    pin_btn_->setIconSize(QSize(16, 16));
    top_row->addWidget(pin_btn_, 0, Qt::AlignTop);

    send_btn_ = new QPushButton(QStringLiteral("↑"), this);
    send_btn_->setCursor(Qt::PointingHandCursor);
    send_btn_->setFixedSize(32, 32);
    send_btn_->setToolTip(QStringLiteral("Send (Enter)"));
    top_row->addWidget(send_btn_, 0, Qt::AlignTop);

    outer->addLayout(top_row);

    // Horizontally scrollable attachment chip strip (images + files)
    chip_scroll_ = new QScrollArea(this);
    chip_scroll_->setFrameShape(QFrame::NoFrame);
    chip_scroll_->setWidgetResizable(true);
    chip_scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    chip_scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    chip_scroll_->setFixedHeight(34);
    chip_scroll_->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; border: none; }"));
    chip_scroll_->viewport()->setAutoFillBackground(false);

    chip_row_ = new QWidget(chip_scroll_);
    chip_row_->setAutoFillBackground(false);
    chip_row_->setStyleSheet(QStringLiteral("background: transparent;"));
    chip_layout_ = new QHBoxLayout(chip_row_);
    chip_layout_->setContentsMargins(44, 0, 0, 0);
    chip_layout_->setSpacing(6);
    chip_layout_->addStretch(1);
    chip_scroll_->setWidget(chip_row_);
    chip_scroll_->hide();
    outer->addWidget(chip_scroll_);

    // Single-line ephemeral status / error strip
    status_label_ = new QLabel(this);
    status_label_->setContentsMargins(44, 0, 0, 0);
    status_label_->setWordWrap(true);
    status_label_->hide();
    outer->addWidget(status_label_);

    // Inline outside-workspace permission bar (stays intact if popup is hidden)
    confirm_panel_ = new QFrame(this);
    confirm_panel_->setObjectName(QStringLiteral("quickAskConfirmPanel"));
    auto* confirm_layout = new QVBoxLayout(confirm_panel_);
    confirm_layout->setContentsMargins(12, 10, 12, 10);
    confirm_layout->setSpacing(6);

    confirm_title_label_ = new QLabel(confirm_panel_);
    confirm_title_label_->setWordWrap(true);
    confirm_layout->addWidget(confirm_title_label_);

    confirm_detail_label_ = new QLabel(confirm_panel_);
    confirm_detail_label_->setWordWrap(true);
    confirm_detail_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    confirm_layout->addWidget(confirm_detail_label_);

    auto* confirm_btns = new QHBoxLayout();
    confirm_btns->setContentsMargins(0, 2, 0, 0);
    confirm_btns->setSpacing(6);
    confirm_btns->addStretch(1);

    confirm_deny_btn_ = new QPushButton(QStringLiteral("Deny"), confirm_panel_);
    confirm_deny_btn_->setCursor(Qt::PointingHandCursor);
    confirm_deny_btn_->setFixedHeight(26);
    confirm_btns->addWidget(confirm_deny_btn_);

    confirm_allow_session_btn_ = new QPushButton(QStringLiteral("Allow session"), confirm_panel_);
    confirm_allow_session_btn_->setCursor(Qt::PointingHandCursor);
    confirm_allow_session_btn_->setFixedHeight(26);
    confirm_btns->addWidget(confirm_allow_session_btn_);

    confirm_allow_once_btn_ = new QPushButton(QStringLiteral("Allow once"), confirm_panel_);
    confirm_allow_once_btn_->setCursor(Qt::PointingHandCursor);
    confirm_allow_once_btn_->setFixedHeight(26);
    confirm_btns->addWidget(confirm_allow_once_btn_);

    confirm_layout->addLayout(confirm_btns);
    confirm_panel_->hide();
    outer->addWidget(confirm_panel_);

    auto resolve_confirm = [this](bool approved, ciel::OutsideWorkspaceScope scope) {
        if (pending_confirm_id_ == 0) {
            return;
        }
        const quint64 cid = pending_confirm_id_;
        clearPendingConfirm();
        emit outsideWorkspaceConfirmResolved(cid, approved, scope);
    };
    connect(confirm_deny_btn_, &QPushButton::clicked, this, [resolve_confirm]() {
        resolve_confirm(false, ciel::OutsideWorkspaceScope::Call);
    });
    connect(confirm_allow_once_btn_, &QPushButton::clicked, this, [resolve_confirm]() {
        resolve_confirm(true, ciel::OutsideWorkspaceScope::Call);
    });
    connect(confirm_allow_session_btn_, &QPushButton::clicked, this, [resolve_confirm]() {
        resolve_confirm(true, ciel::OutsideWorkspaceScope::Thread);
    });

    // Expandable one-time response drawer
    answer_panel_ = new QWidget(this);
    auto* ans_layout = new QVBoxLayout(answer_panel_);
    ans_layout->setContentsMargins(0, 2, 0, 0);
    ans_layout->setSpacing(8);

    answer_divider_ = new QFrame(answer_panel_);
    answer_divider_->setFrameShape(QFrame::HLine);
    answer_divider_->setFixedHeight(1);
    ans_layout->addWidget(answer_divider_);

    answer_view_ = new QTextBrowser(answer_panel_);
    answer_view_->setReadOnly(true);
    answer_view_->setOpenExternalLinks(true);
    answer_view_->setFrameShape(QFrame::NoFrame);
    answer_view_->setLineWrapMode(QTextEdit::WidgetWidth);
    answer_view_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    answer_view_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    answer_view_->setMinimumHeight(80);
    ans_layout->addWidget(answer_view_);

    auto* footer = new QHBoxLayout();
    footer->setContentsMargins(0, 0, 0, 0);
    footer->setSpacing(8);
    footer->addStretch(1);

    copy_btn_ = new QPushButton(QStringLiteral("Copy"), answer_panel_);
    copy_btn_->setCursor(Qt::PointingHandCursor);
    copy_btn_->setFixedHeight(28);
    footer->addWidget(copy_btn_);

    open_thread_btn_ = new QPushButton(QStringLiteral("Open in Thread"), answer_panel_);
    open_thread_btn_->setCursor(Qt::PointingHandCursor);
    open_thread_btn_->setFixedHeight(28);
    footer->addWidget(open_thread_btn_);

    close_btn_ = new QPushButton(QStringLiteral("Close"), answer_panel_);
    close_btn_->setCursor(Qt::PointingHandCursor);
    close_btn_->setFixedHeight(28);
    footer->addWidget(close_btn_);

    ans_layout->addLayout(footer);
    answer_panel_->hide();
    outer->addWidget(answer_panel_);

    connect(input_, &QPlainTextEdit::textChanged, this, [this]() {
        adjustInputHeight();
        updateSendButton();
    });
    connect(input_, &QuickAskInputEdit::imagePasted, this,
            [this](const QString& name, const QString& data_uri, const QPixmap& preview, int width, int height) {
        if (generating_) {
            return;
        }
        attached_images_.push_back(AttachedImage{name, data_uri, preview, width, height, false});
        if (status_label_->isVisible()) {
            setStatusText(QString());
        }
        rebuildAttachmentChips();
    });
    connect(input_, &QuickAskInputEdit::filePasted, this, [this](const QString& path) {
        if (generating_) {
            return;
        }
        const auto mod = ciel::Tui::classify_media_extension(path.toStdString());
        if (mod.has_value() && *mod == ciel::AttachmentModality::Image) {
            addLocalImageFile(path);
        } else {
            addLocalFile(path);
        }
        rebuildAttachmentChips();
    });
    connect(input_, &QuickAskInputEdit::attachmentRejected, this, &QuickAskPopup::setErrorText);

    connect(attach_btn_, &QPushButton::clicked, this, &QuickAskPopup::showAttachMenu);
    connect(pin_btn_, &QPushButton::toggled, this, [this](bool checked) {
        if (pinned_ == checked) {
            return;
        }
        pinned_ = checked;
        updatePinButton();
        emit pinnedChanged(pinned_);
    });
    connect(send_btn_, &QPushButton::clicked, this, &QuickAskPopup::handleSubmitOrCancel);
    connect(capture_btn_, &QPushButton::clicked, this, [this]() {
        if (!capture_supported_ || !image_supported_) {
            return;
        }
        suppress_focus_dismiss_ = true;
        hide();
        QTimer::singleShot(140, this, [this]() {
            emit captureScreenRequested();
        });
    });
    connect(copy_btn_, &QPushButton::clicked, this, &QuickAskPopup::handleCopyResponse);
    connect(open_thread_btn_, &QPushButton::clicked, this, &QuickAskPopup::handleOpenInThread);
    connect(close_btn_, &QPushButton::clicked, this, &QuickAskPopup::dismiss);

    render_timer_.setSingleShot(true);
    render_timer_.setInterval(32);
    connect(&render_timer_, &QTimer::timeout, this, [this]() {
        renderAnswerMarkdown();
    });

    if (theme_) {
        connect(theme_, &ThemeManager::themeChanged, this, &QuickAskPopup::applyTheme);
    }
    applyTheme();
    updateAttachButton();
    updateCaptureButton();
    updatePinButton();
    updateSendButton();
    syncHeightToContent();
}

bool QuickAskPopup::hasScreenshot() const noexcept {
    return std::any_of(attached_images_.begin(), attached_images_.end(),
                       [](const AttachedImage& img) { return img.isScreenshot; });
}

bool QuickAskPopup::hasAttachments() const noexcept {
    return !attached_images_.isEmpty() || !attached_files_.isEmpty();
}

void QuickAskPopup::setScreenCaptureSupported(bool supported) {
    capture_supported_ = supported;
    updateCaptureButton();
}

void QuickAskPopup::setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model_name) {
    model_name_ = model_name;
    // Only disable image attachments when we know for sure the active model rejects images.
    image_supported_ = !modalities.known || modalities.image;
    input_->setImageSupported(image_supported_);
    input_->setModelName(model_name_);
    updateCaptureButton();
    if (!image_supported_ && !attached_images_.isEmpty()) {
        attached_images_.clear();
        rebuildAttachmentChips();
        setErrorText(QStringLiteral("%1 does not support image inputs.")
                         .arg(model_name_.isEmpty() ? QStringLiteral("Active model") : model_name_));
    }
}

void QuickAskPopup::setAttachedScreenshot(const CapturedScreenImage& image) {
    suppress_focus_dismiss_ = false;
    AttachedImage entry;
    entry.name = QStringLiteral("Screen %1×%2").arg(image.width).arg(image.height);
    entry.dataUri = image.dataUri;
    entry.preview = image.preview;
    entry.width = image.width;
    entry.height = image.height;
    entry.isScreenshot = true;

    auto it = std::find_if(attached_images_.begin(), attached_images_.end(),
                           [](const AttachedImage& img) { return img.isScreenshot; });
    if (it != attached_images_.end()) {
        *it = std::move(entry);
    } else {
        attached_images_.prepend(std::move(entry));
    }

    rebuildAttachmentChips();
    reactivatePopup();
}

void QuickAskPopup::clearAttachedScreenshot() {
    auto it = std::remove_if(attached_images_.begin(), attached_images_.end(),
                             [](const AttachedImage& img) { return img.isScreenshot; });
    if (it != attached_images_.end()) {
        attached_images_.erase(it, attached_images_.end());
        rebuildAttachmentChips();
    }
}

void QuickAskPopup::clearAttachments() {
    attached_images_.clear();
    attached_files_.clear();
    rebuildAttachmentChips();
}

void QuickAskPopup::setStatusText(const QString& text) {
    if (text.trimmed().isEmpty()) {
        status_label_->hide();
    } else {
        const auto& p = theme_ ? theme_->palette() : ThemePalette{};
        status_label_->setStyleSheet(QStringLiteral("color: %1; font-size: 12px;").arg(p.textSecondary.name()));
        status_label_->setText(text);
        status_label_->show();
    }
    syncHeightToContent();
}

bool QuickAskPopup::showingHostActivity() const {
    return !generating_ && !has_unseen_result_ && pending_confirm_id_ == 0 &&
           latest_prose_.isEmpty() && last_prompt_.isEmpty() &&
           host_state_ != OrbState::Resting && !host_status_text_.isEmpty();
}

void QuickAskPopup::setHostActivity(OrbState state, const QString& label, const QString& detail) {
    if (state == OrbState::Resting || state == OrbState::Vanished) {
        host_state_ = OrbState::Resting;
        host_status_text_.clear();
    } else {
        host_state_ = state;
        const QString lbl = label.trimmed();
        const QString det = detail.trimmed();
        const bool generic_detail =
            det.isEmpty() ||
            det == lbl ||
            det.compare(QLatin1String("tool"), Qt::CaseInsensitive) == 0 ||
            det.compare(QLatin1String("python_shell"), Qt::CaseInsensitive) == 0;

        switch (state) {
        case OrbState::Prefill:
            host_status_text_ = generic_detail
                ? QStringLiteral("Reading…")
                : QStringLiteral("Reading: %1").arg(det);
            break;
        case OrbState::Reasoning:
            host_status_text_ = QStringLiteral("Reasoning…");
            break;
        case OrbState::ToolCalling:
            host_status_text_ = generic_detail
                ? QStringLiteral("Taking action…")
                : QStringLiteral("Taking action: %1").arg(det);
            break;
        case OrbState::Compacting:
            host_status_text_ = generic_detail
                ? QStringLiteral("Compacting context…")
                : QStringLiteral("Compacting context: %1").arg(det);
            break;
        case OrbState::Dreaming:
            host_status_text_ = generic_detail
                ? QStringLiteral("Dreaming…")
                : QStringLiteral("Dreaming: %1").arg(det);
            break;
        case OrbState::Streaming:
            host_status_text_ = QStringLiteral("Generating…");
            break;
        default:
            host_status_text_ = generic_detail ? lbl : QStringLiteral("%1: %2").arg(lbl, det);
            break;
        }
    }
    applyHostActivityIfIdle();
}

void QuickAskPopup::applyHostActivityIfIdle() {
    if (generating_ || has_unseen_result_ || pending_confirm_id_ != 0) {
        return;
    }
    if (orb_ && orb_->state() != host_state_) {
        orb_->setState(host_state_);
    }
    setStatusText(host_status_text_);
    const bool show_host_panel = showingHostActivity();
    if (answer_view_) {
        answer_view_->setVisible(!show_host_panel && !latest_prose_.isEmpty());
    }
    setAnswerVisible(show_host_panel || !latest_prose_.isEmpty());
    updateCloseButton();
    syncHeightToContent();
}

void QuickAskPopup::setErrorText(const QString& text) {
    suppress_focus_dismiss_ = false;
    if (!isVisible()) {
        syncHeightToContent();
        positionOnActiveScreen();
        show();
        raise();
        activateWindow();
        input_->setFocus(Qt::ShortcutFocusReason);
    }
    if (text.trimmed().isEmpty()) {
        status_label_->hide();
    } else {
        status_label_->setStyleSheet(QStringLiteral("color: #f87171; font-size: 12px;"));
        status_label_->setText(text);
        status_label_->show();
    }
    syncHeightToContent();
}

void QuickAskPopup::onQuickAskDelta(quint64 request_id, const QString& delta) {
    if (request_id != current_request_id_) {
        return;
    }
    if (orb_->state() != OrbState::Streaming) {
        orb_->setState(OrbState::Streaming);
    }
    if (status_label_->isVisible()) {
        setStatusText(QString());
    }
    if (needs_paragraph_break_) {
        needs_paragraph_break_ = false;
        if (!response_buffer_.isEmpty() && !response_buffer_.endsWith(QLatin1String("\n\n"))) {
            response_buffer_ += response_buffer_.endsWith(QLatin1Char('\n'))
                ? QStringLiteral("\n")
                : QStringLiteral("\n\n");
        }
    }
    orb_->onTokenChunk();
    const bool first_chunk = !answer_panel_->isVisible();
    response_buffer_ += delta;
    if (reset_prose_on_next_delta_) {
        if (!delta.trimmed().isEmpty()) {
            latest_prose_.clear();
            reset_prose_on_next_delta_ = false;
            QString trimmed_delta = delta;
            while (trimmed_delta.startsWith(QLatin1Char('\n')) ||
                   trimmed_delta.startsWith(QLatin1Char('\r'))) {
                trimmed_delta.remove(0, 1);
            }
            latest_prose_ += trimmed_delta;
        }
    } else {
        latest_prose_ += delta;
    }
    if (!isVisible()) {
        return;
    }
    if (first_chunk) {
        renderAnswerMarkdown();
        setAnswerVisible(true);
        syncHeightToContent();
    } else if (!render_timer_.isActive()) {
        render_timer_.start();
    }
}

void QuickAskPopup::onQuickAskStatus(quint64 request_id, const QString& status) {
    if (request_id != current_request_id_) {
        return;
    }
    if (status.startsWith(QLatin1String("Taking action")) ||
        status.startsWith(QLatin1String("Taking an action")) ||
        status.startsWith(QLatin1String("Running:"))) {
        if (!response_buffer_.isEmpty()) {
            needs_paragraph_break_ = true;
            reset_prose_on_next_delta_ = true;
        }
        orb_->setState(OrbState::ToolCalling);
    } else if (status.startsWith(QLatin1String("Reasoning")) ||
               status.startsWith(QLatin1String("Thinking")) ||
               status.startsWith(QLatin1String("Processing"))) {
        if (!response_buffer_.isEmpty()) {
            needs_paragraph_break_ = true;
            reset_prose_on_next_delta_ = true;
        }
        orb_->setState(OrbState::Reasoning);
    } else if (status.startsWith(QLatin1String("Reading")) ||
               status.startsWith(QLatin1String("Prefilling"))) {
        orb_->setState(OrbState::Prefill);
    }
    setStatusText(status);
}

void QuickAskPopup::onQuickAskReasoningPulse(quint64 request_id) {
    if (request_id != current_request_id_) {
        return;
    }
    if (orb_->state() != OrbState::Reasoning) {
        orb_->setState(OrbState::Reasoning);
    }
    orb_->onTokenChunk();
}

void QuickAskPopup::onQuickAskPrefillProgress(quint64 request_id, int processed, int total, int cache) {
    if (request_id != current_request_id_) {
        return;
    }
    if (orb_->state() != OrbState::Prefill) {
        orb_->setState(OrbState::Prefill);
    }
    orb_->onPrefillProgress(processed, total, cache);
}

void QuickAskPopup::onQuickAskTimings(quint64 request_id, double predicted_tps) {
    if (request_id != current_request_id_) {
        return;
    }
    orb_->setServerTps(predicted_tps);
}

void QuickAskPopup::onQuickAskFinished(quint64 request_id) {
    if (request_id != current_request_id_) {
        return;
    }
    clearPendingConfirm();
    render_timer_.stop();
    generating_ = false;
    has_unseen_result_ = !isVisible();
    orb_->setState(OrbState::Resting);
    setStatusText(QString());
    if (isVisible()) {
        if (!latest_prose_.isEmpty()) {
            renderAnswerMarkdown();
        }
        setAnswerVisible(!latest_prose_.isEmpty());
    }
    setInputEnabled(true);
    updateSendButton();
    updateCloseButton();
    if (isVisible()) {
        syncHeightToContent();
    }
}

void QuickAskPopup::onQuickAskFailed(quint64 request_id, const QString& error) {
    if (request_id != current_request_id_) {
        return;
    }
    clearPendingConfirm();
    render_timer_.stop();
    generating_ = false;
    has_unseen_result_ = !isVisible();
    orb_->setState(OrbState::Resting);
    setInputEnabled(true);
    updateSendButton();
    updateCloseButton();
    setErrorText(error);
}

void QuickAskPopup::onOutsideWorkspaceConfirmRequested(quint64 request_id,
                                                       quint64 confirm_id,
                                                       const QString& action,
                                                       const QString& path,
                                                       const QString& workspace) {
    if (request_id != current_request_id_) {
        emit outsideWorkspaceConfirmResolved(confirm_id, false, ciel::OutsideWorkspaceScope::Call);
        return;
    }
    pending_confirm_id_ = confirm_id;
    confirm_title_label_->setText(
        QStringLiteral("Permission required: %1").arg(action.isEmpty() ? QStringLiteral("outside workspace") : action));
    QString detail = path;
    if (!workspace.isEmpty()) {
        detail += QStringLiteral("\nOutside workspace: %1").arg(workspace);
    }
    confirm_detail_label_->setText(detail);
    confirm_panel_->show();
    orb_->setState(OrbState::ToolCalling);
    setStatusText(QStringLiteral("Waiting for approval…"));
    if (isVisible()) {
        syncHeightToContent();
    }
}

void QuickAskPopup::clearPendingConfirm() {
    pending_confirm_id_ = 0;
    if (confirm_panel_) {
        confirm_panel_->hide();
    }
    if (isVisible()) {
        syncHeightToContent();
    }
}

void QuickAskPopup::setPosition(const QString& position) {
    QString normalized = position.trimmed().toLower();
    if (normalized.isEmpty()) {
        normalized = QStringLiteral("center");
    }
    if (position_ == normalized) {
        return;
    }
    position_ = normalized;
    if (isVisible()) {
        syncHeightToContent();
        positionOnActiveScreen();
    }
}

void QuickAskPopup::setPinned(bool pinned) {
    if (pinned_ == pinned) {
        return;
    }
    pinned_ = pinned;
    if (pin_btn_) {
        const QSignalBlocker blocker(pin_btn_);
        pin_btn_->setChecked(pinned_);
    }
    updatePinButton();
}

void QuickAskPopup::present(bool auto_attach_screen) {
    suppress_focus_dismiss_ = false;
    if (!generating_ && !has_unseen_result_ && pending_confirm_id_ == 0) {
        resetConversation();
        setStatusText(QString());
        setInputEnabled(true);
        applyHostActivityIfIdle();
    } else if (!response_buffer_.isEmpty()) {
        setAnswerVisible(true);
        renderAnswerMarkdown();
    }
    if (pending_confirm_id_ != 0 && confirm_panel_) {
        confirm_panel_->show();
    }
    has_unseen_result_ = false;
    updateCloseButton();
    syncHeightToContent();
    positionOnActiveScreen();
    if (auto_attach_screen && capture_supported_ && image_supported_ && !hasScreenshot()) {
        suppress_focus_dismiss_ = true;
        hide();
        QTimer::singleShot(100, this, [this]() {
            emit captureScreenRequested();
        });
        return;
    }
    show();
    raise();
    activateWindow();
    if (input_->isEnabled()) {
        input_->setFocus(Qt::ShortcutFocusReason);
    } else if (send_btn_->isEnabled()) {
        send_btn_->setFocus(Qt::ShortcutFocusReason);
    }
    syncHeightToContent();
    QTimer::singleShot(0, this, [this]() {
        if (isVisible()) {
            syncHeightToContent();
        }
    });
}

void QuickAskPopup::dismiss() {
    suppress_focus_dismiss_ = false;
    render_timer_.stop();
    if (generating_) {
        // Keep the agent running silently in the background; tray icon shows live state.
        hide();
        return;
    }
    has_unseen_result_ = false;
    resetConversation();
    hide();
}

void QuickAskPopup::clearIfIdle() {
    if (generating_) {
        return;
    }
    has_unseen_result_ = false;
    render_timer_.stop();
    resetConversation();
    updateCloseButton();
}

void QuickAskPopup::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF card = QRectF(rect()).adjusted(kOuterMargin, kOuterMargin, -kOuterMargin, -kOuterMargin);
    const bool dark = theme_ ? theme_->isDark() : true;

    // Soft layered drop shadow for floating KRunner feel
    for (int i = 4; i >= 1; --i) {
        const qreal spread = i * 2.5;
        QPainterPath shadow_path;
        shadow_path.addRoundedRect(card.adjusted(-spread * 0.45, -spread * 0.25 + 2.0, spread * 0.45, spread * 0.75 + 2.0),
                                   kCornerRadius + spread * 0.35, kCornerRadius + spread * 0.35);
        p.fillPath(shadow_path, QColor(0, 0, 0, dark ? (18 - i * 3) : (14 - i * 2)));
    }

    QPainterPath path;
    path.addRoundedRect(card, kCornerRadius, kCornerRadius);

    const QColor bg = dark ? QColor(24, 24, 29, 218) : QColor(248, 248, 252, 226);
    p.fillPath(path, bg);

    // Subtle specular top rim
    const QColor border = dark ? QColor(255, 255, 255, 34) : QColor(0, 0, 0, 26);
    p.setPen(QPen(border, 1.0));
    p.drawPath(path);
}

bool QuickAskPopup::eventFilter(QObject* watched, QEvent* event) {
    if (watched == input_ && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Escape) {
            dismiss();
            return true;
        }
        if ((ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter)
            && !(ke->modifiers() & Qt::ShiftModifier)) {
            handleSubmitOrCancel();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void QuickAskPopup::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::ActivationChange && !isActiveWindow()) {
        if (!pinned_ && !suppress_focus_dismiss_ && !generating_ && isVisible()) {
            resetConversation();
            hide();
        }
    }
}

void QuickAskPopup::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        dismiss();
        return;
    }
    QWidget::keyPressEvent(event);
}

void QuickAskPopup::dragEnterEvent(QDragEnterEvent* event) {
    if (!generating_ && event->mimeData() && event->mimeData()->hasUrls()) {
        for (const QUrl& url : event->mimeData()->urls()) {
            if (url.isLocalFile() && QFileInfo(url.toLocalFile()).isFile()) {
                event->acceptProposedAction();
                return;
            }
        }
    }
    event->ignore();
}

void QuickAskPopup::dropEvent(QDropEvent* event) {
    if (generating_ || !event->mimeData() || !event->mimeData()->hasUrls()) {
        event->ignore();
        return;
    }
    bool added_any = false;
    for (const QUrl& url : event->mimeData()->urls()) {
        if (!url.isLocalFile()) {
            continue;
        }
        const QString path = url.toLocalFile();
        if (path.isEmpty() || !QFileInfo(path).isFile()) {
            continue;
        }
        const auto mod = ciel::Tui::classify_media_extension(path.toStdString());
        if (mod.has_value() && *mod == ciel::AttachmentModality::Image) {
            addLocalImageFile(path);
        } else {
            addLocalFile(path);
        }
        added_any = true;
    }
    if (added_any) {
        rebuildAttachmentChips();
        reactivatePopup();
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void QuickAskPopup::applyTheme() {
    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    const QString text_col = pal.textPrimary.name();
    const QString muted_col = pal.textSecondary.name();
    const QString subtle_bg = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,20)")
        : QStringLiteral("rgba(0,0,0,14)");
    const QString subtle_hover = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,34)")
        : QStringLiteral("rgba(0,0,0,26)");
    const QString border_col = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,28)")
        : QStringLiteral("rgba(0,0,0,22)");

    input_->setStyleSheet(QStringLiteral(
        "QPlainTextEdit { background: transparent; color: %1; font-size: 15px; border: none; padding-top: 5px; }"
        "QPlainTextEdit:disabled { color: %2; }")
        .arg(text_col, muted_col));

    const QString pill_style = QStringLiteral(
        "QPushButton { background: %1; color: %2; border: 1px solid %3; border-radius: 9px; padding: 0 10px; font-size: 12px; }"
        "QPushButton:hover { background: %4; }"
        "QPushButton:disabled { color: %5; opacity: 0.55; }")
        .arg(subtle_bg, text_col, border_col, subtle_hover, muted_col);

    attach_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: %2; border: 1px solid %3; border-radius: 9px; font-size: 15px; font-weight: 500; }"
        "QPushButton:hover { background: %4; }"
        "QPushButton:disabled { color: %5; opacity: 0.55; }")
        .arg(subtle_bg, text_col, border_col, subtle_hover, muted_col));

    capture_btn_->setStyleSheet(pill_style);
    copy_btn_->setStyleSheet(pill_style);
    close_btn_->setStyleSheet(pill_style);

    open_thread_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 9px; padding: 0 12px; font-size: 12px; font-weight: 600; }"
        "QPushButton:hover { background: %3; }")
        .arg(pal.accent.name(), pal.accentText.name(), pal.accentHover.name()));

    answer_divider_->setStyleSheet(QStringLiteral("background: %1; border: none;").arg(border_col));
    answer_view_->setStyleSheet(QStringLiteral(
        "QTextBrowser { background: transparent; color: %1; font-size: 13px; border: none; }")
        .arg(text_col));

    const QString warn_bg = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(245,158,11,34)")
        : QStringLiteral("rgba(245,158,11,28)");
    const QString warn_border = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(245,158,11,110)")
        : QStringLiteral("rgba(217,119,6,110)");
    confirm_panel_->setStyleSheet(QStringLiteral(
        "QFrame#quickAskConfirmPanel { background: %1; border: 1px solid %2; border-radius: 10px; }")
        .arg(warn_bg, warn_border));
    confirm_title_label_->setStyleSheet(QStringLiteral(
        "color: %1; font-size: 12px; font-weight: 600; background: transparent; border: none;")
        .arg(text_col));
    confirm_detail_label_->setStyleSheet(QStringLiteral(
        "color: %1; font-size: 11px; background: transparent; border: none;")
        .arg(muted_col));
    confirm_deny_btn_->setStyleSheet(pill_style);
    confirm_allow_session_btn_->setStyleSheet(pill_style);
    confirm_allow_once_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 9px; padding: 0 12px; font-size: 12px; font-weight: 600; }"
        "QPushButton:hover { background: %3; }")
        .arg(pal.accent.name(), pal.accentText.name(), pal.accentHover.name()));
    if (!response_buffer_.isEmpty()) {
        renderAnswerMarkdown();
    }

    rebuildAttachmentChips();
    updatePinButton();
    updateSendButton();
    update();
}

void QuickAskPopup::adjustInputHeight() {
    const int line_h = input_->fontMetrics().lineSpacing();
    const int lines = std::clamp(static_cast<int>(input_->document()->lineCount()), 1, 4);
    const int target_h = std::max(34, lines * line_h + 14);
    if (input_->height() != target_h) {
        input_->setFixedHeight(target_h);
        input_->setVerticalScrollBarPolicy(input_->document()->lineCount() > 4
            ? Qt::ScrollBarAsNeeded
            : Qt::ScrollBarAlwaysOff);
        syncHeightToContent();
    }
}

void QuickAskPopup::showAttachMenu() {
    if (generating_) {
        return;
    }
    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background-color: %1; color: %2; border: 1px solid %3; border-radius: 10px; padding: 4px; }"
        "QMenu::item { padding: 6px 14px; border-radius: 6px; font-size: 12.5px; }"
        "QMenu::item:selected { background-color: %4; }"
        "QMenu::item:disabled { color: %5; }")
        .arg(pal.elevatedBg.name(), pal.textPrimary.name(), pal.border.name(), pal.hoverBg.name(), pal.textMuted.name()));

    QString img_label = QStringLiteral("Attach Image…");
    if (!image_supported_) {
        img_label = QStringLiteral("Attach Image… (not supported)");
    }
    QAction* img_act = menu.addAction(img_label);
    img_act->setEnabled(image_supported_);
    if (!image_supported_) {
        img_act->setToolTip(QStringLiteral("%1 does not support image inputs.")
            .arg(model_name_.isEmpty() ? QStringLiteral("Active model") : model_name_));
    }
    QAction* file_act = menu.addAction(QStringLiteral("Attach File…"));

    suppress_focus_dismiss_ = true;
    const QPoint pos = attach_btn_->mapToGlobal(QPoint(0, attach_btn_->height() + 6));
    QAction* chosen = menu.exec(pos);
    if (chosen == img_act) {
        attachImagesFromDialog();
    } else if (chosen == file_act) {
        attachFilesFromDialog();
    }
    suppress_focus_dismiss_ = false;
    reactivatePopup();
}

void QuickAskPopup::attachImagesFromDialog() {
    if (!image_supported_) {
        setErrorText(QStringLiteral("%1 does not support image inputs.")
            .arg(model_name_.isEmpty() ? QStringLiteral("Active model") : model_name_));
        return;
    }
    suppress_focus_dismiss_ = true;
    const QStringList paths = QFileDialog::getOpenFileNames(
        this,
        QStringLiteral("Attach Images"),
        QString(),
        QStringLiteral("Images (*.png *.jpg *.jpeg *.webp *.gif)"));
    suppress_focus_dismiss_ = false;
    for (const QString& path : paths) {
        addLocalImageFile(path);
    }
    rebuildAttachmentChips();
}

void QuickAskPopup::attachFilesFromDialog() {
    suppress_focus_dismiss_ = true;
    const QStringList paths = QFileDialog::getOpenFileNames(
        this,
        QStringLiteral("Attach Files"),
        QString());
    suppress_focus_dismiss_ = false;
    for (const QString& path : paths) {
        const auto mod = ciel::Tui::classify_media_extension(path.toStdString());
        if (mod.has_value() && *mod == ciel::AttachmentModality::Image) {
            addLocalImageFile(path);
        } else {
            addLocalFile(path);
        }
    }
    rebuildAttachmentChips();
}

void QuickAskPopup::addLocalImageFile(const QString& path) {
    if (!image_supported_) {
        setErrorText(QStringLiteral("%1 does not support image inputs.")
            .arg(model_name_.isEmpty() ? QStringLiteral("Active model") : model_name_));
        return;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        setErrorText(QStringLiteral("Could not read image: %1").arg(QFileInfo(path).fileName()));
        return;
    }
    if (f.size() > kMaxImageBytes) {
        setErrorText(QStringLiteral("%1 exceeds 10 MB attachment limit.").arg(QFileInfo(path).fileName()));
        return;
    }
    const QByteArray raw = f.readAll();
    ciel::AttachmentModality detected = ciel::AttachmentModality::Image;
    const std::string mime = ciel::Tui::infer_media_mime(
        std::string(raw.constData(), static_cast<size_t>(raw.size())),
        path.toStdString(),
        &detected);
    if (mime.empty() || detected != ciel::AttachmentModality::Image) {
        setErrorText(QStringLiteral("Unsupported image format: %1").arg(QFileInfo(path).fileName()));
        return;
    }
    QImage img;
    img.loadFromData(raw);
    const QString uri = QStringLiteral("data:%1;base64,%2")
        .arg(QString::fromStdString(mime), QString::fromLatin1(raw.toBase64()));
    AttachedImage entry;
    entry.name = QFileInfo(path).fileName();
    entry.dataUri = uri;
    entry.preview = makePreviewThumb(img);
    entry.width = img.width();
    entry.height = img.height();
    entry.isScreenshot = false;
    attached_images_.push_back(std::move(entry));
    if (status_label_->isVisible()) {
        setStatusText(QString());
    }
}

void QuickAskPopup::addLocalFile(const QString& path) {
    const QString clean = QDir::cleanPath(path);
    if (clean.isEmpty() || !QFileInfo(clean).isFile()) {
        return;
    }
    if (!attached_files_.contains(clean)) {
        attached_files_.push_back(clean);
    }
    if (status_label_->isVisible()) {
        setStatusText(QString());
    }
}

void QuickAskPopup::rebuildAttachmentChips() {
    while (chip_layout_->count() > 1) {
        QLayoutItem* item = chip_layout_->takeAt(0);
        if (item->widget()) {
            item->widget()->deleteLater();
        }
        delete item;
    }

    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    const QString chip_bg = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,18)")
        : QStringLiteral("rgba(0,0,0,12)");
    const QString chip_border = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,26)")
        : QStringLiteral("rgba(0,0,0,20)");
    const QString text_col = pal.textSecondary.name();
    const QString rm_col = pal.textMuted.name();
    const QString rm_hover = pal.textPrimary.name();

    auto makeChip = [&](const QPixmap& thumb,
                        const QString& label,
                        const QString& tooltip,
                        std::function<void()> on_remove) {
        auto* chip = new QFrame(chip_row_);
        chip->setToolTip(tooltip);
        chip->setStyleSheet(QStringLiteral(
            "QFrame { background-color: %1; border: 1px solid %2; border-radius: 8px; }")
            .arg(chip_bg, chip_border));
        auto* h = new QHBoxLayout(chip);
        h->setContentsMargins(thumb.isNull() ? 8 : 4, 3, 5, 3);
        h->setSpacing(5);

        if (!thumb.isNull()) {
            auto* thumb_lbl = new QLabel(chip);
            thumb_lbl->setFixedSize(kChipThumbW, kChipThumbH);
            thumb_lbl->setScaledContents(true);
            thumb_lbl->setPixmap(thumb);
            thumb_lbl->setStyleSheet(QStringLiteral("border: none; border-radius: 4px; background: transparent;"));
            h->addWidget(thumb_lbl, 0, Qt::AlignVCenter);
        }

        auto* txt = new QLabel(label, chip);
        txt->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-size: 11.5px; color: %1;").arg(text_col));
        h->addWidget(txt, 0, Qt::AlignVCenter);

        auto* rm = new QPushButton(QStringLiteral("×"), chip);
        rm->setCursor(Qt::PointingHandCursor);
        rm->setFixedSize(16, 16);
        rm->setToolTip(QStringLiteral("Remove"));
        rm->setStyleSheet(QStringLiteral(
            "QPushButton { background: transparent; border: none; font-size: 13px; color: %1; }"
            "QPushButton:hover { color: %2; }")
            .arg(rm_col, rm_hover));
        connect(rm, &QPushButton::clicked, this, std::move(on_remove));
        h->addWidget(rm, 0, Qt::AlignVCenter);
        return chip;
    };

    for (qsizetype i = 0; i < attached_images_.size(); ++i) {
        const auto& img = attached_images_[i];
        const QString tip = (img.width > 0 && img.height > 0)
            ? QStringLiteral("%1 (%2×%3)").arg(img.name).arg(img.width).arg(img.height)
            : img.name;
        const QString label = img.preview.isNull() ? QStringLiteral("🖼 %1").arg(img.name) : img.name;
        auto* chip = makeChip(img.preview, label, tip, [this, i]() {
            if (i < attached_images_.size()) {
                attached_images_.removeAt(i);
                rebuildAttachmentChips();
            }
        });
        chip_layout_->insertWidget(chip_layout_->count() - 1, chip);
    }

    for (qsizetype i = 0; i < attached_files_.size(); ++i) {
        const QString path = attached_files_[i];
        auto* chip = makeChip(QPixmap(),
                              QStringLiteral("📄 %1").arg(QFileInfo(path).fileName()),
                              path,
                              [this, i]() {
            if (i < attached_files_.size()) {
                attached_files_.removeAt(i);
                rebuildAttachmentChips();
            }
        });
        chip_layout_->insertWidget(chip_layout_->count() - 1, chip);
    }

    const bool any = hasAttachments();
    chip_scroll_->setVisible(any);
    updateSendButton();
    syncHeightToContent();
}

void QuickAskPopup::handleSubmitOrCancel() {
    if (generating_) {
        render_timer_.stop();
        clearPendingConfirm();
        emit cancelRequested(current_request_id_);
        generating_ = false;
        has_unseen_result_ = false;
        orb_->setState(OrbState::Resting);
        setStatusText(QStringLiteral("Cancelled."));
        setInputEnabled(true);
        updateSendButton();
        updateCloseButton();
        return;
    }

    const QString prompt = input_->toPlainText().trimmed();
    if (prompt.isEmpty() && !hasAttachments()) {
        return;
    }

    QStringList image_uris;
    image_uris.reserve(attached_images_.size());
    for (const auto& img : attached_images_) {
        if (!img.dataUri.isEmpty()) {
            image_uris.push_back(img.dataUri);
        }
    }
    const QStringList files = attached_files_;

    QString effective_prompt = prompt;
    if (effective_prompt.isEmpty()) {
        if (!image_uris.isEmpty() && !files.isEmpty()) {
            effective_prompt = QStringLiteral("Analyze the attached image(s) and file(s).");
        } else if (!files.isEmpty()) {
            effective_prompt = QStringLiteral("Analyze the attached file(s).");
        } else if (image_uris.size() == 1 && attached_images_.first().isScreenshot) {
            effective_prompt = QStringLiteral("Describe what is on this screen.");
        } else {
            effective_prompt = QStringLiteral("Describe the attached image(s).");
        }
    }

    render_timer_.stop();
    current_request_id_ = next_request_id_++;
    last_prompt_ = effective_prompt;
    last_image_data_uris_ = image_uris;
    last_attached_files_ = files;
    clearAnswerViews();
    setStatusText(QStringLiteral("Thinking…"));

    generating_ = true;
    has_unseen_result_ = false;
    orb_->setState(OrbState::Prefill);
    updateSendButton();
    updateCloseButton();
    setInputEnabled(false);

    input_->clear();
    clearAttachments();
    emit submitRequested(current_request_id_, last_prompt_, last_image_data_uris_, last_attached_files_);
}

void QuickAskPopup::handleCopyResponse() {
    if (!latest_prose_.isEmpty()) {
        QApplication::clipboard()->setText(latest_prose_);
        setStatusText(QStringLiteral("Copied to clipboard."));
    }
}

void QuickAskPopup::handleOpenInThread() {
    if (showingHostActivity()) {
        emit openHostThreadRequested();
        dismiss();
        return;
    }
    const QString prompt = last_prompt_;
    const QStringList imgs = last_image_data_uris_;
    const QStringList files = last_attached_files_;
    const QString resp = response_buffer_;
    has_unseen_result_ = false;
    emit openInThreadRequested(prompt, imgs, files, resp);
    dismiss();
}

void QuickAskPopup::updateCloseButton() {
    if (!close_btn_) {
        return;
    }
    if (generating_) {
        close_btn_->setText(QStringLiteral("Hide"));
        close_btn_->setToolTip(QStringLiteral("Hide popup and keep running in background (Esc) · Use ■ to stop"));
    } else if (showingHostActivity()) {
        close_btn_->setText(QStringLiteral("Hide"));
        close_btn_->setToolTip(QStringLiteral("Hide popup (Esc)"));
    } else {
        close_btn_->setText(QStringLiteral("Close"));
        close_btn_->setToolTip(QStringLiteral("Close popup (Esc)"));
    }
}

void QuickAskPopup::updateSendButton() {
    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    if (generating_) {
        send_btn_->setText(QStringLiteral("■"));
        send_btn_->setToolTip(QStringLiteral("Stop"));
        send_btn_->setEnabled(true);
        send_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: none; border-radius: 16px; font-size: 11px; }"
            "QPushButton:hover { background: %3; }")
            .arg(pal.accent.name(), pal.accentText.name(), pal.accentHover.name()));
    } else {
        const bool has_content = !input_->toPlainText().trimmed().isEmpty() || hasAttachments();
        send_btn_->setText(QStringLiteral("↑"));
        send_btn_->setToolTip(QStringLiteral("Send (Enter)"));
        send_btn_->setEnabled(has_content);
        send_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: none; border-radius: 16px; font-size: 15px; font-weight: 700; }"
            "QPushButton:hover { background: %3; }"
            "QPushButton:disabled { background: %4; color: %5; }")
            .arg(pal.accent.name(),
                 pal.accentText.name(),
                 pal.accentHover.name(),
                 pal.mode == ThemeMode::Dark ? QStringLiteral("rgba(255,255,255,26)") : QStringLiteral("rgba(0,0,0,22)"),
                 pal.textMuted.name()));
    }
}

void QuickAskPopup::updateCaptureButton() {
    if (generating_) {
        capture_btn_->setEnabled(false);
        capture_btn_->setToolTip(QStringLiteral("Waiting for current response to finish."));
    } else if (!capture_supported_) {
        capture_btn_->setEnabled(false);
        capture_btn_->setToolTip(QStringLiteral("Screen capture is not supported or not implemented on this OS."));
    } else if (!image_supported_) {
        capture_btn_->setEnabled(false);
        capture_btn_->setToolTip(QStringLiteral("Active model does not support image inputs."));
    } else {
        capture_btn_->setEnabled(true);
        capture_btn_->setToolTip(QStringLiteral("Attach current screen screenshot"));
    }
}

void QuickAskPopup::updateAttachButton() {
    attach_btn_->setEnabled(!generating_);
    attach_btn_->setToolTip(generating_
        ? QStringLiteral("Waiting for current response to finish.")
        : QStringLiteral("Attach image or file (or paste / drop)"));
}

void QuickAskPopup::updatePinButton() {
    if (!pin_btn_) {
        return;
    }
    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    const QString subtle_bg = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,20)")
        : QStringLiteral("rgba(0,0,0,14)");
    const QString subtle_hover = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,34)")
        : QStringLiteral("rgba(0,0,0,26)");
    const QString border_col = pal.mode == ThemeMode::Dark
        ? QStringLiteral("rgba(255,255,255,28)")
        : QStringLiteral("rgba(0,0,0,22)");

    const QColor acc = pal.accent;
    const QString pinned_bg = QStringLiteral("rgba(%1,%2,%3,52)")
        .arg(acc.red()).arg(acc.green()).arg(acc.blue());
    const QString pinned_hover = QStringLiteral("rgba(%1,%2,%3,76)")
        .arg(acc.red()).arg(acc.green()).arg(acc.blue());
    const QString pinned_border = QStringLiteral("rgba(%1,%2,%3,170)")
        .arg(acc.red()).arg(acc.green()).arg(acc.blue());

    pin_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; border: 1px solid %2; border-radius: 9px; padding: 0; }"
        "QPushButton:hover { background: %3; }"
        "QPushButton:checked { background: %4; border: 1px solid %5; }"
        "QPushButton:checked:hover { background: %6; }")
        .arg(subtle_bg, border_col, subtle_hover, pinned_bg, pinned_border, pinned_hover));

    pin_btn_->setIcon(makePinIcon(pinned_, pinned_ ? acc : pal.textSecondary));
    pin_btn_->setToolTip(pinned_
        ? QStringLiteral("Pinned on top — click to unpin (closing when clicking other apps)")
        : QStringLiteral("Pin on top (keep open when clicking other apps)"));
}

void QuickAskPopup::setInputEnabled(bool enabled) {
    input_->setEnabled(enabled);
    input_->setPlaceholderText(enabled
        ? QStringLiteral("Ask anything…")
        : QStringLiteral("Waiting for response…"));
    if (enabled) {
        if (isVisible()) {
            input_->setFocus(Qt::OtherFocusReason);
        }
    } else if (send_btn_->isEnabled()) {
        send_btn_->setFocus(Qt::OtherFocusReason);
    }
    updateAttachButton();
    updateCaptureButton();
}

void QuickAskPopup::clearAnswerViews() {
    render_timer_.stop();
    response_buffer_.clear();
    latest_prose_.clear();
    needs_paragraph_break_ = false;
    reset_prose_on_next_delta_ = false;
    if (answer_view_) {
        answer_view_->clear();
        answer_view_->document()->clear();
        answer_view_->setFixedHeight(60);
        if (answer_view_->viewport()) {
            answer_view_->viewport()->update();
        }
    }
    setAnswerVisible(false);
    syncHeightToContent();
    update();
}

void QuickAskPopup::resetConversation() {
    last_prompt_.clear();
    last_image_data_uris_.clear();
    last_attached_files_.clear();
    clearAnswerViews();
    emit sessionResetRequested();
}

void QuickAskPopup::renderAnswerMarkdown() {
    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    QScrollBar* sb = answer_view_->verticalScrollBar();
    const bool at_bottom = !sb || (sb->value() >= sb->maximum() - 12);
    const int prev_scroll = sb ? sb->value() : 0;

    answer_view_->setHtml(MarkdownRenderer::toRichTextHtml(latest_prose_, pal));

    syncHeightToContent();

    if (sb) {
        sb->setValue(at_bottom ? sb->maximum() : std::min(prev_scroll, sb->maximum()));
    }
}

bool QuickAskPopup::applyLayerShellPosition() {
#ifdef CIEL_HAVE_LAYER_SHELL_QT
    if (!isWaylandPlatform()) {
        return false;
    }
    // Ensure the underlying QWindow exists before registering it with LayerShellQt
    // (must happen prior to mapping/showing the surface).
    (void)winId();
    QWindow* win = windowHandle();
    if (!win) {
        return false;
    }
    LayerShellQt::Window* lsw = LayerShellQt::Window::get(win);
    if (!lsw) {
        return false;
    }

    if (!layer_shell_initialized_) {
        layer_shell_initialized_ = true;
        lsw->setScope(QStringLiteral("ciel-quick-ask"));
        lsw->setLayer(LayerShellQt::Window::LayerOverlay);
        lsw->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityOnDemand);
        lsw->setExclusiveZone(0);
        lsw->setActivateOnShow(true);
        lsw->setCloseOnDismissed(false);
#ifdef CIEL_LAYER_SHELL_QT_HAS_ACTIVE_SCREEN
        lsw->setWantsToBeOnActiveScreen(true);
#else
        lsw->setScreenConfiguration(LayerShellQt::Window::ScreenFromCompositor);
#endif
    }

    LayerShellQt::Window::Anchors anchors = LayerShellQt::Window::AnchorNone;
    QMargins margins;
    if (position_ == QLatin1String("top-center")) {
        anchors.setFlag(LayerShellQt::Window::AnchorTop);
        margins.setTop(kEdgeMargin);
    } else if (position_ == QLatin1String("top-left")) {
        anchors.setFlag(LayerShellQt::Window::AnchorTop);
        anchors.setFlag(LayerShellQt::Window::AnchorLeft);
        margins.setTop(kEdgeMargin);
        margins.setLeft(kEdgeMargin);
    } else if (position_ == QLatin1String("top-right")) {
        anchors.setFlag(LayerShellQt::Window::AnchorTop);
        anchors.setFlag(LayerShellQt::Window::AnchorRight);
        margins.setTop(kEdgeMargin);
        margins.setRight(kEdgeMargin);
    } else if (position_ == QLatin1String("bottom-center")) {
        anchors.setFlag(LayerShellQt::Window::AnchorBottom);
        margins.setBottom(kEdgeMargin);
    } else if (position_ == QLatin1String("bottom-left")) {
        anchors.setFlag(LayerShellQt::Window::AnchorBottom);
        anchors.setFlag(LayerShellQt::Window::AnchorLeft);
        margins.setBottom(kEdgeMargin);
        margins.setLeft(kEdgeMargin);
    } else if (position_ == QLatin1String("bottom-right")) {
        anchors.setFlag(LayerShellQt::Window::AnchorBottom);
        anchors.setFlag(LayerShellQt::Window::AnchorRight);
        margins.setBottom(kEdgeMargin);
        margins.setRight(kEdgeMargin);
    }

    lsw->setAnchors(anchors);
    lsw->setMargins(margins);
    lsw->setDesiredSize(size());
    return true;
#else
    return false;
#endif
}

void QuickAskPopup::positionOnActiveScreen() {
    if (applyLayerShellPosition()) {
        return;
    }

    QScreen* screen = QApplication::screenAt(QCursor::pos());
    if (!screen) {
        screen = QApplication::primaryScreen();
    }
    if (!screen) {
        return;
    }
    const QRect avail = screen->availableGeometry();
    const int right_edge = avail.right() + 1;   // exclusive right edge (avail.x() + avail.width())
    const int bottom_edge = avail.bottom() + 1; // exclusive bottom edge (avail.y() + avail.height())
    const int w = width();
    const int h = height();

    int x;
    int y;
    if (position_ == QLatin1String("top-center")) {
        x = avail.x() + (avail.width() - w) / 2;
        y = avail.y() + kEdgeMargin;
    } else if (position_ == QLatin1String("top-left")) {
        x = avail.x() + kEdgeMargin;
        y = avail.y() + kEdgeMargin;
    } else if (position_ == QLatin1String("top-right")) {
        x = right_edge - w - kEdgeMargin;
        y = avail.y() + kEdgeMargin;
    } else if (position_ == QLatin1String("bottom-center")) {
        x = avail.x() + (avail.width() - w) / 2;
        y = bottom_edge - h - kEdgeMargin;
    } else if (position_ == QLatin1String("bottom-left")) {
        x = avail.x() + kEdgeMargin;
        y = bottom_edge - h - kEdgeMargin;
    } else if (position_ == QLatin1String("bottom-right")) {
        x = right_edge - w - kEdgeMargin;
        y = bottom_edge - h - kEdgeMargin;
    } else { // "center" (default) or anything unrecognized
        x = avail.x() + (avail.width() - w) / 2;
        y = avail.y() + (avail.height() - h) / 2;
    }

    const int min_x = avail.x();
    const int max_x = std::max(min_x, right_edge - w);
    const int min_y = avail.y();
    const int max_y = std::max(min_y, bottom_edge - h);
    x = std::clamp(x, min_x, max_x);
    y = std::clamp(y, min_y, max_y);
    move(x, y);
}

void QuickAskPopup::reactivatePopup() {
    if (!isVisible()) {
        syncHeightToContent();
        positionOnActiveScreen();
        show();
    }
    raise();
    activateWindow();
    if (input_->isEnabled()) {
        input_->setFocus(Qt::ShortcutFocusReason);
    }
    syncHeightToContent();
}

void QuickAskPopup::setAnswerVisible(bool visible) {
    answer_panel_->setVisible(visible);
    if (answer_view_ && visible && !showingHostActivity()) {
        answer_view_->show();
    }
    open_thread_btn_->setEnabled(!last_prompt_.isEmpty() || showingHostActivity());
    copy_btn_->setEnabled(!latest_prose_.isEmpty());
}

void QuickAskPopup::syncHeightToContent() {
    QScreen* screen = QApplication::screenAt(isVisible() ? geometry().center() : QCursor::pos());
    if (!screen) {
        screen = QApplication::primaryScreen();
    }
    const QRect avail = screen ? screen->availableGeometry() : QRect(0, 0, 1280, 720);
    const int max_popup_h = std::max(320, static_cast<int>(std::floor(avail.height() * 0.80)));

    if (answer_panel_->layout()) {
        answer_panel_->layout()->invalidate();
        answer_panel_->layout()->activate();
    }
    layout()->invalidate();
    layout()->activate();
    if (answer_panel_->isVisibleTo(this)) {
        const int prev_view_h = (answer_view_->minimumHeight() == answer_view_->maximumHeight())
            ? answer_view_->minimumHeight()
            : answer_view_->height();
        const int current_h = layout()->sizeHint().height();
        const int chrome_h = std::max(0, current_h - prev_view_h);
        const int max_view_h = std::max(80, max_popup_h - chrome_h);

        int content_w = answer_view_->viewport()->width();
        if (content_w < 120) {
            content_w = std::max(120, kPopupWidth - 28);
        }
        answer_view_->document()->setTextWidth(content_w);
        int doc_h = static_cast<int>(std::ceil(answer_view_->document()->size().height()));
        if (doc_h + 10 > max_view_h) {
            const int sb_w = answer_view_->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, answer_view_);
            const int narrow_w = std::max(120, content_w - sb_w);
            if (narrow_w != content_w) {
                answer_view_->document()->setTextWidth(narrow_w);
                doc_h = static_cast<int>(std::ceil(answer_view_->document()->size().height()));
            }
        }
        const int view_h = std::clamp(doc_h + 10, 60, max_view_h);
        if (answer_view_->minimumHeight() != view_h || answer_view_->maximumHeight() != view_h) {
            answer_view_->setFixedHeight(view_h);
            answer_view_->updateGeometry();
        }
        if (answer_panel_->layout()) {
            answer_panel_->layout()->invalidate();
            answer_panel_->layout()->activate();
        }
    }
    layout()->invalidate();
    layout()->activate();
    const int desired_h = std::clamp(layout()->sizeHint().height(), 84, max_popup_h);
    setFixedHeight(desired_h);

#ifdef CIEL_HAVE_LAYER_SHELL_QT
    if (layer_shell_initialized_) {
        if (QWindow* win = windowHandle()) {
            if (LayerShellQt::Window* lsw = LayerShellQt::Window::get(win)) {
                lsw->setDesiredSize(QSize(width(), desired_h));
            }
        }
        return;
    }
#endif

    if (isVisible() && y() + desired_h - 1 > avail.bottom()) {
        const bool bottom_pos = position_.startsWith(QLatin1String("bottom"));
        const int margin = (bottom_pos && desired_h + kEdgeMargin <= avail.height()) ? kEdgeMargin : 0;
        move(x(), std::max(avail.y(), avail.bottom() - desired_h - margin + 1));
    }
}

} // namespace ciel::studio
