#pragma once

#include "config.hpp"
#include "ui/theme_manager.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStringList>
#include <QVector>
#include <QWidget>
#include <QVBoxLayout>
#include <array>
#include <vector>

namespace ciel::studio {

class ToolsetsPage;

class SettingsPage final : public QWidget {
    Q_OBJECT

public:
    enum class Section : int {
        Appearance = 0,
        Provider = 1,
        Sampling = 2,
        Memory = 3,
        Background = 4,
        QuickAsk = 5,
        WebUI = 6,
        AcpAgents = 7,
        Toolsets = 8,
    };

    explicit SettingsPage(ThemeManager* theme, QWidget* parent = nullptr);

    void embedToolsetsPage(ToolsetsPage* page);
    void setActiveSection(Section section);
    void loadConfig(const ciel::Config& cfg);
    void setWebServerUrls(const QStringList& urls, bool running);

signals:
    void backRequested();
    void configSaved(const ciel::Config& cfg);
    void noticeRequested(const QString& message);
    void toolsetsTabSelected();

private slots:
    void applyTheme();
    void handleSave();
    void handleReset();

private:
    void updateNavStyles();
    void updateAccentChipStyles();
    void syncControlsFromConfig(const ciel::Config& cfg);
    void rebuildAcpRows();
    void addAcpRow(const ciel::AcpAgentProfile& profile);
    std::vector<ciel::AcpAgentProfile> collectAcpProfiles() const;

    ThemeManager* theme_ = nullptr;
    ciel::Config current_cfg_;
    Section active_section_ = Section::Appearance;

    QPushButton* back_btn_ = nullptr;
    QPushButton* reset_btn_ = nullptr;
    QPushButton* save_btn_ = nullptr;

    QWidget* nav_rail_ = nullptr;
    QFrame* nav_divider_ = nullptr;
    struct NavEntry {
        Section section;
        QPushButton* btn = nullptr;
        QWidget* indicator = nullptr;
    };
    std::array<NavEntry, 9> nav_entries_{};

    QStackedWidget* section_stack_ = nullptr;
    QWidget* toolsets_slot_ = nullptr;
    ToolsetsPage* embedded_toolsets_ = nullptr;

    // Appearance
    QComboBox* theme_combo_ = nullptr;
    QCheckBox* hide_sidebar_check_ = nullptr;
    struct AccentChip {
        AccentPreset preset;
        QPushButton* btn = nullptr;
        QWidget* dot = nullptr;
        QLabel* label = nullptr;
    };
    std::array<AccentChip, 5> accent_chips_{};

    // Provider & Model
    QComboBox* provider_combo_ = nullptr;
    QLineEdit* url_edit_ = nullptr;
    QLineEdit* api_key_edit_ = nullptr;
    QLineEdit* model_edit_ = nullptr;
    QComboBox* effort_combo_ = nullptr;
    QSpinBox* remote_ctx_spin_ = nullptr;

    QFrame* llama_advanced_card_ = nullptr;
    QCheckBox* slot_save_enabled_check_ = nullptr;
    QLineEdit* slot_save_path_edit_ = nullptr;
    QSpinBox* slot_save_min_tokens_spin_ = nullptr;

    // Sampling (sliders + live value labels)
    QSlider* sampler_temp_slider_ = nullptr;
    QLabel* sampler_temp_val_ = nullptr;
    QSlider* sampler_top_p_slider_ = nullptr;
    QLabel* sampler_top_p_val_ = nullptr;
    QSlider* sampler_top_k_slider_ = nullptr;
    QLabel* sampler_top_k_val_ = nullptr;
    QSlider* sampler_min_p_slider_ = nullptr;
    QLabel* sampler_min_p_val_ = nullptr;
    QSlider* sampler_repeat_slider_ = nullptr;
    QLabel* sampler_repeat_val_ = nullptr;

    // Memory
    QLineEdit* memory_dir_edit_ = nullptr;
    QCheckBox* auto_dream_check_ = nullptr;
    QDoubleSpinBox* compact_thresh_spin_ = nullptr;

    // Background
    QCheckBox* run_watch_daemon_check_ = nullptr;
    QCheckBox* start_at_login_check_ = nullptr;

    // Quick Ask
    QCheckBox* quick_ask_enabled_check_ = nullptr;
    QLineEdit* quick_ask_shortcut_edit_ = nullptr;
    QComboBox* quick_ask_position_combo_ = nullptr;
    QCheckBox* quick_ask_auto_screen_check_ = nullptr;
    QCheckBox* quick_ask_pinned_check_ = nullptr;

    // Web UI
    QCheckBox* web_server_enabled_check_ = nullptr;
    QSpinBox* web_server_port_spin_ = nullptr;
    QLineEdit* web_server_pin_edit_ = nullptr;
    QPushButton* web_server_pin_toggle_btn_ = nullptr;
    QPushButton* web_server_pin_gen_btn_ = nullptr;
    QLabel* web_server_url_label_ = nullptr;

    // ACP Agents (external CLI agents driven over Agent Client Protocol)
    struct AcpRow {
        QWidget* widget = nullptr;
        QCheckBox* enabled = nullptr;
        QLineEdit* name = nullptr;
        QLineEdit* command = nullptr;
        QLineEdit* args = nullptr;
        QCheckBox* auto_approve = nullptr;
    };
    QVector<AcpRow> acp_rows_;
    QVBoxLayout* acp_rows_layout_ = nullptr;
};

} // namespace ciel::studio
