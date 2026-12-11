#include "widgets/dream_view.hpp"

#include <QDateTime>
#include <QFont>
#include <QFontMetrics>
#include <QHideEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QResizeEvent>
#include <QShowEvent>
#include <algorithm>
#include <cmath>
#include <random>

namespace ciel::studio {

namespace {
constexpr double kPi = 3.14159265358979323846;
} // namespace

DreamView::DreamView(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent, true);

    orb_ = new TransformerOrbWidget(theme_, this);
    orb_->setCustomRadius(58.0);
    orb_->setState(OrbState::Dreaming);

    initParticles();

    anim_timer_.setTimerType(Qt::PreciseTimer);
    anim_timer_.setInterval(16); // ~60 Hz ambient canvas
    connect(&anim_timer_, &QTimer::timeout, this, &DreamView::tick);

    status_text_ = QStringLiteral("Resting quietly · memories consolidated");
}

void DreamView::initParticles() {
    std::mt19937 rng(42);
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    std::uniform_real_distribution<double> star_r(0.6, 1.75);
    std::uniform_real_distribution<double> star_spd(0.6, 1.9);

    stars_.resize(60);
    for (auto& s : stars_) {
        s.x = u01(rng);
        s.y = u01(rng);
        s.radius = star_r(rng);
        s.speed = star_spd(rng);
        s.phase = u01(rng) * 2.0 * kPi;
        s.alpha = 0.22 + 0.55 * u01(rng);
    }

    motes_.resize(16);
    for (std::size_t i = 0; i < motes_.size(); ++i) {
        auto& m = motes_[i];
        m.x_offset = (u01(rng) - 0.5) * 320.0;
        m.progress = u01(rng);
        m.speed = 0.032 + 0.035 * u01(rng);
        m.sway_freq = 0.8 + 1.1 * u01(rng);
        m.sway_amp = 10.0 + 18.0 * u01(rng);
        m.radius = 1.8 + 2.4 * u01(rng);
        m.color_idx = static_cast<int>(i % 3);
    }
}

void DreamView::start(bool actively_dreaming) {
    actively_dreaming_ = actively_dreaming;
    if (actively_dreaming_) {
        if (status_text_.isEmpty() || status_text_.startsWith(QStringLiteral("Resting"))) {
            status_text_ = QStringLiteral("Consolidating episodic memories...");
        }
    } else {
        status_text_ = QStringLiteral("Resting quietly · memories consolidated");
    }

    fade_alpha_ = 0.0;
    has_last_mouse_ = false;
    grace_timer_.restart();
    clock_.restart();
    last_ns_ = clock_.nsecsElapsed();

    orb_->setCustomRadius(58.0);
    orb_->setState(OrbState::Dreaming);
    updateOrbPosition();
    orb_->raise();

    if (!anim_timer_.isActive()) {
        anim_timer_.start();
    }
    setFocus();
    update();
}

void DreamView::stop() {
    anim_timer_.stop();
    if (orb_) {
        orb_->setState(OrbState::Vanished);
    }
}

void DreamView::setDreamingActive(bool active) {
    actively_dreaming_ = active;
    if (!active && (status_text_.isEmpty() || status_text_.contains(QStringLiteral("...")) ||
                    status_text_.contains(QStringLiteral("Consolidating")))) {
        status_text_ = QStringLiteral("Resting quietly · memories consolidated");
    }
    update();
}

void DreamView::setStatusText(const QString& status) {
    const QString trimmed = status.trimmed();
    if (trimmed.isEmpty()) return;
    status_text_ = trimmed;
    update();
}

void DreamView::pulseDreamToken() {
    if (orb_ && isVisible()) {
        orb_->onTokenChunk();
    }
}

QPointF DreamView::orbCenter() const noexcept {
    return QPointF(width() * 0.5, height() * 0.42);
}

void DreamView::updateOrbPosition() {
    if (!orb_) return;
    orb_->setGeometry(rect());
    orb_->setTargetPosition(orbCenter(), true);
}

void DreamView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    updateOrbPosition();
}

void DreamView::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    updateOrbPosition();
    if (!anim_timer_.isActive()) {
        clock_.restart();
        last_ns_ = clock_.nsecsElapsed();
        anim_timer_.start();
    }
}

void DreamView::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    anim_timer_.stop();
}

void DreamView::mousePressEvent(QMouseEvent* event) {
    event->accept();
    emit wakeRequested();
}

void DreamView::mouseMoveEvent(QMouseEvent* event) {
    if (grace_timer_.isValid() && grace_timer_.elapsed() < 1500) {
        last_mouse_pos_ = event->position();
        has_last_mouse_ = true;
        return;
    }
    if (!has_last_mouse_) {
        last_mouse_pos_ = event->position();
        has_last_mouse_ = true;
        return;
    }
    const QPointF delta = event->position() - last_mouse_pos_;
    if (std::hypot(delta.x(), delta.y()) >= 18.0) {
        emit wakeRequested();
    }
}

void DreamView::keyPressEvent(QKeyEvent* event) {
    event->accept();
    emit wakeRequested();
}

void DreamView::tick() {
    const qint64 now_ns = clock_.nsecsElapsed();
    const double dt = std::clamp(static_cast<double>(now_ns - last_ns_) / 1e9, 0.001, 0.05);
    last_ns_ = now_ns;

    phase_ += dt;
    fade_alpha_ = std::min(1.0, fade_alpha_ + dt * 1.8);

    for (auto& s : stars_) {
        s.x += 0.0014 * dt * s.speed;
        if (s.x > 1.0) s.x -= 1.0;
    }

    for (auto& m : motes_) {
        m.progress += m.speed * dt;
        if (m.progress >= 1.0) {
            m.progress -= 1.0;
        }
    }

    update();
}

void DreamView::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const double w = static_cast<double>(width());
    const double h = static_cast<double>(height());
    const QPointF center = orbCenter();
    const auto& pal = theme_->palette();
    const QColor dream_indigo = pal.dreamColor;
    const QColor dream_violet(168, 85, 247);
    const QColor dream_cyan(56, 189, 248);

    // 1. Deep nocturnal radial backdrop
    QRadialGradient bg(center, std::max(w, h) * 0.78);
    bg.setColorAt(0.0, QColor(19, 23, 46));
    bg.setColorAt(0.45, QColor(10, 12, 26));
    bg.setColorAt(1.0, QColor(5, 6, 12));
    p.fillRect(rect(), bg);

    p.setOpacity(fade_alpha_);

    // 2. Soft drifting aurora nebulae behind the orb
    {
        const QPointF nebula1(center.x() + std::cos(phase_ * 0.22) * 70.0,
                              center.y() + std::sin(phase_ * 0.17) * 40.0);
        QRadialGradient g1(nebula1, 300.0);
        g1.setColorAt(0.0, ThemeManager::withAlpha(dream_indigo, 0.16));
        g1.setColorAt(0.55, ThemeManager::withAlpha(dream_indigo, 0.05));
        g1.setColorAt(1.0, Qt::transparent);
        p.setPen(Qt::NoPen);
        p.setBrush(g1);
        p.drawEllipse(nebula1, 300.0, 300.0);

        const QPointF nebula2(center.x() - std::sin(phase_ * 0.19) * 90.0,
                              center.y() + 30.0 + std::cos(phase_ * 0.25) * 45.0);
        QRadialGradient g2(nebula2, 260.0);
        g2.setColorAt(0.0, ThemeManager::withAlpha(dream_violet, 0.11));
        g2.setColorAt(0.6, ThemeManager::withAlpha(dream_violet, 0.03));
        g2.setColorAt(1.0, Qt::transparent);
        p.setBrush(g2);
        p.drawEllipse(nebula2, 260.0, 260.0);
    }

    // 3. Twinkling starfield
    p.setPen(Qt::NoPen);
    for (const auto& s : stars_) {
        const double twinkle = 0.45 + 0.55 * std::sin(phase_ * s.speed + s.phase);
        const double a = s.alpha * twinkle;
        p.setBrush(QColor(226, 232, 255, static_cast<int>(std::clamp(a, 0.0, 1.0) * 255.0)));
        p.drawEllipse(QPointF(s.x * w, s.y * h), s.radius, s.radius);
    }

    // 4. Concentric breathing aurora rings around the sleeping orb
    for (int i = 0; i < 3; ++i) {
        const double ring_t = std::fmod(phase_ * 0.16 + static_cast<double>(i) * 0.33, 1.0);
        const double ring_r = 76.0 + ring_t * 145.0;
        const double ring_alpha = std::sin(ring_t * kPi) * (actively_dreaming_ ? 0.22 : 0.12);
        QPen ring_pen(ThemeManager::withAlpha(dream_indigo.lighter(125), ring_alpha), 1.25);
        p.setPen(ring_pen);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(center, ring_r, ring_r);
    }

    // 5. Floating memory motes rising gently around the orb
    p.setPen(Qt::NoPen);
    for (const auto& m : motes_) {
        const double alpha = std::sin(m.progress * kPi) * 0.55;
        const double mx = center.x() + m.x_offset + std::sin(phase_ * m.sway_freq + m.progress * 6.0) * m.sway_amp;
        const double my = center.y() + 110.0 - m.progress * 260.0;
        const QColor base = (m.color_idx == 0) ? dream_indigo
                          : (m.color_idx == 1) ? dream_violet
                                               : dream_cyan;
        QRadialGradient mg(QPointF(mx, my), m.radius * 3.0);
        mg.setColorAt(0.0, ThemeManager::withAlpha(base.lighter(140), alpha));
        mg.setColorAt(1.0, Qt::transparent);
        p.setBrush(mg);
        p.drawEllipse(QPointF(mx, my), m.radius * 3.0, m.radius * 3.0);
    }

    // 6. Top pill: CIEL · DREAMING / SLEEPING
    {
        const QString badge_text = actively_dreaming_
            ? QStringLiteral("CIEL  ·  DREAMING")
            : QStringLiteral("CIEL  ·  SLEEPING");
        QFont badge_font = font();
        badge_font.setPointSize(10);
        badge_font.setWeight(QFont::DemiBold);
        badge_font.setLetterSpacing(QFont::AbsoluteSpacing, 1.6);
        p.setFont(badge_font);
        const QFontMetrics fm(badge_font);
        const int text_w = fm.horizontalAdvance(badge_text);
        const int pill_w = text_w + 38;
        const int pill_h = 26;
        const QRectF pill_rect((w - pill_w) * 0.5, 28.0, pill_w, pill_h);

        p.setPen(QPen(ThemeManager::withAlpha(dream_indigo, 0.28), 1.0));
        p.setBrush(QColor(17, 21, 42, 165));
        p.drawRoundedRect(pill_rect, pill_h * 0.5, pill_h * 0.5);

        const double dot_pulse = 0.55 + 0.45 * std::sin(phase_ * 2.4);
        p.setPen(Qt::NoPen);
        p.setBrush(ThemeManager::withAlpha(dream_indigo.lighter(130), dot_pulse));
        p.drawEllipse(QPointF(pill_rect.left() + 14.0, pill_rect.center().y()), 3.2, 3.2);

        p.setPen(QColor(226, 232, 240, 215));
        p.drawText(pill_rect.adjusted(12, 0, 0, 0), Qt::AlignCenter, badge_text);
    }

    // 7. Ambient clock, date, and live dream whisper below the orb
    {
        const QDateTime now = QDateTime::currentDateTime();
        const QString time_str = now.toString(QStringLiteral("HH:mm"));
        const QString date_str = now.toString(QStringLiteral("dddd, MMM d"));

        const double text_top = center.y() + 104.0;

        QFont time_font = font();
        time_font.setPointSize(34);
        time_font.setWeight(QFont::Light);
        time_font.setLetterSpacing(QFont::AbsoluteSpacing, 1.5);
        p.setFont(time_font);
        p.setPen(QColor(241, 245, 249, 224));
        p.drawText(QRectF(0, text_top, w, 48), Qt::AlignHCenter | Qt::AlignTop, time_str);

        QFont date_font = font();
        date_font.setPointSize(11);
        date_font.setWeight(QFont::Normal);
        p.setFont(date_font);
        p.setPen(QColor(148, 163, 184, 180));
        p.drawText(QRectF(0, text_top + 48, w, 24), Qt::AlignHCenter | Qt::AlignTop, date_str);

        QFont status_font = font();
        status_font.setPointSize(11);
        status_font.setWeight(QFont::Medium);
        p.setFont(status_font);
        const double status_alpha = actively_dreaming_
            ? (0.72 + 0.25 * std::sin(phase_ * 2.2))
            : 0.72;
        p.setPen(ThemeManager::withAlpha(dream_indigo.lighter(140), status_alpha));
        p.drawText(QRectF(40, text_top + 84, w - 80, 28), Qt::AlignHCenter | Qt::AlignTop, status_text_);
    }

    // 8. Bottom wake hint
    {
        QFont hint_font = font();
        hint_font.setPointSize(10);
        p.setFont(hint_font);
        p.setPen(QColor(148, 163, 184, 115));
        p.drawText(QRectF(0, h - 42.0, w, 24),
                   Qt::AlignHCenter | Qt::AlignTop,
                   QStringLiteral("Move mouse, click, or press any key to wake"));
    }
}

} // namespace ciel::studio
