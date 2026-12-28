#include "widgets/transformer_orb_widget.hpp"

#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

namespace {

struct Vec2 {
    double x;
    double y;
};

constexpr std::array<Vec2, 12> kFfnNodes = {{
    {-0.26, 0.25}, {0.00, 0.27}, {0.26, 0.25},
    {-0.52, 0.46}, {-0.31, 0.49}, {-0.10, 0.51},
    {0.10, 0.51}, {0.31, 0.49}, {0.52, 0.46},
    {-0.24, 0.70}, {0.00, 0.73}, {0.24, 0.70},
}};

struct Edge {
    int u;
    int v;
};

constexpr auto buildFfnEdges() {
    std::array<Edge, 36> edges{};
    size_t idx = 0;
    for (int i = 0; i < 3; ++i) {
        for (int h = 3; h < 9; ++h) {
            edges[idx++] = {i, h};
        }
    }
    for (int h = 3; h < 9; ++h) {
        for (int o = 9; o < 12; ++o) {
            edges[idx++] = {h, o};
        }
    }
    return edges;
}

constexpr std::array<Edge, 36> kFfnEdges = buildFfnEdges();
constexpr double kPi = 3.14159265358979323846;

} // namespace

TransformerOrbWidget::TransformerOrbWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setFocusPolicy(Qt::NoFocus);

    timer_.setTimerType(Qt::PreciseTimer);
    timer_.setInterval(16); // ~60 Hz
    connect(&timer_, &QTimer::timeout, this, &TransformerOrbWidget::tick);

    frame_clock_.start();
    last_tick_ns_ = frame_clock_.nsecsElapsed();

    setState(OrbState::Resting);
}

void TransformerOrbWidget::ensureTimerRunning() {
    if (headless_ || !isVisible()) return;
    if (!timer_.isActive()) {
        last_tick_ns_ = frame_clock_.nsecsElapsed();
        timer_.start();
    }
}

void TransformerOrbWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (headless_) return;
    if (state_ == OrbState::Vanished) {
        opacity_ = 0.0;
        timer_.stop();
        hide();
        return;
    }
    ensureTimerRunning();
}

void TransformerOrbWidget::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    if (timer_.isActive()) {
        timer_.stop();
    }
}

void TransformerOrbWidget::setHeadlessMode(bool headless) {
    headless_ = headless;
    if (headless_) {
        timer_.stop();
        hide();
    }
}

void TransformerOrbWidget::setCustomRadius(std::optional<double> radius) {
    custom_radius_ = radius;
    if (custom_radius_.has_value() && state_ != OrbState::Vanished) {
        target_radius_ = *custom_radius_;
    }
}

void TransformerOrbWidget::setState(OrbState state) {
    const OrbState prev_state = state_;
    state_ = state;
    switch (state_) {
    case OrbState::Resting:
        target_opacity_ = 1.0;
        target_radius_ = custom_radius_.value_or(23.0); // ~46px diameter
        throughput_.reset();
        if (prev_state != OrbState::Resting) {
            // Friendly little greeting hop when entering Resting
            bounce_vy_ = -52.0;
            squash_ = 0.14;
            smile_hold_ = 1.4;
        }
        timer_.setInterval(16); // ~60 Hz gentle hover
        if (!headless_) {
            show();
            raise();
            ensureTimerRunning();
        }
        break;
    case OrbState::Prefill:
        throughput_.resetPrefill();
        [[fallthrough]];
    case OrbState::Reasoning:
    case OrbState::ToolCalling:
    case OrbState::Compacting:
    case OrbState::Dreaming:
        target_opacity_ = 1.0;
        target_radius_ = custom_radius_.value_or(11.5);
        timer_.setInterval(16); // ~60 Hz
        if (!headless_) {
            show();
            raise();
            ensureTimerRunning();
        }
        break;
    case OrbState::Streaming:
        target_opacity_ = 1.0;
        target_radius_ = custom_radius_.value_or(7.0); // ~14px true cursor height matching 15px prose
        timer_.setInterval(16); // ~60 Hz
        if (!headless_) {
            show();
            raise();
            ensureTimerRunning();
        }
        break;
    case OrbState::Vanished:
        target_opacity_ = 0.0;
        target_radius_ = 4.0;
        if (!headless_) {
            if (isVisible()) {
                ensureTimerRunning();
            } else {
                opacity_ = 0.0;
                radius_ = target_radius_;
                timer_.stop();
                hide();
            }
        }
        break;
    }
}

void TransformerOrbWidget::syncOverlayBounds() {
    if (headless_ || !has_pos_) return;
    const double max_r = std::max({radius_, target_radius_, 8.0});
    const int half = static_cast<int>(std::ceil(max_r * 2.0)) + 4;
    const QRect target_rect(
        static_cast<int>(std::floor(x_)) - half,
        static_cast<int>(std::floor(y_)) - half,
        half * 2,
        half * 2
    );
    if (geometry() != target_rect) {
        setGeometry(target_rect);
    }
}

void TransformerOrbWidget::setTargetPosition(const QPointF& pos, bool snap) {
    target_x_ = pos.x();
    target_y_ = pos.y();
    if (!has_pos_ || snap) {
        x_ = target_x_;
        y_ = target_y_;
        vx_ = 0.0;
        vy_ = 0.0;
        has_pos_ = true;
        syncOverlayBounds();
    }
}

void TransformerOrbWidget::onTokenChunk() {
    throughput_.recordChunk();
    if (state_ == OrbState::Streaming) {
        token_pulse_ = 1.0;
        bounce_vy_ = -36.0;
        squash_ = std::max(squash_, 0.10);
    }
    for (int k = 0; k < 2; ++k) {
        const size_t idx = static_cast<size_t>(rand01() * static_cast<double>(ffn_nodes_.size())) % ffn_nodes_.size();
        ffn_nodes_[idx] = 1.1;
    }
    const size_t a_idx = static_cast<size_t>(rand01() * static_cast<double>(attn_pulses_.size())) % attn_pulses_.size();
    attn_pulses_[a_idx] = 0.9;
}

void TransformerOrbWidget::setServerTps(double tps) {
    throughput_.setServerTps(tps);
}

void TransformerOrbWidget::onPrefillProgress(int processed, int total, int cache) {
    if (!throughput_.recordPrefillProgress(processed, total, cache)) {
        return;
    }
    for (int k = 0; k < 2; ++k) {
        const size_t idx = static_cast<size_t>(rand01() * static_cast<double>(ffn_nodes_.size())) % ffn_nodes_.size();
        ffn_nodes_[idx] = 1.0;
    }
    const size_t a_idx = static_cast<size_t>(rand01() * static_cast<double>(attn_pulses_.size())) % attn_pulses_.size();
    attn_pulses_[a_idx] = 0.85;
}

double TransformerOrbWidget::approach(double curr, double target, double rate, double dt) const noexcept {
    return curr + (target - curr) * (1.0 - std::exp(-rate * dt));
}

double TransformerOrbWidget::rand01() noexcept {
    rng_state_ ^= rng_state_ << 13;
    rng_state_ ^= rng_state_ >> 17;
    rng_state_ ^= rng_state_ << 5;
    return static_cast<double>(rng_state_ & 0x00FFFFFFu) / static_cast<double>(0x01000000u);
}

QColor TransformerOrbWidget::blendedStateColor() const {
    const auto& pal = theme_->palette();
    QColor c = pal.accent;
    c = ThemeManager::lerpColor(c, pal.prefillColor, std::clamp(w_prefill_, 0.0, 1.0));
    c = ThemeManager::lerpColor(c, pal.reasoningColor, std::clamp(w_reasoning_, 0.0, 1.0));
    c = ThemeManager::lerpColor(c, pal.toolColor, std::clamp(w_tool_, 0.0, 1.0));
    c = ThemeManager::lerpColor(c, pal.compactingColor, std::clamp(w_compacting_, 0.0, 1.0));
    c = ThemeManager::lerpColor(c, pal.dreamColor, std::clamp(w_dreaming_, 0.0, 1.0));
    return c;
}

void TransformerOrbWidget::tick() {
    const qint64 now_ns = frame_clock_.nsecsElapsed();
    const double raw_dt = static_cast<double>(now_ns - last_tick_ns_) / 1e9;
    last_tick_ns_ = now_ns;
    const double dt = std::clamp(raw_dt, 0.001, 0.033);

    advanceAnimation(dt);
    syncOverlayBounds();
    update();
}

void TransformerOrbWidget::stepFrame(double dt_sec) {
    const double dt = std::clamp(dt_sec, 0.001, 0.1);
    advanceAnimation(dt);
}

QPixmap TransformerOrbWidget::renderPixmap(int size_px) const {
    const int sz = std::clamp(size_px, 16, 256);
    QPixmap pm(sz, sz);
    pm.fill(Qt::transparent);
    if (opacity_ <= 0.01) return pm;
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const double base_r = custom_radius_.value_or(radius_);
    const double scale = (base_r > 0.1) ? ((static_cast<double>(sz) * 0.43) / base_r) : 1.0;
    p.translate(sz * 0.5, sz * 0.5);
    p.scale(scale, scale);
    paintOrb(p, QPointF(0.0, 0.0));
    return pm;
}

void TransformerOrbWidget::advanceAnimation(double dt) {
    opacity_ = approach(opacity_, target_opacity_, target_opacity_ < opacity_ ? 9.0 : 14.0, dt);
    radius_ = approach(radius_, target_radius_, 12.0, dt);

    if (state_ == OrbState::Vanished && opacity_ < 0.01) {
        opacity_ = 0.0;
        if (!headless_) {
            timer_.stop();
            hide();
        }
        return;
    }

    w_prefill_ = approach(w_prefill_, state_ == OrbState::Prefill ? 1.0 : 0.0, 11.0, dt);
    w_reasoning_ = approach(w_reasoning_, state_ == OrbState::Reasoning ? 1.0 : 0.0, 11.0, dt);
    w_tool_ = approach(w_tool_, state_ == OrbState::ToolCalling ? 1.0 : 0.0, 11.0, dt);
    w_compacting_ = approach(w_compacting_, state_ == OrbState::Compacting ? 1.0 : 0.0, 11.0, dt);
    w_dreaming_ = approach(w_dreaming_, state_ == OrbState::Dreaming ? 1.0 : 0.0, 11.0, dt);
    w_streaming_ = approach(w_streaming_, state_ == OrbState::Streaming ? 1.0 : 0.0, 11.0, dt);

    throughput_.decay(dt);
    const double tps_ema = throughput_.tpsEma();
    const double tps_scale = (w_streaming_ + w_reasoning_ + w_dreaming_ + w_compacting_ + w_tool_) > 0.05
        ? std::clamp(tps_ema / 22.0, 0.0, 2.8)
        : 1.0;
    const double prefill_scale = throughput_.prefillScale();

    phase_ += (0.35 * (1.0 - w_prefill_)
        + (0.5 + 1.4 * tps_scale) * w_reasoning_
        + (0.4 + 2.0 * tps_scale) * w_streaming_
        + (0.4 + 1.2 * tps_scale) * w_dreaming_
        + (0.4 + 1.5 * tps_scale) * w_compacting_
        + (1.1 + 0.6 * tps_scale) * w_tool_
        + (1.3 * prefill_scale) * w_prefill_) * dt;
    token_pulse_ *= std::exp(-12.0 * dt);

    for (double& v : ffn_nodes_) v *= std::exp(-5.6 * dt);
    for (double& v : attn_pulses_) v *= std::exp(-6.2 * dt);

    const bool is_active = state_ != OrbState::Resting && state_ != OrbState::Vanished;
    if (is_active) {
        if (w_prefill_ > 0.25 && prefill_scale > 0.05 && rand01() < 0.22 * std::min(1.5, prefill_scale)) {
            ingest_particles_.push_back({
                rand01() * 2.0 * kPi,
                radius_ * 1.95,
                radius_ * 1.5 * std::max(0.5, prefill_scale),
                0.8
            });
        }

        const double fire_hz = (5.0 * tps_scale) * w_reasoning_
            + (4.8 * tps_scale) * w_dreaming_
            + (4.2 * tps_scale) * w_compacting_
            + (1.8 + 1.4 * tps_scale) * w_tool_
            + (5.4 * tps_scale) * w_streaming_
            + (3.8 * prefill_scale) * w_prefill_;
        ffn_accum_ += fire_hz * dt;
        while (ffn_accum_ >= 1.0) {
            ffn_accum_ -= 1.0;
            const size_t idx = static_cast<size_t>(rand01() * static_cast<double>(ffn_nodes_.size())) % ffn_nodes_.size();
            ffn_nodes_[idx] = 0.95;
        }
        attn_accum_ += (fire_hz * 0.7) * dt;
        while (attn_accum_ >= 1.0) {
            attn_accum_ -= 1.0;
            const size_t idx = static_cast<size_t>(rand01() * static_cast<double>(attn_pulses_.size())) % attn_pulses_.size();
            attn_pulses_[idx] = 0.9;
        }
    } else {
        ingest_particles_.clear();
    }

    for (auto it = ingest_particles_.begin(); it != ingest_particles_.end();) {
        it->dist -= it->speed * dt;
        it->angle += 1.8 * dt;
        if (it->dist <= radius_ * 0.78) {
            it = ingest_particles_.erase(it);
        } else {
            ++it;
        }
    }

    // Critically damped harmonic spring-damper (F = -kx - cv, zero overshoot)
    if (has_pos_) {
        const double k = (state_ == OrbState::Streaming) ? 1400.0 : 280.0;
        const double c = 2.0 * std::sqrt(k);
        const double ax = -k * (x_ - target_x_) - c * vx_;
        const double ay = -k * (y_ - target_y_) - c * vy_;
        vx_ += ax * dt;
        vy_ += ay * dt;
        x_ += vx_ * dt;
        y_ += vy_ * dt;
    }

    constexpr double bk = 320.0;
    const double bc = 2.0 * std::sqrt(bk) * 0.72;
    bounce_vy_ += (-bk * bounce_y_ - bc * bounce_vy_) * dt;
    bounce_y_ += bounce_vy_ * dt;

    // Gentle squash-and-stretch decay & sparkle drift
    squash_ *= std::exp(-10.0 * dt);
    sparkle_phase_ += dt * (state_ == OrbState::Resting ? 1.35 : 2.1);

    // Occasional warm smile-squint while Resting so the mascot feels friendly and alive
    if (state_ == OrbState::Resting) {
        if (smile_hold_ > 0.0) {
            smile_hold_ = std::max(0.0, smile_hold_ - dt);
        } else {
            smile_timer_ -= dt;
            if (smile_timer_ <= 0.0) {
                smile_hold_ = 1.3 + rand01() * 1.1;
                smile_timer_ = 4.2 + rand01() * 3.8;
            }
        }
    } else {
        smile_hold_ = 0.0;
    }

    // Soft rosy cheek blush target per state
    double t_blush = 0.36;
    if (state_ == OrbState::Prefill) {
        t_blush = 0.24;
    } else if (state_ == OrbState::Reasoning) {
        t_blush = 0.16;
    } else if (state_ == OrbState::ToolCalling || state_ == OrbState::Compacting) {
        t_blush = 0.08;
    } else if (state_ == OrbState::Dreaming) {
        t_blush = 0.28;
    } else if (state_ == OrbState::Streaming) {
        t_blush = 0.50;
    } else if (state_ == OrbState::Resting) {
        t_blush = (smile_hold_ > 0.0) ? 0.52 : 0.34;
    }
    blush_alpha_ = approach(blush_alpha_, t_blush, 8.0, dt);

    // Expressive Disney/EVE LED eyes
    double t_open_l = 1.0, t_open_r = 1.0, t_brow_l = 0.04, t_brow_r = 0.04, t_squint = 0.14;
    if (state_ == OrbState::Resting && smile_hold_ > 0.0) {
        t_open_l = 0.88; t_open_r = 0.88; t_brow_l = 0.18; t_brow_r = 0.18; t_squint = 0.58;
    } else if (state_ == OrbState::Prefill) {
        t_open_l = 1.28; t_open_r = 1.22; t_brow_l = 0.42; t_brow_r = 0.48; t_squint = 0.02;
    } else if (state_ == OrbState::Reasoning) {
        t_open_l = 0.48; t_open_r = 1.22; t_brow_l = -0.58; t_brow_r = 0.56; t_squint = 0.26;
    } else if (state_ == OrbState::ToolCalling) {
        t_open_l = 0.46; t_open_r = 0.46; t_brow_l = -0.48; t_brow_r = -0.48; t_squint = 0.34;
    } else if (state_ == OrbState::Compacting) {
        t_open_l = 0.28; t_open_r = 0.28; t_brow_l = -0.68; t_brow_r = -0.68; t_squint = 0.92;
    } else if (state_ == OrbState::Dreaming) {
        t_open_l = 0.14; t_open_r = 0.14; t_brow_l = -0.15; t_brow_r = -0.15; t_squint = 0.95;
    } else if (state_ == OrbState::Streaming) {
        t_open_l = 0.88; t_open_r = 0.88; t_brow_l = 0.22; t_brow_r = 0.22; t_squint = 0.86;
    }

    open_l_ = approach(open_l_, t_open_l, 12.0, dt);
    open_r_ = approach(open_r_, t_open_r, 12.0, dt);
    brow_l_ = approach(brow_l_, t_brow_l, 12.0, dt);
    brow_r_ = approach(brow_r_, t_brow_r, 12.0, dt);
    cheek_squint_ = approach(cheek_squint_, t_squint, 12.0, dt);

    // Involuntary double-blinks
    blink_timer_ -= dt;
    if (blink_timer_ <= 0.0 && blink_phase_ == 0.0) {
        blink_timer_ = 2.6 + rand01() * 3.0;
        if (state_ != OrbState::ToolCalling && state_ != OrbState::Dreaming) {
            blink_phase_ = 0.001;
            double_blink_pending_ = (rand01() < 0.28);
        }
    }
    if (blink_phase_ > 0.0) {
        blink_phase_ += dt * 7.5;
        if (blink_phase_ >= 1.0) {
            if (double_blink_pending_) {
                double_blink_pending_ = false;
                blink_phase_ = 0.001;
            } else {
                blink_phase_ = 0.0;
                blink_closure_ = 0.0;
            }
        } else {
            blink_closure_ = std::sin(blink_phase_ * kPi);
        }
    }

    // State-driven saccades
    saccade_timer_ -= dt;
    if (saccade_timer_ <= 0.0) {
        if (state_ == OrbState::Prefill) {
            saccade_timer_ = 0.26 + rand01() * 0.18;
            saccade_x_ = (rand01() - 0.5) * 1.05;
            saccade_y_ = (rand01() - 0.5) * 0.20;
        } else if (state_ == OrbState::Reasoning) {
            saccade_timer_ = 0.70 + rand01() * 0.55;
            saccade_x_ = 0.38 + rand01() * 0.42;
            saccade_y_ = -0.42 - rand01() * 0.32;
        } else if (state_ == OrbState::ToolCalling) {
            saccade_timer_ = 0.42;
            saccade_x_ = saccade_x_ > 0.0 ? -0.55 : 0.55;
            saccade_y_ = 0.08;
        } else {
            saccade_timer_ = 1.1 + rand01() * 1.4;
            saccade_x_ = (rand01() - 0.5) * 0.18;
            saccade_y_ = (rand01() - 0.5) * 0.14;
        }
    }

    const double desired_gaze_x = (state_ == OrbState::Streaming)
        ? -0.35
        : std::clamp(saccade_x_ + vx_ * 0.002, -0.85, 0.85);
    const double desired_gaze_y = (state_ == OrbState::Streaming)
        ? 0.35
        : std::clamp(saccade_y_, -0.75, 0.75);
    gaze_x_ = approach(gaze_x_, desired_gaze_x, 14.0, dt);
    gaze_y_ = approach(gaze_y_, desired_gaze_y, 14.0, dt);
}

void TransformerOrbWidget::paintEvent(QPaintEvent* /*event*/) {
    if (opacity_ <= 0.01 || !has_pos_) return;

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    paintOrb(p, QPointF(x_ - static_cast<double>(x()), y_ - static_cast<double>(y())));
}

void TransformerOrbWidget::paintOrb(QPainter& p, const QPointF& center) const {

    const bool is_dark = theme_->isDark();
    const QColor accent = blendedStateColor();
    const QColor bright = accent.lighter(145);

    const double w_wait = std::min(1.0, w_prefill_ + w_reasoning_ + w_tool_);
    const double resting_breathe = (!headless_ && state_ == OrbState::Resting)
        ? (1.0 + 0.032 * std::sin(phase_ * 2.1))
        : 1.0;
    const double breathe_pulse = headless_ ? 1.0 : (resting_breathe + w_wait * (0.04 + 0.14 * std::sin(phase_ * 2.2)));
    const double resting_hover = (!headless_ && state_ == OrbState::Resting) ? std::sin(phase_ * 1.8) * 3.0 : 0.0;
    const double dream_bob = headless_ ? 0.0 : (w_dreaming_ * std::sin(phase_ * 1.1) * std::max(1.4, radius_ * 0.08));
    const double bounce_offset = headless_ ? 0.0 : bounce_y_;
    const double R = radius_ * breathe_pulse + (headless_ ? 0.0 : 2.2 * token_pulse_);

    // Compacting: rhythmic effortful squeeze + micro-tremor at peak compression
    // Friendly hop: subtle squash-and-stretch volume preservation
    const double strain = std::max(0.0, std::sin(phase_ * 2.4));
    const double tremor_x = headless_ ? 0.0 : (w_compacting_ * strain * std::sin(phase_ * 28.0) * 0.65);
    const double hop_squash = headless_ ? 0.0 : squash_;
    const double squeeze_sx = (1.0 - w_compacting_ * (headless_ ? 0.14 : 0.24) * strain) * (1.0 - hop_squash * 0.55);
    const double squeeze_sy = (1.0 + w_compacting_ * (headless_ ? 0.08 : 0.14) * strain) * (1.0 + hop_squash * 0.72);

    p.save();
    p.setOpacity(opacity_);
    p.translate(center.x() + tremor_x, center.y() + bounce_offset + resting_hover + dream_bob);
    p.scale(squeeze_sx, squeeze_sy);

    const double vel_tilt_rad = std::clamp(vx_ * 0.0003, -0.2, 0.2);
    const double resting_tilt_rad = (!headless_ && state_ == OrbState::Resting)
        ? (std::sin(phase_ * 0.95) * 0.075) // cute gentle ±4.3° head bob
        : 0.0;
    const double reasoning_tilt_rad = w_reasoning_ * std::sin(phase_ * 1.1) * 0.14; // ~±8°
    const double dream_tilt_rad = w_dreaming_ * (-0.95 + 0.05 * std::sin(phase_ * 0.9)); // sleep sideways
    p.rotate(qRadiansToDegrees(vel_tilt_rad + resting_tilt_rad + reasoning_tilt_rad + dream_tilt_rad));

    // Prefill: Inward-sweeping context ingestion particles
    if (w_prefill_ > 0.04) {
        p.setPen(Qt::NoPen);
        for (const auto& pt : ingest_particles_) {
            const double px = std::cos(pt.angle) * pt.dist;
            const double py = std::sin(pt.angle) * pt.dist;
            p.setBrush(ThemeManager::withAlpha(bright, pt.alpha * w_prefill_));
            const double pr = std::max(1.0, R * 0.065);
            p.drawEllipse(QPointF(px, py), pr, pr);
        }
    }

    // ToolCalling: Expanding emerald sonar ring
    if (w_tool_ > 0.04) {
        const double sonar_t = std::fmod(phase_ * 0.45, 1.0);
        const double sonar_r = R * (1.02 + sonar_t * 0.95);
        QPen sonar_pen(ThemeManager::withAlpha(bright, (1.0 - sonar_t) * 0.85 * w_tool_),
                       std::max(1.2, R * 0.08));
        p.setPen(sonar_pen);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QPointF(0.0, 0.0), sonar_r, sonar_r);
    }

    // Compacting: Inward-pulling compression ring
    if (w_compacting_ > 0.04) {
        const double comp_t = std::fmod(phase_ * 0.55, 1.0);
        const double comp_r = R * (1.72 - comp_t * 0.68);
        QPen comp_pen(ThemeManager::withAlpha(bright, comp_t * 0.78 * w_compacting_),
                      std::max(1.2, R * 0.08));
        p.setPen(comp_pen);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QPointF(0.0, 0.0), comp_r, comp_r);
    }

    // Theme-adaptive aura / drop shadow
    if (is_dark) {
        QRadialGradient aura(0.0, 0.0, R * 1.65);
        aura.setColorAt(0.0, ThemeManager::withAlpha(accent, 0.28));
        aura.setColorAt(1.0, ThemeManager::withAlpha(accent, 0.0));
        p.setPen(Qt::NoPen);
        p.setBrush(aura);
        p.drawEllipse(QPointF(0.0, 0.0), R * 1.65, R * 1.65);
    } else {
        QRadialGradient shadow(0.0, R * 0.16, R * 1.25);
        shadow.setColorAt(0.0, QColor(15, 23, 42, 60));
        shadow.setColorAt(1.0, QColor(15, 23, 42, 0));
        p.setPen(Qt::NoPen);
        p.setBrush(shadow);
        p.drawEllipse(QPointF(0.0, R * 0.16), R * 1.25, R * 1.25);
    }

    // Spherical Obsidian Visor
    QRadialGradient shell_grad(QPointF(-R * 0.34, -R * 0.38), R * 1.2, QPointF(-R * 0.34, -R * 0.38));
    shell_grad.setColorAt(0.0, is_dark ? QColor(71, 85, 105) : QColor(51, 65, 85));
    shell_grad.setColorAt(0.32, QColor(30, 41, 59));
    shell_grad.setColorAt(0.78, QColor(9, 13, 22));
    shell_grad.setColorAt(1.0, QColor(2, 6, 23));
    p.setPen(Qt::NoPen);
    p.setBrush(shell_grad);
    p.drawEllipse(QPointF(0.0, 0.0), R, R);

    // Clip interior architecture
    p.save();
    QPainterPath clip_path;
    clip_path.addEllipse(QPointF(0.0, 0.0), std::max(1.0, R - 1.2), std::max(1.0, R - 1.2));
    p.setClipPath(clip_path);

    // 1. Top Hemisphere: 4x4 Causal Self-Attention Lower-Triangular Matrix
    constexpr int attn_n = 4;
    const double cell = R * 0.175;
    const double gap = R * 0.032;
    const double step = cell + gap;
    const double grid_w = attn_n * step - gap;
    const double start_x = -grid_w * 0.5;
    const double start_y = -R * 0.80;
    const int sweep_col = static_cast<int>(std::fmod(phase_ * (w_reasoning_ > 0.25 ? 5.5 : 2.3), attn_n));

    size_t a_idx = 0;
    p.setPen(Qt::NoPen);
    for (int row = 0; row < attn_n; ++row) {
        for (int col = 0; col <= row; ++col) {
            const double pulse = attn_pulses_[a_idx % attn_pulses_.size()];
            const bool prefill_sweeping = (w_prefill_ > 0.2 && throughput_.prefillScale() > 0.05);
            const bool is_sweep = (col == sweep_col) && (w_reasoning_ > 0.2 || w_streaming_ > 0.2 || prefill_sweeping || w_dreaming_ > 0.2 || w_compacting_ > 0.2 || w_tool_ > 0.2);
            const double alpha = std::min(0.95, (row == col ? 0.28 : 0.14) + pulse * 0.65 + (is_sweep ? 0.35 : 0.0));
            const QColor cell_col = (is_sweep || pulse > 0.35) ? bright : accent;
            p.setBrush(ThemeManager::withAlpha(cell_col, alpha));
            const double rad = std::max(0.8, cell * 0.22);
            p.drawRoundedRect(QRectF(start_x + col * step, start_y + row * step, cell, cell), rad, rad);
            ++a_idx;
        }
    }

    // 2. Bottom Hemisphere: 3 -> 6 -> 3 FFN Node Graph
    std::array<QPointF, 12> node_pos{};
    for (size_t i = 0; i < kFfnNodes.size(); ++i) {
        node_pos[i] = QPointF(kFfnNodes[i].x * R, kFfnNodes[i].y * R);
    }

    for (const auto& e : kFfnEdges) {
        const double act = std::max(ffn_nodes_[static_cast<size_t>(e.u)], ffn_nodes_[static_cast<size_t>(e.v)]);
        const QColor edge_col = act > 0.25 ? bright : accent;
        QPen edge_pen(ThemeManager::withAlpha(edge_col, 0.16 + act * 0.52),
                      std::max(0.65, R * (0.025 + act * 0.025)));
        p.setPen(edge_pen);
        p.drawLine(node_pos[static_cast<size_t>(e.u)], node_pos[static_cast<size_t>(e.v)]);
    }

    p.setPen(Qt::NoPen);
    for (size_t i = 0; i < node_pos.size(); ++i) {
        const double act = ffn_nodes_[i];
        const double nr = R * (0.052 + act * 0.036);
        if (act > 0.15) {
            p.setBrush(ThemeManager::withAlpha(bright, act * 0.42));
            p.drawEllipse(node_pos[i], nr * 1.9, nr * 1.9);
        }
        p.setBrush(act > 0.35 ? QColor(255, 255, 255) : ThemeManager::withAlpha(bright, 0.45 + act * 0.55));
        p.drawEllipse(node_pos[i], nr, nr);
    }

    // 3. Middle Visor: Expressive Disney/EVE LED Eyes
    const double eye_offset_x = R * 0.33;
    const double eye_base_w = R * 0.26;
    const double eye_base_h = R * 0.32;
    const double gx = gaze_x_ * R * 0.15;
    const double gy = -R * 0.03 + gaze_y_ * R * 0.11;

    struct EyeSpec {
        int side;
        double open;
        double brow;
    };
    const std::array<EyeSpec, 2> eyes = {{
        {-1, open_l_, brow_l_},
        { 1, open_r_, brow_r_}
    }};

    for (const auto& eye : eyes) {
        const double eff_open = std::max(0.12, eye.open * (1.0 - blink_closure_ * 0.92));
        // Subtle horizontal foreshortening for 3D spherical gaze parallax
        const double foreshorten = 1.0 - std::abs(gaze_x_) * 0.12;
        const double w = eye_base_w * foreshorten;
        const double h = eye_base_h * eff_open;
        const double hw = w * 0.5;
        const double hh = h * 0.5;

        const double brow_delta = eye.brow * std::min(R * 0.11, hh * 0.65);
        const double left_top_y = (eye.side == -1) ? (-hh + brow_delta * 0.85) : (-hh - brow_delta);
        const double right_top_y = (eye.side == -1) ? (-hh - brow_delta) : (-hh + brow_delta * 0.85);
        const double squint_lift = cheek_squint_ * std::min(R * 0.14, hh * 0.85);
        const double bot_corner_y = hh - squint_lift * 0.25;
        const double bot_center_y = hh - squint_lift * 1.15;

        p.save();
        p.translate(gx + eye.side * eye_offset_x, gy);

        // Dark backdrop halo behind eyes for crisp legibility at text scale
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(2, 6, 23, 185));
        p.drawEllipse(QPointF(0.0, 0.0), hw * 1.38, std::max(hh * 1.32, R * 0.12));

        // Soft LED glow halo
        p.setBrush(ThemeManager::withAlpha(bright, 0.35));
        QPainterPath eye_path;
        eye_path.moveTo(-hw * 0.82, left_top_y);
        eye_path.quadTo(0.0, std::min(left_top_y, right_top_y) - hh * 0.32, hw * 0.82, right_top_y);
        eye_path.quadTo(hw * 1.05, 0.0, hw * 0.82, bot_corner_y);
        eye_path.quadTo(0.0, bot_center_y, -hw * 0.82, bot_corner_y);
        eye_path.quadTo(-hw * 1.05, 0.0, -hw * 0.82, left_top_y);
        eye_path.closeSubpath();

        p.save();
        p.scale(1.12, 1.12);
        p.drawPath(eye_path);
        p.restore();

        p.setBrush(QColor(255, 255, 255));
        p.drawPath(eye_path);
        p.restore();
    }

    // Soft cute rosy cheek blush beneath outer lower eye corners
    const double eff_blush = std::min(0.65, blush_alpha_ + token_pulse_ * 0.18);
    if (eff_blush > 0.05) {
        const QColor blush_col = QColor(255, 138, 174); // warm soft rose
        const double br_x = R * 0.145;
        const double br_y = R * 0.075;
        const double cheek_y = gy + R * 0.19;
        p.setPen(Qt::NoPen);
        for (const int side : {-1, 1}) {
            const QPointF cp(gx + side * R * 0.46, cheek_y);
            QRadialGradient bg(cp, br_x * 1.45);
            bg.setColorAt(0.0, ThemeManager::withAlpha(blush_col, eff_blush));
            bg.setColorAt(1.0, ThemeManager::withAlpha(blush_col, 0.0));
            p.setBrush(bg);
            p.drawEllipse(cp, br_x * 1.45, br_y * 1.6);
        }
    }

    p.restore(); // unclip interior

    // Tool Calling: Crisp [ ] visor telemetry brackets
    if (w_tool_ > 0.08) {
        p.save();
        p.setOpacity(opacity_ * w_tool_ * 0.9);
        QPen bracket_pen(ThemeManager::withAlpha(bright, 0.95), std::max(1.0, R * 0.065),
                         Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(bracket_pen);
        p.setBrush(Qt::NoBrush);
        const double bx = R * 0.68;
        const double by = R * 0.22;
        const double lip = R * 0.14;

        QPainterPath brackets;
        brackets.moveTo(-bx + lip, -by);
        brackets.lineTo(-bx, -by);
        brackets.lineTo(-bx, by);
        brackets.lineTo(-bx + lip, by);

        brackets.moveTo(bx - lip, -by);
        brackets.lineTo(bx, -by);
        brackets.lineTo(bx, by);
        brackets.lineTo(bx - lip, by);
        p.drawPath(brackets);
        p.restore();
    }

    // Specular Glass Highlight
    QPen spec_pen(QColor(255, 255, 255, 66), std::max(1.0, R * 0.065), Qt::SolidLine, Qt::RoundCap);
    p.setPen(spec_pen);
    p.setBrush(Qt::NoBrush);
    const double spec_r = R * 0.86;
    // Qt angles are in 1/16th of a degree, counter-clockwise from 3 o'clock
    p.drawArc(QRectF(-spec_r, -spec_r, spec_r * 2.0, spec_r * 2.0),
              static_cast<int>(108 * 16), static_cast<int>(45 * 16));

    // Outer Rim Bevel
    QPen rim_pen(is_dark ? ThemeManager::withAlpha(bright, 0.58) : QColor(15, 23, 42, 140),
                 is_dark ? 1.25 : 1.5);
    p.setPen(rim_pen);
    p.drawEllipse(QPointF(0.0, 0.0), R, R);

    p.restore();

    // Cute twinkling 4-point sparkles in Resting (warm welcoming mascot vibe)
    if (!headless_ && state_ == OrbState::Resting && R >= 14.0) {
        auto drawSparkle = [&](const QPointF& pos, double sr, double alpha) {
            if (alpha <= 0.02 || sr < 1.0) return;
            QPainterPath sp;
            sp.moveTo(pos.x(), pos.y() - sr);
            sp.quadTo(pos.x(), pos.y(), pos.x() + sr, pos.y());
            sp.quadTo(pos.x(), pos.y(), pos.x(), pos.y() + sr);
            sp.quadTo(pos.x(), pos.y(), pos.x() - sr, pos.y());
            sp.quadTo(pos.x(), pos.y(), pos.x(), pos.y() - sr);
            sp.closeSubpath();
            p.setPen(Qt::NoPen);
            p.setBrush(ThemeManager::withAlpha(bright, alpha));
            p.drawPath(sp);
        };
        p.save();
        p.translate(center.x(), center.y() + bounce_offset + resting_hover);
        const double t1 = 0.5 + 0.5 * std::sin(sparkle_phase_ * 1.7);
        const double t2 = 0.5 + 0.5 * std::sin(sparkle_phase_ * 2.1 + 2.3);
        drawSparkle(QPointF(R * 1.08, -R * 0.72), R * (0.11 + 0.09 * t1), opacity_ * (0.20 + 0.65 * t1));
        drawSparkle(QPointF(-R * 1.05, R * 0.42), R * (0.08 + 0.06 * t2), opacity_ * (0.15 + 0.50 * t2));
        p.restore();
    }

    // Dreaming: Floating upright "Zzz" drifting from the sleeping orb
    if (w_dreaming_ > 0.05) {
        p.save();
        p.translate(center.x(), center.y() + bounce_y_ + dream_bob);
        QFont zfont = p.font();
        zfont.setBold(true);
        for (int i = 0; i < 3; ++i) {
            const double t = std::fmod(phase_ * 0.42 + static_cast<double>(i) * 0.33, 1.0);
            const double alpha = std::sin(t * kPi) * opacity_ * w_dreaming_ * 0.92;
            const double zx = R * (0.62 + t * 0.68) + i * 1.5;
            const double zy = -R * (0.58 + t * 0.95);
            zfont.setPointSizeF(std::max(6.5, R * (0.42 + 0.14 * t)));
            p.setFont(zfont);
            p.setPen(ThemeManager::withAlpha(bright, alpha));
            p.drawText(QPointF(zx, zy), i == 0 ? QStringLiteral("Z") : QStringLiteral("z"));
        }
        p.restore();
    }
}

} // namespace ciel::studio
