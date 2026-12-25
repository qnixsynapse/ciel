#include "widgets/settings_page.hpp"

#include "agent.hpp"
#include "service/autostart_manager.hpp"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QRandomGenerator>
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

    // Sticky Header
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

    auto makeSection = [&](const QString& heading, QFrame** outCard = nullptr) {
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
        if (outCard) *outCard = card;
        return form;
    };

    // 1. Remote Provider & API (primary configuration)
    auto* prov_form = makeSection(QStringLiteral("Provider & API"));

    provider_combo_ = new QComboBox(col);
    provider_combo_->addItem(QStringLiteral("Remote OpenAI-Compatible API (Chat Completions)"), QStringLiteral("openai"));
    provider_combo_->addItem(QStringLiteral("OpenAI Responses API"), QStringLiteral("openai-responses"));
    provider_combo_->addItem(QStringLiteral("Anthropic Messages API"), QStringLiteral("anthropic"));
    provider_combo_->addItem(QStringLiteral("Remote llama.cpp Server"), QStringLiteral("llama-remote"));

    url_edit_ = new QLineEdit(col);
    url_edit_->setPlaceholderText(QStringLiteral("https://api.openai.com/v1 or custom endpoint"));

    api_key_edit_ = new QLineEdit(col);
    api_key_edit_->setEchoMode(QLineEdit::Password);
    api_key_edit_->setPlaceholderText(QStringLiteral("Bearer API key (or OPENAI_API_KEY / CIEL_API_KEY)"));

    model_edit_ = new QLineEdit(col);
    model_edit_->setPlaceholderText(QStringLiteral("e.g. gpt-4o, claude-sonnet-4, or server model ID"));

    effort_combo_ = new QComboBox(col);
    effort_combo_->addItem(QStringLiteral("Server Default"), QStringLiteral(""));
    effort_combo_->addItem(QStringLiteral("Off (none)"), QStringLiteral("none"));
    effort_combo_->addItem(QStringLiteral("Minimal"), QStringLiteral("minimal"));
    effort_combo_->addItem(QStringLiteral("Low"), QStringLiteral("low"));
    effort_combo_->addItem(QStringLiteral("Medium"), QStringLiteral("medium"));
    effort_combo_->addItem(QStringLiteral("High"), QStringLiteral("high"));
    effort_combo_->addItem(QStringLiteral("Extra High (xhigh)"), QStringLiteral("xhigh"));
    effort_combo_->addItem(QStringLiteral("Max"), QStringLiteral("max"));

    remote_ctx_spin_ = new QSpinBox(col);
    remote_ctx_spin_->setRange(0, 1048576);
    remote_ctx_spin_->setSingleStep(4096);
    remote_ctx_spin_->setSpecialValueText(QStringLiteral("Auto-detect"));

    auto* prov_hint = new QLabel(
        QStringLiteral("Supports OpenAI Chat Completions, OpenAI Responses API, Anthropic Messages API, OpenRouter, vLLM, and remote llama-server."),
        col);
    prov_hint->setWordWrap(true);
    prov_hint->setObjectName(QStringLiteral("settingsHint"));

    prov_form->addRow(QStringLiteral("Provider"), provider_combo_);
    prov_form->addRow(QStringLiteral("Endpoint URL"), url_edit_);
    prov_form->addRow(QStringLiteral("API Key"), api_key_edit_);
    prov_form->addRow(QStringLiteral("Model"), model_edit_);
    prov_form->addRow(QStringLiteral("Reasoning Effort"), effort_combo_);
    prov_form->addRow(QStringLiteral("Context Length"), remote_ctx_spin_);
    prov_form->addRow(QString(), prov_hint);

    // 1b. Remote llama.cpp Server Options (only shown for llama-remote)
    auto* llama_form = makeSection(QStringLiteral("Remote llama.cpp Options"), &llama_advanced_card_);

    slot_save_enabled_check_ = new QCheckBox(
        QStringLiteral("Save and restore KV slot state on idle/resume"), col);
    slot_save_path_edit_ = new QLineEdit(col);
    slot_save_path_edit_->setPlaceholderText(QStringLiteral("Optional local dir matching --slot-save-path"));
    slot_save_min_tokens_spin_ = new QSpinBox(col);
    slot_save_min_tokens_spin_->setRange(0, 1048576);
    slot_save_min_tokens_spin_->setSingleStep(512);
    slot_save_min_tokens_spin_->setSuffix(QStringLiteral(" tokens"));
    auto* slot_hint = new QLabel(
        QStringLiteral("Requires the remote llama-server to be started with --slot-save-path DIR."),
        col);
    slot_hint->setWordWrap(true);
    slot_hint->setObjectName(QStringLiteral("settingsHint"));

    llama_form->addRow(QStringLiteral("KV Slot Save"), slot_save_enabled_check_);
    llama_form->addRow(QStringLiteral("Slot Save Path"), slot_save_path_edit_);
    llama_form->addRow(QStringLiteral("Min Prompt Tokens"), slot_save_min_tokens_spin_);
    llama_form->addRow(QString(), slot_hint);

    auto updateProviderSpecificUi = [this]() {
        const QString prov = provider_combo_->currentData().toString();
        const bool is_llama_remote = (prov == QStringLiteral("llama-remote"));
        if (llama_advanced_card_) {
            llama_advanced_card_->setVisible(is_llama_remote);
        }
        if (prov == QStringLiteral("anthropic")) {
            url_edit_->setPlaceholderText(QStringLiteral("https://api.anthropic.com"));
            api_key_edit_->setPlaceholderText(QStringLiteral("x-api-key (or ANTHROPIC_API_KEY / CIEL_API_KEY)"));
            model_edit_->setPlaceholderText(QStringLiteral("e.g. claude-sonnet-4-20250514"));
        } else if (prov == QStringLiteral("openai-responses")) {
            url_edit_->setPlaceholderText(QStringLiteral("https://api.openai.com/v1"));
            api_key_edit_->setPlaceholderText(QStringLiteral("Bearer API key (or OPENAI_API_KEY / CIEL_API_KEY)"));
            model_edit_->setPlaceholderText(QStringLiteral("e.g. gpt-5, gpt-4.1, o4-mini"));
        } else if (is_llama_remote) {
            url_edit_->setPlaceholderText(QStringLiteral("http://127.0.0.1:8912"));
            api_key_edit_->setPlaceholderText(QStringLiteral("Optional Bearer API key"));
            model_edit_->setPlaceholderText(QStringLiteral("Auto-detect from llama-server"));
        } else {
            url_edit_->setPlaceholderText(QStringLiteral("https://api.openai.com/v1 or custom endpoint"));
            api_key_edit_->setPlaceholderText(QStringLiteral("Bearer API key (or OPENAI_API_KEY / CIEL_API_KEY)"));
            model_edit_->setPlaceholderText(QStringLiteral("e.g. gpt-4o, claude-sonnet-4, or server model ID"));
        }
    };
    connect(provider_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [updateProviderSpecificUi](int) { updateProviderSpecificUi(); });

    // 2. Appearance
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

    // 3. Sampling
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

    samp_form->addRow(QStringLiteral("Temperature"), sampler_temp_spin_);
    samp_form->addRow(QStringLiteral("Top-P"), sampler_top_p_spin_);
    samp_form->addRow(QStringLiteral("Top-K"), sampler_top_k_spin_);
    samp_form->addRow(QStringLiteral("Min-P"), sampler_min_p_spin_);
    samp_form->addRow(QStringLiteral("Repeat Penalty"), sampler_repeat_spin_);

    // 4. Memory & Compaction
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

    // 5. Background Service & Startup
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

    // 6. Quick Ask Popup
    auto* qa_form = makeSection(QStringLiteral("Quick Ask"));
    quick_ask_enabled_check_ = new QCheckBox(
        QStringLiteral("Enable translucent Quick Ask popup via global shortcut"), col);
    quick_ask_shortcut_edit_ = new QLineEdit(col);
    quick_ask_shortcut_edit_->setPlaceholderText(QStringLiteral("Meta+Shift+Space"));
    quick_ask_auto_screen_check_ = new QCheckBox(
        QStringLiteral("Automatically attach current screen screenshot on open"), col);
    quick_ask_pinned_check_ = new QCheckBox(
        QStringLiteral("Keep popup pinned on top (don't close when clicking other apps)"), col);
    quick_ask_position_combo_ = new QComboBox(col);
    quick_ask_position_combo_->addItem(QStringLiteral("Center"), QStringLiteral("center"));
    quick_ask_position_combo_->addItem(QStringLiteral("Top Center"), QStringLiteral("top-center"));
    quick_ask_position_combo_->addItem(QStringLiteral("Top Left"), QStringLiteral("top-left"));
    quick_ask_position_combo_->addItem(QStringLiteral("Top Right"), QStringLiteral("top-right"));
    quick_ask_position_combo_->addItem(QStringLiteral("Bottom Center"), QStringLiteral("bottom-center"));
    quick_ask_position_combo_->addItem(QStringLiteral("Bottom Left"), QStringLiteral("bottom-left"));
    quick_ask_position_combo_->addItem(QStringLiteral("Bottom Right"), QStringLiteral("bottom-right"));
    auto* qa_hint = new QLabel(
        QStringLiteral("On Linux/Wayland, shortcuts are requested through xdg-desktop-portal. "
                       "You can also bind `ciel-studio --quick-ask` in system settings. "
                       "Avoid Ctrl+A since it overrides Select All."),
        col);
    qa_hint->setWordWrap(true);
    qa_hint->setObjectName(QStringLiteral("settingsHint"));

    qa_form->addRow(QStringLiteral("Quick Ask"), quick_ask_enabled_check_);
    qa_form->addRow(QStringLiteral("Shortcut"), quick_ask_shortcut_edit_);
    qa_form->addRow(QStringLiteral("Position"), quick_ask_position_combo_);
    qa_form->addRow(QStringLiteral("Screenshot"), quick_ask_auto_screen_check_);
    qa_form->addRow(QStringLiteral("Pin on Top"), quick_ask_pinned_check_);
    qa_form->addRow(QString(), qa_hint);

    // 7. Remote Web Access (LAN)
    auto* web_form = makeSection(QStringLiteral("Remote Web Access"));
    web_server_enabled_check_ = new QCheckBox(
        QStringLiteral("Enable local network web server (PIN required)"), col);
    web_server_port_spin_ = new QSpinBox(col);
    web_server_port_spin_->setRange(1024, 65535);
    web_server_port_spin_->setValue(8920);

    auto* pin_row_widget = new QWidget(col);
    auto* pin_row_lay = new QHBoxLayout(pin_row_widget);
    pin_row_lay->setContentsMargins(0, 0, 0, 0);
    pin_row_lay->setSpacing(8);

    web_server_pin_edit_ = new QLineEdit(pin_row_widget);
    web_server_pin_edit_->setEchoMode(QLineEdit::Password);
    web_server_pin_edit_->setPlaceholderText(QStringLiteral("6-digit PIN (auto-generated if blank)"));

    web_server_pin_toggle_btn_ = new QPushButton(QStringLiteral("Show"), pin_row_widget);
    web_server_pin_toggle_btn_->setCursor(Qt::PointingHandCursor);
    connect(web_server_pin_toggle_btn_, &QPushButton::clicked, this, [this]() {
        const bool showing = (web_server_pin_edit_->echoMode() == QLineEdit::Normal);
        web_server_pin_edit_->setEchoMode(showing ? QLineEdit::Password : QLineEdit::Normal);
        web_server_pin_toggle_btn_->setText(showing ? QStringLiteral("Show") : QStringLiteral("Hide"));
    });

    web_server_pin_gen_btn_ = new QPushButton(QStringLiteral("Generate"), pin_row_widget);
    web_server_pin_gen_btn_->setCursor(Qt::PointingHandCursor);
    connect(web_server_pin_gen_btn_, &QPushButton::clicked, this, [this]() {
        const quint32 code = QRandomGenerator::system()->bounded(100000, 1000000);
        web_server_pin_edit_->setText(QString::number(code));
        web_server_pin_edit_->setEchoMode(QLineEdit::Normal);
        web_server_pin_toggle_btn_->setText(QStringLiteral("Hide"));
    });

    pin_row_lay->addWidget(web_server_pin_edit_, 1);
    pin_row_lay->addWidget(web_server_pin_toggle_btn_);
    pin_row_lay->addWidget(web_server_pin_gen_btn_);

    web_server_url_label_ = new QLabel(
        QStringLiteral("Disabled — enable to control Ciel from phones or other devices on your local network."),
        col);
    web_server_url_label_->setWordWrap(true);
    web_server_url_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    web_server_url_label_->setObjectName(QStringLiteral("settingsHint"));

    web_form->addRow(QStringLiteral("LAN Web UI"), web_server_enabled_check_);
    web_form->addRow(QStringLiteral("Port"), web_server_port_spin_);
    web_form->addRow(QStringLiteral("Access PIN"), pin_row_widget);
    web_form->addRow(QString(), web_server_url_label_);

    col_lay->addStretch(1);

    center_h->addWidget(col, 1);
    center_h->addStretch(0);
    scroll->setWidget(content);
    root->addWidget(scroll, 1);

    connect(theme_, &ThemeManager::themeChanged, this, &SettingsPage::applyTheme);
    applyTheme();
    updateProviderSpecificUi();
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

    QString eff_provider = QString::fromStdString(cfg.provider);
    if (eff_provider == QLatin1String("llama")) {
        eff_provider = QStringLiteral("llama-remote");
    }
    const int prov_idx = provider_combo_->findData(eff_provider);
    provider_combo_->setCurrentIndex(prov_idx >= 0 ? prov_idx : 0);

    const std::string eff_ext_url = cfg.remote_url.empty() ? cfg.llama_url : cfg.remote_url;
    const std::string eff_ext_key = cfg.remote_api_key.empty() ? cfg.api_key : cfg.remote_api_key;
    url_edit_->setText(QString::fromStdString(eff_ext_url));
    api_key_edit_->setText(QString::fromStdString(eff_ext_key));
    remote_ctx_spin_->setValue(cfg.remote_context_length > 0 ? cfg.remote_context_length : cfg.context_length);
    model_edit_->setText(QString::fromStdString(cfg.model));

    std::string norm_effort;
    if (!ciel::Agent::normalize_reasoning_effort(cfg.reasoning_effort, norm_effort)) {
        norm_effort.clear();
    }
    const int eff_idx = effort_combo_->findData(QString::fromStdString(norm_effort));
    effort_combo_->setCurrentIndex(eff_idx >= 0 ? eff_idx : 0);

    const bool is_llama_remote =
        (provider_combo_->currentData().toString() == QStringLiteral("llama-remote"));
    if (llama_advanced_card_) {
        llama_advanced_card_->setVisible(is_llama_remote);
    }

    sampler_temp_spin_->setValue(cfg.sampler_temperature);
    sampler_top_p_spin_->setValue(cfg.sampler_top_p);
    sampler_top_k_spin_->setValue(cfg.sampler_top_k);
    sampler_min_p_spin_->setValue(cfg.sampler_min_p);
    sampler_repeat_spin_->setValue(cfg.sampler_repeat_penalty);
    slot_save_enabled_check_->setChecked(cfg.slot_save_enabled);
    slot_save_path_edit_->setText(QString::fromStdString(cfg.slot_save_path));
    slot_save_min_tokens_spin_->setValue(cfg.slot_save_min_tokens);
    memory_dir_edit_->setText(QString::fromStdString(cfg.memory_dir));
    auto_dream_check_->setChecked(cfg.auto_dream_enabled);
    compact_thresh_spin_->setValue(cfg.compact_threshold);
    run_watch_daemon_check_->setChecked(cfg.run_watch_daemon);
    start_at_login_check_->setChecked(AutostartManager::isEnabled());
    quick_ask_enabled_check_->setChecked(cfg.quick_ask_enabled);
    quick_ask_shortcut_edit_->setText(QString::fromStdString(cfg.quick_ask_shortcut));
    quick_ask_auto_screen_check_->setChecked(cfg.quick_ask_auto_attach_screen);
    quick_ask_pinned_check_->setChecked(cfg.quick_ask_pinned);

    const int position_idx = quick_ask_position_combo_->findData(QString::fromStdString(cfg.quick_ask_position));
    quick_ask_position_combo_->setCurrentIndex(position_idx >= 0 ? position_idx : 0);

    web_server_enabled_check_->setChecked(cfg.web_server_enabled);
    web_server_port_spin_->setValue(cfg.web_server_port > 0 ? cfg.web_server_port : 8920);
    web_server_pin_edit_->setText(QString::fromStdString(cfg.web_server_pin));
}

void SettingsPage::setWebServerUrls(const QStringList& urls, bool running) {
    if (!web_server_url_label_) {
        return;
    }
    if (!running || urls.isEmpty()) {
        web_server_url_label_->setText(
            QStringLiteral("Disabled — enable and save to access Ciel from phones or other devices on your local network."));
        return;
    }
    web_server_url_label_->setText(
        QStringLiteral("Listening on: %1 (same Wi-Fi / LAN, PIN required)").arg(urls.join(QStringLiteral(", "))));
}

void SettingsPage::handleSave() {
    ciel::Config cfg = current_cfg_;
    cfg.provider = provider_combo_->currentData().toString().toStdString();
    cfg.remote_url = url_edit_->text().trimmed().toStdString();
    cfg.remote_api_key = api_key_edit_->text().trimmed().toStdString();
    cfg.remote_context_length = remote_ctx_spin_->value();
    cfg.llama_url = cfg.remote_url;
    cfg.api_key = cfg.remote_api_key;
    cfg.context_length = cfg.remote_context_length;
    cfg.model = model_edit_->text().trimmed().toStdString();
    cfg.sampler_temperature = sampler_temp_spin_->value();
    cfg.sampler_top_p = sampler_top_p_spin_->value();
    cfg.sampler_top_k = sampler_top_k_spin_->value();
    cfg.sampler_min_p = sampler_min_p_spin_->value();
    cfg.sampler_repeat_penalty = sampler_repeat_spin_->value();
    cfg.reasoning_effort = effort_combo_->currentData().toString().toStdString();
    cfg.slot_save_enabled = slot_save_enabled_check_->isChecked();
    cfg.slot_save_path = slot_save_path_edit_->text().trimmed().toStdString();
    cfg.slot_save_min_tokens = slot_save_min_tokens_spin_->value();
    cfg.memory_dir = memory_dir_edit_->text().trimmed().toStdString();
    cfg.auto_dream_enabled = auto_dream_check_->isChecked();
    cfg.compact_threshold = compact_thresh_spin_->value();
    cfg.hide_sidebar_by_default = hide_sidebar_check_->isChecked();
    cfg.run_watch_daemon = run_watch_daemon_check_->isChecked();
    cfg.quick_ask_enabled = quick_ask_enabled_check_->isChecked();
    const QString qa_shortcut = quick_ask_shortcut_edit_->text().trimmed();
    cfg.quick_ask_shortcut = qa_shortcut.isEmpty() ? std::string("Meta+Shift+Space") : qa_shortcut.toStdString();
    cfg.quick_ask_auto_attach_screen = quick_ask_auto_screen_check_->isChecked();
    cfg.quick_ask_pinned = quick_ask_pinned_check_->isChecked();
    cfg.quick_ask_position = quick_ask_position_combo_->currentData().toString().toStdString();
    cfg.web_server_enabled = web_server_enabled_check_->isChecked();
    cfg.web_server_port = web_server_port_spin_->value();
    QString web_pin = web_server_pin_edit_->text().trimmed();
    if (cfg.web_server_enabled && web_pin.isEmpty()) {
        web_pin = QString::number(QRandomGenerator::system()->bounded(100000, 1000000));
        web_server_pin_edit_->setText(web_pin);
    }
    cfg.web_server_pin = web_pin.toStdString();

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
