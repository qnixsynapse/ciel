#pragma once

#include "ui/theme_manager.hpp"

#include <QElapsedTimer>
#include <QPixmap>
#include <QPointF>
#include <QTimer>
#include <QWidget>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <vector>

namespace ciel::studio {

enum class OrbState {
    Resting,
    Prefill,
    Reasoning,
    ToolCalling,
    Compacting,
    Dreaming,
    Streaming,
    Vanished
};

class ThroughputTracker {
public:
    void reset() noexcept {
        has_last_chunk_ = false;
        live_tps_ema_ = 0.0;
        server_tps_ = 0.0;
        resetPrefill();
    }

    void resetPrefill() noexcept {
        has_last_prefill_ = false;
        last_prefill_processed_ = -1;
        prefill_tps_ema_ = 0.0;
    }

    void setServerTps(double tps) noexcept {
        if (tps <= 0.0) return;
        const double clamped = std::clamp(tps, 0.5, 400.0);
        server_tps_ = server_tps_ > 0.1
            ? (server_tps_ * 0.65 + clamped * 0.35)
            : clamped;
        live_tps_ema_ = std::max(live_tps_ema_, server_tps_);
    }

    void recordChunk() noexcept {
        const auto now = std::chrono::steady_clock::now();
        if (has_last_chunk_) {
            const double dt = std::chrono::duration<double>(now - last_chunk_).count();
            const double clamped_dt = std::max(0.008, dt);
            const double inst_tps = std::min(160.0, 1.0 / clamped_dt);
            live_tps_ema_ = live_tps_ema_ > 0.1
                ? (live_tps_ema_ * 0.72 + inst_tps * 0.28)
                : inst_tps;
        } else {
            has_last_chunk_ = true;
            live_tps_ema_ = server_tps_ > 0.1 ? server_tps_ : 24.0;
        }
        last_chunk_ = now;
    }

    // Estimates prefill token throughput from prompt_progress deltas.
    // Returns true if forward token progress was observed.
    bool recordPrefillProgress(int processed, int total, int cache) noexcept {
        if (total <= 0 || processed <= 0) {
            return false;
        }
        int delta_tokens = 0;
        if (last_prefill_processed_ < 0 || processed < last_prefill_processed_) {
            delta_tokens = std::max(0, processed - std::max(0, cache));
        } else {
            delta_tokens = processed - last_prefill_processed_;
        }
        last_prefill_processed_ = processed;
        if (delta_tokens <= 0) {
            return false;
        }

        const auto now = std::chrono::steady_clock::now();
        if (has_last_prefill_) {
            const double dt = std::chrono::duration<double>(now - last_prefill_).count();
            const double clamped_dt = std::max(0.01, dt);
            const double inst_tps = std::clamp(static_cast<double>(delta_tokens) / clamped_dt, 20.0, 8000.0);
            prefill_tps_ema_ = prefill_tps_ema_ > 1.0
                ? (prefill_tps_ema_ * 0.72 + inst_tps * 0.28)
                : inst_tps;
        } else {
            has_last_prefill_ = true;
            prefill_tps_ema_ = std::clamp(static_cast<double>(delta_tokens) / 0.25, 120.0, 4000.0);
        }
        last_prefill_ = now;
        return true;
    }

    void decay(double dt_sec) noexcept {
        live_tps_ema_ *= std::exp(-3.5 * dt_sec);
        prefill_tps_ema_ *= std::exp(-2.5 * dt_sec);
    }

    [[nodiscard]] double tpsEma() const noexcept { return live_tps_ema_; }
    [[nodiscard]] double prefillTpsEma() const noexcept { return prefill_tps_ema_; }
    [[nodiscard]] double prefillScale() const noexcept {
        return prefill_tps_ema_ > 1.0
            ? std::clamp(prefill_tps_ema_ / 500.0, 0.2, 2.2)
            : 0.0;
    }

private:
    std::chrono::steady_clock::time_point last_chunk_{};
    bool has_last_chunk_ = false;
    double live_tps_ema_ = 0.0;
    double server_tps_ = 0.0;

    std::chrono::steady_clock::time_point last_prefill_{};
    bool has_last_prefill_ = false;
    int last_prefill_processed_ = -1;
    double prefill_tps_ema_ = 0.0;
};

class TransformerOrbWidget final : public QWidget {
    Q_OBJECT

public:
    explicit TransformerOrbWidget(ThemeManager* theme, QWidget* parent = nullptr);

    [[nodiscard]] OrbState state() const noexcept { return state_; }
    [[nodiscard]] double liveTps() const noexcept { return throughput_.tpsEma(); }

    void setState(OrbState state);
    void setHeadlessMode(bool headless);
    void setCustomRadius(std::optional<double> radius);
    void setTargetPosition(const QPointF& pos, bool snap = false);
    void stepFrame(double dt_sec);
    [[nodiscard]] QPixmap renderPixmap(int size_px = 64) const;
    void onTokenChunk();
    void onPrefillProgress(int processed, int total, int cache);
    void setServerTps(double tps);

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private slots:
    void tick();

private:
    struct IngestParticle {
        double angle = 0.0;
        double dist = 0.0;
        double speed = 0.0;
        double alpha = 0.85;
    };

    void ensureTimerRunning();
    void syncOverlayBounds();
    void advanceAnimation(double dt);
    void paintOrb(QPainter& p, const QPointF& center) const;
    [[nodiscard]] QColor blendedStateColor() const;
    [[nodiscard]] double approach(double curr, double target, double rate, double dt) const noexcept;
    [[nodiscard]] double rand01() noexcept;

    ThemeManager* theme_ = nullptr;
    QTimer timer_;
    QElapsedTimer frame_clock_;
    qint64 last_tick_ns_ = 0;
    bool headless_ = false;

    OrbState state_ = OrbState::Resting;
    ThroughputTracker throughput_;

    double opacity_ = 1.0;
    double target_opacity_ = 1.0;

    bool has_pos_ = false;
    double x_ = 0.0;
    double y_ = 0.0;
    double vx_ = 0.0;
    double vy_ = 0.0;
    double target_x_ = 0.0;
    double target_y_ = 0.0;

    double radius_ = 23.0;       // ~46px diameter in Resting
    double target_radius_ = 23.0;
    std::optional<double> custom_radius_;

    double phase_ = 0.0;
    double w_prefill_ = 0.0;
    double w_reasoning_ = 0.0;
    double w_tool_ = 0.0;
    double w_compacting_ = 0.0;
    double w_dreaming_ = 0.0;
    double w_streaming_ = 0.0;

    double open_l_ = 1.0;
    double open_r_ = 1.0;
    double brow_l_ = 0.04;
    double brow_r_ = 0.04;
    double cheek_squint_ = 0.14;

    double gaze_x_ = 0.0;
    double gaze_y_ = 0.0;
    double saccade_x_ = 0.0;
    double saccade_y_ = 0.0;
    double saccade_timer_ = 0.4;

    double blink_timer_ = 2.6;
    double blink_phase_ = 0.0;
    double blink_closure_ = 0.0;
    bool double_blink_pending_ = false;

    std::array<double, 12> ffn_nodes_{};
    std::array<double, 10> attn_pulses_{};
    double ffn_accum_ = 0.0;
    double attn_accum_ = 0.0;
    std::vector<IngestParticle> ingest_particles_;

    double token_pulse_ = 0.0;
    double bounce_vy_ = 0.0;
    double bounce_y_ = 0.0;
    double blush_alpha_ = 0.36;
    double squash_ = 0.0;
    double smile_timer_ = 3.8;
    double smile_hold_ = 0.0;
    double sparkle_phase_ = 0.0;

    uint32_t rng_state_ = 0x9E3779B9u;
};

} // namespace ciel::studio
