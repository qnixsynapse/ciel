#pragma once

#include "ui/theme_manager.hpp"
#include "widgets/transformer_orb_widget.hpp"

#include <QElapsedTimer>
#include <QPointF>
#include <QString>
#include <QTimer>
#include <QWidget>
#include <vector>

namespace ciel::studio {

class DreamView final : public QWidget {
    Q_OBJECT

public:
    explicit DreamView(ThemeManager* theme, QWidget* parent = nullptr);

    void start(bool actively_dreaming);
    void stop();
    void setDreamingActive(bool active);
    void setStatusText(const QString& status);
    void pulseDreamToken();

signals:
    void wakeRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private slots:
    void tick();

private:
    struct Star {
        double x = 0.0;
        double y = 0.0;
        double radius = 1.0;
        double speed = 1.0;
        double phase = 0.0;
        double alpha = 0.5;
    };

    struct MemoryMote {
        double x_offset = 0.0;
        double progress = 0.0;
        double speed = 0.05;
        double sway_freq = 1.0;
        double sway_amp = 14.0;
        double radius = 2.5;
        int color_idx = 0;
    };

    void initParticles();
    void updateOrbPosition();
    [[nodiscard]] QPointF orbCenter() const noexcept;

    ThemeManager* theme_ = nullptr;
    TransformerOrbWidget* orb_ = nullptr;

    QTimer anim_timer_;
    QElapsedTimer clock_;
    QElapsedTimer grace_timer_;
    qint64 last_ns_ = 0;

    double phase_ = 0.0;
    double fade_alpha_ = 0.0;
    bool actively_dreaming_ = false;
    QString status_text_;

    bool has_last_mouse_ = false;
    QPointF last_mouse_pos_;

    std::vector<Star> stars_;
    std::vector<MemoryMote> motes_;
};

} // namespace ciel::studio
