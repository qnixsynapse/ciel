#pragma once

#include "provider.hpp"
#include "service/screen_capture_service.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/transformer_orb_widget.hpp"

#include <QFrame>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QString>
#include <QTextBrowser>
#include <QTimer>
#include <QWidget>

namespace ciel::studio {

/// Compact KRunner-style translucent popup for one-time Quick Ask queries,
/// with optional full-screen screenshot attachment and "Open in Thread" promotion.
class QuickAskPopup final : public QWidget {
    Q_OBJECT

public:
    explicit QuickAskPopup(ThemeManager* theme, QWidget* parent = nullptr);
    ~QuickAskPopup() override = default;

    void setScreenCaptureSupported(bool supported);
    void setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model_name);
    void setAttachedScreenshot(const CapturedScreenImage& image);
    void clearAttachedScreenshot();
    void setStatusText(const QString& text);
    void setErrorText(const QString& text);

    void onQuickAskDelta(quint64 request_id, const QString& delta);
    void onQuickAskStatus(quint64 request_id, const QString& status);
    void onQuickAskReasoningPulse(quint64 request_id);
    void onQuickAskPrefillProgress(quint64 request_id, int processed, int total, int cache);
    void onQuickAskTimings(quint64 request_id, double predicted_tps);
    void onQuickAskFinished(quint64 request_id);
    void onQuickAskFailed(quint64 request_id, const QString& error);

    void presentCentered(bool auto_attach_screen);
    void dismiss();

    [[nodiscard]] bool isGenerating() const noexcept { return generating_; }
    [[nodiscard]] bool hasScreenshot() const noexcept { return !screenshot_data_uri_.isEmpty(); }

signals:
    void submitRequested(quint64 request_id, const QString& prompt, const QString& image_data_uri);
    void cancelRequested(quint64 request_id);
    void captureScreenRequested();
    void openInThreadRequested(const QString& prompt, const QString& image_data_uri, const QString& response_text);

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private slots:
    void applyTheme();
    void adjustInputHeight();
    void handleSubmitOrCancel();
    void handleCopyResponse();
    void handleOpenInThread();

private:
    void updateSendButton();
    void updateCaptureButton();
    void setInputEnabled(bool enabled);
    void renderAnswerMarkdown();
    void positionOnActiveScreen();
    void setAnswerVisible(bool visible);
    void syncHeightToContent();

    ThemeManager* theme_ = nullptr;
    QWidget* orb_slot_ = nullptr;
    TransformerOrbWidget* orb_ = nullptr;
    QPlainTextEdit* input_ = nullptr;
    QPushButton* capture_btn_ = nullptr;
    QPushButton* send_btn_ = nullptr;

    QWidget* chip_row_ = nullptr;
    QLabel* thumb_label_ = nullptr;
    QLabel* thumb_meta_ = nullptr;
    QPushButton* detach_btn_ = nullptr;

    QLabel* status_label_ = nullptr;

    QWidget* answer_panel_ = nullptr;
    QFrame* answer_divider_ = nullptr;
    QTextBrowser* answer_view_ = nullptr;
    QPushButton* copy_btn_ = nullptr;
    QPushButton* open_thread_btn_ = nullptr;
    QPushButton* close_btn_ = nullptr;

    bool capture_supported_ = false;
    bool image_supported_ = true;
    QString model_name_;
    bool generating_ = false;
    bool suppress_focus_dismiss_ = false;
    quint64 current_request_id_ = 0;
    quint64 next_request_id_ = 1;

    QString last_prompt_;
    QString screenshot_data_uri_;
    QString last_screenshot_data_uri_;
    QString response_buffer_;
    bool needs_paragraph_break_ = false;
    QTimer render_timer_;
};

} // namespace ciel::studio
