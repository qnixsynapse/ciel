#pragma once

#include "bridge/agent_bridge.hpp"
#include "provider.hpp"
#include "ui/theme_manager.hpp"

#include <QFrame>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStringList>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <memory>

class QAudioSource;
class QBuffer;

namespace ciel::studio {

class ComposerTextEdit final : public QPlainTextEdit {
    Q_OBJECT

public:
    explicit ComposerTextEdit(QWidget* parent = nullptr);
    void setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model_name);

signals:
    void submitRequested();
    void mediaPasted(const QString& name, const QString& data_uri, ciel::AttachmentModality modality);
    void attachmentRejected(const QString& reason);

protected:
    void keyPressEvent(QKeyEvent* event) override;
    [[nodiscard]] bool canInsertFromMimeData(const QMimeData* source) const override;
    void insertFromMimeData(const QMimeData* source) override;

private:
    ciel::ModelInputModalities input_modalities_;
    QString active_model_;
};

class ComposerBar final : public QWidget {
    Q_OBJECT

public:
    explicit ComposerBar(ThemeManager* theme, QWidget* parent = nullptr);
    ~ComposerBar() override;

    void setModels(const QVector<ModelItem>& models, const QString& error = QString());
    void applyModelStatusEvent(const QString& modelId, const QString& status, double loadProgress);
    void setActiveModel(const QString& model);
    void setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model = QString());
    void onModelActionFinished(const QString& model, bool is_load, bool ok, const QString& error);
    void setReasoningEffort(const QString& effort);
    void setSessionDiffs(const QVector<ToolDiffItem>& diffs);
    void setContextStats(int used_tokens, int max_tokens);
    void setJobsCount(int running_jobs);
    void setHelpersCount(int running_helpers);
    void setHelpers(const QVector<HelperSummary>& helpers);
    void setHelperProfiles(const std::vector<ciel::AcpAgentProfile>& profiles);
    void setInteractiveHelperState(bool running, bool connected, const QString& agent_name = QString());
    void setToolsetsCount(int enabled_toolsets);
    [[nodiscard]] QPushButton* helpersButton() const { return helpers_btn_; }
    void setWorkingDirectory(const QString& dir);
    void setGenerating(bool generating);
    void setReadOnlyReason(const QString& reason);
    void setSttSupported(bool supported);
    void onSttTranscriptionReady(quint64 request_id, const QString& text);
    void onSttTranscriptionFailed(quint64 request_id, const QString& error);
    void focusInput();
    void forwardKeyPress(QKeyEvent* event);

signals:
    void submitMessage(const QString& text, const QStringList& image_data_uris, const QStringList& file_paths);
    void steerMessage(const QString& text, const QStringList& image_data_uris, const QStringList& file_paths);
    void workingDirectoryChanged(const QString& dir);
    void cancelRequested();
    void modelSelected(const QString& model);
    void refreshModelsRequested();
    void loadModelRequested(const QString& model);
    void unloadModelRequested(const QString& model);
    void effortSelected(const QString& effort);
    void dreamRequested();
    void compactRequested();
    void sessionDiffsClicked();
    void jobsClicked();
    void toolsetsClicked();
    void helpersClicked();
    void helperStopRequested(int helper_id);
    void helpersRefreshRequested();
    void launchHelperProfileRequested(const ciel::AcpAgentProfile& profile);
    void stopInteractiveHelperRequested();
    void manageHelpersRequested();
    void attachmentRejected(const QString& reason);
    void sttRequested(quint64 request_id, const QByteArray& wav_data);
    void cancelSttRequested(quint64 request_id);

protected:
    void resizeEvent(QResizeEvent* event) override;

private slots:
    void adjustInputHeight();
    void showAttachMenu();
    void toggleModelPopover();
    void toggleHelpersPopover();
    void toggleEffortMenu();
    void applyTheme();

private:
    void handleSendOrCancel();
    void handleSubmitKey();
    void dispatchComposerPayload(bool as_steering);
    void updateSendButtonState();
    void updateAttachButtonState();
    [[nodiscard]] bool hasPendingPayload() const;
    void attachMedia(ciel::AttachmentModality modality);
    void attachFiles();
    void attachDirectory();
    void rebuildAttachmentChips();
    void rebuildModelPopover();
    void rebuildHelpersPopover();
    void updateFooterChips();
    void updateChangedFilesBadge();
    void positionPopover(QFrame* popup, QWidget* anchor, bool align_right);
    [[nodiscard]] QString formattedEffortLabel(const QString& raw) const;

    ThemeManager* theme_ = nullptr;
    QFrame* shell_ = nullptr;
    QWidget* chips_bar_ = nullptr;
    QHBoxLayout* chips_layout_ = nullptr;
    QPushButton* attach_btn_ = nullptr;
    ComposerTextEdit* input_ = nullptr;
    QPushButton* model_btn_ = nullptr;
    QPushButton* reasoning_btn_ = nullptr;
    QPushButton* jobs_btn_ = nullptr;
    QPushButton* helpers_btn_ = nullptr;
    QPushButton* toolsets_btn_ = nullptr;
    QPushButton* mic_btn_ = nullptr;
    QPushButton* send_btn_ = nullptr;
    QWidget* dir_chip_slot_ = nullptr;
    QHBoxLayout* dir_chip_layout_ = nullptr;
    QPushButton* changed_files_btn_ = nullptr;

    QFrame* model_popover_ = nullptr;
    QFrame* helpers_popover_ = nullptr;

    struct AttachedMedia {
        QString name;
        QString data_uri;
        ciel::AttachmentModality modality = ciel::AttachmentModality::Image;
    };
    QVector<AttachedMedia> attached_media_;
    QStringList attached_files_;
    QString attached_dir_;
    ciel::ModelInputModalities input_modalities_;

    QVector<ModelItem> models_;
    QHash<QString, QString> pending_model_actions_; // model_id -> "load" | "unload"

    enum class SttState { Idle, Recording, Transcribing };
    void handleMicClicked();
    void stopSttRecordingAndReset(bool cancel_remote = true);
    void updateMicButtonVisual();

    bool stt_supported_ = false;
    SttState stt_state_ = SttState::Idle;
    quint64 next_stt_request_id_ = 0;
    quint64 active_stt_request_id_ = 0;
    std::unique_ptr<QAudioSource> stt_audio_source_;
    std::unique_ptr<QBuffer> stt_audio_buffer_;
    quint32 stt_sample_rate_ = 16000;
    quint16 stt_channels_ = 1;
    QString model_list_error_;
    bool is_refreshing_models_ = false;
    QVector<ToolDiffItem> session_diffs_;
    QString active_model_;
    QString effort_ = QStringLiteral("Auto");
    int jobs_count_ = 0;
    int helpers_count_ = 0;
    QVector<HelperSummary> helpers_;
    std::vector<ciel::AcpAgentProfile> helper_profiles_;
    bool interactive_helper_running_ = false;
    bool interactive_helper_connected_ = false;
    QString interactive_helper_name_;
    int toolsets_count_ = 0;
    bool generating_ = false;
    QString read_only_reason_;
    int context_used_ = 0;
    int context_max_ = 0;
};

} // namespace ciel::studio
