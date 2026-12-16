#include "widgets/model_hub_dialog.hpp"

#include <QHBoxLayout>
#include <QMetaObject>
#include <QPointer>
#include <QSplitter>
#include <QVBoxLayout>

namespace ciel::studio {

namespace {

QString formatBytes(uint64_t bytes) {
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * kMiB;
    if (bytes >= static_cast<uint64_t>(kGiB)) {
        return QString::number(static_cast<double>(bytes) / kGiB, 'f', 2) + QStringLiteral(" GiB");
    }
    return QString::number(static_cast<double>(bytes) / kMiB, 'f', 1) + QStringLiteral(" MiB");
}

} // namespace

ModelHubDialog::ModelHubDialog(ThemeManager* theme, QString models_dir, QString hf_token, QWidget* parent)
    : QDialog(parent)
    , theme_(theme)
    , models_dir_(std::move(models_dir))
    , hf_token_(std::move(hf_token)) {
    setWindowTitle(QStringLiteral("Ciel Model Hub"));
    resize(840, 560);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(10);

    auto* top_row = new QHBoxLayout();
    dir_label_ = new QLabel(QStringLiteral("Models folder: %1").arg(models_dir_), this);
    dir_label_->setWordWrap(true);
    top_row->addWidget(dir_label_, 1);
    root->addLayout(top_row);

    tabs_ = new QTabWidget(this);

    // Tab 1: Local GGUF models
    auto* local_tab = new QWidget(tabs_);
    auto* local_lay = new QVBoxLayout(local_tab);
    local_lay->setContentsMargins(10, 10, 10, 10);
    local_lay->setSpacing(8);

    local_list_ = new QListWidget(local_tab);
    local_lay->addWidget(local_list_, 1);

    auto* local_btns = new QHBoxLayout();
    refresh_local_btn_ = new QPushButton(QStringLiteral("Refresh"), local_tab);
    load_local_btn_ = new QPushButton(QStringLiteral("Load in Ciel Host"), local_tab);
    load_local_btn_->setEnabled(false);
    local_btns->addWidget(refresh_local_btn_);
    local_btns->addStretch(1);
    local_btns->addWidget(load_local_btn_);
    local_lay->addLayout(local_btns);

    tabs_->addTab(local_tab, QStringLiteral("Local GGUF Models"));

    // Tab 2: Hugging Face Hub
    auto* hf_tab = new QWidget(tabs_);
    auto* hf_lay = new QVBoxLayout(hf_tab);
    hf_lay->setContentsMargins(10, 10, 10, 10);
    hf_lay->setSpacing(8);

    auto* search_row = new QHBoxLayout();
    search_edit_ = new QLineEdit(hf_tab);
    search_edit_->setPlaceholderText(QStringLiteral("Search Hugging Face GGUF models (e.g. Qwen, Gemma, Llama)..."));
    search_btn_ = new QPushButton(QStringLiteral("Search"), hf_tab);
    search_row->addWidget(search_edit_, 1);
    search_row->addWidget(search_btn_);
    hf_lay->addLayout(search_row);

    auto* splitter = new QSplitter(Qt::Horizontal, hf_tab);
    repo_list_ = new QListWidget(splitter);
    file_list_ = new QListWidget(splitter);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 1);
    hf_lay->addWidget(splitter, 1);

    auto* dl_row = new QHBoxLayout();
    dl_progress_ = new QProgressBar(hf_tab);
    dl_progress_->setRange(0, 100);
    dl_progress_->setValue(0);
    download_btn_ = new QPushButton(QStringLiteral("Download Selected"), hf_tab);
    download_btn_->setEnabled(false);
    cancel_dl_btn_ = new QPushButton(QStringLiteral("Cancel"), hf_tab);
    cancel_dl_btn_->setEnabled(false);
    dl_row->addWidget(dl_progress_, 1);
    dl_row->addWidget(download_btn_);
    dl_row->addWidget(cancel_dl_btn_);
    hf_lay->addLayout(dl_row);

    status_label_ = new QLabel(QStringLiteral("Ready"), hf_tab);
    hf_lay->addWidget(status_label_);

    tabs_->addTab(hf_tab, QStringLiteral("Hugging Face Hub"));
    root->addWidget(tabs_, 1);

    connect(refresh_local_btn_, &QPushButton::clicked, this, &ModelHubDialog::refreshLocalModels);
    connect(load_local_btn_, &QPushButton::clicked, this, &ModelHubDialog::loadSelectedLocalModel);
    connect(local_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        load_local_btn_->setEnabled(row >= 0 && static_cast<size_t>(row) < local_models_.size());
    });
    connect(local_list_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem*) {
        loadSelectedLocalModel();
    });

    connect(search_btn_, &QPushButton::clicked, this, &ModelHubDialog::startSearch);
    connect(search_edit_, &QLineEdit::returnPressed, this, &ModelHubDialog::startSearch);
    connect(repo_list_, &QListWidget::currentRowChanged, this, &ModelHubDialog::onRepoSelected);
    connect(file_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        const bool busy = cancel_dl_btn_->isEnabled();
        download_btn_->setEnabled(!busy && row >= 0 && static_cast<size_t>(row) < repo_files_.size());
    });
    connect(download_btn_, &QPushButton::clicked, this, &ModelHubDialog::startDownload);
    connect(cancel_dl_btn_, &QPushButton::clicked, this, &ModelHubDialog::cancelDownload);

    if (theme_) {
        connect(theme_, &ThemeManager::themeChanged, this, &ModelHubDialog::applyTheme);
        applyTheme();
    }

    refreshLocalModels();
}

ModelHubDialog::~ModelHubDialog() {
    destroyed_.store(true, std::memory_order_release);
    if (cancel_dl_flag_) {
        cancel_dl_flag_->store(true, std::memory_order_release);
    }
    joinSearchThread();
    joinFilesThread();
    joinDownloadThread();
}

void ModelHubDialog::setModelsDir(const QString& dir) {
    models_dir_ = dir;
    dir_label_->setText(QStringLiteral("Models folder: %1").arg(models_dir_));
    refreshLocalModels();
}

void ModelHubDialog::applyTheme() {
    if (!theme_) return;
    const auto& p = theme_->palette();
    setStyleSheet(QStringLiteral(
        "QDialog { background: %1; color: %2; }"
        "QListWidget { background: %3; color: %2; border: 1px solid %4; border-radius: 6px; }"
        "QLineEdit { background: %3; color: %2; border: 1px solid %4; border-radius: 6px; padding: 6px 8px; }"
        "QPushButton { background: %5; color: %2; border: 1px solid %4; border-radius: 6px; padding: 6px 12px; }"
        "QPushButton:disabled { opacity: 0.5; }"
    ).arg(p.windowBg.name(), p.textPrimary.name(), p.surfaceBg.name(),
          p.borderSubtle.name(), p.elevatedBg.name()));
}

void ModelHubDialog::refreshLocalModels() {
    local_list_->clear();
    local_models_ = ciel::engine::scan_local_gguf_models(models_dir_.toStdString());
    for (const auto& m : local_models_) {
        QString label = QString::fromStdString(m.filename);
        if (!m.quant_hint.empty()) {
            label += QStringLiteral("  [%1]").arg(QString::fromStdString(m.quant_hint));
        }
        label += QStringLiteral("  ·  %1").arg(formatBytes(m.size_bytes));
        if (!m.repo_hint.empty()) {
            label += QStringLiteral("  (%1)").arg(QString::fromStdString(m.repo_hint));
        }
        if (!m.mmproj_path.empty()) {
            label += QStringLiteral("  +mmproj");
        }
        local_list_->addItem(label);
    }
    load_local_btn_->setEnabled(false);
}

void ModelHubDialog::loadSelectedLocalModel() {
    const int row = local_list_->currentRow();
    if (row < 0 || static_cast<size_t>(row) >= local_models_.size()) return;
    const auto& m = local_models_[static_cast<size_t>(row)];
    emit loadModelRequested(
        QString::fromStdString(m.path),
        QString::fromStdString(m.mmproj_path));
    accept();
}

void ModelHubDialog::joinSearchThread() {
    if (search_thread_.joinable()) search_thread_.join();
}

void ModelHubDialog::joinFilesThread() {
    if (files_thread_.joinable()) files_thread_.join();
}

void ModelHubDialog::joinDownloadThread() {
    if (download_thread_.joinable()) download_thread_.join();
}

void ModelHubDialog::startSearch() {
    joinSearchThread();
    const std::string query = search_edit_->text().trimmed().toStdString();
    search_btn_->setEnabled(false);
    status_label_->setText(QStringLiteral("Searching Hugging Face Hub..."));
    repo_list_->clear();
    file_list_->clear();
    repos_.clear();
    repo_files_.clear();
    download_btn_->setEnabled(false);

    QPointer<ModelHubDialog> self(this);
    search_thread_ = std::thread([this, self, query]() {
        ciel::HttpClient http;
        std::string err;
        auto results = ciel::engine::search_hf_gguf_models(http, query, 25, &err);
        if (destroyed_.load(std::memory_order_acquire)) return;
        QMetaObject::invokeMethod(this, [self, results = std::move(results), err]() mutable {
            if (!self) return;
            self->search_btn_->setEnabled(true);
            if (!err.empty()) {
                self->status_label_->setText(QStringLiteral("Search error: %1").arg(QString::fromStdString(err)));
                return;
            }
            self->repos_ = std::move(results);
            for (const auto& r : self->repos_) {
                self->repo_list_->addItem(QStringLiteral("%1  (%2 dl)")
                    .arg(QString::fromStdString(r.id))
                    .arg(r.downloads));
            }
            self->status_label_->setText(QStringLiteral("Found %1 GGUF repositories").arg(self->repos_.size()));
        }, Qt::QueuedConnection);
    });
}

void ModelHubDialog::onRepoSelected(int row) {
    if (row < 0 || static_cast<size_t>(row) >= repos_.size()) return;
    joinFilesThread();
    const std::string repo_id = repos_[static_cast<size_t>(row)].id;
    active_repo_id_ = QString::fromStdString(repo_id);
    file_list_->clear();
    repo_files_.clear();
    download_btn_->setEnabled(false);
    status_label_->setText(QStringLiteral("Listing files in %1...").arg(active_repo_id_));

    const std::string tok = hf_token_.toStdString();
    QPointer<ModelHubDialog> self(this);
    files_thread_ = std::thread([this, self, repo_id, tok]() {
        ciel::HttpClient http;
        std::string err;
        auto files = ciel::engine::list_hf_repo_gguf_files(http, repo_id, tok, &err);
        if (destroyed_.load(std::memory_order_acquire)) return;
        QMetaObject::invokeMethod(this, [self, repo_id, files = std::move(files), err]() mutable {
            if (!self) return;
            if (self->active_repo_id_.toStdString() != repo_id) return;
            if (!err.empty()) {
                self->status_label_->setText(QStringLiteral("Error: %1").arg(QString::fromStdString(err)));
                return;
            }
            self->repo_files_ = std::move(files);
            for (const auto& f : self->repo_files_) {
                QString label = QString::fromStdString(f.path);
                if (!f.quant_hint.empty()) {
                    label += QStringLiteral("  [%1]").arg(QString::fromStdString(f.quant_hint));
                }
                if (f.size_bytes > 0) {
                    label += QStringLiteral("  ·  %1").arg(formatBytes(f.size_bytes));
                }
                self->file_list_->addItem(label);
            }
            self->status_label_->setText(QStringLiteral("%1 GGUF files in %2")
                .arg(self->repo_files_.size()).arg(self->active_repo_id_));
        }, Qt::QueuedConnection);
    });
}

void ModelHubDialog::startDownload() {
    const int row = file_list_->currentRow();
    if (row < 0 || static_cast<size_t>(row) >= repo_files_.size() || active_repo_id_.isEmpty()) return;

    joinDownloadThread();
    const std::string repo_id = active_repo_id_.toStdString();
    const std::string file_path = repo_files_[static_cast<size_t>(row)].path;
    const std::string dest_dir = models_dir_.toStdString();
    const std::string tok = hf_token_.toStdString();

    cancel_dl_flag_ = std::make_shared<std::atomic<bool>>(false);
    auto cancel_flag = cancel_dl_flag_;

    download_btn_->setEnabled(false);
    cancel_dl_btn_->setEnabled(true);
    dl_progress_->setValue(0);
    status_label_->setText(QStringLiteral("Downloading %1...").arg(QString::fromStdString(file_path)));

    QPointer<ModelHubDialog> self(this);
    download_thread_ = std::thread([this, self, repo_id, file_path, dest_dir, tok, cancel_flag]() {
        std::string saved_path;
        std::string err;
        const bool ok = ciel::engine::download_hf_file(
            repo_id,
            file_path,
            dest_dir,
            tok,
            [this, self](const ciel::engine::DownloadProgress& p) {
                if (destroyed_.load(std::memory_order_acquire)) return;
                QMetaObject::invokeMethod(this, [self, p]() {
                    if (!self) return;
                    if (p.total_bytes > 0) {
                        const int pct = static_cast<int>((p.bytes_downloaded * 100ULL) / p.total_bytes);
                        self->dl_progress_->setValue(std::clamp(pct, 0, 100));
                    }
                    const double mib_s = p.speed_bytes_per_sec / (1024.0 * 1024.0);
                    self->status_label_->setText(QStringLiteral("%1 / %2  (%3 MiB/s)")
                        .arg(formatBytes(p.bytes_downloaded),
                             p.total_bytes > 0 ? formatBytes(p.total_bytes) : QStringLiteral("?"),
                             QString::number(mib_s, 'f', 1)));
                }, Qt::QueuedConnection);
            },
            [cancel_flag]() { return cancel_flag->load(std::memory_order_acquire); },
            &saved_path,
            &err);

        if (destroyed_.load(std::memory_order_acquire)) return;
        QMetaObject::invokeMethod(this, [self, ok, saved_path, err]() {
            if (!self) return;
            self->cancel_dl_btn_->setEnabled(false);
            self->download_btn_->setEnabled(self->file_list_->currentRow() >= 0);
            if (ok) {
                self->dl_progress_->setValue(100);
                self->status_label_->setText(QStringLiteral("Saved: %1").arg(QString::fromStdString(saved_path)));
                self->refreshLocalModels();
            } else {
                self->status_label_->setText(QStringLiteral("Download failed: %1").arg(QString::fromStdString(err)));
            }
        }, Qt::QueuedConnection);
    });
}

void ModelHubDialog::cancelDownload() {
    if (cancel_dl_flag_) {
        cancel_dl_flag_->store(true, std::memory_order_release);
    }
    status_label_->setText(QStringLiteral("Cancelling download..."));
}

} // namespace ciel::studio
