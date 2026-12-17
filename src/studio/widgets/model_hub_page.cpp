#include "widgets/model_hub_page.hpp"

#include <QColor>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QMap>
#include <QMetaObject>
#include <QPointer>
#include <algorithm>
#include <array>
#include <filesystem>

namespace ciel::studio {

namespace {

QString formatBytes(uint64_t bytes) {
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        return QStringLiteral("%1 GiB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
    }
    if (bytes >= 1024ULL * 1024ULL) {
        return QStringLiteral("%1 MiB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 1);
    }
    return QStringLiteral("%1 KiB").arg(bytes / 1024ULL);
}

QString formatCompactCount(uint64_t n) {
    if (n >= 1000000ULL) {
        return QStringLiteral("%1M").arg(static_cast<double>(n) / 1000000.0, 0, 'f', 1);
    }
    if (n >= 1000ULL) {
        return QStringLiteral("%1K").arg(static_cast<double>(n) / 1000.0, 0, 'f', 1);
    }
    return QString::number(n);
}

QColor avatarColorForRepo(const QString& repoId) {
    static constexpr std::array<const char*, 8> kPalette = {
        "#3b82f6", "#8b5cf6", "#ec4899", "#10b981",
        "#f59e0b", "#06b6d4", "#6366f1", "#ef4444"
    };
    uint32_t h = 2166136261u;
    for (QChar ch : repoId) {
        h ^= static_cast<uint32_t>(ch.unicode());
        h *= 16777619u;
    }
    return QColor(QString::fromLatin1(kPalette[h % kPalette.size()]));
}

void splitRepoId(const QString& fullId, QString& outAuthor, QString& outName) {
    const qsizetype slash = fullId.indexOf(QLatin1Char('/'));
    if (slash > 0) {
        outAuthor = fullId.left(slash);
        outName = fullId.mid(slash + 1);
    } else {
        outAuthor = QStringLiteral("Hugging Face");
        outName = fullId;
    }
}

bool isSidecarEntry(const ciel::engine::HfFileEntry& f) {
    if (f.is_mmproj) return true;
    const QString lower = QFileInfo(QString::fromStdString(f.path)).fileName().toLower();
    return lower.startsWith(QStringLiteral("mtp-")) ||
           lower.startsWith(QStringLiteral("mtp_")) ||
           lower.startsWith(QStringLiteral("dspark-")) ||
           lower.startsWith(QStringLiteral("dflash-")) ||
           lower.startsWith(QStringLiteral("draft-")) ||
           lower.contains(QStringLiteral("-draft."));
}

void clearLayout(QLayout* lay) {
    if (!lay) return;
    QLayoutItem* item = nullptr;
    while ((item = lay->takeAt(0)) != nullptr) {
        if (auto* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        if (auto* childLay = item->layout()) {
            clearLayout(childLay);
        }
        delete item;
    }
}

} // namespace

ModelHubPage::ModelHubPage(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(24, 18, 24, 18);
    root->setSpacing(14);

    // Top bar: Back | Title | Discover / Installed tabs | Folder
    auto* top_row = new QHBoxLayout();
    top_row->setSpacing(10);
    back_btn_ = new QPushButton(QStringLiteral("← Back to Chat"), this);
    back_btn_->setCursor(Qt::PointingHandCursor);
    back_btn_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(back_btn_, &QPushButton::clicked, this, &ModelHubPage::backRequested);
    top_row->addWidget(back_btn_);

    title_label_ = new QLabel(QStringLiteral("Model Hub"), this);
    top_row->addWidget(title_label_);

    top_row->addSpacing(12);
    tab_discover_btn_ = new QPushButton(QStringLiteral("Discover"), this);
    tab_discover_btn_->setCheckable(true);
    tab_discover_btn_->setChecked(true);
    tab_discover_btn_->setCursor(Qt::PointingHandCursor);
    connect(tab_discover_btn_, &QPushButton::clicked, this, &ModelHubPage::showDiscoverTab);

    tab_installed_btn_ = new QPushButton(QStringLiteral("Installed"), this);
    tab_installed_btn_->setCheckable(true);
    tab_installed_btn_->setCursor(Qt::PointingHandCursor);
    connect(tab_installed_btn_, &QPushButton::clicked, this, &ModelHubPage::showInstalledTab);

    top_row->addWidget(tab_discover_btn_);
    top_row->addWidget(tab_installed_btn_);
    top_row->addStretch(1);

    dir_label_ = new QLabel(this);
    top_row->addWidget(dir_label_);
    root->addLayout(top_row);

    // Search bar
    auto* search_row = new QHBoxLayout();
    search_row->setSpacing(8);
    search_edit_ = new QLineEdit(this);
    search_edit_->setPlaceholderText(QStringLiteral("Search models & quantizations on Hugging Face (e.g. Qwen, Gemma, Llama, Unsloth)..."));
    connect(search_edit_, &QLineEdit::returnPressed, this, &ModelHubPage::startSearch);
    search_btn_ = new QPushButton(QStringLiteral("Search"), this);
    search_btn_->setCursor(Qt::PointingHandCursor);
    search_btn_->setMinimumWidth(92);
    connect(search_btn_, &QPushButton::clicked, this, &ModelHubPage::startSearch);
    search_row->addWidget(search_edit_, 1);
    search_row->addWidget(search_btn_);
    root->addLayout(search_row);

    // Stacked body: 0 = Discover Grid, 1 = Repo Detail, 2 = Installed
    body_stack_ = new QStackedWidget(this);

    // Page 0: Discover Grid
    auto* discover_page = new QWidget(body_stack_);
    auto* discover_v = new QVBoxLayout(discover_page);
    discover_v->setContentsMargins(0, 0, 0, 0);
    discover_v->setSpacing(8);

    grid_status_label_ = new QLabel(QStringLiteral("Top GGUF Models"), discover_page);
    discover_v->addWidget(grid_status_label_);

    grid_scroll_ = new QScrollArea(discover_page);
    grid_scroll_->setWidgetResizable(true);
    grid_scroll_->setFrameShape(QFrame::NoFrame);
    grid_scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    grid_host_ = new QWidget(grid_scroll_);
    grid_layout_ = new QGridLayout(grid_host_);
    grid_layout_->setContentsMargins(0, 0, 6, 8);
    grid_layout_->setSpacing(12);
    grid_layout_->setColumnStretch(0, 1);
    grid_layout_->setColumnStretch(1, 1);
    grid_scroll_->setWidget(grid_host_);
    discover_v->addWidget(grid_scroll_, 1);
    body_stack_->addWidget(discover_page);

    // Page 1: Repo Detail (Play Store App Detail style)
    detail_scroll_ = new QScrollArea(body_stack_);
    detail_scroll_->setWidgetResizable(true);
    detail_scroll_->setFrameShape(QFrame::NoFrame);
    detail_scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    detail_host_ = new QWidget(detail_scroll_);
    auto* detail_v = new QVBoxLayout(detail_host_);
    detail_v->setContentsMargins(0, 0, 8, 12);
    detail_v->setSpacing(14);

    auto* detail_nav = new QHBoxLayout();
    detail_back_btn_ = new QPushButton(QStringLiteral("← All Models"), detail_host_);
    detail_back_btn_->setCursor(Qt::PointingHandCursor);
    connect(detail_back_btn_, &QPushButton::clicked, this, &ModelHubPage::backToDiscoverGrid);
    detail_nav->addWidget(detail_back_btn_);
    detail_nav->addStretch(1);
    detail_v->addLayout(detail_nav);

    auto* hero_card = new QFrame(detail_host_);
    hero_card->setProperty("hubCard", true);
    auto* hero_h = new QHBoxLayout(hero_card);
    hero_h->setContentsMargins(18, 16, 18, 16);
    hero_h->setSpacing(16);

    detail_avatar_ = new QLabel(QStringLiteral("M"), hero_card);
    detail_avatar_->setFixedSize(64, 64);
    detail_avatar_->setAlignment(Qt::AlignCenter);
    hero_h->addWidget(detail_avatar_);

    auto* hero_info = new QVBoxLayout();
    hero_info->setSpacing(4);
    detail_title_ = new QLabel(hero_card);
    detail_author_ = new QLabel(hero_card);
    detail_stats_ = new QLabel(hero_card);
    hero_info->addWidget(detail_title_);
    hero_info->addWidget(detail_author_);
    hero_info->addWidget(detail_stats_);
    hero_h->addLayout(hero_info, 1);
    detail_v->addWidget(hero_card);

    include_mmproj_check_ = new QCheckBox(
        QStringLiteral("Include companion mmproj (vision / audio projector) when downloading"), detail_host_);
    include_mmproj_check_->setChecked(true);
    detail_v->addWidget(include_mmproj_check_);

    detail_status_label_ = new QLabel(detail_host_);
    detail_v->addWidget(detail_status_label_);

    auto* quants_hdr = new QLabel(QStringLiteral("AVAILABLE QUANTIZATIONS"), detail_host_);
    quants_hdr->setProperty("hubSection", true);
    detail_v->addWidget(quants_hdr);

    quants_layout_ = new QVBoxLayout();
    quants_layout_->setSpacing(8);
    detail_v->addLayout(quants_layout_);

    auto* sidecars_hdr = new QLabel(QStringLiteral("COMPANION & DRAFT FILES"), detail_host_);
    sidecars_hdr->setProperty("hubSection", true);
    detail_v->addWidget(sidecars_hdr);

    sidecars_layout_ = new QVBoxLayout();
    sidecars_layout_->setSpacing(8);
    detail_v->addLayout(sidecars_layout_);

    detail_v->addStretch(1);
    detail_scroll_->setWidget(detail_host_);
    body_stack_->addWidget(detail_scroll_);

    // Page 2: Installed Local Models
    auto* installed_page = new QWidget(body_stack_);
    auto* inst_v = new QVBoxLayout(installed_page);
    inst_v->setContentsMargins(0, 0, 0, 0);
    inst_v->setSpacing(10);

    auto* inst_hdr = new QHBoxLayout();
    auto* inst_title = new QLabel(QStringLiteral("Installed Local Models"), installed_page);
    inst_title->setProperty("hubSection", true);
    refresh_local_btn_ = new QPushButton(QStringLiteral("Refresh"), installed_page);
    refresh_local_btn_->setCursor(Qt::PointingHandCursor);
    connect(refresh_local_btn_, &QPushButton::clicked, this, &ModelHubPage::refreshLocalModels);
    inst_hdr->addWidget(inst_title, 1);
    inst_hdr->addWidget(refresh_local_btn_);
    inst_v->addLayout(inst_hdr);

    installed_scroll_ = new QScrollArea(installed_page);
    installed_scroll_->setWidgetResizable(true);
    installed_scroll_->setFrameShape(QFrame::NoFrame);
    installed_scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    installed_host_ = new QWidget(installed_scroll_);
    installed_layout_ = new QVBoxLayout(installed_host_);
    installed_layout_->setContentsMargins(0, 0, 6, 8);
    installed_layout_->setSpacing(10);
    installed_scroll_->setWidget(installed_host_);
    inst_v->addWidget(installed_scroll_, 1);
    body_stack_->addWidget(installed_page);

    root->addWidget(body_stack_, 1);

    // Bottom download bar (shown when downloading or just finished)
    dl_bar_ = new QFrame(this);
    dl_bar_->setProperty("hubCard", true);
    dl_bar_->hide();
    auto* dl_v = new QVBoxLayout(dl_bar_);
    dl_v->setContentsMargins(14, 10, 14, 10);
    dl_v->setSpacing(6);

    auto* dl_top = new QHBoxLayout();
    dl_status_label_ = new QLabel(QStringLiteral("Ready"), dl_bar_);
    dl_status_label_->setWordWrap(true);
    cancel_dl_btn_ = new QPushButton(QStringLiteral("Cancel"), dl_bar_);
    cancel_dl_btn_->setCursor(Qt::PointingHandCursor);
    cancel_dl_btn_->setMinimumWidth(84);
    connect(cancel_dl_btn_, &QPushButton::clicked, this, &ModelHubPage::cancelDownload);
    dl_top->addWidget(dl_status_label_, 1);
    dl_top->addWidget(cancel_dl_btn_);
    dl_v->addLayout(dl_top);

    dl_progress_ = new QProgressBar(dl_bar_);
    dl_progress_->setRange(0, 100);
    dl_progress_->setFixedHeight(8);
    dl_progress_->setTextVisible(false);
    dl_v->addWidget(dl_progress_);
    root->addWidget(dl_bar_);

    connect(theme_, &ThemeManager::themeChanged, this, &ModelHubPage::applyTheme);
    applyTheme();
}

ModelHubPage::~ModelHubPage() {
    destroyed_.store(true);
    if (cancel_dl_flag_) {
        cancel_dl_flag_->store(true);
    }
    joinSearchThread();
    joinFilesThread();
    joinDownloadThread();
}

void ModelHubPage::joinSearchThread() {
    if (search_thread_.joinable()) search_thread_.join();
}

void ModelHubPage::joinFilesThread() {
    if (files_thread_.joinable()) files_thread_.join();
}

void ModelHubPage::joinDownloadThread() {
    if (download_thread_.joinable()) download_thread_.join();
}

void ModelHubPage::setModelsDir(const QString& dir) {
    models_dir_ = dir;
    dir_label_->setText(QStringLiteral("Weights: %1").arg(models_dir_));
    refreshLocalModels();
}

void ModelHubPage::setHfToken(const QString& token) {
    hf_token_ = token;
}

void ModelHubPage::ensureInitialModelsLoaded() {
    if (initial_loaded_) return;
    initial_loaded_ = true;
    startSearch();
}

void ModelHubPage::showDiscoverTab() {
    tab_discover_btn_->setChecked(true);
    tab_installed_btn_->setChecked(false);
    body_stack_->setCurrentIndex(active_repo_idx_ >= 0 ? 1 : 0);
}

void ModelHubPage::showInstalledTab() {
    tab_discover_btn_->setChecked(false);
    tab_installed_btn_->setChecked(true);
    refreshLocalModels();
    body_stack_->setCurrentIndex(2);
}

void ModelHubPage::backToDiscoverGrid() {
    active_repo_idx_ = -1;
    body_stack_->setCurrentIndex(0);
}

void ModelHubPage::refreshLocalModels() {
    local_models_ = ciel::engine::scan_local_gguf_models(models_dir_.toStdString());
    rebuildInstalledList();
}

void ModelHubPage::rebuildInstalledList() {
    clearLayout(installed_layout_);
    const auto& pal = theme_->palette();

    if (local_models_.empty()) {
        auto* empty = new QLabel(QStringLiteral("No local GGUF models found in %1").arg(models_dir_), installed_host_);
        empty->setStyleSheet(QStringLiteral("color: %1; padding: 20px;").arg(pal.textMuted.name()));
        installed_layout_->addWidget(empty);
        installed_layout_->addStretch(1);
        return;
    }

    for (const auto& m : local_models_) {
        const QString name = QString::fromStdString(m.repo_hint.empty() ? m.filename : m.repo_hint);
        auto* card = new QFrame(installed_host_);
        card->setProperty("hubCard", true);
        auto* h = new QHBoxLayout(card);
        h->setContentsMargins(14, 12, 14, 12);
        h->setSpacing(12);

        const QColor av_col = avatarColorForRepo(name);
        auto* av = new QLabel(name.left(1).toUpper(), card);
        av->setFixedSize(42, 42);
        av->setAlignment(Qt::AlignCenter);
        av->setStyleSheet(QStringLiteral(
            "background-color: %1; color: #ffffff; border-radius: 10px; font-size: 17px; font-weight: 700;"
        ).arg(av_col.name()));
        h->addWidget(av);

        auto* info = new QVBoxLayout();
        info->setSpacing(3);
        auto* title = new QLabel(name, card);
        title->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
        QString meta = formatBytes(m.size_bytes);
        if (!m.quant_hint.empty()) meta += QStringLiteral("  ·  %1").arg(QString::fromStdString(m.quant_hint));
        if (!m.mmproj_path.empty()) meta += QStringLiteral("  ·  + Vision/mmproj");
        auto* sub = new QLabel(meta, card);
        sub->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textSecondary.name()));
        info->addWidget(title);
        info->addWidget(sub);
        h->addLayout(info, 1);

        auto* load_btn = new QPushButton(QStringLiteral("Load in Host"), card);
        load_btn->setCursor(Qt::PointingHandCursor);
        load_btn->setMinimumWidth(112);
        load_btn->setProperty("primaryBtn", true);
        const QString mp = QString::fromStdString(m.path);
        const QString mmp = QString::fromStdString(m.mmproj_path);
        connect(load_btn, &QPushButton::clicked, this, [this, mp, mmp]() {
            emit loadModelRequested(mp, mmp);
        });
        h->addWidget(load_btn);

        installed_layout_->addWidget(card);
    }
    installed_layout_->addStretch(1);
    applyTheme();
}

void ModelHubPage::startSearch() {
    joinSearchThread();
    active_repo_idx_ = -1;
    tab_discover_btn_->setChecked(true);
    tab_installed_btn_->setChecked(false);
    body_stack_->setCurrentIndex(0);

    const std::string q = search_edit_->text().trimmed().toStdString();
    search_btn_->setEnabled(false);
    grid_status_label_->setText(q.empty()
        ? QStringLiteral("Loading popular GGUF models from Hugging Face...")
        : QStringLiteral("Searching Hugging Face for \"%1\"...").arg(QString::fromStdString(q)));

    QPointer<ModelHubPage> self(this);
    search_thread_ = std::thread([self, q, this]() {
        ciel::HttpClient http;
        std::string err;
        auto results = ciel::engine::search_hf_gguf_models(http, q, 40, &err);
        if (destroyed_.load()) return;
        QMetaObject::invokeMethod(self, [self, q, results = std::move(results), err = std::move(err)]() {
            if (!self) return;
            self->search_btn_->setEnabled(true);
            self->repos_ = results;
            self->rebuildRepoGrid();
            if (!err.empty()) {
                self->grid_status_label_->setText(QString::fromStdString(err));
            } else {
                self->grid_status_label_->setText(q.empty()
                    ? QStringLiteral("Popular GGUF Models (%1)").arg(self->repos_.size())
                    : QStringLiteral("Search Results (%1)").arg(self->repos_.size()));
            }
        }, Qt::QueuedConnection);
    });
}

void ModelHubPage::rebuildRepoGrid() {
    clearLayout(grid_layout_);
    const auto& pal = theme_->palette();

    for (size_t i = 0; i < repos_.size(); ++i) {
        const auto& r = repos_[i];
        const QString fullId = QString::fromStdString(r.id);
        QString author, name;
        splitRepoId(fullId, author, name);

        auto* card = new QFrame(grid_host_);
        card->setProperty("hubCard", true);
        card->setCursor(Qt::PointingHandCursor);
        auto* v = new QVBoxLayout(card);
        v->setContentsMargins(14, 12, 14, 12);
        v->setSpacing(8);

        auto* top = new QHBoxLayout();
        top->setSpacing(12);

        const QColor av_col = avatarColorForRepo(fullId);
        auto* av = new QLabel(name.left(1).toUpper(), card);
        av->setFixedSize(44, 44);
        av->setAlignment(Qt::AlignCenter);
        av->setStyleSheet(QStringLiteral(
            "background-color: %1; color: #ffffff; border-radius: 11px; font-size: 18px; font-weight: 700;"
        ).arg(av_col.name()));
        top->addWidget(av);

        auto* title_col = new QVBoxLayout();
        title_col->setSpacing(2);
        auto* title_lbl = new QLabel(name, card);
        title_lbl->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
        title_lbl->setWordWrap(false);
        auto* author_lbl = new QLabel(QStringLiteral("by %1").arg(author), card);
        author_lbl->setStyleSheet(QStringLiteral("font-size: 11.5px; color: %1;").arg(pal.textSecondary.name()));
        title_col->addWidget(title_lbl);
        title_col->addWidget(author_lbl);
        top->addLayout(title_col, 1);

        auto* open_btn = new QPushButton(QStringLiteral("Get"), card);
        open_btn->setCursor(Qt::PointingHandCursor);
        open_btn->setFixedWidth(64);
        open_btn->setProperty("primaryBtn", true);
        const int idx = static_cast<int>(i);
        connect(open_btn, &QPushButton::clicked, this, [this, idx]() {
            openRepoDetail(idx);
        });
        top->addWidget(open_btn);
        v->addLayout(top);

        auto* meta_lbl = new QLabel(
            QStringLiteral("↓ %1 downloads   ·   ♥ %2 likes")
                .arg(formatCompactCount(r.downloads), formatCompactCount(r.likes)),
            card);
        meta_lbl->setStyleSheet(QStringLiteral("font-size: 11.5px; color: %1;").arg(pal.textMuted.name()));
        v->addWidget(meta_lbl);

        const int row = static_cast<int>(i / 2);
        const int col = static_cast<int>(i % 2);
        grid_layout_->addWidget(card, row, col);
    }

    const int spacerRow = static_cast<int>((repos_.size() + 1) / 2);
    grid_layout_->setRowStretch(spacerRow, 1);
    applyTheme();
}

void ModelHubPage::openRepoDetail(int repoIndex) {
    if (repoIndex < 0 || static_cast<size_t>(repoIndex) >= repos_.size()) return;
    joinFilesThread();

    active_repo_idx_ = repoIndex;
    const auto& r = repos_[static_cast<size_t>(repoIndex)];
    active_repo_id_ = QString::fromStdString(r.id);

    QString author, name;
    splitRepoId(active_repo_id_, author, name);

    const QColor av_col = avatarColorForRepo(active_repo_id_);
    detail_avatar_->setText(name.left(1).toUpper());
    detail_avatar_->setStyleSheet(QStringLiteral(
        "background-color: %1; color: #ffffff; border-radius: 14px; font-size: 24px; font-weight: 700;"
    ).arg(av_col.name()));
    detail_title_->setText(name);
    detail_author_->setText(QStringLiteral("by %1  ·  %2").arg(author, active_repo_id_));
    detail_stats_->setText(QStringLiteral("↓ %1 downloads  ·  ♥ %2 likes")
        .arg(formatCompactCount(r.downloads), formatCompactCount(r.likes)));
    detail_status_label_->setText(QStringLiteral("Loading available quantizations..."));

    quant_groups_.clear();
    sidecar_files_.clear();
    clearLayout(quants_layout_);
    clearLayout(sidecars_layout_);
    body_stack_->setCurrentIndex(1);

    const std::string repo = active_repo_id_.toStdString();
    const std::string token = hf_token_.toStdString();
    QPointer<ModelHubPage> self(this);
    files_thread_ = std::thread([self, repo, token, this]() {
        ciel::HttpClient http;
        std::string err;
        auto files = ciel::engine::list_hf_repo_gguf_files(http, repo, token, &err);
        if (destroyed_.load()) return;
        QMetaObject::invokeMethod(self, [self, repo, files = std::move(files), err = std::move(err)]() {
            if (!self || self->active_repo_id_.toStdString() != repo) return;
            self->repo_files_ = files;

            QMap<QString, QuantGroup> grouped;
            QStringList order;
            self->sidecar_files_.clear();

            for (const auto& f : self->repo_files_) {
                if (isSidecarEntry(f)) {
                    self->sidecar_files_.push_back(f);
                    continue;
                }
                const QString q = f.quant_hint.empty()
                    ? QFileInfo(QString::fromStdString(f.path)).completeBaseName()
                    : QString::fromStdString(f.quant_hint);
                if (!grouped.contains(q)) {
                    QuantGroup g;
                    g.quantName = q;
                    g.isRecommended = (q == QLatin1String("Q4_K_M") || q == QLatin1String("Q5_K_M"));
                    grouped.insert(q, g);
                    order.push_back(q);
                }
                grouped[q].totalBytes += f.size_bytes;
                grouped[q].files.push_back(f);
            }

            self->quant_groups_.clear();
            for (const QString& q : order) {
                self->quant_groups_.push_back(grouped.value(q));
            }
            self->rebuildDetailView();

            if (!err.empty()) {
                self->detail_status_label_->setText(QString::fromStdString(err));
            } else {
                self->detail_status_label_->setText(
                    QStringLiteral("%1 quantizations available (%2 total GGUF files)")
                        .arg(self->quant_groups_.size())
                        .arg(self->repo_files_.size()));
            }
        }, Qt::QueuedConnection);
    });
}

void ModelHubPage::rebuildDetailView() {
    clearLayout(quants_layout_);
    clearLayout(sidecars_layout_);
    const auto& pal = theme_->palette();

    for (size_t i = 0; i < quant_groups_.size(); ++i) {
        const auto& g = quant_groups_[i];
        auto* row_card = new QFrame(detail_host_);
        row_card->setProperty("hubCard", true);
        auto* h = new QHBoxLayout(row_card);
        h->setContentsMargins(14, 10, 14, 10);
        h->setSpacing(12);

        auto* info = new QVBoxLayout();
        info->setSpacing(2);

        auto* title_row = new QHBoxLayout();
        title_row->setSpacing(8);
        auto* q_lbl = new QLabel(g.quantName, row_card);
        q_lbl->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
        title_row->addWidget(q_lbl);
        if (g.isRecommended) {
            auto* rec = new QLabel(QStringLiteral("Recommended"), row_card);
            rec->setStyleSheet(QStringLiteral(
                "background-color: %1; color: %2; border-radius: 6px; padding: 2px 7px; font-size: 10.5px; font-weight: 600;"
            ).arg(ThemeManager::withAlpha(pal.toolColor, 0.18).name(QColor::HexArgb), pal.toolColor.name()));
            title_row->addWidget(rec);
        }
        title_row->addStretch(1);
        info->addLayout(title_row);

        const QString shard_info = g.files.size() > 1
            ? QStringLiteral("%1  ·  %2 shards").arg(formatBytes(g.totalBytes)).arg(g.files.size())
            : formatBytes(g.totalBytes);
        auto* sub = new QLabel(shard_info, row_card);
        sub->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textSecondary.name()));
        info->addWidget(sub);
        h->addLayout(info, 1);

        auto* dl_btn = new QPushButton(QStringLiteral("Download"), row_card);
        dl_btn->setCursor(Qt::PointingHandCursor);
        dl_btn->setMinimumWidth(104);
        dl_btn->setProperty("primaryBtn", true);
        connect(dl_btn, &QPushButton::clicked, this, [this, g]() {
            startDownloadGroup(g);
        });
        h->addWidget(dl_btn);

        quants_layout_->addWidget(row_card);
    }

    if (sidecar_files_.empty()) {
        auto* none_lbl = new QLabel(QStringLiteral("No companion mmproj or draft files in this repository."), detail_host_);
        none_lbl->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textMuted.name()));
        sidecars_layout_->addWidget(none_lbl);
    } else {
        for (const auto& sf : sidecar_files_) {
            auto* row_card = new QFrame(detail_host_);
            row_card->setProperty("hubCard", true);
            auto* h = new QHBoxLayout(row_card);
            h->setContentsMargins(14, 9, 14, 9);
            h->setSpacing(12);

            auto* lbl = new QLabel(QStringLiteral("%1  (%2)")
                .arg(QString::fromStdString(sf.path), formatBytes(sf.size_bytes)), row_card);
            lbl->setStyleSheet(QStringLiteral("font-size: 12.5px; color: %1;").arg(pal.textPrimary.name()));
            h->addWidget(lbl, 1);

            QuantGroup single;
            single.quantName = QFileInfo(QString::fromStdString(sf.path)).fileName();
            single.totalBytes = sf.size_bytes;
            single.files.push_back(sf);
            auto* dl_btn = new QPushButton(QStringLiteral("Download"), row_card);
            dl_btn->setCursor(Qt::PointingHandCursor);
            dl_btn->setMinimumWidth(104);
            connect(dl_btn, &QPushButton::clicked, this, [this, single]() {
                startDownloadGroup(single);
            });
            h->addWidget(dl_btn);
            sidecars_layout_->addWidget(row_card);
        }
    }

    applyTheme();
}

void ModelHubPage::startDownloadGroup(const QuantGroup& group) {
    if (group.files.empty() || active_repo_id_.isEmpty()) return;

    joinDownloadThread();
    const std::string repo = active_repo_id_.toStdString();
    const std::string token = hf_token_.toStdString();

    std::vector<ciel::engine::HfFileEntry> queue = group.files;
    if (include_mmproj_check_->isChecked()) {
        for (const auto& sf : sidecar_files_) {
            if (sf.is_mmproj) {
                queue.push_back(sf);
                break;
            }
        }
    }

    QString safe_sub = active_repo_id_;
    safe_sub.replace(QLatin1Char('/'), QLatin1Char('_'));
    const std::string dest_dir = (std::filesystem::path(models_dir_.toStdString()) / safe_sub.toStdString()).string();

    cancel_dl_flag_ = std::make_shared<std::atomic<bool>>(false);
    auto cancel_flag = cancel_dl_flag_;

    dl_bar_->show();
    cancel_dl_btn_->setEnabled(true);
    dl_progress_->setValue(0);
    dl_status_label_->setText(QStringLiteral("Downloading %1 (%2 files)...")
        .arg(group.quantName)
        .arg(queue.size()));

    QPointer<ModelHubPage> self(this);
    download_thread_ = std::thread([self, repo, queue = std::move(queue), dest_dir, token, cancel_flag, qname = group.quantName, this]() {
        bool all_ok = true;
        std::string last_saved, last_err;
        const size_t total_files = queue.size();

        for (size_t idx = 0; idx < total_files; ++idx) {
            if (cancel_flag->load()) {
                all_ok = false;
                last_err = "Cancelled";
                break;
            }
            const auto& entry = queue[idx];
            std::string saved, err;
            const bool ok = ciel::engine::download_hf_file(
                repo,
                entry.path,
                dest_dir,
                token,
                [self, cancel_flag, idx, total_files, qname](const ciel::engine::DownloadProgress& dp) {
                    if (cancel_flag->load()) return;
                    const int file_pct = dp.total_bytes > 0
                        ? static_cast<int>((dp.bytes_downloaded * 100ULL) / dp.total_bytes)
                        : 0;
                    const double mib_s = dp.speed_bytes_per_sec / (1024.0 * 1024.0);
                    QMetaObject::invokeMethod(self, [self, file_pct, dp, mib_s, idx, total_files, qname]() {
                        if (!self) return;
                        self->dl_progress_->setValue(std::clamp(file_pct, 0, 100));
                        self->dl_status_label_->setText(
                            QStringLiteral("Downloading %1 (file %2/%3): %4 / %5 (%6 MiB/s)")
                                .arg(qname)
                                .arg(idx + 1)
                                .arg(total_files)
                                .arg(formatBytes(dp.bytes_downloaded),
                                     dp.total_bytes > 0 ? formatBytes(dp.total_bytes) : QStringLiteral("?"))
                                .arg(mib_s, 0, 'f', 1));
                    }, Qt::QueuedConnection);
                },
                [cancel_flag]() { return cancel_flag->load(); },
                &saved,
                &err);
            if (!ok) {
                all_ok = false;
                last_err = err.empty() ? "Download failed" : err;
                break;
            }
            last_saved = saved;
        }

        if (destroyed_.load()) return;
        QMetaObject::invokeMethod(self, [self, all_ok, last_saved, last_err, qname]() {
            if (!self) return;
            self->cancel_dl_btn_->setEnabled(false);
            if (all_ok) {
                self->dl_progress_->setValue(100);
                self->dl_status_label_->setText(QStringLiteral("Installed %1 to %2")
                    .arg(qname, QString::fromStdString(last_saved)));
                self->refreshLocalModels();
                emit self->modelsChanged();
            } else {
                self->dl_status_label_->setText(QString::fromStdString(last_err));
            }
        }, Qt::QueuedConnection);
    });
}

void ModelHubPage::cancelDownload() {
    if (cancel_dl_flag_) {
        cancel_dl_flag_->store(true);
    }
    cancel_dl_btn_->setEnabled(false);
    dl_status_label_->setText(QStringLiteral("Cancelling download..."));
}

void ModelHubPage::applyTheme() {
    const auto& pal = theme_->palette();
    setStyleSheet(QStringLiteral(R"(
        QWidget { background-color: %1; color: %2; font-size: 13px; }
        QFrame[hubCard="true"] {
            background-color: %3;
            border: 1px solid %4;
            border-radius: 12px;
        }
        QLabel[hubSection="true"] {
            font-size: 10.5px;
            font-weight: 700;
            letter-spacing: 0.6px;
            color: %5;
        }
        QLineEdit {
            background-color: %3;
            color: %2;
            border: 1px solid %4;
            border-radius: 10px;
            padding: 8px 12px;
        }
        QPushButton {
            background-color: %3;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 12px;
            font-weight: 500;
        }
        QPushButton:hover { background-color: %6; }
        QPushButton:checked {
            background-color: %7;
            border-color: %8;
            color: %8;
            font-weight: 600;
        }
        QPushButton[primaryBtn="true"] {
            background-color: %8;
            color: %9;
            border: none;
            font-weight: 600;
        }
        QPushButton[primaryBtn="true"]:hover {
            background-color: %10;
        }
        QProgressBar {
            background-color: %4;
            border: none;
            border-radius: 4px;
        }
        QProgressBar::chunk {
            background-color: %8;
            border-radius: 4px;
        }
    )").arg(pal.windowBg.name(),
            pal.textPrimary.name(),
            pal.elevatedBg.name(),
            pal.borderSubtle.name(),
            pal.textMuted.name(),
            pal.hoverBg.name(),
            ThemeManager::withAlpha(pal.accent, 0.16).name(QColor::HexArgb),
            pal.accent.name(),
            pal.accentText.name(),
            pal.accentHover.name()));

    title_label_->setStyleSheet(QStringLiteral("font-size: 19px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
    dir_label_->setStyleSheet(QStringLiteral("font-size: 11px; color: %1;").arg(pal.textMuted.name()));
    grid_status_label_->setStyleSheet(QStringLiteral("font-size: 12px; font-weight: 600; color: %1;").arg(pal.textSecondary.name()));
    detail_title_->setStyleSheet(QStringLiteral("font-size: 18px; font-weight: 700; color: %1;").arg(pal.textPrimary.name()));
    detail_author_->setStyleSheet(QStringLiteral("font-size: 12.5px; color: %1;").arg(pal.textSecondary.name()));
    detail_stats_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textMuted.name()));
    detail_status_label_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textSecondary.name()));
    dl_status_label_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textPrimary.name()));
}

} // namespace ciel::studio
