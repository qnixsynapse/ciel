#include "widgets/settings_page.hpp"
#include "widgets/toolsets_page.hpp"

#include "agent.hpp"
#include "service/autostart_manager.hpp"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QRandomGenerator>
#include <QUuid>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <cmath>

namespace ciel::studio {

namespace {

QString fmtFloat2(double v) {
    return QString::number(v, 'f', 2);
}

} // namespace

SettingsPage::SettingsPage(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Sticky Header (matches .fig top bar + keeps back/save outside QScrollArea)
    // .fig top bar: title left (x=24), Reset + Save right; compact back arrow beside title
    auto* hdr_bar = new QWidget(this);
    hdr_bar->setObjectName(QStringLiteral("settingsHeaderBar"));
    auto* hdr_outer = new QHBoxLayout(hdr_bar);
    hdr_outer->setContentsMargins(24, 12, 24, 12);
    hdr_outer->setSpacing(10);

    back_btn_ = new QPushButton(QStringLiteral("←"), hdr_bar);
    back_btn_->setObjectName(QStringLiteral("settingsIconBtn"));
    back_btn_->setCursor(Qt::PointingHandCursor);
    back_btn_->setFixedSize(32, 32);
    back_btn_->setToolTip(QStringLiteral("Back to chat (Esc)"));
    connect(back_btn_, &QPushButton::clicked, this, &SettingsPage::backRequested);

    auto* title = new QLabel(QStringLiteral("Settings"), hdr_bar);
    title->setObjectName(QStringLiteral("settingsPageTitle"));

    hdr_outer->addWidget(back_btn_, 0, Qt::AlignVCenter);
    hdr_outer->addWidget(title, 0, Qt::AlignVCenter);
    hdr_outer->addStretch(1);

    reset_btn_ = new QPushButton(QStringLiteral("Reset"), hdr_bar);
    reset_btn_->setObjectName(QStringLiteral("settingsSecondaryBtn"));
    reset_btn_->setCursor(Qt::PointingHandCursor);
    connect(reset_btn_, &QPushButton::clicked, this, &SettingsPage::handleReset);

    save_btn_ = new QPushButton(QStringLiteral("Save Changes"), hdr_bar);
    save_btn_->setObjectName(QStringLiteral("settingsPrimaryBtn"));
    save_btn_->setCursor(Qt::PointingHandCursor);
    connect(save_btn_, &QPushButton::clicked, this, &SettingsPage::handleSave);

    hdr_outer->addWidget(reset_btn_, 0, Qt::AlignVCenter);
    hdr_outer->addWidget(save_btn_, 0, Qt::AlignVCenter);
    root->addWidget(hdr_bar);

    auto* top_divider = new QFrame(this);
    top_divider->setObjectName(QStringLiteral("settingsDivider"));
    top_divider->setFixedHeight(1);
    root->addWidget(top_divider);

    // Two-column body: left Settings nav rail + vertical divider + stacked section pages
    auto* body = new QWidget(this);
    auto* body_h = new QHBoxLayout(body);
    body_h->setContentsMargins(24, 20, 24, 16);
    body_h->setSpacing(16);

    nav_rail_ = new QWidget(body);
    nav_rail_->setFixedWidth(188);
    auto* nav_v = new QVBoxLayout(nav_rail_);
    nav_v->setContentsMargins(0, 0, 0, 0);
    nav_v->setSpacing(4);

    struct NavSpec {
        Section section;
        const char* label;
    };
    constexpr std::array<NavSpec, 9> specs = {{
        {Section::Appearance, "Appearance"},
        {Section::Provider,   "Provider & Model"},
        {Section::Sampling,   "Sampling"},
        {Section::Memory,     "Memory"},
        {Section::Background, "Background"},
        {Section::QuickAsk,   "Quick Ask"},
        {Section::WebUI,      "Web UI"},
        {Section::AcpAgents,  "ACP Agents"},
        {Section::Toolsets,   "Toolsets & MCP"},
    }};

    for (size_t i = 0; i < specs.size(); ++i) {
        auto* btn = new QPushButton(nav_rail_);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setFixedHeight(34);
        btn->setFlat(true);
        auto* row = new QHBoxLayout(btn);
        row->setContentsMargins(6, 0, 10, 0);
        row->setSpacing(8);

        auto* bar = new QWidget(btn);
        bar->setFixedSize(3, 16);
        auto* lbl = new QLabel(QString::fromUtf8(specs[i].label), btn);
        lbl->setAttribute(Qt::WA_TransparentForMouseEvents);
        lbl->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px;"));
        row->addWidget(bar);
        row->addWidget(lbl, 1);

        nav_entries_[i] = {specs[i].section, btn, bar};
        connect(btn, &QPushButton::clicked, this, [this, s = specs[i].section]() {
            setActiveSection(s);
        });
        nav_v->addWidget(btn);
    }
    nav_v->addStretch(1);
    body_h->addWidget(nav_rail_);

    nav_divider_ = new QFrame(body);
    nav_divider_->setObjectName(QStringLiteral("settingsDivider"));
    nav_divider_->setFixedWidth(1);
    body_h->addWidget(nav_divider_);

    // Right stacked content wrapped inside a scroll area
    auto* scroll = new QScrollArea(body);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    section_stack_ = new QStackedWidget(scroll);
    section_stack_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto makePage = [&](const QString& heading, const QString& hint) {
        auto* page = new QWidget(section_stack_);
        auto* v = new QVBoxLayout(page);
        v->setContentsMargins(4, 0, 4, 24);
        v->setSpacing(12);

        auto* h_lbl = new QLabel(heading, page);
        h_lbl->setObjectName(QStringLiteral("settingsSectionTitle"));
        v->addWidget(h_lbl);

        auto* hint_lbl = new QLabel(hint, page);
        hint_lbl->setObjectName(QStringLiteral("settingsSectionHint"));
        hint_lbl->setWordWrap(true);
        v->addWidget(hint_lbl);

        section_stack_->addWidget(page);
        return std::pair<QWidget*, QVBoxLayout*>{page, v};
    };

    auto makeCard = [&](QWidget* parent_page, QVBoxLayout* page_lay, const QString& heading, QFrame** outCard = nullptr) {
        auto* card = new QFrame(parent_page);
        card->setObjectName(QStringLiteral("settingsCard"));
        auto* card_lay = new QVBoxLayout(card);
        card_lay->setContentsMargins(20, 14, 20, 16);
        card_lay->setSpacing(12);

        auto* h_lbl = new QLabel(heading, card);
        h_lbl->setObjectName(QStringLiteral("settingsCardHeading"));
        card_lay->addWidget(h_lbl);

        auto* form = new QFormLayout();
        form->setHorizontalSpacing(18);
        form->setVerticalSpacing(12);
        form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        card_lay->addLayout(form);
        page_lay->addWidget(card);
        if (outCard) *outCard = card;
        return form;
    };

    // --- 0. Appearance ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Appearance"),
            QStringLiteral("Theme, accent, and shell layout. Preview applies live; Save persists to config.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Shell"));

        theme_combo_ = new QComboBox(page);
        theme_combo_->addItem(QStringLiteral("Auto (System)"), static_cast<int>(ThemePreference::Auto));
        theme_combo_->addItem(QStringLiteral("Dark"), static_cast<int>(ThemePreference::Dark));
        theme_combo_->addItem(QStringLiteral("Light"), static_cast<int>(ThemePreference::Light));
        theme_combo_->setMaximumWidth(240);
        connect(theme_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
            const auto pref = static_cast<ThemePreference>(theme_combo_->itemData(idx).toInt());
            theme_->setPreference(pref);
        });

        auto* chips_row_widget = new QWidget(page);
        auto* chips_row = new QHBoxLayout(chips_row_widget);
        chips_row->setContentsMargins(0, 0, 0, 0);
        chips_row->setSpacing(8);

        struct PresetSpec {
            AccentPreset preset;
            const char* short_name;
        };
        constexpr std::array<PresetSpec, 5> presets = {{
            {AccentPreset::System,  "System"},
            {AccentPreset::Breeze,  "Breeze"},
            {AccentPreset::Violet,  "Violet"},
            {AccentPreset::Emerald, "Emerald"},
            {AccentPreset::Amber,   "Amber"},
        }};
        for (size_t i = 0; i < presets.size(); ++i) {
            auto* chip = new QPushButton(chips_row_widget);
            chip->setCursor(Qt::PointingHandCursor);
            chip->setFixedHeight(28);
            chip->setToolTip(ThemeManager::presetName(presets[i].preset));
            auto* cl = new QHBoxLayout(chip);
            cl->setContentsMargins(10, 0, 10, 0);
            cl->setSpacing(6);

            auto* dot = new QWidget(chip);
            dot->setFixedSize(8, 8);
            dot->setAttribute(Qt::WA_TransparentForMouseEvents);

            auto* lbl = new QLabel(QString::fromUtf8(presets[i].short_name), chip);
            lbl->setAttribute(Qt::WA_TransparentForMouseEvents);
            lbl->setStyleSheet(QStringLiteral("background: transparent; border: none; font-size: 12px;"));
            lbl->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Preferred);

            cl->addWidget(dot);
            cl->addWidget(lbl);
            // QPushButton ignores child layout sizeHints, so set explicit comfortable width
            const int text_w = lbl->fontMetrics().horizontalAdvance(lbl->text());
            chip->setMinimumWidth(text_w + 38);
            chip->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
            accent_chips_[i] = {presets[i].preset, chip, dot, lbl};
            connect(chip, &QPushButton::clicked, this, [this, p = presets[i].preset]() {
                theme_->setAccentPreset(p);
                updateAccentChipStyles();
            });
            chips_row->addWidget(chip);
        }
        chips_row->addStretch(1);

        hide_sidebar_check_ = new QCheckBox(QStringLiteral("Hide sidebar by default"), page);

        form->addRow(QStringLiteral("Theme"), theme_combo_);
        form->addRow(QStringLiteral("Accent color"), chips_row_widget);
        form->addRow(QStringLiteral("Hide sidebar"), hide_sidebar_check_);
        lay->addStretch(1);
    }

    // --- 1. Provider & Model ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Provider & Model"),
            QStringLiteral("Backend and model. Endpoint and key live in config, never in the thread log.")
        );
        auto* prov_form = makeCard(page, lay, QStringLiteral("Backend"));

        provider_combo_ = new QComboBox(page);
        provider_combo_->addItem(QStringLiteral("Remote OpenAI-Compatible API (Chat Completions)"), QStringLiteral("openai"));
        provider_combo_->addItem(QStringLiteral("OpenAI Responses API"), QStringLiteral("openai-responses"));
        provider_combo_->addItem(QStringLiteral("Anthropic Messages API"), QStringLiteral("anthropic"));
        provider_combo_->addItem(QStringLiteral("Remote llama.cpp Server"), QStringLiteral("llama-remote"));

        url_edit_ = new QLineEdit(page);
        url_edit_->setPlaceholderText(QStringLiteral("https://api.openai.com/v1 or custom endpoint"));

        api_key_edit_ = new QLineEdit(page);
        api_key_edit_->setEchoMode(QLineEdit::Password);
        api_key_edit_->setPlaceholderText(QStringLiteral("Bearer API key (or OPENAI_API_KEY / CIEL_API_KEY)"));

        model_edit_ = new QLineEdit(page);
        model_edit_->setPlaceholderText(QStringLiteral("e.g. gpt-4o, claude-sonnet-4, or server model ID"));

        effort_combo_ = new QComboBox(page);
        effort_combo_->addItem(QStringLiteral("Server Default"), QStringLiteral(""));
        effort_combo_->addItem(QStringLiteral("Off (none)"), QStringLiteral("none"));
        effort_combo_->addItem(QStringLiteral("Minimal"), QStringLiteral("minimal"));
        effort_combo_->addItem(QStringLiteral("Low"), QStringLiteral("low"));
        effort_combo_->addItem(QStringLiteral("Medium"), QStringLiteral("medium"));
        effort_combo_->addItem(QStringLiteral("High"), QStringLiteral("high"));
        effort_combo_->addItem(QStringLiteral("Extra High (xhigh)"), QStringLiteral("xhigh"));
        effort_combo_->addItem(QStringLiteral("Max"), QStringLiteral("max"));
        effort_combo_->setMaximumWidth(220);

        remote_ctx_spin_ = new QSpinBox(page);
        remote_ctx_spin_->setRange(0, 1048576);
        remote_ctx_spin_->setSingleStep(4096);
        remote_ctx_spin_->setSpecialValueText(QStringLiteral("Auto-detect"));
        remote_ctx_spin_->setMaximumWidth(180);

        auto* prov_hint = new QLabel(
            QStringLiteral("Supports OpenAI Chat Completions, OpenAI Responses API, Anthropic Messages API, OpenRouter, vLLM, and remote llama-server."),
            page);
        prov_hint->setWordWrap(true);
        prov_hint->setObjectName(QStringLiteral("settingsHint"));

        prov_form->addRow(QStringLiteral("Provider"), provider_combo_);
        prov_form->addRow(QStringLiteral("Endpoint URL"), url_edit_);
        prov_form->addRow(QStringLiteral("API Key"), api_key_edit_);
        prov_form->addRow(QStringLiteral("Model"), model_edit_);
        prov_form->addRow(QStringLiteral("Reasoning effort"), effort_combo_);
        prov_form->addRow(QStringLiteral("Context length"), remote_ctx_spin_);
        prov_form->addRow(QString(), prov_hint);

        auto* llama_form = makeCard(page, lay, QStringLiteral("KV slot cache (llama.cpp)"), &llama_advanced_card_);

        slot_save_enabled_check_ = new QCheckBox(
            QStringLiteral("Save and restore KV slot state on idle/resume"), page);
        slot_save_path_edit_ = new QLineEdit(page);
        slot_save_path_edit_->setPlaceholderText(QStringLiteral("Optional local dir matching --slot-save-path"));
        slot_save_min_tokens_spin_ = new QSpinBox(page);
        slot_save_min_tokens_spin_->setRange(0, 1048576);
        slot_save_min_tokens_spin_->setSingleStep(512);
        slot_save_min_tokens_spin_->setSuffix(QStringLiteral(" tokens"));
        slot_save_min_tokens_spin_->setMaximumWidth(180);
        auto* slot_hint = new QLabel(
            QStringLiteral("Requires the remote llama-server to be started with --slot-save-path DIR."),
            page);
        slot_hint->setWordWrap(true);
        slot_hint->setObjectName(QStringLiteral("settingsHint"));

        llama_form->addRow(QStringLiteral("KV slot save"), slot_save_enabled_check_);
        llama_form->addRow(QStringLiteral("Slot save path"), slot_save_path_edit_);
        llama_form->addRow(QStringLiteral("Min prompt tokens"), slot_save_min_tokens_spin_);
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
        lay->addStretch(1);
    }

    // --- 2. Sampling (sliders matching .fig) ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Sampling"),
            QStringLiteral("Decoder sampling knobs. Applied to the next request after Save.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Samplers"));

        auto makeSliderRow = [&](int min_v, int max_v, QSlider*& out_slider, QLabel*& out_val,
                                 std::function<QString(int)> formatter) {
            auto* row_w = new QWidget(page);
            auto* row = new QHBoxLayout(row_w);
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(16);

            auto* slider = new QSlider(Qt::Horizontal, row_w);
            slider->setRange(min_v, max_v);
            slider->setMaximumWidth(340);

            auto* val_lbl = new QLabel(formatter(min_v), row_w);
            val_lbl->setObjectName(QStringLiteral("settingsSliderValue"));
            val_lbl->setFixedWidth(52);
            val_lbl->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);

            connect(slider, &QSlider::valueChanged, this, [val_lbl, formatter](int v) {
                val_lbl->setText(formatter(v));
            });

            row->addWidget(slider, 1);
            row->addWidget(val_lbl);
            out_slider = slider;
            out_val = val_lbl;
            return row_w;
        };

        auto* temp_row = makeSliderRow(0, 200, sampler_temp_slider_, sampler_temp_val_,
            [](int v) { return fmtFloat2(v / 100.0); });
        auto* topp_row = makeSliderRow(0, 100, sampler_top_p_slider_, sampler_top_p_val_,
            [](int v) { return fmtFloat2(v / 100.0); });
        auto* topk_row = makeSliderRow(0, 200, sampler_top_k_slider_, sampler_top_k_val_,
            [](int v) { return v == 0 ? QStringLiteral("off") : QString::number(v); });
        auto* minp_row = makeSliderRow(0, 100, sampler_min_p_slider_, sampler_min_p_val_,
            [](int v) { return fmtFloat2(v / 100.0); });
        auto* rep_row = makeSliderRow(80, 200, sampler_repeat_slider_, sampler_repeat_val_,
            [](int v) { return fmtFloat2(v / 100.0); });

        form->addRow(QStringLiteral("Temperature"), temp_row);
        form->addRow(QStringLiteral("Top-P"), topp_row);
        form->addRow(QStringLiteral("Top-K"), topk_row);
        form->addRow(QStringLiteral("Min-P"), minp_row);
        form->addRow(QStringLiteral("Repeat penalty"), rep_row);
        lay->addStretch(1);
    }

    // --- 3. Memory ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Memory"),
            QStringLiteral("Where threads and topics live, and how often the agent consolidates them.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Store"));

        memory_dir_edit_ = new QLineEdit(page);
        memory_dir_edit_->setPlaceholderText(QStringLiteral("~/.local/share/ciel/memories"));

        auto_dream_check_ = new QCheckBox(
            QStringLiteral("Enable scheduled memory consolidation (Auto-Dream)"), page);

        compact_thresh_spin_ = new QDoubleSpinBox(page);
        compact_thresh_spin_->setRange(0.20, 0.95);
        compact_thresh_spin_->setSingleStep(0.05);
        compact_thresh_spin_->setDecimals(2);
        compact_thresh_spin_->setMaximumWidth(140);

        form->addRow(QStringLiteral("Memory directory"), memory_dir_edit_);
        form->addRow(QStringLiteral("Auto-dream"), auto_dream_check_);
        form->addRow(QStringLiteral("Compact threshold"), compact_thresh_spin_);
        lay->addStretch(1);
    }

    // --- 4. Background ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Background"),
            QStringLiteral("Proactive watcher daemon and login startup behavior.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Service & Startup"));

        run_watch_daemon_check_ = new QCheckBox(
            QStringLiteral("Run proactive watcher service while a model is loaded"), page);
        connect(run_watch_daemon_check_, &QCheckBox::toggled, this, [this](bool checked) {
            current_cfg_.run_watch_daemon = checked;
            emit configSaved(current_cfg_);
        });

        start_at_login_check_ = new QCheckBox(
            QStringLiteral("Start Ciel Studio at login (XDG autostart)"), page);

        auto* bg_hint = new QLabel(
            QStringLiteral("Closing the window hides Studio to the system tray (when a model is loaded). Use Quit (Ctrl+Q) to exit Studio and stop the watcher service."),
            page);
        bg_hint->setWordWrap(true);
        bg_hint->setObjectName(QStringLiteral("settingsHint"));

        form->addRow(QStringLiteral("Background watcher"), run_watch_daemon_check_);
        form->addRow(QStringLiteral("Start at login"), start_at_login_check_);
        form->addRow(QString(), bg_hint);
        lay->addStretch(1);
    }

    // --- 5. Quick Ask ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Quick Ask"),
            QStringLiteral("Global translucent popup for fast prompts from anywhere on the desktop.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Popup"));

        quick_ask_enabled_check_ = new QCheckBox(
            QStringLiteral("Enable translucent Quick Ask popup via global shortcut"), page);
        quick_ask_shortcut_edit_ = new QLineEdit(page);
        quick_ask_shortcut_edit_->setPlaceholderText(QStringLiteral("Meta+Shift+Space"));
        quick_ask_shortcut_edit_->setMaximumWidth(280);

        quick_ask_position_combo_ = new QComboBox(page);
        quick_ask_position_combo_->addItem(QStringLiteral("Center"), QStringLiteral("center"));
        quick_ask_position_combo_->addItem(QStringLiteral("Top Center"), QStringLiteral("top-center"));
        quick_ask_position_combo_->addItem(QStringLiteral("Top Left"), QStringLiteral("top-left"));
        quick_ask_position_combo_->addItem(QStringLiteral("Top Right"), QStringLiteral("top-right"));
        quick_ask_position_combo_->addItem(QStringLiteral("Bottom Center"), QStringLiteral("bottom-center"));
        quick_ask_position_combo_->addItem(QStringLiteral("Bottom Left"), QStringLiteral("bottom-left"));
        quick_ask_position_combo_->addItem(QStringLiteral("Bottom Right"), QStringLiteral("bottom-right"));
        quick_ask_position_combo_->setMaximumWidth(220);

        quick_ask_auto_screen_check_ = new QCheckBox(
            QStringLiteral("Automatically attach current screen screenshot on open"), page);
        quick_ask_pinned_check_ = new QCheckBox(
            QStringLiteral("Keep popup pinned on top (don't close when clicking other apps)"), page);

        auto* qa_hint = new QLabel(
            QStringLiteral("On Linux/Wayland, shortcuts are requested through xdg-desktop-portal. "
                           "You can also bind `ciel-studio --quick-ask` in system settings. "
                           "Avoid Ctrl+A since it overrides Select All."),
            page);
        qa_hint->setWordWrap(true);
        qa_hint->setObjectName(QStringLiteral("settingsHint"));

        form->addRow(QStringLiteral("Quick Ask"), quick_ask_enabled_check_);
        form->addRow(QStringLiteral("Shortcut"), quick_ask_shortcut_edit_);
        form->addRow(QStringLiteral("Position"), quick_ask_position_combo_);
        form->addRow(QStringLiteral("Screenshot"), quick_ask_auto_screen_check_);
        form->addRow(QStringLiteral("Pin on top"), quick_ask_pinned_check_);
        form->addRow(QString(), qa_hint);
        lay->addStretch(1);
    }

    // --- 6. Web UI ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("Web UI"),
            QStringLiteral("PIN-protected local network web interface for phones and other devices on your LAN.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Remote Web Access"));

        web_server_enabled_check_ = new QCheckBox(
            QStringLiteral("Enable local network web server (PIN required)"), page);
        web_server_port_spin_ = new QSpinBox(page);
        web_server_port_spin_->setRange(1024, 65535);
        web_server_port_spin_->setValue(8920);
        web_server_port_spin_->setMaximumWidth(140);

        auto* pin_row_widget = new QWidget(page);
        auto* pin_row_lay = new QHBoxLayout(pin_row_widget);
        pin_row_lay->setContentsMargins(0, 0, 0, 0);
        pin_row_lay->setSpacing(8);

        web_server_pin_edit_ = new QLineEdit(pin_row_widget);
        web_server_pin_edit_->setEchoMode(QLineEdit::Password);
        web_server_pin_edit_->setPlaceholderText(QStringLiteral("6-digit PIN (auto-generated if blank)"));
        web_server_pin_edit_->setMaximumWidth(280);

        web_server_pin_toggle_btn_ = new QPushButton(QStringLiteral("Show"), pin_row_widget);
        web_server_pin_toggle_btn_->setObjectName(QStringLiteral("settingsSecondaryBtn"));
        web_server_pin_toggle_btn_->setCursor(Qt::PointingHandCursor);
        connect(web_server_pin_toggle_btn_, &QPushButton::clicked, this, [this]() {
            const bool showing = (web_server_pin_edit_->echoMode() == QLineEdit::Normal);
            web_server_pin_edit_->setEchoMode(showing ? QLineEdit::Password : QLineEdit::Normal);
            web_server_pin_toggle_btn_->setText(showing ? QStringLiteral("Show") : QStringLiteral("Hide"));
        });

        web_server_pin_gen_btn_ = new QPushButton(QStringLiteral("Generate"), pin_row_widget);
        web_server_pin_gen_btn_->setObjectName(QStringLiteral("settingsSecondaryBtn"));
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
        pin_row_lay->addStretch(1);

        web_server_url_label_ = new QLabel(
            QStringLiteral("Disabled — enable and save to access Ciel from phones or other devices on your local network."),
            page);
        web_server_url_label_->setWordWrap(true);
        web_server_url_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        web_server_url_label_->setObjectName(QStringLiteral("settingsHint"));

        form->addRow(QStringLiteral("LAN Web UI"), web_server_enabled_check_);
        form->addRow(QStringLiteral("Port"), web_server_port_spin_);
        form->addRow(QStringLiteral("Access PIN"), pin_row_widget);
        form->addRow(QString(), web_server_url_label_);
        lay->addStretch(1);
    }

    // --- 8. ACP Agents (external CLI agents over Agent Client Protocol) ---
    {
        auto [page, lay] = makePage(
            QStringLiteral("ACP Agents"),
            QStringLiteral("External command-line agents that speak the Agent Client Protocol "
                           "(JSON-RPC over stdio). Each profile is spawned as a subprocess and "
                           "driven from the chat composer. The local Ciel backend can be exposed "
                           "with the built-in preset below.")
        );
        auto* form = makeCard(page, lay, QStringLiteral("Agent Profiles"));

        acp_rows_layout_ = new QVBoxLayout();
        acp_rows_layout_->setContentsMargins(0, 4, 0, 4);
        acp_rows_layout_->setSpacing(8);
        form->addRow(QString(), acp_rows_layout_);

        auto* btn_row = new QWidget(page);
        auto* btn_lay = new QHBoxLayout(btn_row);
        btn_lay->setContentsMargins(0, 0, 0, 0);
        btn_lay->setSpacing(8);

        auto* add_btn = new QPushButton(QStringLiteral("+ Add agent"), btn_row);
        add_btn->setObjectName(QStringLiteral("settingsSecondaryBtn"));
        add_btn->setCursor(Qt::PointingHandCursor);
        connect(add_btn, &QPushButton::clicked, this, [this]() {
            addAcpRow(ciel::AcpAgentProfile{});
        });

        auto* ciel_preset_btn = new QPushButton(QStringLiteral("+ Local Ciel (--acp)"), btn_row);
        ciel_preset_btn->setObjectName(QStringLiteral("settingsSecondaryBtn"));
        ciel_preset_btn->setCursor(Qt::PointingHandCursor);
        connect(ciel_preset_btn, &QPushButton::clicked, this, [this]() {
            ciel::AcpAgentProfile profile;
            profile.id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
            profile.name = "Ciel (local)";
            profile.command = "ciel";
            profile.args = {"--acp"};
            addAcpRow(profile);
        });

        btn_lay->addWidget(add_btn);
        btn_lay->addWidget(ciel_preset_btn);
        btn_lay->addStretch(1);
        form->addRow(QString(), btn_row);

        auto* hint = new QLabel(
            QStringLiteral("Arguments are space-separated. Environment variables can be managed in "
                           "settings.json under \"acp_agents\". Auto-approve skips the "
                           "outside-workspace confirmation for that agent."),
            page);
        hint->setWordWrap(true);
        hint->setObjectName(QStringLiteral("settingsHint"));
        lay->addWidget(hint);
        lay->addStretch(1);
    }

    // --- 7. Toolsets & MCP (slot for embedded ToolsetsPage) ---
    toolsets_slot_ = new QWidget(section_stack_);
    auto* ts_lay = new QVBoxLayout(toolsets_slot_);
    ts_lay->setContentsMargins(4, 0, 4, 0);
    ts_lay->setSpacing(0);
    section_stack_->addWidget(toolsets_slot_);

    scroll->setWidget(section_stack_);
    body_h->addWidget(scroll, 1);
    root->addWidget(body, 1);

    connect(theme_, &ThemeManager::themeChanged, this, &SettingsPage::applyTheme);
    setActiveSection(Section::Appearance);
    applyTheme();
}

void SettingsPage::embedToolsetsPage(ToolsetsPage* page) {
    if (!page || !toolsets_slot_) return;
    embedded_toolsets_ = page;
    page->setEmbedded(true);
    auto* lay = qobject_cast<QVBoxLayout*>(toolsets_slot_->layout());
    if (lay) {
        page->setParent(toolsets_slot_);
        lay->addWidget(page, 1);
    }
}

void SettingsPage::setActiveSection(Section section) {
    active_section_ = section;
    const int idx = static_cast<int>(section);
    if (section_stack_ && idx >= 0 && idx < section_stack_->count()) {
        section_stack_->setCurrentIndex(idx);
    }
    updateNavStyles();
    if (section == Section::Toolsets) {
        emit toolsetsTabSelected();
    }
}

void SettingsPage::loadConfig(const ciel::Config& cfg) {
    current_cfg_ = cfg;
    syncControlsFromConfig(cfg);
}

void SettingsPage::syncControlsFromConfig(const ciel::Config& cfg) {
    hide_sidebar_check_->setChecked(cfg.hide_sidebar_by_default);

    const QSignalBlocker block_theme(theme_combo_);
    const QSignalBlocker block_watch(run_watch_daemon_check_);

    const int theme_idx = theme_combo_->findData(static_cast<int>(theme_->preference()));
    if (theme_idx >= 0) theme_combo_->setCurrentIndex(theme_idx);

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

    sampler_temp_slider_->setValue(static_cast<int>(std::lround(cfg.sampler_temperature * 100.0)));
    sampler_top_p_slider_->setValue(static_cast<int>(std::lround(cfg.sampler_top_p * 100.0)));
    sampler_top_k_slider_->setValue(cfg.sampler_top_k);
    sampler_min_p_slider_->setValue(static_cast<int>(std::lround(cfg.sampler_min_p * 100.0)));
    sampler_repeat_slider_->setValue(static_cast<int>(std::lround(cfg.sampler_repeat_penalty * 100.0)));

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

    rebuildAcpRows();

    updateAccentChipStyles();
}

void SettingsPage::rebuildAcpRows() {
    for (const auto& row : acp_rows_) {
        acp_rows_layout_->removeWidget(row.widget);
        row.widget->deleteLater();
    }
    acp_rows_.clear();
    for (const auto& profile : current_cfg_.acp_agents) {
        addAcpRow(profile);
    }
}

void SettingsPage::addAcpRow(const ciel::AcpAgentProfile& profile) {
    auto* row_widget = new QWidget(this);
    auto* row_lay = new QHBoxLayout(row_widget);
    row_lay->setContentsMargins(0, 0, 0, 0);
    row_lay->setSpacing(8);

    auto* enabled = new QCheckBox(row_widget);
    enabled->setChecked(profile.enabled);
    enabled->setToolTip(QStringLiteral("Enable this agent"));

    auto* name = new QLineEdit(row_widget);
    name->setText(QString::fromStdString(profile.name));
    name->setPlaceholderText(QStringLiteral("Display name"));
    name->setMaximumWidth(150);

    auto* command = new QLineEdit(row_widget);
    command->setText(QString::fromStdString(profile.command));
    command->setPlaceholderText(QStringLiteral("Command (e.g. ciel)"));
    command->setMaximumWidth(200);

    QString args_text;
    for (const auto& arg : profile.args) {
        if (!args_text.isEmpty()) args_text += QLatin1Char(' ');
        args_text += QString::fromStdString(arg);
    }
    auto* args = new QLineEdit(row_widget);
    args->setText(args_text);
    args->setPlaceholderText(QStringLiteral("Arguments (space-separated)"));

    auto* auto_approve = new QCheckBox(row_widget);
    auto_approve->setChecked(profile.auto_approve_outside_workspace);
    auto_approve->setToolTip(QStringLiteral("Auto-approve outside-workspace actions"));

    auto* remove_btn = new QPushButton(QStringLiteral("\u00d7"), row_widget);
    remove_btn->setObjectName(QStringLiteral("settingsIconBtn"));
    remove_btn->setCursor(Qt::PointingHandCursor);
    remove_btn->setFixedSize(28, 28);
    remove_btn->setToolTip(QStringLiteral("Remove agent"));

    row_lay->addWidget(enabled);
    row_lay->addWidget(name, 1);
    row_lay->addWidget(command, 2);
    row_lay->addWidget(args, 2);
    row_lay->addWidget(auto_approve);
    row_lay->addWidget(remove_btn);

    AcpRow row{row_widget, enabled, name, command, args, auto_approve};
    connect(remove_btn, &QPushButton::clicked, this, [this, row_widget]() {
        for (int i = 0; i < acp_rows_.size(); ++i) {
            if (acp_rows_[i].widget == row_widget) {
                acp_rows_layout_->removeWidget(row_widget);
                row_widget->deleteLater();
                acp_rows_.removeAt(i);
                break;
            }
        }
    });

    acp_rows_.append(row);
    acp_rows_layout_->addWidget(row_widget);
}

std::vector<ciel::AcpAgentProfile> SettingsPage::collectAcpProfiles() const {
    std::vector<ciel::AcpAgentProfile> profiles;
    for (const auto& row : acp_rows_) {
        const QString command = row.command->text().trimmed();
        const QString name = row.name->text().trimmed();
        if (command.isEmpty() && name.isEmpty()) continue; // blank row
        ciel::AcpAgentProfile profile;
        profile.id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        profile.name = name.isEmpty() ? command.toStdString() : name.toStdString();
        profile.command = command.toStdString();
        const auto arg_parts = row.args->text().trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const auto& part : arg_parts) {
            profile.args.push_back(part.toStdString());
        }
        profile.enabled = row.enabled->isChecked();
        profile.auto_approve_outside_workspace = row.auto_approve->isChecked();
        profiles.push_back(std::move(profile));
    }
    return profiles;
}

void SettingsPage::handleReset() {
    syncControlsFromConfig(current_cfg_);
    emit noticeRequested(QStringLiteral("Reverted unsaved changes."));
}

void SettingsPage::setWebServerUrls(const QStringList& urls, bool running) {
    if (!web_server_url_label_) return;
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
    cfg.sampler_temperature = sampler_temp_slider_->value() / 100.0;
    cfg.sampler_top_p = sampler_top_p_slider_->value() / 100.0;
    cfg.sampler_top_k = sampler_top_k_slider_->value();
    cfg.sampler_min_p = sampler_min_p_slider_->value() / 100.0;
    cfg.sampler_repeat_penalty = sampler_repeat_slider_->value() / 100.0;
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
    cfg.acp_agents = collectAcpProfiles();

    QString autostart_err;
    if (!AutostartManager::setEnabled(start_at_login_check_->isChecked(), {}, &autostart_err) &&
        !autostart_err.isEmpty()) {
        emit noticeRequested(autostart_err);
    }

    current_cfg_ = cfg;
    emit configSaved(cfg);
    emit backRequested();
}

void SettingsPage::updateNavStyles() {
    const auto& pal = theme_->palette();
    for (const auto& entry : nav_entries_) {
        if (!entry.btn || !entry.indicator) continue;
        const bool active = (entry.section == active_section_);
        entry.btn->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: %1; border: none; border-radius: 8px; text-align: left; color: %2; font-weight: %3; }"
            "QPushButton:hover { background-color: %4; color: %5; }")
            .arg(
                active ? pal.hoverBg.name() : QStringLiteral("transparent"),
                active ? pal.textPrimary.name() : pal.textMuted.name(),
                active ? QStringLiteral("500") : QStringLiteral("400"),
                pal.hoverBg.name(),
                pal.textPrimary.name()
            ));
        entry.indicator->setStyleSheet(QStringLiteral(
            "background-color: %1; border-radius: 1px;")
            .arg(active ? pal.accent.name() : QStringLiteral("transparent")));
        auto* lbl = entry.btn->findChild<QLabel*>();
        if (lbl) {
            lbl->setStyleSheet(QStringLiteral(
                "background: transparent; font-size: 12px; color: %1; font-weight: %2;")
                .arg(active ? pal.textPrimary.name() : pal.textMuted.name(),
                     active ? QStringLiteral("500") : QStringLiteral("400")));
        }
    }
}

void SettingsPage::updateAccentChipStyles() {
    const auto& pal = theme_->palette();
    const QColor sys_hl = ThemeManager::presetColor(AccentPreset::System, pal.accent);
    for (const auto& chip : accent_chips_) {
        if (!chip.btn || !chip.dot || !chip.label) continue;
        const QColor c = (chip.preset == AccentPreset::System)
            ? sys_hl
            : ThemeManager::presetColor(chip.preset, sys_hl);
        const bool active = (chip.preset == theme_->accentPreset());
        chip.btn->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
            "QPushButton:hover { border-color: %3; }")
            .arg(
                pal.hoverBg.name(),
                active ? pal.accent.name() : pal.border.name(),
                pal.accent.name()
            ));
        chip.dot->setStyleSheet(QStringLiteral(
            "background-color: %1; border-radius: 4px; border: none;").arg(c.name()));
        chip.label->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-size: 12px; color: %1;")
            .arg(active ? pal.textPrimary.name() : pal.textSecondary.name()));
    }
}

void SettingsPage::applyTheme() {
    const auto& pal = theme_->palette();

    setStyleSheet(QStringLiteral(R"(
        SettingsPage, QScrollArea, QScrollArea > QWidget > QWidget {
            background-color: %1;
            color: %2;
        }
        #settingsHeaderBar {
            background-color: %1;
        }
        #settingsDivider {
            background-color: %4;
            border: none;
        }
        #settingsPageTitle, #settingsSectionTitle {
            font-size: 15px;
            font-weight: 600;
            color: %2;
        }
        #settingsSectionHint {
            font-size: 12px;
            color: %6;
        }
        #settingsCard {
            background-color: %3;
            border: 1px solid %4;
            border-radius: 12px;
        }
        #settingsCardHeading {
            font-size: 13px;
            font-weight: 600;
            color: %2;
        }
        #settingsHint {
            font-size: 11.5px;
            color: %6;
        }
        #settingsSliderValue {
            font-size: 12px;
            color: %7;
        }
        QFormLayout > QLabel {
            font-size: 12px;
            color: %6;
        }
        QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {
            background-color: %1;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 10px;
            font-size: 12px;
        }
        QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus {
            border-color: %5;
        }
        QSlider::groove:horizontal {
            height: 4px;
            background: %4;
            border-radius: 2px;
        }
        QSlider::sub-page:horizontal {
            background: %5;
            border-radius: 2px;
        }
        QSlider::handle:horizontal {
            width: 12px;
            height: 12px;
            margin: -4px 0;
            border-radius: 6px;
            background: %2;
        }
        QCheckBox {
            font-size: 12px;
            color: %2;
            spacing: 8px;
        }
        QCheckBox::indicator {
            width: 16px;
            height: 16px;
            border-radius: 4px;
            border: 1px solid %4;
            background: %1;
        }
        QCheckBox::indicator:checked {
            background: %5;
            border-color: %5;
        }
        #settingsSecondaryBtn {
            background-color: %1;
            color: %7;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 12px;
            font-size: 12px;
            font-weight: 500;
        }
        #settingsSecondaryBtn:hover {
            background-color: %8;
            color: %2;
        }
        #settingsIconBtn {
            background-color: %1;
            color: %7;
            border: 1px solid %4;
            border-radius: 8px;
            font-size: 14px;
            font-weight: 500;
        }
        #settingsIconBtn:hover {
            background-color: %8;
            color: %2;
        }
        #settingsPrimaryBtn {
            background-color: %5;
            color: %9;
            border: none;
            border-radius: 8px;
            padding: 6px 14px;
            font-size: 12px;
            font-weight: 600;
        }
        #settingsPrimaryBtn:hover {
            background-color: %10;
        }
    )").arg(
        pal.windowBg.name(),
        pal.textPrimary.name(),
        pal.surfaceBg.name(),
        pal.border.name(),
        pal.accent.name(),
        pal.textMuted.name(),
        pal.textSecondary.name(),
        pal.hoverBg.name(),
        pal.accentText.name(),
        pal.accentHover.name()
    ));

    updateNavStyles();
    updateAccentChipStyles();
}

} // namespace ciel::studio
