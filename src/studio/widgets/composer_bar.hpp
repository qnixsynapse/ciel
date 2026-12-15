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

    void setModels(const QVector<ModelItem>& models, const QString& error = QString());
    void setActiveModel(const QString& model);
    void setInputModalities(const ciel::ModelInputModalities& modalities, const QString& model = QString());
    void onModelActionFinished(const QString& model, bool is_load, bool ok, const QString& error);
    void setReasoningEffort(const QString& effort);
    void setSessionDiffs(const QVector<ToolDiffItem>& diffs);
    void setContextStats(int used_tokens, int max_tokens);
    void setWorkingDirectory(const QString& dir);
    void setGenerating(bool generating);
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
    void attachmentRejected(const QString& reason);

protected:
    void resizeEvent(QResizeEvent* event) override;

private slots:
    void adjustInputHeight();
    void showAttachMenu();
    void toggleModelPopover();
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
    QPushButton* send_btn_ = nullptr;
    QWidget* dir_chip_slot_ = nullptr;
    QHBoxLayout* dir_chip_layout_ = nullptr;
    QPushButton* changed_files_btn_ = nullptr;

    QFrame* model_popover_ = nullptr;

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
    QString model_list_error_;
    bool is_refreshing_models_ = false;
    QVector<ToolDiffItem> session_diffs_;
    QString active_model_;
    QString effort_ = QStringLiteral("Auto");
    bool generating_ = false;
    int context_used_ = 0;
    int context_max_ = 0;
};

} // namespace ciel::studio
