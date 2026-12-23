#include "widgets/quick_ask_popup.hpp"
#include "ui/markdown_renderer.hpp"

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QScrollBar>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

namespace {

constexpr int kPopupWidth = 620;
constexpr int kOuterMargin = 14; // breathing room for soft drop shadow
constexpr int kCornerRadius = 18;

} // namespace

QuickAskPopup::QuickAskPopup(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setFixedWidth(kPopupWidth + kOuterMargin * 2);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(kOuterMargin + 14, kOuterMargin + 12, kOuterMargin + 14, kOuterMargin + 12);
    outer->setSpacing(8);

    // Top input row
    auto* top_row = new QHBoxLayout();
    top_row->setContentsMargins(0, 0, 0, 0);
    top_row->setSpacing(10);

    orb_slot_ = new QWidget(this);
    orb_slot_->setFixedSize(36, 36);
    orb_ = new TransformerOrbWidget(theme_, orb_slot_);
    orb_->setCustomRadius(11.0);
    orb_->setGeometry(0, 0, 36, 36);
    orb_->setTargetPosition(QPointF(18.0, 18.0), true);
    orb_->setState(OrbState::Resting);
    top_row->addWidget(orb_slot_, 0, Qt::AlignTop);

    input_ = new QPlainTextEdit(this);
    input_->setPlaceholderText(QStringLiteral("Ask anything…"));
    input_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    input_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    input_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    input_->setFrameShape(QFrame::NoFrame);
    input_->setTabChangesFocus(true);
    input_->setFixedHeight(34);
    input_->installEventFilter(this);
    top_row->addWidget(input_, 1, Qt::AlignVCenter);

    capture_btn_ = new QPushButton(QStringLiteral("Screen"), this);
    capture_btn_->setCursor(Qt::PointingHandCursor);
    capture_btn_->setFixedHeight(30);
    capture_btn_->setToolTip(QStringLiteral("Attach current screen screenshot"));
    top_row->addWidget(capture_btn_, 0, Qt::AlignTop);

    send_btn_ = new QPushButton(QStringLiteral("↑"), this);
    send_btn_->setCursor(Qt::PointingHandCursor);
    send_btn_->setFixedSize(32, 32);
    send_btn_->setToolTip(QStringLiteral("Send (Enter)"));
    top_row->addWidget(send_btn_, 0, Qt::AlignTop);

    outer->addLayout(top_row);

    // Screenshot attachment chip row
    chip_row_ = new QWidget(this);
    auto* chip_layout = new QHBoxLayout(chip_row_);
    chip_layout->setContentsMargins(46, 0, 0, 0);
    chip_layout->setSpacing(8);

    thumb_label_ = new QLabel(chip_row_);
    thumb_label_->setFixedSize(64, 38);
    thumb_label_->setScaledContents(true);
    chip_layout->addWidget(thumb_label_, 0);

    thumb_meta_ = new QLabel(chip_row_);
    chip_layout->addWidget(thumb_meta_, 0);

    detach_btn_ = new QPushButton(QStringLiteral("×"), chip_row_);
    detach_btn_->setCursor(Qt::PointingHandCursor);
    detach_btn_->setFixedSize(22, 22);
    detach_btn_->setToolTip(QStringLiteral("Remove screenshot"));
    chip_layout->addWidget(detach_btn_, 0);
    chip_layout->addStretch(1);
    chip_row_->hide();
    outer->addWidget(chip_row_);

    // Single-line ephemeral status / error strip
    status_label_ = new QLabel(this);
    status_label_->setContentsMargins(46, 0, 0, 0);
    status_label_->setWordWrap(true);
    status_label_->hide();
    outer->addWidget(status_label_);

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
    answer_view_->setMinimumHeight(80);
    answer_view_->setMaximumHeight(340);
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
    connect(detach_btn_, &QPushButton::clicked, this, &QuickAskPopup::clearAttachedScreenshot);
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
    updateCaptureButton();
    updateSendButton();
    syncHeightToContent();
}

void QuickAskPopup::setScreenCaptureSupported(bool supported) {
    capture_supported_ = supported;
    updateCaptureButton();
}

void QuickAskPopup::setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model_name) {
    model_name_ = model_name;
    // Only disable image capture when we know for sure the active model rejects images.
    image_supported_ = !modalities.known || modalities.image;
    updateCaptureButton();
    if (!image_supported_ && hasScreenshot()) {
        clearAttachedScreenshot();
        setErrorText(QStringLiteral("%1 does not support image inputs.")
                         .arg(model_name_.isEmpty() ? QStringLiteral("Active model") : model_name_));
    }
}

void QuickAskPopup::setAttachedScreenshot(const CapturedScreenImage& image) {
    suppress_focus_dismiss_ = false;
    screenshot_data_uri_ = image.dataUri;
    thumb_label_->setPixmap(image.preview);
    thumb_meta_->setText(QStringLiteral("Screen attached (%1×%2)").arg(image.width).arg(image.height));
    chip_row_->show();
    if (!isVisible()) {
        positionOnActiveScreen();
        show();
    }
    raise();
    activateWindow();
    input_->setFocus(Qt::ShortcutFocusReason);
    updateSendButton();
    syncHeightToContent();
}

void QuickAskPopup::clearAttachedScreenshot() {
    screenshot_data_uri_.clear();
    thumb_label_->clear();
    chip_row_->hide();
    updateSendButton();
    syncHeightToContent();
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

void QuickAskPopup::setErrorText(const QString& text) {
    suppress_focus_dismiss_ = false;
    if (!isVisible()) {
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
    response_buffer_ += delta;
    setAnswerVisible(true);
    if (!render_timer_.isActive()) {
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
        if (!response_buffer_.isEmpty()) needs_paragraph_break_ = true;
        orb_->setState(OrbState::ToolCalling);
    } else if (status.startsWith(QLatin1String("Reasoning")) ||
               status.startsWith(QLatin1String("Thinking")) ||
               status.startsWith(QLatin1String("Processing"))) {
        if (!response_buffer_.isEmpty()) needs_paragraph_break_ = true;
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
    render_timer_.stop();
    generating_ = false;
    orb_->setState(OrbState::Resting);
    setStatusText(QString());
    if (!response_buffer_.isEmpty()) {
        renderAnswerMarkdown();
    }
    setAnswerVisible(!response_buffer_.isEmpty());
    setInputEnabled(true);
    updateSendButton();
    syncHeightToContent();
}

void QuickAskPopup::onQuickAskFailed(quint64 request_id, const QString& error) {
    if (request_id != current_request_id_) {
        return;
    }
    render_timer_.stop();
    generating_ = false;
    orb_->setState(OrbState::Resting);
    setInputEnabled(true);
    updateSendButton();
    setErrorText(error);
}

void QuickAskPopup::presentCentered(bool auto_attach_screen) {
    suppress_focus_dismiss_ = false;
    if (!generating_) {
        render_timer_.stop();
        response_buffer_.clear();
        needs_paragraph_break_ = false;
        answer_view_->clear();
        setAnswerVisible(false);
        setStatusText(QString());
        setInputEnabled(true);
    }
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
}

void QuickAskPopup::dismiss() {
    suppress_focus_dismiss_ = false;
    render_timer_.stop();
    if (generating_) {
        emit cancelRequested(current_request_id_);
        generating_ = false;
        setInputEnabled(true);
        updateSendButton();
    }
    hide();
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
        if (!suppress_focus_dismiss_ && !generating_ && isVisible()) {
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

    capture_btn_->setStyleSheet(pill_style);
    copy_btn_->setStyleSheet(pill_style);
    close_btn_->setStyleSheet(pill_style);
    detach_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 11px; font-size: 13px; }"
        "QPushButton:hover { background: %3; }")
        .arg(subtle_bg, text_col, subtle_hover));

    open_thread_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 9px; padding: 0 12px; font-size: 12px; font-weight: 600; }"
        "QPushButton:hover { background: %3; }")
        .arg(pal.accent.name(), pal.accentFg.name(), pal.accentHover.name()));

    thumb_meta_->setStyleSheet(QStringLiteral("color: %1; font-size: 12px;").arg(muted_col));
    answer_divider_->setStyleSheet(QStringLiteral("background: %1; border: none;").arg(border_col));
    answer_view_->setStyleSheet(QStringLiteral(
        "QTextBrowser { background: transparent; color: %1; font-size: 13px; border: none; }")
        .arg(text_col));
    if (!response_buffer_.isEmpty()) {
        renderAnswerMarkdown();
    }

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

void QuickAskPopup::handleSubmitOrCancel() {
    if (generating_) {
        render_timer_.stop();
        emit cancelRequested(current_request_id_);
        generating_ = false;
        orb_->setState(OrbState::Resting);
        setStatusText(QStringLiteral("Cancelled."));
        setInputEnabled(true);
        updateSendButton();
        return;
    }

    const QString prompt = input_->toPlainText().trimmed();
    if (prompt.isEmpty() && screenshot_data_uri_.isEmpty()) {
        return;
    }

    render_timer_.stop();
    current_request_id_ = next_request_id_++;
    last_prompt_ = prompt.isEmpty() ? QStringLiteral("Describe what is on this screen.") : prompt;
    last_screenshot_data_uri_ = screenshot_data_uri_;
    response_buffer_.clear();
    answer_view_->clear();
    setAnswerVisible(false);
    setStatusText(QStringLiteral("Thinking…"));

    generating_ = true;
    orb_->setState(OrbState::Prefill);
    updateSendButton();
    setInputEnabled(false);

    input_->clear();
    clearAttachedScreenshot();
    emit submitRequested(current_request_id_, last_prompt_, last_screenshot_data_uri_);
}

void QuickAskPopup::handleCopyResponse() {
    if (!response_buffer_.isEmpty()) {
        QApplication::clipboard()->setText(response_buffer_);
        setStatusText(QStringLiteral("Copied to clipboard."));
    }
}

void QuickAskPopup::handleOpenInThread() {
    const QString prompt = last_prompt_;
    const QString img = last_screenshot_data_uri_;
    const QString resp = response_buffer_;
    dismiss();
    emit openInThreadRequested(prompt, img, resp);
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
            .arg(pal.accent.name(), pal.accentFg.name(), pal.accentHover.name()));
    } else {
        const bool has_content = !input_->toPlainText().trimmed().isEmpty() || !screenshot_data_uri_.isEmpty();
        send_btn_->setText(QStringLiteral("↑"));
        send_btn_->setToolTip(QStringLiteral("Send (Enter)"));
        send_btn_->setEnabled(has_content);
        send_btn_->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: none; border-radius: 16px; font-size: 15px; font-weight: 700; }"
            "QPushButton:hover { background: %3; }"
            "QPushButton:disabled { background: %4; color: %5; }")
            .arg(pal.accent.name(),
                 pal.accentFg.name(),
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
    updateCaptureButton();
}

void QuickAskPopup::renderAnswerMarkdown() {
    QScrollBar* sb = answer_view_->verticalScrollBar();
    const bool at_bottom = !sb || (sb->value() >= sb->maximum() - 12);
    const int prev_scroll = sb ? sb->value() : 0;

    const ThemePalette pal = theme_ ? theme_->palette() : ThemePalette{};
    answer_view_->setHtml(MarkdownRenderer::toRichTextHtml(response_buffer_, pal));

    syncHeightToContent();

    if (sb) {
        sb->setValue(at_bottom ? sb->maximum() : std::min(prev_scroll, sb->maximum()));
    }
}

void QuickAskPopup::positionOnActiveScreen() {
    QScreen* screen = QApplication::screenAt(QCursor::pos());
    if (!screen) {
        screen = QApplication::primaryScreen();
    }
    if (!screen) {
        return;
    }
    const QRect avail = screen->availableGeometry();
    const int x = avail.x() + (avail.width() - width()) / 2;
    const int y = avail.y() + std::max(60, avail.height() / 5);
    move(x, y);
}

void QuickAskPopup::setAnswerVisible(bool visible) {
    answer_panel_->setVisible(visible);
    open_thread_btn_->setEnabled(!last_prompt_.isEmpty());
    copy_btn_->setEnabled(!response_buffer_.isEmpty());
}

void QuickAskPopup::syncHeightToContent() {
    if (answer_panel_->isVisible()) {
        const int content_w = std::max(120, kPopupWidth - 28 - 4);
        answer_view_->document()->setTextWidth(content_w);
        const int doc_h = static_cast<int>(std::ceil(answer_view_->document()->size().height()));
        const int view_h = std::clamp(doc_h + 10, 60, 340);
        if (answer_view_->height() != view_h) {
            answer_view_->setFixedHeight(view_h);
        }
    }
    layout()->activate();
    const int desired_h = std::min(560, layout()->sizeHint().height());
    setFixedHeight(std::max(84, desired_h));
}

} // namespace ciel::studio
