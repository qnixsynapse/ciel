#include "widgets/settings_page.hpp"

#include "agent.hpp"
#include "service/autostart_manager.hpp"

#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace ciel::studio {

SettingsPage::SettingsPage(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Sticky Header (remains visible when scrolling down to Background & Startup)
    auto* hdr_bar = new QWidget(this);
    auto* hdr_outer = new QHBoxLayout(hdr_bar);
    hdr_outer->setContentsMargins(24, 18, 24, 12);
    hdr_outer->addStretch(0);

    auto* hdr_col = new QWidget(hdr_bar);
    hdr_col->setMaximumWidth(640);
    hdr_col->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto* hdr_row = new QHBoxLayout(hdr_col);
    hdr_row->setContentsMargins(0, 0, 0, 0);

    back_btn_ = new QPushButton(QStringLiteral("← Back to chat"), hdr_col);
    back_btn_->setCursor(Qt::PointingHandCursor);
    connect(back_btn_, &QPushButton::clicked, this, &SettingsPage::backRequested);

    auto* title = new QLabel(QStringLiteral("Settings"), hdr_col);
    title->setStyleSheet(QStringLiteral("font-size: 20px; font-weight: 600;"));

    save_btn_ = new QPushButton(QStringLiteral("Save Changes"), hdr_col);
    save_btn_->setCursor(Qt::PointingHandCursor);
    connect(save_btn_, &QPushButton::clicked, this, &SettingsPage::handleSave);

    hdr_row->addWidget(back_btn_);
    hdr_row->addSpacing(12);
    hdr_row->addWidget(title, 1);
    hdr_row->addWidget(save_btn_);
    hdr_outer->addWidget(hdr_col, 1);
    hdr_outer->addStretch(0);
    root->addWidget(hdr_bar);

    auto* scroll = new QScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* content = new QWidget(scroll);
    auto* center_h = new QHBoxLayout(content);
    center_h->setContentsMargins(24, 6, 24, 32);
    center_h->addStretch(0);

    auto* col = new QWidget(content);
    col->setMaximumWidth(640);
    col->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto* col_lay = new QVBoxLayout(col);
    col_lay->setContentsMargins(0, 0, 0, 0);
    col_lay->setSpacing(18);

    auto makeSection = [&](const QString& heading) {
        auto* card = new QFrame(col);
        card->setObjectName(QStringLiteral("settingsCard"));
        auto* card_lay = new QVBoxLayout(card);
        card_lay->setContentsMargins(18, 16, 18, 16);
        card_lay->setSpacing(12);

        auto* h_lbl = new QLabel(heading, card);
        h_lbl->setStyleSheet(QStringLiteral("font-size: 13px; font-weight: 600;"));
        card_lay->addWidget(h_lbl);

        auto* form = new QFormLayout();
        form->setSpacing(10);
        form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        card_lay->addLayout(form);
        col_lay->addWidget(card);
        return form;
    };

    // 1. Appearance
    auto* app_form = makeSection(QStringLiteral("Appearance"));
    theme_combo_ = new QComboBox(col);
    theme_combo_->addItem(QStringLiteral("Auto (System)"), static_cast<int>(ThemePreference::Auto));
    theme_combo_->addItem(QStringLiteral("Dark"), static_cast<int>(ThemePreference::Dark));
    theme_combo_->addItem(QStringLiteral("Light"), static_cast<int>(ThemePreference::Light));
    connect(theme_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
        const auto pref = static_cast<ThemePreference>(theme_combo_->itemData(idx).toInt());
        theme_->setPreference(pref);
    });

    auto* accent_row_widget = new QWidget(col);
    auto* accent_row_lay = new QHBoxLayout(accent_row_widget);
    accent_row_lay->setContentsMargins(0, 0, 0, 0);
    accent_row_lay->setSpacing(10);

    accent_combo_ = new QComboBox(accent_row_widget);
    const std::array<AccentPreset, 5> presets = {{
        AccentPreset::System,
        AccentPreset::Breeze,
        AccentPreset::Violet,
        AccentPreset::Emerald,
        AccentPreset::Amber
    }};
    for (const auto p : presets) {
        accent_combo_->addItem(ThemeManager::presetName(p), static_cast<int>(p));
    }
    connect(accent_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
        const auto p = static_cast<AccentPreset>(accent_combo_->itemData(idx).toInt());
        theme_->setAccentPreset(p);
    });
    accent_row_lay->addWidget(accent_combo_, 1);

    for (size_t i = 0; i < presets.size(); ++i) {
        auto* dot = new QPushButton(accent_row_widget);
        dot->setFixedSize(16, 16);
        dot->setCursor(Qt::PointingHandCursor);
        dot->setToolTip(ThemeManager::presetName(presets[i]));
        accent_dots_[i] = {presets[i], dot};
        connect(dot, &QPushButton::clicked, this, [this, p = presets[i]]() {
            theme_->setAccentPreset(p);
            const int idx = accent_combo_->findData(static_cast<int>(p));
            if (idx >= 0) accent_combo_->setCurrentIndex(idx);
        });
        accent_row_lay->addWidget(dot);
    }

    hide_sidebar_check_ = new QCheckBox(QStringLiteral("Hide sidebar by default"), col);

    app_form->addRow(QStringLiteral("Theme"), theme_combo_);
    app_form->addRow(QStringLiteral("Accent Color"), accent_row_widget);
    app_form->addRow(QString(), hide_sidebar_check_);

    // 2. Local AI Engine (Built-in Ciel Host)
    auto* inf_form = makeSection(QStringLiteral("Local AI Engine (Built-in Ciel Host)"));

    model_edit_ = new QLineEdit(col);
    model_edit_->setPlaceholderText(QStringLiteral("Auto-detect from loaded GGUF"));

    auto* models_dir_row = new QWidget(col);
    auto* models_dir_lay = new QHBoxLayout(models_dir_row);
    models_dir_lay->setContentsMargins(0, 0, 0, 0);
    models_dir_lay->setSpacing(6);
    models_dir_edit_ = new QLineEdit(models_dir_row);
    models_dir_edit_->setPlaceholderText(QString::fromStdString(ciel::default_models_dir()));
    models_dir_browse_btn_ = new QPushButton(QStringLiteral("Browse..."), models_dir_row);
    open_hub_btn_ = new QPushButton(QStringLiteral("Model Hub..."), models_dir_row);
    connect(models_dir_browse_btn_, &QPushButton::clicked, this, [this]() {
        const QString start_dir = models_dir_edit_->text().trimmed().isEmpty()
            ? QString::fromStdString(ciel::default_models_dir())
            : models_dir_edit_->text().trimmed();
        const QString picked = QFileDialog::getExistingDirectory(
            this, QStringLiteral("Select GGUF Models Folder"), start_dir);
        if (!picked.isEmpty()) {
            models_dir_edit_->setText(picked);
        }
    });
    connect(open_hub_btn_, &QPushButton::clicked, this, &SettingsPage::modelHubRequested);
    models_dir_lay->addWidget(models_dir_edit_, 1);
    models_dir_lay->addWidget(models_dir_browse_btn_);
    models_dir_lay->addWidget(open_hub_btn_);

    effort_combo_ = new QComboBox(col);
    effort_combo_->addItem(QStringLiteral("Server Default"), QStringLiteral(""));
    effort_combo_->addItem(QStringLiteral("Off (none)"), QStringLiteral("none"));
    effort_combo_->addItem(QStringLiteral("Minimal"), QStringLiteral("minimal"));
    effort_combo_->addItem(QStringLiteral("Low"), QStringLiteral("low"));
    effort_combo_->addItem(QStringLiteral("Medium"), QStringLiteral("medium"));
    effort_combo_->addItem(QStringLiteral("High"), QStringLiteral("high"));
    effort_combo_->addItem(QStringLiteral("Extra High (xhigh)"), QStringLiteral("xhigh"));
    effort_combo_->addItem(QStringLiteral("Max"), QStringLiteral("max"));

    ctx_spin_ = new QSpinBox(col);
    ctx_spin_->setRange(0, 1048576);
    ctx_spin_->setSingleStep(4096);
    ctx_spin_->setSpecialValueText(QStringLiteral("Auto (FitPlanner)"));

    slot_save_enabled_check_ = new QCheckBox(
        QStringLiteral("Save and restore KV slot state on idle/resume"), col);
    slot_save_path_edit_ = new QLineEdit(col);
    slot_save_path_edit_->setPlaceholderText(QStringLiteral("Optional local dir matching --slot-save-path"));
    slot_save_min_tokens_spin_ = new QSpinBox(col);
    slot_save_min_tokens_spin_->setRange(0, 1048576);
    slot_save_min_tokens_spin_->setSingleStep(512);
    slot_save_min_tokens_spin_->setSuffix(QStringLiteral(" tokens"));
    auto* slot_hint = new QLabel(
        QStringLiteral("Runs on an isolated ephemeral loopback port secured with a per-session API key."),
        col);
    slot_hint->setWordWrap(true);
    slot_hint->setObjectName(QStringLiteral("settingsHint"));

    inf_form->addRow(QStringLiteral("GGUF Models Folder"), models_dir_row);
    inf_form->addRow(QStringLiteral("Active Model"), model_edit_);
    inf_form->addRow(QStringLiteral("Reasoning Effort"), effort_combo_);
    inf_form->addRow(QStringLiteral("Context Length"), ctx_spin_);
    inf_form->addRow(QStringLiteral("KV Slot Save"), slot_save_enabled_check_);
    inf_form->addRow(QStringLiteral("Slot Save Path"), slot_save_path_edit_);
    inf_form->addRow(QStringLiteral("Min Prompt Tokens"), slot_save_min_tokens_spin_);

    override_fit_check_ = new QCheckBox(
        QStringLiteral("Override FitPlanner auto-fitting using llama-server.env & model_def.ini"), col);

    auto* env_row = new QWidget(col);
    auto* env_lay = new QHBoxLayout(env_row);
    env_lay->setContentsMargins(0, 0, 0, 0);
    env_lay->setSpacing(6);
    llama_env_edit_ = new QLineEdit(env_row);
    llama_env_edit_->setPlaceholderText(QStringLiteral("Optional ~/.config/llama-server.env"));
    llama_env_browse_btn_ = new QPushButton(QStringLiteral("Browse..."), env_row);
    connect(llama_env_browse_btn_, &QPushButton::clicked, this, [this]() {
        const QString start_dir = QDir::homePath() + QStringLiteral("/.config");
        const QString picked = QFileDialog::getOpenFileName(
            this, QStringLiteral("Select llama-server.env"), start_dir,
            QStringLiteral("Env files (*.env);;All files (*)"));
        if (!picked.isEmpty()) {
            llama_env_edit_->setText(picked);
        }
    });
    env_lay->addWidget(llama_env_edit_, 1);
    env_lay->addWidget(llama_env_browse_btn_);

    auto* preset_row = new QWidget(col);
    auto* preset_lay = new QHBoxLayout(preset_row);
    preset_lay->setContentsMargins(0, 0, 0, 0);
    preset_lay->setSpacing(6);
    llama_preset_edit_ = new QLineEdit(preset_row);
    llama_preset_edit_->setPlaceholderText(QStringLiteral("Optional ~/.config/model_def.ini"));
    llama_preset_browse_btn_ = new QPushButton(QStringLiteral("Browse..."), preset_row);
    connect(llama_preset_browse_btn_, &QPushButton::clicked, this, [this]() {
        const QString start_dir = QDir::homePath() + QStringLiteral("/.config");
        const QString picked = QFileDialog::getOpenFileName(
            this, QStringLiteral("Select model_def.ini"), start_dir,
            QStringLiteral("INI files (*.ini);;All files (*)"));
        if (!picked.isEmpty()) {
            llama_preset_edit_->setText(picked);
        }
    });
    preset_lay->addWidget(llama_preset_edit_, 1);
    preset_lay->addWidget(llama_preset_browse_btn_);

    import_llama_cfg_btn_ = new QPushButton(
        QStringLiteral("Import ~/.config/llama-server.env && model_def.ini"), col);
    import_llama_cfg_btn_->setCursor(Qt::PointingHandCursor);
    connect(import_llama_cfg_btn_, &QPushButton::clicked, this, [this]() {
        const QString cfg_dir = QDir::homePath() + QStringLiteral("/.config");
        const QString def_env = cfg_dir + QStringLiteral("/llama-server.env");
        const QString def_ini = cfg_dir + QStringLiteral("/model_def.ini");
        QStringList found;
        if (QFileInfo::exists(def_env)) {
            llama_env_edit_->setText(def_env);
            found << QStringLiteral("llama-server.env");
            QFile f(def_env);
            if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                while (!f.atEnd()) {
                    const QString line = QString::fromUtf8(f.readLine()).trimmed();
                    if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) continue;
                    const qsizetype eq = line.indexOf(QLatin1Char('='));
                    if (eq <= 0) continue;
                    const QString k = line.left(eq).trimmed();
                    const QString v = line.mid(eq + 1).trimmed();
                    if (k == QLatin1String("LLAMA_ARG_MODELS_DIR") && !v.isEmpty()) {
                        models_dir_edit_->setText(v);
                    } else if (k == QLatin1String("LLAMA_ARG_MODELS_PRESET") && !v.isEmpty() && QFileInfo::exists(v)) {
                        llama_preset_edit_->setText(v);
                        if (!found.contains(QStringLiteral("model_def.ini"))) {
                            found << QFileInfo(v).fileName();
                        }
                    } else if (k == QLatin1String("LLAMA_ARG_SLOT_SAVE_PATH") && !v.isEmpty()) {
                        slot_save_path_edit_->setText(v);
                    }
                }
            }
        }
        if (QFileInfo::exists(def_ini) && llama_preset_edit_->text().trimmed().isEmpty()) {
            llama_preset_edit_->setText(def_ini);
            found << QStringLiteral("model_def.ini");
        }
        if (found.isEmpty()) {
            emit noticeRequested(QStringLiteral("No ~/.config/llama-server.env or model_def.ini found."));
        } else {
            override_fit_check_->setChecked(true);
            emit noticeRequested(QStringLiteral("Imported %1 (click Save to apply).").arg(found.join(QStringLiteral(", "))));
        }
    });

    inf_form->addRow(QStringLiteral("Override Auto-Fit"), override_fit_check_);
    inf_form->addRow(QStringLiteral("llama-server.env"), env_row);
    inf_form->addRow(QStringLiteral("model_def.ini"), preset_row);
    inf_form->addRow(QString(), import_llama_cfg_btn_);
    inf_form->addRow(QString(), slot_hint);

    // 2a. External / Third-Party OpenAI-Compatible Endpoints
    auto* ext_form = makeSection(QStringLiteral("External / Third-Party Endpoints"));
    provider_combo_ = new QComboBox(col);
    provider_combo_->addItem(QStringLiteral("Built-in Ciel Host (Local llama.cpp)"), QStringLiteral("llama"));
    provider_combo_->addItem(QStringLiteral("Third-Party OpenAI-Compatible Endpoint"), QStringLiteral("openai"));
    provider_combo_->addItem(QStringLiteral("Remote llama.cpp Server"), QStringLiteral("llama-remote"));

    url_edit_ = new QLineEdit(col);
    url_edit_->setPlaceholderText(QStringLiteral("https://api.openai.com/v1 or custom endpoint"));

    api_key_edit_ = new QLineEdit(col);
    api_key_edit_->setEchoMode(QLineEdit::Password);
    api_key_edit_->setPlaceholderText(QStringLiteral("Optional Bearer API key (auto-generated for Ciel Host)"));

    hf_token_edit_ = new QLineEdit(col);
    hf_token_edit_->setEchoMode(QLineEdit::Password);
    hf_token_edit_->setPlaceholderText(QStringLiteral("Optional Hugging Face token for gated models"));

    remote_ctx_spin_ = new QSpinBox(col);
    remote_ctx_spin_->setRange(0, 1048576);
    remote_ctx_spin_->setSingleStep(4096);
    remote_ctx_spin_->setSpecialValueText(QStringLiteral("Auto-detect"));

    auto updateEndpointInputs = [this]() {
        const bool is_external = (provider_combo_->currentData().toString() != QStringLiteral("llama"));
        url_edit_->setEnabled(is_external);
        api_key_edit_->setEnabled(is_external);
        remote_ctx_spin_->setEnabled(is_external);
    };
    connect(provider_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [updateEndpointInputs](int) { updateEndpointInputs(); });

    ext_form->addRow(QStringLiteral("Backend Mode"), provider_combo_);
    ext_form->addRow(QStringLiteral("Endpoint URL"), url_edit_);
    ext_form->addRow(QStringLiteral("API Key"), api_key_edit_);
    ext_form->addRow(QStringLiteral("Context Length Override"), remote_ctx_spin_);
    ext_form->addRow(QStringLiteral("HF Hub Token"), hf_token_edit_);

    // 2b. Sampling (everything else is autonomously adjusted by Ciel FitPlanner)
    auto* samp_form = makeSection(QStringLiteral("Sampling"));
    sampler_temp_spin_ = new QDoubleSpinBox(col);
    sampler_temp_spin_->setRange(0.0, 2.0);
    sampler_temp_spin_->setSingleStep(0.05);
    sampler_temp_spin_->setDecimals(2);

    sampler_top_p_spin_ = new QDoubleSpinBox(col);
    sampler_top_p_spin_->setRange(0.0, 1.0);
    sampler_top_p_spin_->setSingleStep(0.05);
    sampler_top_p_spin_->setDecimals(2);

    sampler_top_k_spin_ = new QSpinBox(col);
    sampler_top_k_spin_->setRange(0, 1000);
    sampler_top_k_spin_->setSingleStep(5);
    sampler_top_k_spin_->setSpecialValueText(QStringLiteral("Disabled (0)"));

    sampler_min_p_spin_ = new QDoubleSpinBox(col);
    sampler_min_p_spin_->setRange(0.0, 1.0);
    sampler_min_p_spin_->setSingleStep(0.01);
    sampler_min_p_spin_->setDecimals(2);

    sampler_repeat_spin_ = new QDoubleSpinBox(col);
    sampler_repeat_spin_->setRange(0.80, 2.00);
    sampler_repeat_spin_->setSingleStep(0.05);
    sampler_repeat_spin_->setDecimals(2);

    auto* fit_hint = new QLabel(
        QStringLiteral("GPU layer offload, MoE CPU expert cache, PLE mmap, and memory sizing are managed autonomously by Ciel FitPlanner."),
        col);
    fit_hint->setWordWrap(true);
    fit_hint->setObjectName(QStringLiteral("settingsHint"));

    samp_form->addRow(QStringLiteral("Temperature"), sampler_temp_spin_);
    samp_form->addRow(QStringLiteral("Top-P"), sampler_top_p_spin_);
    samp_form->addRow(QStringLiteral("Top-K"), sampler_top_k_spin_);
    samp_form->addRow(QStringLiteral("Min-P"), sampler_min_p_spin_);
    samp_form->addRow(QStringLiteral("Repeat Penalty"), sampler_repeat_spin_);
    samp_form->addRow(QString(), fit_hint);

    // 3. Memory & Compaction
    auto* mem_form = makeSection(QStringLiteral("Memory & Compaction"));
    memory_dir_edit_ = new QLineEdit(col);
    memory_dir_edit_->setPlaceholderText(QStringLiteral("~/.local/share/ciel/memories"));

    auto_dream_check_ = new QCheckBox(QStringLiteral("Enable scheduled memory consolidation (Auto-Dream)"), col);

    compact_thresh_spin_ = new QDoubleSpinBox(col);
    compact_thresh_spin_->setRange(0.20, 0.95);
    compact_thresh_spin_->setSingleStep(0.05);

    mem_form->addRow(QStringLiteral("Memory Directory"), memory_dir_edit_);
    mem_form->addRow(QStringLiteral("Auto-Dream"), auto_dream_check_);
    mem_form->addRow(QStringLiteral("Compact Threshold"), compact_thresh_spin_);

    // 4. Background Service & Startup
    auto* bg_form = makeSection(QStringLiteral("Background & Startup"));
    run_watch_daemon_check_ = new QCheckBox(
        QStringLiteral("Run proactive watcher service while a model is loaded"), col);
    connect(run_watch_daemon_check_, &QCheckBox::toggled, this, [this](bool checked) {
        current_cfg_.run_watch_daemon = checked;
        emit configSaved(current_cfg_);
    });
    start_at_login_check_ = new QCheckBox(
        QStringLiteral("Start Ciel Studio at login (XDG autostart)"), col);
    auto* bg_hint = new QLabel(
        QStringLiteral("Closing the window hides Studio to the system tray (when a model is loaded). Use Quit (Ctrl+Q) to exit Studio and stop the watcher service."),
        col);
    bg_hint->setWordWrap(true);
    bg_hint->setObjectName(QStringLiteral("settingsHint"));

    bg_form->addRow(QStringLiteral("Background Watcher"), run_watch_daemon_check_);
    bg_form->addRow(QStringLiteral("Start at Login"), start_at_login_check_);
    bg_form->addRow(QString(), bg_hint);

    col_lay->addStretch(1);

    center_h->addWidget(col, 1);
    center_h->addStretch(0);
    scroll->setWidget(content);
    root->addWidget(scroll, 1);

    connect(theme_, &ThemeManager::themeChanged, this, &SettingsPage::applyTheme);
    applyTheme();
}

void SettingsPage::loadConfig(const ciel::Config& cfg) {
    current_cfg_ = cfg;

    hide_sidebar_check_->setChecked(cfg.hide_sidebar_by_default);

    const QSignalBlocker block_theme(theme_combo_);
    const QSignalBlocker block_accent(accent_combo_);
    const QSignalBlocker block_watch(run_watch_daemon_check_);

    const int theme_idx = theme_combo_->findData(static_cast<int>(theme_->preference()));
    if (theme_idx >= 0) theme_combo_->setCurrentIndex(theme_idx);

    const int acc_idx = accent_combo_->findData(static_cast<int>(theme_->accentPreset()));
    if (acc_idx >= 0) accent_combo_->setCurrentIndex(acc_idx);

    const int prov_idx = provider_combo_->findData(QString::fromStdString(cfg.provider));
    provider_combo_->setCurrentIndex(prov_idx >= 0 ? prov_idx : 0);

    const std::string eff_ext_url = cfg.remote_url.empty() ? cfg.llama_url : cfg.remote_url;
    const std::string eff_ext_key = cfg.remote_api_key.empty() ? cfg.api_key : cfg.remote_api_key;
    url_edit_->setText(QString::fromStdString(eff_ext_url));
    api_key_edit_->setText(QString::fromStdString(eff_ext_key));
    hf_token_edit_->setText(QString::fromStdString(cfg.hf_token));
    remote_ctx_spin_->setValue(cfg.remote_context_length);
    const bool is_external = (cfg.provider != "llama");
    url_edit_->setEnabled(is_external);
    api_key_edit_->setEnabled(is_external);
    remote_ctx_spin_->setEnabled(is_external);
    model_edit_->setText(QString::fromStdString(cfg.model));
    models_dir_edit_->setText(QString::fromStdString(cfg.models_dir));

    std::string norm_effort;
    if (!ciel::Agent::normalize_reasoning_effort(cfg.reasoning_effort, norm_effort)) {
        norm_effort.clear();
    }
    const int eff_idx = effort_combo_->findData(QString::fromStdString(norm_effort));
    effort_combo_->setCurrentIndex(eff_idx >= 0 ? eff_idx : 0);

    ctx_spin_->setValue(cfg.context_length);
    sampler_temp_spin_->setValue(cfg.sampler_temperature);
    sampler_top_p_spin_->setValue(cfg.sampler_top_p);
    sampler_top_k_spin_->setValue(cfg.sampler_top_k);
    sampler_min_p_spin_->setValue(cfg.sampler_min_p);
    sampler_repeat_spin_->setValue(cfg.sampler_repeat_penalty);
    slot_save_enabled_check_->setChecked(cfg.slot_save_enabled);
    slot_save_path_edit_->setText(QString::fromStdString(cfg.slot_save_path));
    slot_save_min_tokens_spin_->setValue(cfg.slot_save_min_tokens);
    override_fit_check_->setChecked(cfg.override_auto_fit_with_llama_configs);
    llama_env_edit_->setText(QString::fromStdString(cfg.llama_env_path));
    llama_preset_edit_->setText(QString::fromStdString(cfg.llama_preset_path));
    memory_dir_edit_->setText(QString::fromStdString(cfg.memory_dir));
    auto_dream_check_->setChecked(cfg.auto_dream_enabled);
    compact_thresh_spin_->setValue(cfg.compact_threshold);
    run_watch_daemon_check_->setChecked(cfg.run_watch_daemon);
    start_at_login_check_->setChecked(AutostartManager::isEnabled());
}

void SettingsPage::handleSave() {
    ciel::Config cfg = current_cfg_;
    cfg.provider = provider_combo_->currentData().toString().toStdString();
    if (cfg.provider != "llama") {
        // External modes keep their own endpoint fields; the in-house trio is never clobbered.
        cfg.remote_url = url_edit_->text().trimmed().toStdString();
        cfg.remote_api_key = api_key_edit_->text().trimmed().toStdString();
        cfg.remote_context_length = remote_ctx_spin_->value();
    }
    cfg.hf_token = hf_token_edit_->text().trimmed().toStdString();
    cfg.model = model_edit_->text().trimmed().toStdString();
    cfg.models_dir = models_dir_edit_->text().trimmed().toStdString();
    cfg.sampler_temperature = sampler_temp_spin_->value();
    cfg.sampler_top_p = sampler_top_p_spin_->value();
    cfg.sampler_top_k = sampler_top_k_spin_->value();
    cfg.sampler_min_p = sampler_min_p_spin_->value();
    cfg.sampler_repeat_penalty = sampler_repeat_spin_->value();
    cfg.reasoning_effort = effort_combo_->currentData().toString().toStdString();
    cfg.context_length = ctx_spin_->value();
    cfg.slot_save_enabled = slot_save_enabled_check_->isChecked();
    cfg.slot_save_path = slot_save_path_edit_->text().trimmed().toStdString();
    cfg.slot_save_min_tokens = slot_save_min_tokens_spin_->value();
    cfg.override_auto_fit_with_llama_configs = override_fit_check_->isChecked();
    cfg.llama_env_path = llama_env_edit_->text().trimmed().toStdString();
    cfg.llama_preset_path = llama_preset_edit_->text().trimmed().toStdString();
    cfg.memory_dir = memory_dir_edit_->text().trimmed().toStdString();
    cfg.auto_dream_enabled = auto_dream_check_->isChecked();
    cfg.compact_threshold = compact_thresh_spin_->value();
    cfg.hide_sidebar_by_default = hide_sidebar_check_->isChecked();
    cfg.run_watch_daemon = run_watch_daemon_check_->isChecked();

    QString autostart_err;
    if (!AutostartManager::setEnabled(start_at_login_check_->isChecked(), {}, &autostart_err) &&
        !autostart_err.isEmpty()) {
        emit noticeRequested(autostart_err);
    }

    current_cfg_ = cfg;
    emit configSaved(cfg);
    emit backRequested();
}

void SettingsPage::applyTheme() {
    const auto& pal = theme_->palette();

    setStyleSheet(QStringLiteral(R"(
        SettingsPage, QScrollArea, QScrollArea > QWidget > QWidget {
            background-color: %1;
            color: %2;
        }
        #settingsCard {
            background-color: %3;
            border: 1px solid %4;
            border-radius: 14px;
        }
        QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {
            background-color: %1;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 10px;
            font-size: 13px;
        }
        QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus {
            border-color: %5;
        }
        #settingsHint {
            font-size: 11.5px;
            color: %6;
        }
    )").arg(
        pal.windowBg.name(),
        pal.textPrimary.name(),
        pal.surfaceBg.name(),
        pal.border.name(),
        pal.accent.name(),
        pal.textMuted.name()
    ));

    back_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: none;
            border-radius: 9px;
            padding: 6px 12px;
            font-size: 12px;
            font-weight: 500;
        }
        QPushButton:hover { background-color: %3; }
    )").arg(pal.hoverBg.name(), pal.textPrimary.name(), pal.border.name()));

    save_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            color: %2;
            border: none;
            border-radius: 9px;
            padding: 7px 14px;
            font-size: 12px;
            font-weight: 600;
        }
        QPushButton:hover { background-color: %3; }
    )").arg(pal.accent.name(), pal.accentText.name(), pal.accentHover.name()));

    const QColor sys_hl = ThemeManager::presetColor(AccentPreset::System, pal.accent);
    for (const auto& dot : accent_dots_) {
        if (!dot.btn) continue;
        const QColor c = (dot.preset == AccentPreset::System)
            ? sys_hl
            : ThemeManager::presetColor(dot.preset, sys_hl);
        const bool active = (dot.preset == theme_->accentPreset());
        dot.btn->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: %1; border-radius: 8px; border: %2; }"
        ).arg(
            c.name(),
            active ? QStringLiteral("2px solid %1").arg(pal.textPrimary.name()) : QStringLiteral("none")
        ));
    }
}

} // namespace ciel::studio
