#pragma once

#include "engine/hf_hub.hpp"
#include "ui/theme_manager.hpp"

#include <QCheckBox>
#include <QFrame>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QWidget>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace ciel::studio {

struct QuantGroup {
    QString quantName;
    uint64_t totalBytes = 0;
    std::vector<ciel::engine::HfFileEntry> files; // all shards for this quant
    bool isRecommended = false;
};

class ModelHubPage final : public QWidget {
    Q_OBJECT

public:
    explicit ModelHubPage(ThemeManager* theme, QWidget* parent = nullptr);
    ~ModelHubPage() override;

    void setModelsDir(const QString& dir);
    void setHfToken(const QString& token);
    void ensureInitialModelsLoaded();

signals:
    void backRequested();
    void loadModelRequested(const QString& modelPath, const QString& mmprojPath);
    void modelsChanged();

private slots:
    void applyTheme();
    void startSearch();
    void showDiscoverTab();
    void showInstalledTab();
    void openRepoDetail(int repoIndex);
    void backToDiscoverGrid();
    void cancelDownload();
    void refreshLocalModels();

private:
    void rebuildRepoGrid();
    void rebuildDetailView();
    void rebuildInstalledList();
    void startDownloadGroup(const QuantGroup& group);
    void joinSearchThread();
    void joinFilesThread();
    void joinDownloadThread();

    ThemeManager* theme_ = nullptr;
    QString models_dir_;
    QString hf_token_;
    bool initial_loaded_ = false;

    // Header
    QPushButton* back_btn_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* dir_label_ = nullptr;
    QPushButton* tab_discover_btn_ = nullptr;
    QPushButton* tab_installed_btn_ = nullptr;
    QLineEdit* search_edit_ = nullptr;
    QPushButton* search_btn_ = nullptr;

    // Pages: 0 = Discover grid, 1 = Repo Detail, 2 = Installed list
    QStackedWidget* body_stack_ = nullptr;

    // Discover grid
    QScrollArea* grid_scroll_ = nullptr;
    QWidget* grid_host_ = nullptr;
    QGridLayout* grid_layout_ = nullptr;
    QLabel* grid_status_label_ = nullptr;

    // Repo detail
    QScrollArea* detail_scroll_ = nullptr;
    QWidget* detail_host_ = nullptr;
    QPushButton* detail_back_btn_ = nullptr;
    QLabel* detail_avatar_ = nullptr;
    QLabel* detail_title_ = nullptr;
    QLabel* detail_author_ = nullptr;
    QLabel* detail_stats_ = nullptr;
    QCheckBox* include_mmproj_check_ = nullptr;
    QLabel* detail_status_label_ = nullptr;
    QVBoxLayout* quants_layout_ = nullptr;
    QVBoxLayout* sidecars_layout_ = nullptr;

    // Installed list
    QScrollArea* installed_scroll_ = nullptr;
    QWidget* installed_host_ = nullptr;
    QVBoxLayout* installed_layout_ = nullptr;
    QPushButton* refresh_local_btn_ = nullptr;

    // Bottom download bar
    QFrame* dl_bar_ = nullptr;
    QLabel* dl_status_label_ = nullptr;
    QProgressBar* dl_progress_ = nullptr;
    QPushButton* cancel_dl_btn_ = nullptr;

    std::vector<ciel::engine::HfModelSummary> repos_;
    std::vector<ciel::engine::HfFileEntry> repo_files_;
    std::vector<QuantGroup> quant_groups_;
    std::vector<ciel::engine::HfFileEntry> sidecar_files_;
    std::vector<ciel::engine::LocalGgufModel> local_models_;
    int active_repo_idx_ = -1;
    QString active_repo_id_;

    std::thread search_thread_;
    std::thread files_thread_;
    std::thread download_thread_;
    std::shared_ptr<std::atomic<bool>> cancel_dl_flag_;
    std::atomic<bool> destroyed_{false};
};

} // namespace ciel::studio
