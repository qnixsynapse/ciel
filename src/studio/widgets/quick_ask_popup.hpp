#pragma once

#include "provider.hpp"
#include "python_shell.hpp"
#include "service/screen_capture_service.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/transformer_orb_widget.hpp"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QString>
#include <QStringList>
#include <QTextBrowser>
#include <QTimer>
#include <QVector>
#include <QWidget>

namespace ciel::studio {

class QuickAskInputEdit final : public QPlainTextEdit {
    Q_OBJECT

public:
    explicit QuickAskInputEdit(QWidget* parent = nullptr);
    void setImageSupported(bool supported) noexcept { image_supported_ = supported; }
    void setModelName(const QString& model_name) { model_name_ = model_name; }

signals:
    void imagePasted(const QString& name, const QString& data_uri, const QPixmap& preview, int width, int height);
    void filePasted(const QString& path);
    void attachmentRejected(const QString& reason);

protected:
    [[nodiscard]] bool canInsertFromMimeData(const QMimeData* source) const override;
    void insertFromMimeData(const QMimeData* source) override;

private:
    bool image_supported_ = true;
    QString model_name_;
};

/// Compact KRunner-style translucent popup for one-time Quick Ask queries,
/// with optional screenshot, image, and file attachments and "Open in Thread" promotion.
class QuickAskPopup final : public QWidget {
    Q_OBJECT

public:
    explicit QuickAskPopup(ThemeManager* theme, QWidget* parent = nullptr);
    ~QuickAskPopup() override = default;

    void setScreenCaptureSupported(bool supported);
    void setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model_name);
    void setPosition(const QString& position);
    void setPinned(bool pinned);
    void setAttachedScreenshot(const CapturedScreenImage& image);
    void clearAttachedScreenshot();
    void clearAttachments();
    void setStatusText(const QString& text);
    void setHostActivity(OrbState state, const QString& label, const QString& detail = {});
    void setErrorText(const QString& text);

    void onQuickAskDelta(quint64 request_id, const QString& delta);
    void onQuickAskStatus(quint64 request_id, const QString& status);
    void onQuickAskReasoningPulse(quint64 request_id);
    void onQuickAskPrefillProgress(quint64 request_id, int processed, int total, int cache);
    void onQuickAskTimings(quint64 request_id, double predicted_tps);
    void onQuickAskFinished(quint64 request_id);
    void onQuickAskFailed(quint64 request_id, const QString& error);
    void onOutsideWorkspaceConfirmRequested(quint64 request_id,
                                            quint64 confirm_id,
                                            const QString& action,
                                            const QString& path,
                                            const QString& workspace);
    void clearPendingConfirm();

    void present(bool auto_attach_screen);
    void dismiss();
    void clearIfIdle();

    [[nodiscard]] bool isGenerating() const noexcept { return generating_; }
    [[nodiscard]] bool hasUnseenResult() const noexcept { return has_unseen_result_; }
    [[nodiscard]] bool hasPendingConfirm() const noexcept { return pending_confirm_id_ != 0; }
    [[nodiscard]] quint64 pendingConfirmId() const noexcept { return pending_confirm_id_; }
    [[nodiscard]] bool isPinned() const noexcept { return pinned_; }
    [[nodiscard]] bool hasScreenshot() const noexcept;
    [[nodiscard]] bool hasAttachments() const noexcept;
    [[nodiscard]] QString responseBuffer() const { return response_buffer_; }
    [[nodiscard]] QString latestProse() const { return latest_prose_; }

signals:
    void submitRequested(quint64 request_id,
                         const QString& prompt,
                         const QStringList& image_data_uris,
                         const QStringList& attached_files);
    void cancelRequested(quint64 request_id);
    void outsideWorkspaceConfirmResolved(quint64 confirm_id, bool approved, ciel::OutsideWorkspaceScope scope);
    void captureScreenRequested();
    void openInThreadRequested(const QString& prompt,
                               const QStringList& image_data_uris,
                               const QStringList& attached_files,
                               const QString& response_text);
    void openHostThreadRequested();
    void sessionResetRequested();
    void pinnedChanged(bool pinned);

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private slots:
    void applyTheme();
    void adjustInputHeight();
    void handleSubmitOrCancel();
    void handleCopyResponse();
    void handleOpenInThread();
    void showAttachMenu();

private:
    struct AttachedImage {
        QString name;
        QString dataUri;
        QPixmap preview;
        int width = 0;
        int height = 0;
        bool isScreenshot = false;
    };

    void attachImagesFromDialog();
    void attachFilesFromDialog();
    void addLocalImageFile(const QString& path);
    void addLocalFile(const QString& path);
    void rebuildAttachmentChips();
    void updateSendButton();
    void updateCloseButton();
    void updateCaptureButton();
    void updateAttachButton();
    void updatePinButton();
    void setInputEnabled(bool enabled);
    void resetConversation();
    void clearAnswerViews();
    void renderAnswerMarkdown();
    bool applyLayerShellPosition();
    void positionOnActiveScreen();
    void setAnswerVisible(bool visible);
    void syncHeightToContent();
    void applyHostActivityIfIdle();
    [[nodiscard]] bool showingHostActivity() const;
    void reactivatePopup();

    ThemeManager* theme_ = nullptr;
    QWidget* orb_slot_ = nullptr;
    TransformerOrbWidget* orb_ = nullptr;
    QuickAskInputEdit* input_ = nullptr;
    QPushButton* attach_btn_ = nullptr;
    QPushButton* capture_btn_ = nullptr;
    QPushButton* pin_btn_ = nullptr;
    QPushButton* send_btn_ = nullptr;

    QScrollArea* chip_scroll_ = nullptr;
    QWidget* chip_row_ = nullptr;
    QHBoxLayout* chip_layout_ = nullptr;

    QLabel* status_label_ = nullptr;

    QFrame* confirm_panel_ = nullptr;
    QLabel* confirm_title_label_ = nullptr;
    QLabel* confirm_detail_label_ = nullptr;
    QPushButton* confirm_allow_once_btn_ = nullptr;
    QPushButton* confirm_allow_session_btn_ = nullptr;
    QPushButton* confirm_deny_btn_ = nullptr;
    quint64 pending_confirm_id_ = 0;

    QWidget* answer_panel_ = nullptr;
    QFrame* answer_divider_ = nullptr;
    QTextBrowser* answer_view_ = nullptr;
    QPushButton* copy_btn_ = nullptr;
    QPushButton* open_thread_btn_ = nullptr;
    QPushButton* close_btn_ = nullptr;

    bool capture_supported_ = false;
    bool image_supported_ = true;
    QString model_name_;
    QString position_ = QStringLiteral("center");
    bool layer_shell_initialized_ = false;
    bool generating_ = false;
    bool has_unseen_result_ = false;
    bool pinned_ = false;
    bool suppress_focus_dismiss_ = false;
    quint64 current_request_id_ = 0;
    quint64 next_request_id_ = 1;

    QString last_prompt_;
    QVector<AttachedImage> attached_images_;
    QStringList attached_files_;
    QStringList last_image_data_uris_;
    QStringList last_attached_files_;
    QString response_buffer_;
    QString latest_prose_;
    bool needs_paragraph_break_ = false;
    bool reset_prose_on_next_delta_ = false;
    OrbState host_state_ = OrbState::Resting;
    QString host_status_text_;
    QTimer render_timer_;
};

} // namespace ciel::studio
