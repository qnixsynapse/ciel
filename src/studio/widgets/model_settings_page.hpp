#pragma once

#include "bridge/agent_bridge.hpp"
#include "config.hpp"
#include "engine/fit_planner.hpp"
#include "ui/theme_manager.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QWidget>

namespace ciel::studio {

struct ModelPresetEntry {
    QString modelId;
    QString modelPath;
    QString kvTypeK = QStringLiteral("auto");
    QString kvTypeV = QStringLiteral("auto");
    int contextLength = 0;       // c (0 = auto)
    int minFitContext = 4096;    // fit-ctx (-fitc)
    int fitTargetMib = 500;      // fit-target (-fitt)
    QString loadMode = QStringLiteral("none");
    bool cpuMoe = false;         // -cmoe
    int moeCacheMib = 0;         // --moe-cache-mib
    int nGpuLayers = -1;         // -ngl (-1 = auto)
    bool fitEnabled = true;      // fit = on/off
    bool isMoe = false;          // hint for UI/calculation
    QString mmprojPath;          // optional mmproj from INI
    QString draftModelPath;      // optional model-draft / mtp from INI
    QString plePath;             // optional ple / shard from INI
};

class ModelSettingsPage final : public QWidget {
    Q_OBJECT

public:
    explicit ModelSettingsPage(ThemeManager* theme, QWidget* parent = nullptr);

    void setModels(const QVector<ModelItem>& models);
    void setConfig(const ciel::Config& cfg);
    void selectModel(const QString& modelId);

    [[nodiscard]] static QString defaultManagedPresetPath();
    [[nodiscard]] static QString activePresetPath(const ciel::Config& cfg);

signals:
    void backRequested();
    void presetSaved(const QString& presetPath);
    void noticeRequested(const QString& message);

private slots:
    void applyTheme();
    void onModelSelectionChanged(int index);
    void onCalculateFitClicked();
    void onSaveClicked();
    void onResetClicked();

private:
    void loadPresetFile();
    void populateFieldsForModel(const QString& modelId);
    ModelPresetEntry collectFieldsForModel(const QString& modelId) const;
    QString resolveModelPath(const QString& modelId) const;
    void applyFitPlanToUi(const ciel::engine::FitPlan& plan, const QString& sourceTag);
    void startLlamaMeasure(
        const QString& hostBin,
        const QString& modelPath,
        const QString& plePath,
        const QString& targetModelId,
        int targetCtx,
        int minCtx,
        int fitTargetMib,
        const QString& kvK,
        const QString& kvV,
        bool isMoe,
        bool useCmoe,
        uint32_t nLayers,
        uint64_t extraVramBytes,
        const ciel::engine::FitPlan& fallbackPlan,
        int attempt
    );

    QPointer<QProcess> measure_proc_;

    ThemeManager* theme_ = nullptr;
    ciel::Config config_;
    QVector<ModelItem> models_;
    QMap<QString, ModelPresetEntry> presets_;
    QString current_model_id_;

    QPushButton* back_btn_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* subtitle_label_ = nullptr;
    QLabel* preset_path_label_ = nullptr;

    QComboBox* model_combo_ = nullptr;
    QLineEdit* model_path_edit_ = nullptr;
    QPushButton* model_path_browse_btn_ = nullptr;
    QLineEdit* ple_path_edit_ = nullptr;
    QPushButton* ple_path_browse_btn_ = nullptr;
    QLineEdit* mmproj_path_edit_ = nullptr;
    QPushButton* mmproj_path_browse_btn_ = nullptr;
    QLineEdit* mtp_path_edit_ = nullptr;
    QPushButton* mtp_path_browse_btn_ = nullptr;
    QComboBox* kv_k_combo_ = nullptr;
    QComboBox* kv_v_combo_ = nullptr;
    QSpinBox* ctx_spin_ = nullptr;
    QSpinBox* fit_ctx_spin_ = nullptr;
    QSpinBox* fit_target_spin_ = nullptr;
    QComboBox* load_mode_combo_ = nullptr;
    QSpinBox* ngl_spin_ = nullptr;
    QCheckBox* cmoe_check_ = nullptr;
    QSpinBox* moe_cache_spin_ = nullptr;
    QCheckBox* fit_check_ = nullptr;
    QLabel* fit_summary_label_ = nullptr;

    QPushButton* calc_fit_btn_ = nullptr;
    QPushButton* reset_btn_ = nullptr;
    QPushButton* save_btn_ = nullptr;
};

} // namespace ciel::studio
