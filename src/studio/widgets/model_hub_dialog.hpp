#pragma once

#include "engine/hf_hub.hpp"
#include "ui/theme_manager.hpp"

#include <QDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QTabWidget>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace ciel::studio {

class ModelHubDialog final : public QDialog {
    Q_OBJECT

public:
    ModelHubDialog(ThemeManager* theme, QString models_dir, QString hf_token = {}, QWidget* parent = nullptr);
    ~ModelHubDialog() override;

    void setModelsDir(const QString& dir);

signals:
    void loadModelRequested(const QString& modelPath, const QString& mmprojPath);

private slots:
    void applyTheme();
    void refreshLocalModels();
    void startSearch();
    void onRepoSelected(int row);
    void startDownload();
    void cancelDownload();
    void loadSelectedLocalModel();

private:
    void joinSearchThread();
    void joinFilesThread();
    void joinDownloadThread();

    ThemeManager* theme_ = nullptr;
    QString models_dir_;
    QString hf_token_;

    QTabWidget* tabs_ = nullptr;
    QLabel* dir_label_ = nullptr;

    // Local tab
    QListWidget* local_list_ = nullptr;
    QPushButton* load_local_btn_ = nullptr;
    QPushButton* refresh_local_btn_ = nullptr;
    std::vector<ciel::engine::LocalGgufModel> local_models_;

    // HF Hub tab
    QLineEdit* search_edit_ = nullptr;
    QPushButton* search_btn_ = nullptr;
    QListWidget* repo_list_ = nullptr;
    QListWidget* file_list_ = nullptr;
    QPushButton* download_btn_ = nullptr;
    QPushButton* cancel_dl_btn_ = nullptr;
    QProgressBar* dl_progress_ = nullptr;
    QLabel* status_label_ = nullptr;

    std::vector<ciel::engine::HfModelSummary> repos_;
    std::vector<ciel::engine::HfFileEntry> repo_files_;
    QString active_repo_id_;

    std::thread search_thread_;
    std::thread files_thread_;
    std::thread download_thread_;
    std::shared_ptr<std::atomic<bool>> cancel_dl_flag_;
    std::atomic<bool> destroyed_{false};
};

} // namespace ciel::studio
