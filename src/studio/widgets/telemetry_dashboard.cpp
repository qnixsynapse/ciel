#include "widgets/telemetry_dashboard.hpp"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFontMetrics>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QRadialGradient>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <thread>

namespace ciel::studio {

namespace {

QString formatGiB(uint64_t bytes) {
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    return QString::number(static_cast<double>(bytes) / kGiB, 'f', 1);
}

QString sanitizeTokenForDisplay(const QString& tok) {
    QString s = tok;
    s.replace(QLatin1Char('\n'), QStringLiteral("\\n"));
    s.replace(QLatin1Char('\r'), QStringLiteral("\\r"));
    s.replace(QLatin1Char('\t'), QStringLiteral("\\t"));
    if (s == QStringLiteral(" ")) return QStringLiteral("␣");
    if (s.isEmpty()) return QStringLiteral("∅");
    return s;
}

QColor confidenceColor(double prob) {
    if (prob >= 0.85) return QColor(16, 185, 129);  // Emerald
    if (prob >= 0.50) return QColor(245, 158, 11);  // Amber
    return QColor(244, 63, 94);                     // Rose
}

} // namespace

// --- SparklineWidget ---

SparklineWidget::SparklineWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setMinimumHeight(46);
    setMaximumHeight(52);
}

void SparklineWidget::pushSample(double value) {
    samples_.push_back(std::max(0.0, value));
    if (samples_.size() > kMaxSamples) {
        samples_.pop_front();
    }
    update();
}

void SparklineWidget::clear() {
    samples_.clear();
    update();
}

void SparklineWidget::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto& pal = theme_->palette();
    p.setBrush(pal.surfaceBg);
    p.setPen(QPen(pal.borderSubtle, 1.0));
    p.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 8, 8);

    if (samples_.size() < 2) {
        return;
    }

    double max_val = 1.0;
    for (double v : samples_) max_val = std::max(max_val, v);

    const QRectF area = rect().adjusted(6, 8, -6, -6);
    QPainterPath linePath;
    QPainterPath fillPath;
    for (size_t i = 0; i < samples_.size(); ++i) {
        const double x = area.left() + (area.width() * static_cast<double>(i)) /
                                           static_cast<double>(samples_.size() - 1);
        const double y = area.bottom() - (area.height() * (samples_[i] / max_val));
        if (i == 0) {
            linePath.moveTo(x, y);
            fillPath.moveTo(x, area.bottom());
            fillPath.lineTo(x, y);
        } else {
            linePath.lineTo(x, y);
            fillPath.lineTo(x, y);
        }
    }
    fillPath.lineTo(area.right(), area.bottom());
    fillPath.closeSubpath();

    QLinearGradient grad(area.topLeft(), area.bottomLeft());
    QColor cTop = pal.accent;
    cTop.setAlpha(90);
    QColor cBot = pal.accent;
    cBot.setAlpha(8);
    grad.setColorAt(0.0, cTop);
    grad.setColorAt(1.0, cBot);
    p.fillPath(fillPath, grad);

    p.setPen(QPen(pal.accent, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(linePath);
}

// --- ResourceGaugeWidget ---

ResourceGaugeWidget::ResourceGaugeWidget(ThemeManager* theme, QString title, QWidget* parent)
    : QWidget(parent)
    , theme_(theme)
    , title_(std::move(title)) {
    setFixedHeight(42);
}

void ResourceGaugeWidget::setUsage(double ratio, const QString& detailText, const QColor& fillColor) {
    ratio_ = std::clamp(ratio, 0.0, 1.0);
    detail_text_ = detailText;
    custom_color_ = fillColor;
    update();
}

void ResourceGaugeWidget::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = theme_->palette();

    QFont f = font();
    f.setPointSize(9);
    f.setWeight(QFont::DemiBold);
    p.setFont(f);
    p.setPen(pal.textPrimary);
    p.drawText(QRect(0, 0, width() / 2, 18), Qt::AlignLeft | Qt::AlignVCenter, title_);

    f.setWeight(QFont::Normal);
    p.setFont(f);
    p.setPen(pal.textSecondary);
    p.drawText(QRect(0, 0, width(), 18), Qt::AlignRight | Qt::AlignVCenter, detail_text_);

    const QRectF track(0, 24, width(), 10);
    p.setPen(Qt::NoPen);
    p.setBrush(pal.surfaceBg);
    p.drawRoundedRect(track, 5, 5);

    if (ratio_ > 0.01) {
        const QColor fill = custom_color_.isValid() ? custom_color_ : pal.accent;
        const QRectF bar(0, 24, std::max(10.0, track.width() * ratio_), 10);
        p.setBrush(fill);
        p.drawRoundedRect(bar, 5, 5);
    }
}

// --- DualRingGaugeWidget ---

DualRingGaugeWidget::DualRingGaugeWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setFixedHeight(92);
    hide(); // no placeholder rings before real data arrives
}

void DualRingGaugeWidget::setCacheStats(double ratio, const QString& subtitle) {
    cache_ratio_ = std::clamp(ratio, 0.0, 1.0);
    cache_sub_ = subtitle;
    setVisible(cache_sub_ != QStringLiteral("--") || conf_sub_ != QStringLiteral("--"));
    update();
}

void DualRingGaugeWidget::setConfidenceStats(double ratio, const QString& subtitle) {
    conf_ratio_ = std::clamp(ratio, 0.0, 1.0);
    conf_sub_ = subtitle;
    setVisible(cache_sub_ != QStringLiteral("--") || conf_sub_ != QStringLiteral("--"));
    update();
}

void DualRingGaugeWidget::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = theme_->palette();

    auto drawRing = [&](int cx, int cy, double ratio, const QColor& color,
                        const QString& centerTxt, const QString& title, const QString& sub) {
        const int r = 23;
        const QRectF arcRect(cx - r, cy - r, r * 2, r * 2);

        p.setPen(QPen(pal.surfaceBg, 6.0, Qt::SolidLine, Qt::RoundCap));
        p.drawEllipse(arcRect);

        if (ratio > 0.005) {
            p.setPen(QPen(color, 6.0, Qt::SolidLine, Qt::RoundCap));
            p.drawArc(arcRect, 90 * 16, static_cast<int>(-ratio * 360.0 * 16.0));
        }

        QFont f = font();
        f.setPointSize(9);
        f.setWeight(QFont::Bold);
        p.setFont(f);
        p.setPen(pal.textPrimary);
        p.drawText(arcRect, Qt::AlignCenter, centerTxt);

        f.setPointSize(8);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.drawText(QRect(cx - 80, cy + r + 4, 160, 15), Qt::AlignCenter, title);

        f.setWeight(QFont::Normal);
        p.setFont(f);
        p.setPen(pal.textMuted);
        p.drawText(QRect(cx - 80, cy + r + 20, 160, 14), Qt::AlignCenter, sub);
    };

    const int leftCx = width() / 4;
    const int rightCx = (width() * 3) / 4;
    const int cy = 30;

    const QString cachePct = cache_sub_ == QStringLiteral("--")
        ? QStringLiteral("--")
        : QStringLiteral("%1%").arg(qRound(cache_ratio_ * 100.0));
    drawRing(leftCx, cy, cache_ratio_, pal.accent, cachePct,
             QStringLiteral("Memory Reuse"), cache_sub_);

    const QString confPct = conf_sub_ == QStringLiteral("--")
        ? QStringLiteral("--")
        : QStringLiteral("%1%").arg(qRound(conf_ratio_ * 100.0));
    const QColor confCol = conf_sub_ == QStringLiteral("--")
        ? pal.textMuted
        : confidenceColor(conf_ratio_);
    drawRing(rightCx, cy, conf_ratio_, confCol, confPct,
             QStringLiteral("AI Certainty"), conf_sub_);
}

// --- CandidateBarsWidget ---

CandidateBarsWidget::CandidateBarsWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setMinimumHeight(124);
    setMaximumHeight(150);
}

void CandidateBarsWidget::setCandidates(
    const QString& chosenToken, double chosenProb, const QVector<TokenCandidateItem>& candidates
) {
    chosen_token_ = chosenToken;
    chosen_prob_ = std::clamp(chosenProb, 0.0, 1.0);
    has_selection_ = true;
    candidates_ = candidates;
    update();
}

void CandidateBarsWidget::clear() {
    chosen_token_.clear();
    chosen_prob_ = 0.0;
    has_selection_ = false;
    candidates_.clear();
    update();
}

void CandidateBarsWidget::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = theme_->palette();

    p.setBrush(pal.surfaceBg);
    p.setPen(QPen(pal.borderSubtle, 1.0));
    p.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 8, 8);

    if (candidates_.isEmpty()) {
        p.setPen(pal.textMuted);
        QFont f = font();
        f.setPointSize(9);
        p.setFont(f);
        const QString emptyMsg = has_selection_
            ? QStringLiteral("Chosen: \"%1\" (%2%)\nNo alternative candidates returned")
                .arg(sanitizeTokenForDisplay(chosen_token_))
                .arg(QString::number(chosen_prob_ * 100.0, 'f', 1))
            : QStringLiteral("Click any word above to see\nwhat else the AI considered");
        p.drawText(rect(), Qt::AlignCenter, emptyMsg);
        return;
    }

    // Branching tree: root dot at the sampling position fans out to candidate leaves.
    const int n = std::min<int>(5, static_cast<int>(candidates_.size()));
    QFont f = font();
    f.setPointSize(9);
    p.setFont(f);

    const int padX = 12;
    const double midY = height() / 2.0;
    const int rootX = padX + 5;

    const int rowH = 22;
    const int labelW = std::clamp(width() / 2, 128, 196);
    const int leafX = width() - padX - labelW - 16;
    const int totalH = n * rowH;
    const int startY = (height() - totalH) / 2 + 3;

    // Pass 1: non-chosen branches, pass 2: chosen branch on top.
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < n; ++i) {
            const auto& c = candidates_[i];
            const bool isChosen = (c.token == chosen_token_);
            if ((pass == 0) == isChosen) continue;

            const double cy = startY + i * rowH + rowH / 2.0;
            const double frac = std::clamp(c.prob, 0.0, 1.0);

            QPainterPath path;
            path.moveTo(rootX + 5, midY);
            const double cx1 = rootX + (leafX - rootX) * 0.45;
            const double cx2 = leafX - (leafX - rootX) * 0.30;
            path.cubicTo(cx1, midY, cx2, cy, leafX - 5, cy);

            QColor branchCol = isChosen ? confidenceColor(frac) : pal.textMuted;
            if (!isChosen) {
                QColor dim = branchCol;
                dim.setAlphaF(0.45);
                branchCol = dim;
            }
            QPen pen(branchCol, std::clamp(1.0 + frac * 6.0, 1.0, 7.0));
            pen.setCapStyle(Qt::RoundCap);
            p.setPen(pen);
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);

            // Leaf dot sized by probability
            const double r = std::clamp(2.5 + frac * 3.0, 2.5, 5.5);
            p.setPen(Qt::NoPen);
            p.setBrush(isChosen ? confidenceColor(frac) : QColor(pal.textMuted).darker(110));
            p.drawEllipse(QPointF(leafX, cy), r, r);

            // Label: token + probability
            const QString tokDisp = QStringLiteral("\"%1\"").arg(sanitizeTokenForDisplay(c.token));
            QFont lf = f;
            lf.setWeight(isChosen ? QFont::Bold : QFont::Normal);
            p.setFont(lf);
            p.setPen(isChosen ? pal.textPrimary : pal.textSecondary);
            const QString pctStr = QStringLiteral("  %1%").arg(QString::number(frac * 100.0, 'f', 1));
            const int pctW = p.fontMetrics().horizontalAdvance(pctStr);
            const QString elidedTok = p.fontMetrics().elidedText(
                tokDisp, Qt::ElideRight, std::max(24, labelW - pctW - 4));
            p.drawText(QRect(leafX + 10, cy - rowH / 2.0, labelW, rowH),
                       Qt::AlignLeft | Qt::AlignVCenter, elidedTok + pctStr);
        }
    }

    // Root node on top of branch origins
    p.setPen(Qt::NoPen);
    p.setBrush(pal.accent);
    p.drawEllipse(QPointF(rootX, midY), 5.0, 5.0);
}

// --- NeuralActivityWidget ---

NeuralActivityWidget::NeuralActivityWidget(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setFixedHeight(144);
    anim_timer_.setTimerType(Qt::CoarseTimer);
    anim_timer_.setInterval(28); // ~35 Hz smooth neural canvas without starving VRAM
    connect(&anim_timer_, &QTimer::timeout, this, &NeuralActivityWidget::tick);
    clock_.start();
    last_ns_ = clock_.nsecsElapsed();
}

double NeuralActivityWidget::rand01() {
    rng_state_ ^= rng_state_ << 13;
    rng_state_ ^= rng_state_ >> 17;
    rng_state_ ^= rng_state_ << 5;
    return static_cast<double>(rng_state_ & 0xFFFFFFu) / static_cast<double>(0x1000000u);
}

void NeuralActivityWidget::ensureRunning() {
    if (!isVisible()) return;
    if (!anim_timer_.isActive()) {
        last_ns_ = clock_.nsecsElapsed();
        anim_timer_.start();
    }
}

void NeuralActivityWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (phase_ != Phase::Idle || activity_ > 0.01) {
        ensureRunning();
    }
}

void NeuralActivityWidget::hideEvent(QHideEvent* event) {
    if (anim_timer_.isActive()) {
        anim_timer_.stop();
    }
    QWidget::hideEvent(event);
}

void NeuralActivityWidget::setPhase(Phase phase) {
    phase_ = phase;
    if (phase_ != Phase::Idle) {
        activity_ = std::max(activity_, 0.65);
        ensureRunning();
    }
    update();
}

void NeuralActivityWidget::setThroughput(double tps) {
    live_tps_ = std::max(0.0, tps);
    if (live_tps_ > 0.5 && phase_ != Phase::Idle) {
        ensureRunning();
    }
}

void NeuralActivityWidget::pulseToken(double certainty, double tpsHint) {
    last_certainty_ = std::clamp(certainty, 0.0, 1.0);
    if (tpsHint > 0.0) {
        live_tps_ = tpsHint;
    }
    activity_ = 1.0;

    // Fire causal attention + 3->6->3 FFN pathway in sync with token arrival
    const size_t a1 = static_cast<size_t>(rand01() * attn_pulses_.size()) % attn_pulses_.size();
    const size_t a2 = static_cast<size_t>(rand01() * attn_pulses_.size()) % attn_pulses_.size();
    attn_pulses_[a1] = 1.0;
    attn_pulses_[a2] = std::max(attn_pulses_[a2], 0.72);

    const size_t inIdx = static_cast<size_t>(rand01() * 3.0) % 3;
    const size_t hidIdx1 = 3 + (static_cast<size_t>(rand01() * 6.0) % 6);
    const size_t hidIdx2 = 3 + (static_cast<size_t>(rand01() * 6.0) % 6);
    const size_t outIdx = 9 + (static_cast<size_t>(rand01() * 3.0) % 3);

    ffn_nodes_[inIdx] = 1.0;
    ffn_nodes_[hidIdx1] = 1.0;
    ffn_nodes_[hidIdx2] = std::max(ffn_nodes_[hidIdx2], 0.75);
    ffn_nodes_[outIdx] = std::max(0.55, last_certainty_);

    const size_t bIdx = static_cast<size_t>(rand01() * bridge_pulses_.size()) % bridge_pulses_.size();
    bridge_pulses_[bIdx] = 1.0;

    ensureRunning();
}

void NeuralActivityWidget::reset() {
    phase_ = Phase::Idle;
    activity_ = 0.0;
    live_tps_ = 0.0;
    last_certainty_ = 0.85;
    attn_pulses_.fill(0.0);
    ffn_nodes_.fill(0.0);
    bridge_pulses_.fill(0.0);
    if (anim_timer_.isActive()) {
        anim_timer_.stop();
    }
    update();
}

void NeuralActivityWidget::tick() {
    const qint64 now_ns = clock_.nsecsElapsed();
    const double dt = std::clamp(static_cast<double>(now_ns - last_ns_) / 1e9, 0.001, 0.1);
    last_ns_ = now_ns;

    const double speedScale = 1.0 + std::clamp(live_tps_ / 35.0, 0.0, 2.5);
    phase_time_ += dt * speedScale;

    if (phase_ == Phase::Idle) {
        activity_ = std::max(0.0, activity_ - dt * 1.8);
    } else {
        activity_ = std::max(0.35, activity_ - dt * 0.45);
    }

    const double decay = std::exp(-dt * (phase_ == Phase::Idle ? 5.5 : 3.6));
    for (double& v : attn_pulses_) v *= decay;
    for (double& v : ffn_nodes_) v *= decay;
    for (double& v : bridge_pulses_) v *= decay;

    // Ambient stochastic firings during Prefill / Reasoning / ToolCalling
    if (phase_ == Phase::Prefill || phase_ == Phase::Reasoning || phase_ == Phase::ToolCalling) {
        if (rand01() < dt * 9.0 * speedScale) {
            const size_t a = static_cast<size_t>(rand01() * attn_pulses_.size()) % attn_pulses_.size();
            attn_pulses_[a] = std::max(attn_pulses_[a], 0.85);
        }
        if (rand01() < dt * (phase_ == Phase::Reasoning ? 14.0 : 8.0)) {
            const size_t f = static_cast<size_t>(rand01() * ffn_nodes_.size()) % ffn_nodes_.size();
            ffn_nodes_[f] = std::max(ffn_nodes_[f], 0.90);
        }
        if (rand01() < dt * 7.0) {
            const size_t b = static_cast<size_t>(rand01() * bridge_pulses_.size()) % bridge_pulses_.size();
            bridge_pulses_[b] = 1.0;
        }
    }

    blink_timer_ -= dt;
    if (blink_timer_ <= 0.0) {
        blink_closure_ = 1.0;
        blink_timer_ = 2.2 + rand01() * 2.4;
    } else {
        blink_closure_ = std::max(0.0, blink_closure_ - dt * 8.0);
    }

    update();

    if (phase_ == Phase::Idle && activity_ < 0.01) {
        anim_timer_.stop();
    }
}

void NeuralActivityWidget::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = theme_->palette();
    const bool is_dark = theme_->isDark();

    QColor phaseColor = pal.accent;
    QString phaseText = QStringLiteral("Dormant");
    switch (phase_) {
    case Phase::Idle:
        phaseColor = pal.textMuted;
        phaseText = QStringLiteral("Dormant");
        break;
    case Phase::Prefill:
        phaseColor = QColor(56, 189, 248); // Sky blue
        phaseText = QStringLiteral("Reading Context");
        break;
    case Phase::Reasoning:
        phaseColor = pal.reasoningColor;
        phaseText = QStringLiteral("Reasoning");
        break;
    case Phase::ToolCalling:
        phaseColor = pal.toolColor;
        phaseText = QStringLiteral("Tool Call");
        break;
    case Phase::Streaming:
        phaseColor = pal.accent;
        phaseText = QStringLiteral("Generating Tokens");
        break;
    }

    // Obsidian visor card background
    const QRectF card = rect().adjusted(0, 0, -1, -1);
    QLinearGradient bg(card.topLeft(), card.bottomRight());
    bg.setColorAt(0.0, is_dark ? QColor(11, 16, 28) : QColor(15, 23, 42));
    bg.setColorAt(1.0, is_dark ? QColor(6, 10, 19) : QColor(30, 41, 59));
    p.setBrush(bg);
    p.setPen(QPen(ThemeManager::withAlpha(phaseColor, phase_ == Phase::Idle ? 0.22 : 0.55), 1.0));
    p.drawRoundedRect(card, 10, 10);

    // Header label + live state badge (title elides to avoid colliding with status)
    QFont hf = font();
    hf.setPointSize(8);
    hf.setWeight(QFont::DemiBold);
    p.setFont(hf);

    const QString statusStr = (live_tps_ > 0.1 && phase_ != Phase::Idle)
        ? QStringLiteral("%1 · %2 t/s").arg(phaseText).arg(QString::number(live_tps_, 'f', 1))
        : phaseText;
    QFontMetrics sfm(hf);
    const int statusW = sfm.horizontalAdvance(statusStr);
    const double titleAvail = static_cast<double>(width() - 24 - statusW - 10);

    QString titleStr = QStringLiteral("TRANSFORMER NEURAL PIPELINE");
    if (titleAvail > 20.0 && sfm.horizontalAdvance(titleStr) > titleAvail) {
        titleStr = sfm.elidedText(titleStr, Qt::ElideRight, titleAvail);
    }
    p.setPen(QColor(226, 232, 240));
    p.drawText(QRectF(12, 7, std::max(0.0, titleAvail), 16), Qt::AlignLeft | Qt::AlignVCenter, titleStr);

    p.setPen(phase_ == Phase::Idle ? QColor(148, 163, 184) : phaseColor.lighter(125));
    p.drawText(QRectF(width() - 12.0 - statusW, 7, static_cast<double>(statusW), 16),
               Qt::AlignRight | Qt::AlignVCenter, statusStr);

    const double bodyTop = 28.0;
    const double bodyH = height() - bodyTop - 10.0;
    const double bodyCy = bodyTop + bodyH * 0.5;
    const double w = width();

    // 1. Left: 4x4 Causal Self-Attention Lower-Triangular Matrix
    const double attnCx = w * 0.18;
    const double cell = std::clamp(bodyH * 0.19, 10.0, 17.0);
    const double gap = 3.0;
    const double gridW = 4.0 * cell + 3.0 * gap;
    const double startX = attnCx - gridW * 0.5;
    const double startY = bodyCy - gridW * 0.5;
    const int sweepCol = static_cast<int>(std::fmod(phase_time_ * 2.8, 4.0));

    size_t aIdx = 0;
    p.setPen(Qt::NoPen);
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c <= r; ++c) {
            const double pulse = attn_pulses_[aIdx % attn_pulses_.size()];
            const bool isSweep = (phase_ != Phase::Idle) && (c == sweepCol);
            const double alpha = (phase_ == Phase::Idle && activity_ < 0.02)
                ? (r == c ? 0.22 : 0.12)
                : std::min(0.96, (r == c ? 0.30 : 0.15) + pulse * 0.65 + (isSweep ? 0.32 : 0.0));
            const QColor col = (isSweep || pulse > 0.30) ? phaseColor.lighter(135) : phaseColor;
            p.setBrush(ThemeManager::withAlpha(col, alpha));
            p.drawRoundedRect(QRectF(startX + c * (cell + gap), startY + r * (cell + gap), cell, cell), 2.5, 2.5);
            ++aIdx;
        }
    }

    // 2. Center: Mini Transformer Orb Core
    const double orbCx = w * 0.45;
    const double orbR = std::clamp(bodyH * 0.36, 20.0, 30.0);

    // Synaptic bridge arcs: Attention -> Orb -> FFN
    const double ffnLeftX = w * 0.63;
    const double ffnRightX = w * 0.91;
    for (int i = 0; i < 3; ++i) {
        const double yOff = (i - 1) * 14.0;
        const double bpL = bridge_pulses_[static_cast<size_t>(i)];
        const double bpR = bridge_pulses_[static_cast<size_t>(i + 3)];

        p.setPen(QPen(ThemeManager::withAlpha(phaseColor, 0.14 + bpL * 0.65), 1.2 + bpL * 1.1));
        p.drawLine(QPointF(startX + gridW + 6.0, bodyCy + yOff * 0.7),
                   QPointF(orbCx - orbR - 4.0, bodyCy + yOff * 0.4));

        p.setPen(QPen(ThemeManager::withAlpha(phaseColor, 0.14 + bpR * 0.65), 1.2 + bpR * 1.1));
        p.drawLine(QPointF(orbCx + orbR + 4.0, bodyCy + yOff * 0.4),
                   QPointF(ffnLeftX - 6.0, bodyCy + yOff));
    }

    // Orb aura
    if (activity_ > 0.02) {
        QRadialGradient aura(orbCx, bodyCy, orbR * 1.55);
        aura.setColorAt(0.0, ThemeManager::withAlpha(phaseColor, 0.32 * activity_));
        aura.setColorAt(1.0, ThemeManager::withAlpha(phaseColor, 0.0));
        p.setPen(Qt::NoPen);
        p.setBrush(aura);
        p.drawEllipse(QPointF(orbCx, bodyCy), orbR * 1.55, orbR * 1.55);
    }

    // Orb shell
    QRadialGradient orbShell(QPointF(orbCx - orbR * 0.3, bodyCy - orbR * 0.3), orbR * 1.2);
    orbShell.setColorAt(0.0, QColor(71, 85, 105));
    orbShell.setColorAt(0.45, QColor(30, 41, 59));
    orbShell.setColorAt(1.0, QColor(2, 6, 23));
    p.setBrush(orbShell);
    p.setPen(QPen(ThemeManager::withAlpha(phaseColor, 0.45 + activity_ * 0.4), 1.2));
    p.drawEllipse(QPointF(orbCx, bodyCy), orbR, orbR);

    // Expressive EVE-style LED eyes inside the mini Orb
    const double eyeOpen = phase_ == Phase::Prefill ? 1.15 : (phase_ == Phase::ToolCalling ? 0.65 : 1.0);
    const double effOpen = std::max(0.14, eyeOpen * (1.0 - blink_closure_ * 0.90));
    const double eyeW = orbR * 0.25;
    const double eyeH = orbR * 0.32 * effOpen;
    const double gazeX = (phase_ == Phase::Idle) ? 0.0 : std::sin(phase_time_ * 2.2) * orbR * 0.10;
    const double gazeY = (phase_ == Phase::Reasoning) ? -orbR * 0.08 : 0.0;
    p.setPen(Qt::NoPen);
    p.setBrush(phase_ == Phase::Idle ? QColor(148, 163, 184) : phaseColor.lighter(145));
    for (int side : {-1, 1}) {
        const double ex = orbCx + side * orbR * 0.32 + gazeX;
        const double ey = bodyCy + gazeY;
        p.drawRoundedRect(QRectF(ex - eyeW * 0.5, ey - eyeH * 0.5, eyeW, eyeH), eyeW * 0.45, eyeW * 0.45);
    }

    // 3. Right: 3 -> 6 -> 3 Feed-Forward Network (MLP) Graph
    const double ffnMidX = (ffnLeftX + ffnRightX) * 0.5;
    std::array<QPointF, 12> nodes{};
    for (int i = 0; i < 3; ++i) {
        nodes[static_cast<size_t>(i)] = QPointF(ffnLeftX, bodyCy + (i - 1) * (bodyH * 0.30));
    }
    for (int i = 0; i < 6; ++i) {
        nodes[static_cast<size_t>(3 + i)] = QPointF(ffnMidX, bodyCy + (i - 2.5) * (bodyH * 0.14));
    }
    for (int i = 0; i < 3; ++i) {
        nodes[static_cast<size_t>(9 + i)] = QPointF(ffnRightX, bodyCy + (i - 1) * (bodyH * 0.30));
    }

    // 18 up_proj edges + 18 down_proj edges
    for (int i = 0; i < 3; ++i) {
        for (int h = 0; h < 6; ++h) {
            const double act = std::max(ffn_nodes_[static_cast<size_t>(i)], ffn_nodes_[static_cast<size_t>(3 + h)]);
            p.setPen(QPen(ThemeManager::withAlpha(phaseColor, 0.12 + act * 0.60), 0.9 + act * 0.9));
            p.drawLine(nodes[static_cast<size_t>(i)], nodes[static_cast<size_t>(3 + h)]);
        }
    }
    for (int h = 0; h < 6; ++h) {
        for (int o = 0; o < 3; ++o) {
            const double act = std::max(ffn_nodes_[static_cast<size_t>(3 + h)], ffn_nodes_[static_cast<size_t>(9 + o)]);
            p.setPen(QPen(ThemeManager::withAlpha(phaseColor, 0.12 + act * 0.60), 0.9 + act * 0.9));
            p.drawLine(nodes[static_cast<size_t>(3 + h)], nodes[static_cast<size_t>(9 + o)]);
        }
    }

    p.setPen(Qt::NoPen);
    for (size_t i = 0; i < nodes.size(); ++i) {
        const double act = ffn_nodes_[i];
        const double nr = 2.8 + act * 2.2;
        if (act > 0.15) {
            p.setBrush(ThemeManager::withAlpha(phaseColor.lighter(135), act * 0.42));
            p.drawEllipse(nodes[i], nr * 1.9, nr * 1.9);
        }
        p.setBrush(act > 0.40 ? QColor(255, 255, 255) : ThemeManager::withAlpha(phaseColor.lighter(130), 0.45 + act * 0.55));
        p.drawEllipse(nodes[i], nr, nr);
    }

}

// --- TelemetryDashboard ---

TelemetryDashboard::TelemetryDashboard(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme)
    , hw_timer_(new QTimer(this))
    , token_flush_timer_(new QTimer(this)) {
    setMinimumWidth(340);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    // Content lives in a scroll area: the stacked sections exceed short-window
    // height, and a plain layout would overlap them instead of scrolling.
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    scroll_area_ = new QScrollArea(this);
    scroll_area_->setWidgetResizable(true);
    scroll_area_->setFrameShape(QFrame::NoFrame);
    scroll_area_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll_area_->viewport()->setAutoFillBackground(false);
    outer->addWidget(scroll_area_);

    auto* content = new QWidget;
    content->setAutoFillBackground(false);
    scroll_area_->setWidget(content);

    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(8);

    title_label_ = new QLabel(QStringLiteral("Live AI & System Monitor"), this);
    title_label_->setStyleSheet(QStringLiteral("font-weight: 600; font-size: 13px;"));
    root->addWidget(title_label_);

    fit_badge_label_ = new QLabel(QStringLiteral("Mode: Ready (auto-optimizes on model load)"), this);
    fit_badge_label_->setWordWrap(true);
    fit_badge_label_->setStyleSheet(QStringLiteral("font-size: 11px; padding: 6px 8px; border-radius: 6px;"));
    root->addWidget(fit_badge_label_);

    model_load_label_ = new QLabel(this);
    model_load_label_->setWordWrap(true);
    model_load_label_->hide();
    root->addWidget(model_load_label_);

    model_load_bar_ = new QProgressBar(this);
    model_load_bar_->setTextVisible(false);
    model_load_bar_->setFixedHeight(5);
    model_load_bar_->hide();
    root->addWidget(model_load_bar_);

    model_load_timer_ = new QTimer(this);
    model_load_timer_->setInterval(500);
    connect(model_load_timer_, &QTimer::timeout, this, [this]() {
        if (!model_load_label_ || !model_load_label_->isVisible()) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - model_load_start_tp_).count();
        const QString name = loading_model_name_.isEmpty() ? QStringLiteral("model") : loading_model_name_;
        if (loading_progress_ >= 0.0) {
            const int pct = std::clamp(qRound(loading_progress_ * 100.0), 0, 100);
            model_load_label_->setText(QStringLiteral("Loading %1… %2% (%3s)").arg(name).arg(pct).arg(elapsed));
        } else {
            model_load_label_->setText(QStringLiteral("Loading %1… (%2s)").arg(name).arg(elapsed));
        }
    });

    sampler_badge_label_ = new QLabel(
        QStringLiteral("Sampler: Temp 0.70 · Top-P 0.90 · Top-K 40 · Min-P 0.05 · Rep 1.05"), this);
    sampler_badge_label_->setWordWrap(true);
    sampler_badge_label_->setStyleSheet(QStringLiteral("font-size: 11px; padding: 5px 8px; border-radius: 6px;"));
    root->addWidget(sampler_badge_label_);

    vram_gauge_ = new ResourceGaugeWidget(theme_, QStringLiteral("Graphics Card (VRAM)"), this);
    ram_gauge_ = new ResourceGaugeWidget(theme_, QStringLiteral("System Memory (RAM)"), this);
    cpu_disk_label_ = new QLabel(QStringLiteral("Processor & Disk: --"), this);
    cpu_disk_label_->setWordWrap(true);
    cpu_disk_label_->setStyleSheet(QStringLiteral("font-size: 11px;"));

    root->addWidget(vram_gauge_);
    root->addWidget(ram_gauge_);
    root->addWidget(cpu_disk_label_);

    neural_viz_ = new NeuralActivityWidget(theme_, this);
    root->addWidget(neural_viz_);

    speed_label_ = new QLabel(QStringLiteral("Reading: --  ·  Writing: --"), this);
    speed_label_->setStyleSheet(QStringLiteral("font-size: 11px; font-weight: 600;"));
    speed_label_->hide(); // revealed with the first real t/s measurement
    root->addWidget(speed_label_);

    tg_sparkline_ = new SparklineWidget(theme_, this);
    tg_sparkline_->hide(); // no empty placeholder box before samples exist
    root->addWidget(tg_sparkline_);

    rings_widget_ = new DualRingGaugeWidget(theme_, this);
    root->addWidget(rings_widget_);

    tok_hdr_label_ = new QLabel(QStringLiteral("Words Generated (tap to inspect)"), this);
    tok_hdr_label_->setStyleSheet(QStringLiteral("font-weight: 600; font-size: 12px;"));
    tok_hdr_label_->hide(); // section appears with the first token sample
    root->addWidget(tok_hdr_label_);

    token_list_ = new QListWidget(this);
    token_list_->setFixedHeight(150);
    token_list_->hide();
    root->addWidget(token_list_);

    cand_hdr_label_ = new QLabel(QStringLiteral("Why did the AI choose this word?"), this);
    cand_hdr_label_->setStyleSheet(QStringLiteral("font-weight: 600; font-size: 12px;"));
    cand_hdr_label_->hide(); // appears once a generated word is selected
    root->addWidget(cand_hdr_label_);

    candidate_bars_ = new CandidateBarsWidget(theme_, this);
    candidate_bars_->hide();
    root->addWidget(candidate_bars_);

    // Absorb leftover viewport height so idle (collapsed) sections do not let
    // stretchable labels balloon into giant cards.
    root->addStretch(1);

    connect(token_list_, &QListWidget::currentRowChanged,
            this, &TelemetryDashboard::onTokenRowSelected);

    hw_timer_->setInterval(1000);
    connect(hw_timer_, &QTimer::timeout, this, &TelemetryDashboard::refreshHardware);

    token_flush_timer_->setSingleShot(true);
    token_flush_timer_->setInterval(60);
    connect(token_flush_timer_, &QTimer::timeout, this, &TelemetryDashboard::flushPendingTokenSamples);

    if (theme_) {
        connect(theme_, &ThemeManager::themeChanged, this, &TelemetryDashboard::applyTheme);
        applyTheme();
    }
}

TelemetryDashboard::~TelemetryDashboard() = default;

void TelemetryDashboard::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    refreshHardware();
    if (!hw_timer_->isActive()) {
        hw_timer_->start();
    }
}

void TelemetryDashboard::hideEvent(QHideEvent* event) {
    if (hw_timer_->isActive()) {
        hw_timer_->stop();
    }
    QWidget::hideEvent(event);
}

void TelemetryDashboard::applyTheme() {
    if (!theme_) return;
    const auto& p = theme_->palette();
    setStyleSheet(QStringLiteral(
        "TelemetryDashboard { background: %1; color: %2; border-left: 1px solid %3; }"
        "QScrollArea, QScrollArea > QWidget > QWidget { background: transparent; border: none; }"
        "QListWidget { background: %4; color: %2; border: 1px solid %3; border-radius: 8px; font-size: 11px; }"
    ).arg(p.sidebarBg.name(), p.textPrimary.name(), p.borderSubtle.name(), p.surfaceBg.name()));
    const QString badgeCss = QStringLiteral(
        "font-size: 11px; padding: 5px 8px; border-radius: 6px; background: %1; border: 1px solid %2; color: %3;"
    ).arg(p.surfaceBg.name(), p.borderSubtle.name(), p.textSecondary.name());
    fit_badge_label_->setStyleSheet(badgeCss);
    sampler_badge_label_->setStyleSheet(badgeCss);
    model_load_label_->setStyleSheet(QStringLiteral(
        "font-size: 11px; font-weight: 600; color: %1; padding: 2px 2px 0px 2px;"
    ).arg(p.reasoningColor.name()));
    model_load_bar_->setStyleSheet(QStringLiteral(
        "QProgressBar { background: %1; border: none; border-radius: 2px; }"
        "QProgressBar::chunk { background: %2; border-radius: 2px; }"
    ).arg(p.borderSubtle.name(), p.reasoningColor.name()));
}

void TelemetryDashboard::setModelLoadingState(const QString& modelName, bool loading, double progress) {
    if (!model_load_label_ || !model_load_bar_) return;
    if (!loading) {
        if (model_load_timer_) model_load_timer_->stop();
        loading_model_name_.clear();
        loading_progress_ = -1.0;
        model_load_label_->hide();
        model_load_bar_->hide();
        return;
    }
    const bool new_load = !model_load_label_->isVisible() || (loading_model_name_ != modelName && !modelName.isEmpty());
    if (new_load) {
        model_load_start_tp_ = std::chrono::steady_clock::now();
    }
    if (!modelName.isEmpty()) {
        loading_model_name_ = modelName;
    }
    loading_progress_ = progress;
    const QString name = loading_model_name_.isEmpty() ? QStringLiteral("model") : loading_model_name_;
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - model_load_start_tp_).count();
    if (progress >= 0.0) {
        const int pct = std::clamp(qRound(progress * 100.0), 0, 100);
        model_load_label_->setText(QStringLiteral("Loading %1… %2% (%3s)").arg(name).arg(pct).arg(elapsed));
        model_load_bar_->setRange(0, 100);
        model_load_bar_->setValue(pct);
    } else {
        model_load_label_->setText(QStringLiteral("Loading %1… (%2s)").arg(name).arg(elapsed));
        model_load_bar_->setRange(0, 0);
    }
    model_load_label_->show();
    model_load_bar_->show();
    if (model_load_timer_ && !model_load_timer_->isActive()) {
        model_load_timer_->start();
    }
}

void TelemetryDashboard::resetTurn() {
    token_flush_timer_->stop();
    pending_samples_.clear();
    turn_samples_.clear();
    sum_confidence_ = 0.0;
    total_confidence_tokens_ = 0;
    token_list_->clear();
    tok_hdr_label_->hide();
    token_list_->hide();
    candidate_bars_->clear();
    cand_hdr_label_->hide();
    candidate_bars_->hide();
    rings_widget_->setConfidenceStats(0.0, QStringLiteral("--"));
    rings_widget_->setCacheStats(0.0, QStringLiteral("--"));
    if (neural_viz_) {
        neural_viz_->reset();
    }
}

void TelemetryDashboard::onTurnStarted() {
    if (neural_viz_) {
        neural_viz_->setPhase(NeuralActivityWidget::Phase::Prefill);
    }
}

void TelemetryDashboard::onPrefillProgress(int /*processed*/, int /*total*/, int /*cache*/) {
    if (neural_viz_) {
        neural_viz_->setPhase(NeuralActivityWidget::Phase::Prefill);
    }
}

void TelemetryDashboard::onReasoningActivity() {
    if (neural_viz_) {
        neural_viz_->setPhase(NeuralActivityWidget::Phase::Reasoning);
        neural_viz_->pulseToken(0.75, last_tg_tps_);
    }
}

void TelemetryDashboard::onToolActivity() {
    if (neural_viz_) {
        neural_viz_->setPhase(NeuralActivityWidget::Phase::ToolCalling);
    }
}

void TelemetryDashboard::onTokenDeltaActivity() {
    if (neural_viz_) {
        neural_viz_->setPhase(NeuralActivityWidget::Phase::Streaming);
        neural_viz_->pulseToken(0.85, last_tg_tps_);
    }
}

void TelemetryDashboard::onTurnFinished(double tps) {
    flushPendingTokenSamples();
    if (tps > 0.0) {
        last_tg_tps_ = tps;
    }
    if (neural_viz_) {
        neural_viz_->setThroughput(last_tg_tps_);
        neural_viz_->setPhase(NeuralActivityWidget::Phase::Idle);
    }
}

void TelemetryDashboard::onConfigUpdated(const ciel::Config& cfg) {
    if (!sampler_badge_label_) return;
    sampler_badge_label_->setText(QStringLiteral(
        "Sampler: Temp %1 · Top-P %2 · Top-K %3 · Min-P %4 · Rep %5 · Logprobs %6")
        .arg(QString::number(cfg.sampler_temperature, 'f', 2))
        .arg(QString::number(cfg.sampler_top_p, 'f', 2))
        .arg(cfg.sampler_top_k)
        .arg(QString::number(cfg.sampler_min_p, 'f', 2))
        .arg(QString::number(cfg.sampler_repeat_penalty, 'f', 2))
        .arg(cfg.telemetry_logprobs_enabled ? QStringLiteral("On") : QStringLiteral("Off")));
}

void TelemetryDashboard::onFitPlanJson(const QString& json) {
    const auto doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject()) return;
    const auto o = doc.object();
    const QString mode = o.value(QStringLiteral("mode")).toString();
    const int ngl = o.value(QStringLiteral("ngl")).toInt();
    const int cpuMoe = o.value(QStringLiteral("cpu_moe")).toInt();
    const bool pleMmap = o.value(QStringLiteral("ple_mmap")).toBool();

    QString summary;
    if (mode == QStringLiteral("Full GPU") || mode == QStringLiteral("Full GPU (PLE mmap)")) {
        summary = QStringLiteral("Running 100% on your Graphics Card (Fastest)");
    } else if (cpuMoe > 0) {
        summary = QStringLiteral("Smart Split: Core brain on GPU (%1 layers), extra experts on RAM · Disk-streamed: %2")
            .arg(ngl).arg(pleMmap ? QStringLiteral("Yes") : QStringLiteral("No"));
    } else {
        summary = QStringLiteral("Running in %1 mode (%2 GPU layers)").arg(mode).arg(ngl);
    }
    fit_badge_label_->setText(summary);
}

void TelemetryDashboard::onTimingsUpdated(
    int cacheTokens, int promptTokens, double promptTps, int /*predictedTokens*/, double predictedTps
) {
    if (promptTps > 0.0) last_pp_tps_ = promptTps;
    if (predictedTps > 0.0) {
        last_tg_tps_ = predictedTps;
        tg_sparkline_->pushSample(predictedTps);
        if (tg_sparkline_->sampleCount() >= 2) {
            tg_sparkline_->show();
        }
        if (neural_viz_) {
            neural_viz_->setThroughput(predictedTps);
        }
    }
    if (last_pp_tps_ > 0.0 || last_tg_tps_ > 0.0) {
        speed_label_->show();
    }
    speed_label_->setText(QStringLiteral("Reading: %1 t/s  ·  Writing: %2 t/s")
        .arg(last_pp_tps_ > 0.0 ? QString::number(last_pp_tps_, 'f', 0) : QStringLiteral("--"),
             last_tg_tps_ > 0.0 ? QString::number(last_tg_tps_, 'f', 1) : QStringLiteral("--")));

    const int safeCache = std::max(0, cacheTokens);
    const int safePrompt = std::max(0, promptTokens);
    if (safePrompt > 0 || safeCache > 0) {
        const int totalPrompt = safeCache + safePrompt;
        const double ratio = totalPrompt > 0
            ? static_cast<double>(safeCache) / static_cast<double>(totalPrompt)
            : 0.0;
        rings_widget_->setCacheStats(ratio, QStringLiteral("%1 / %2 tok").arg(safeCache).arg(totalPrompt));
    }
}

void TelemetryDashboard::onTokenSample(const TokenSampleItem& sample) {
    if (neural_viz_) {
        neural_viz_->setPhase(NeuralActivityWidget::Phase::Streaming);
        neural_viz_->pulseToken(sample.chosenProb, last_tg_tps_);
    }

    pending_samples_.push_back(sample);
    if (!token_flush_timer_->isActive()) {
        token_flush_timer_->start();
    }
}

void TelemetryDashboard::flushPendingTokenSamples() {
    if (pending_samples_.empty()) return;

    token_list_->setUpdatesEnabled(false);
    while (!pending_samples_.empty()) {
        TokenSampleItem sample = std::move(pending_samples_.front());
        pending_samples_.pop_front();

        sum_confidence_ += std::clamp(sample.chosenProb, 0.0, 1.0);
        ++total_confidence_tokens_;

        turn_samples_.push_back(sample);
        if (turn_samples_.size() > kMaxStoredTokens) {
            turn_samples_.pop_front();
            if (token_list_->count() > 0) {
                delete token_list_->takeItem(0);
            }
        }

        auto* item = new QListWidgetItem(QStringLiteral("\"%1\"  ·  %2% sure")
            .arg(sanitizeTokenForDisplay(sample.chosenToken))
            .arg(QString::number(std::clamp(sample.chosenProb, 0.0, 1.0) * 100.0, 'f', 0)));
        item->setForeground(confidenceColor(sample.chosenProb));
        token_list_->addItem(item);
    }
    token_list_->setUpdatesEnabled(true);
    if (token_list_->count() > 0) {
        tok_hdr_label_->show();
        token_list_->show();
    }
    token_list_->scrollToBottom();

    if (total_confidence_tokens_ > 0) {
        const double avg = sum_confidence_ / static_cast<double>(total_confidence_tokens_);
        const QString label = avg >= 0.85 ? QStringLiteral("High Certainty")
                            : (avg >= 0.55 ? QStringLiteral("Moderate") : QStringLiteral("Uncertain"));
        rings_widget_->setConfidenceStats(avg, label);
    }
}

void TelemetryDashboard::onTokenRowSelected(int row) {
    if (row < 0 || static_cast<size_t>(row) >= turn_samples_.size()) {
        candidate_bars_->clear();
        cand_hdr_label_->hide();
        candidate_bars_->hide();
        return;
    }
    const auto& s = turn_samples_[static_cast<size_t>(row)];
    candidate_bars_->setCandidates(s.chosenToken, s.chosenProb, s.candidates);
    cand_hdr_label_->show();
    candidate_bars_->show();
}

void TelemetryDashboard::refreshHardware() {
    if (hw_probe_in_flight_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QPointer<TelemetryDashboard> self(this);
    std::thread([self]() {
        const auto hw = ciel::engine::probe_hardware();
        if (auto* app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(app, [self, hw]() {
            if (!self) return;
            self->hw_probe_in_flight_.store(false, std::memory_order_release);

            if (hw.has_gpu && hw.vram_total_bytes > 0) {
                const double ratio = static_cast<double>(hw.vram_used_bytes) / static_cast<double>(hw.vram_total_bytes);
                const QColor col = ratio > 0.90 ? QColor(244, 63, 94)
                                 : (ratio > 0.75 ? QColor(245, 158, 11) : QColor(16, 185, 129));
                self->vram_gauge_->setUsage(ratio,
                    QStringLiteral("%1 / %2 GiB").arg(formatGiB(hw.vram_used_bytes), formatGiB(hw.vram_total_bytes)),
                    col);
            } else {
                self->vram_gauge_->setUsage(0.0, QStringLiteral("Using CPU"));
            }

            if (hw.ram_total_bytes > 0) {
                const uint64_t ram_used = hw.ram_total_bytes > hw.ram_available_bytes
                    ? (hw.ram_total_bytes - hw.ram_available_bytes) : 0;
                const double ratio = static_cast<double>(ram_used) / static_cast<double>(hw.ram_total_bytes);
                self->ram_gauge_->setUsage(ratio,
                    QStringLiteral("%1 / %2 GiB").arg(formatGiB(ram_used), formatGiB(hw.ram_total_bytes)));
            }

            self->cpu_disk_label_->setText(QStringLiteral("Processor: %1 cores · Free storage: %2 GiB")
                .arg(hw.cpu_physical_cores)
                .arg(formatGiB(hw.disk_free_bytes)));
            }, Qt::QueuedConnection);
        }
    }).detach();
}

} // namespace ciel::studio
