#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"

#include <QFrame>
#include <QHBoxLayout>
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

signals:
    void submitRequested();
    void imagePasted(const QString& name, const QString& data_uri);

protected:
    void keyPressEvent(QKeyEvent* event) override;
    [[nodiscard]] bool canInsertFromMimeData(const QMimeData* source) const override;
    void insertFromMimeData(const QMimeData* source) override;
};

class ComposerBar final : public QWidget {
    Q_OBJECT

public:
    explicit ComposerBar(ThemeManager* theme, QWidget* parent = nullptr);

    void setModels(const QVector<ModelItem>& models);
    void setActiveModel(const QString& model);
    void setReasoningEffort(const QString& effort);
    void setJobs(const QVector<JobSummary>& jobs);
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
    void effortSelected(const QString& effort);
    void killJobRequested(int job_id);
    void refreshJobsRequested();
    void dreamRequested();
    void compactRequested();
    void sessionDiffsClicked();

private slots:
    void adjustInputHeight();
    void showAttachMenu();
    void toggleModelPopover();
    void toggleJobsPopover();
    void applyTheme();

private:
    void handleSendOrCancel();
    void handleSubmitKey();
    void dispatchComposerPayload(bool as_steering);
    void updateSendButtonState();
    [[nodiscard]] bool hasPendingPayload() const;
    void attachImages();
    void attachFiles();
    void attachDirectory();
    void rebuildAttachmentChips();
    void rebuildModelPopover();
    void rebuildJobsPopover();
    void updateJobsBadge();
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
    QPushButton* jobs_btn_ = nullptr;
    QPushButton* changed_files_btn_ = nullptr;
    QLabel* context_label_ = nullptr;

    QFrame* model_popover_ = nullptr;
    QFrame* jobs_popover_ = nullptr;
    QTimer* jobs_refresh_timer_ = nullptr;

    struct AttachedImage {
        QString name;
        QString data_uri;
    };
    QVector<AttachedImage> attached_images_;
    QStringList attached_files_;
    QString attached_dir_;

    QVector<ModelItem> models_;
    QVector<JobSummary> jobs_;
    QVector<ToolDiffItem> session_diffs_;
    QString active_model_;
    QString effort_ = QStringLiteral("Auto");
    bool generating_ = false;
};

} // namespace ciel::studio
