#pragma once

#include "bridge/agent_bridge.hpp"
#include "config.hpp"
#include "engine/hw_probe.hpp"
#include "ui/theme_manager.hpp"

#include <QElapsedTimer>
#include <QLabel>
#include <QListWidget>
#include <QProgressBar>
#include <QScrollArea>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>

namespace ciel::studio {

/// Area-filled live speed sparkline for non-technical readability.
class SparklineWidget final : public QWidget {
    Q_OBJECT

public:
    explicit SparklineWidget(ThemeManager* theme, QWidget* parent = nullptr);
    void pushSample(double value);
    void clear();
    size_t sampleCount() const { return samples_.size(); }

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    ThemeManager* theme_ = nullptr;
    std::deque<double> samples_;
    static constexpr size_t kMaxSamples = 48;
};

/// Smooth rounded bar gauge for VRAM / RAM / Disk with plain-English subtitle.
class ResourceGaugeWidget final : public QWidget {
    Q_OBJECT

public:
    explicit ResourceGaugeWidget(ThemeManager* theme, QString title, QWidget* parent = nullptr);
    void setUsage(double ratio, const QString& detailText, const QColor& fillColor = QColor());

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    ThemeManager* theme_ = nullptr;
    QString title_;
    QString detail_text_;
    double ratio_ = 0.0;
    QColor custom_color_;
};

/// Dual circular donut rings for "Memory Reuse (KV Cache)" and "AI Certainty (Confidence)".
class DualRingGaugeWidget final : public QWidget {
    Q_OBJECT

public:
    explicit DualRingGaugeWidget(ThemeManager* theme, QWidget* parent = nullptr);
    void setCacheStats(double ratio, const QString& subtitle);
    void setConfidenceStats(double ratio, const QString& subtitle);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    ThemeManager* theme_ = nullptr;
    double cache_ratio_ = 0.0;
    QString cache_sub_ = QStringLiteral("--");
    double conf_ratio_ = 0.0;
    QString conf_sub_ = QStringLiteral("--");
};

/// Visual horizontal bar chart comparing the chosen word vs top alternatives.
class CandidateBarsWidget final : public QWidget {
    Q_OBJECT

public:
    explicit CandidateBarsWidget(ThemeManager* theme, QWidget* parent = nullptr);
    void setCandidates(const QString& chosenToken, double chosenProb, const QVector<TokenCandidateItem>& candidates);
    void clear();

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    ThemeManager* theme_ = nullptr;
    QString chosen_token_;
    double chosen_prob_ = 0.0;
    bool has_selection_ = false;
    QVector<TokenCandidateItem> candidates_;
};

/// Live neural-network & Transformer Orb internal visualizer (4x4 causal attention -> Orb core -> 3->6->3 FFN).
class NeuralActivityWidget final : public QWidget {
    Q_OBJECT

public:
    enum class Phase {
        Idle,
        Prefill,
        Reasoning,
        ToolCalling,
        Streaming
    };

    explicit NeuralActivityWidget(ThemeManager* theme, QWidget* parent = nullptr);

    void setPhase(Phase phase);
    void pulseToken(double certainty = 0.85, double tpsHint = 0.0);
    void setThroughput(double tps);
    void reset();

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private slots:
    void tick();

private:
    void ensureRunning();
    double rand01();

    ThemeManager* theme_ = nullptr;
    QTimer anim_timer_;
    QElapsedTimer clock_;
    qint64 last_ns_ = 0;

    Phase phase_ = Phase::Idle;
    double phase_time_ = 0.0;
    double activity_ = 0.0;
    double live_tps_ = 0.0;
    double last_certainty_ = 0.85;
    double blink_timer_ = 2.4;
    double blink_closure_ = 0.0;
    uint32_t rng_state_ = 0x9E3779B9u;

    std::array<double, 10> attn_pulses_{};
    std::array<double, 12> ffn_nodes_{}; // 3 input + 6 hidden + 3 output
    std::array<double, 6> bridge_pulses_{};
};

class TelemetryDashboard final : public QWidget {
    Q_OBJECT

public:
    explicit TelemetryDashboard(ThemeManager* theme, QWidget* parent = nullptr);
    ~TelemetryDashboard() override;

public slots:
    void resetTurn();
    void onTurnStarted();
    void onPrefillProgress(int processed, int total, int cache);
    void onReasoningActivity();
    void onToolActivity();
    void onTokenDeltaActivity();
    void onTurnFinished(double tps);
    void onConfigUpdated(const ciel::Config& cfg);
    void onFitPlanJson(const QString& json);
    void setModelLoadingState(const QString& modelName, bool loading, double progress = -1.0);
    void onTimingsUpdated(int cacheTokens, int promptTokens, double promptTps, int predictedTokens, double predictedTps);
    void onTokenSample(const ciel::studio::TokenSampleItem& sample);
    void refreshHardware();
    void applyTheme();

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private slots:
    void onTokenRowSelected(int row);
    void flushPendingTokenSamples();

private:
    ThemeManager* theme_ = nullptr;
    QScrollArea* scroll_area_ = nullptr;
    QTimer* hw_timer_ = nullptr;
    QTimer* token_flush_timer_ = nullptr;
    std::atomic<bool> hw_probe_in_flight_{false};

    QLabel* title_label_ = nullptr;
    QLabel* fit_badge_label_ = nullptr;
    QLabel* model_load_label_ = nullptr;
    QProgressBar* model_load_bar_ = nullptr;
    QTimer* model_load_timer_ = nullptr;
    std::chrono::steady_clock::time_point model_load_start_tp_{};
    QString loading_model_name_;
    double loading_progress_ = -1.0;
    QLabel* sampler_badge_label_ = nullptr;

    ResourceGaugeWidget* vram_gauge_ = nullptr;
    ResourceGaugeWidget* ram_gauge_ = nullptr;
    QLabel* cpu_disk_label_ = nullptr;

    NeuralActivityWidget* neural_viz_ = nullptr;

    QLabel* speed_label_ = nullptr;
    SparklineWidget* tg_sparkline_ = nullptr;
    QLabel* tok_hdr_label_ = nullptr;
    QLabel* cand_hdr_label_ = nullptr;
    DualRingGaugeWidget* rings_widget_ = nullptr;

    QListWidget* token_list_ = nullptr;
    CandidateBarsWidget* candidate_bars_ = nullptr;

    double last_pp_tps_ = 0.0;
    double last_tg_tps_ = 0.0;
    std::deque<TokenSampleItem> turn_samples_;
    std::deque<TokenSampleItem> pending_samples_;
    double sum_confidence_ = 0.0;
    int total_confidence_tokens_ = 0;
    static constexpr size_t kMaxStoredTokens = 256;
};

} // namespace ciel::studio
