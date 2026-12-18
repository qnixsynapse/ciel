#pragma once

#include "config.hpp"
#include "ui/theme_manager.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QWidget>
#include <array>

namespace ciel::studio {

class SettingsPage final : public QWidget {
    Q_OBJECT

public:
    explicit SettingsPage(ThemeManager* theme, QWidget* parent = nullptr);

    void loadConfig(const ciel::Config& cfg);

signals:
    void backRequested();
    void configSaved(const ciel::Config& cfg);
    void noticeRequested(const QString& message);
    void modelHubRequested();

private slots:
    void applyTheme();
    void handleSave();

private:
    ThemeManager* theme_ = nullptr;
    ciel::Config current_cfg_;

    QPushButton* back_btn_ = nullptr;
    QPushButton* save_btn_ = nullptr;

    QComboBox* theme_combo_ = nullptr;
    QCheckBox* hide_sidebar_check_ = nullptr;
    QComboBox* accent_combo_ = nullptr;
    struct AccentDot {
        AccentPreset preset;
        QPushButton* btn = nullptr;
    };
    std::array<AccentDot, 5> accent_dots_{};

    QComboBox* provider_combo_ = nullptr;
    QLineEdit* url_edit_ = nullptr;
    QLineEdit* api_key_edit_ = nullptr;
    QLineEdit* hf_token_edit_ = nullptr;
    QLineEdit* model_edit_ = nullptr;
    QLineEdit* models_dir_edit_ = nullptr;
    QPushButton* models_dir_browse_btn_ = nullptr;
    QPushButton* open_hub_btn_ = nullptr;
    QCheckBox* override_fit_check_ = nullptr;
    QLineEdit* llama_env_edit_ = nullptr;
    QPushButton* llama_env_browse_btn_ = nullptr;
    QLineEdit* llama_preset_edit_ = nullptr;
    QPushButton* llama_preset_browse_btn_ = nullptr;
    QPushButton* import_llama_cfg_btn_ = nullptr;
    QComboBox* effort_combo_ = nullptr;
    QSpinBox* ctx_spin_ = nullptr;
    QSpinBox* remote_ctx_spin_ = nullptr;
    QDoubleSpinBox* sampler_temp_spin_ = nullptr;
    QDoubleSpinBox* sampler_top_p_spin_ = nullptr;
    QSpinBox* sampler_top_k_spin_ = nullptr;
    QDoubleSpinBox* sampler_min_p_spin_ = nullptr;
    QDoubleSpinBox* sampler_repeat_spin_ = nullptr;
    QCheckBox* slot_save_enabled_check_ = nullptr;
    QLineEdit* slot_save_path_edit_ = nullptr;
    QSpinBox* slot_save_min_tokens_spin_ = nullptr;

    QLineEdit* memory_dir_edit_ = nullptr;
    QCheckBox* auto_dream_check_ = nullptr;
    QDoubleSpinBox* compact_thresh_spin_ = nullptr;

    QCheckBox* run_watch_daemon_check_ = nullptr;
    QCheckBox* start_at_login_check_ = nullptr;
};

} // namespace ciel::studio
