#include "widgets/chat_view.hpp"
#include "widgets/code_block_widget.hpp"
#include "ui/markdown_renderer.hpp"

#include <QAudioFormat>
#include <QAudioSink>
#include <QBuffer>
#include <QClipboard>
#include <QCoreApplication>
#include <QMediaDevices>
#include <QKeyEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QFileInfo>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QScrollBar>
#include <QWebEnginePage>
#include <QWebEngineProfile>
#include <QWebEngineSettings>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

namespace {

enum class ActionIcon { Copy, Check, Edit, Retry, Play, Stop };

QIcon makeActionIcon(ActionIcon kind, const QColor& color) {
    constexpr int size = 16;
    constexpr qreal dpr = 2.0;
    QPixmap pm(static_cast<int>(size * dpr), static_cast<int>(size * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(color, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    switch (kind) {
    case ActionIcon::Copy:
        // Front rounded rect
        p.drawRoundedRect(QRectF(5.5, 5.5, 7.5, 8.0), 1.5, 1.5);
        // Back L-frame
        p.drawLine(QPointF(3.0, 10.5), QPointF(3.0, 4.0));
        p.drawArc(QRectF(3.0, 2.5, 3.0, 3.0), 90 * 16, 90 * 16);
        p.drawLine(QPointF(4.5, 2.5), QPointF(10.0, 2.5));
        break;
    case ActionIcon::Check:
        p.drawLine(QPointF(3.2, 8.3), QPointF(6.5, 11.5));
        p.drawLine(QPointF(6.5, 11.5), QPointF(12.8, 4.5));
        break;
    case ActionIcon::Edit: {
        // Diagonal pencil body + tip
        QPainterPath path;
        path.moveTo(11.3, 2.7);
        path.lineTo(13.3, 4.7);
        path.lineTo(5.8, 12.2);
        path.lineTo(2.8, 13.2);
        path.lineTo(3.8, 10.2);
        path.closeSubpath();
        p.drawPath(path);
        p.drawLine(QPointF(9.6, 4.4), QPointF(11.6, 6.4));
        break;
    }
    case ActionIcon::Retry: {
        // Circular arc + arrowhead
        const QRectF arc_rect(3.0, 3.0, 10.0, 10.0);
        p.drawArc(arc_rect, 35 * 16, 285 * 16);
        p.drawLine(QPointF(12.2, 3.2), QPointF(12.5, 6.2));
        p.drawLine(QPointF(12.5, 6.2), QPointF(9.6, 5.9));
        break;
    }
    case ActionIcon::Play: {
        QPainterPath tri;
        tri.moveTo(4.6, 3.2);
        tri.lineTo(12.6, 8.0);
        tri.lineTo(4.6, 12.8);
        tri.closeSubpath();
        p.drawPath(tri);
        break;
    }
    case ActionIcon::Stop:
        p.drawRoundedRect(QRectF(4.2, 4.2, 7.6, 7.6), 1.4, 1.4);
        break;
    }
    return QIcon(pm);
}

bool parseWavPcm(const QByteArray& wav, QAudioFormat& out_fmt, int& out_data_offset, int& out_data_size) {
    if (wav.size() < 44) return false;
    if (wav.mid(0, 4) != "RIFF" || wav.mid(8, 4) != "WAVE") return false;

    auto readU16 = [&](int off) -> quint16 {
        if (off < 0 || off + 2 > wav.size()) return 0;
        const auto* d = reinterpret_cast<const unsigned char*>(wav.constData() + off);
        return static_cast<quint16>(d[0]) | (static_cast<quint16>(d[1]) << 8);
    };
    auto readU32 = [&](int off) -> quint32 {
        if (off < 0 || off + 4 > wav.size()) return 0;
        const auto* d = reinterpret_cast<const unsigned char*>(wav.constData() + off);
        return static_cast<quint32>(d[0]) |
               (static_cast<quint32>(d[1]) << 8) |
               (static_cast<quint32>(d[2]) << 16) |
               (static_cast<quint32>(d[3]) << 24);
    };

    bool has_fmt = false;
    bool has_data = false;
    quint16 audio_format = 0;
    quint16 channels = 0;
    quint32 sample_rate = 0;
    quint16 bits_per_sample = 0;

    int pos = 12;
    while (pos + 8 <= wav.size()) {
        const QByteArray chunk_id = wav.mid(pos, 4);
        const quint32 chunk_size = readU32(pos + 4);
        const int payload_off = pos + 8;
        if (chunk_id == "fmt " && chunk_size >= 16 && payload_off + 16 <= wav.size()) {
            audio_format = readU16(payload_off);
            channels = readU16(payload_off + 2);
            sample_rate = readU32(payload_off + 4);
            bits_per_sample = readU16(payload_off + 14);
            has_fmt = true;
        } else if (chunk_id == "data") {
            out_data_offset = payload_off;
            const int avail = wav.size() - payload_off;
            if (chunk_size == 0xFFFFFFFFu || static_cast<qint64>(chunk_size) > avail) {
                out_data_size = avail;
            } else {
                out_data_size = static_cast<int>(chunk_size);
            }
            has_data = out_data_size > 0;
            break;
        }
        const qint64 next_pos = static_cast<qint64>(payload_off) + chunk_size + (chunk_size & 1u);
        if (next_pos <= pos || next_pos > wav.size()) break;
        pos = static_cast<int>(next_pos);
    }

    if (!has_fmt || !has_data || channels == 0 || sample_rate == 0) return false;
    out_fmt.setChannelCount(channels);
    out_fmt.setSampleRate(static_cast<int>(sample_rate));
    if (audio_format == 1 && bits_per_sample == 16) {
        out_fmt.setSampleFormat(QAudioFormat::Int16);
    } else if (audio_format == 1 && bits_per_sample == 8) {
        out_fmt.setSampleFormat(QAudioFormat::UInt8);
    } else if (audio_format == 3 && bits_per_sample == 32) {
        out_fmt.setSampleFormat(QAudioFormat::Float);
    } else {
        return false;
    }
    return true;
}

void copyTextWithFeedback(const QString& text, QPushButton* btn, ThemeManager* theme) {
    if (auto* cb = QGuiApplication::clipboard()) {
        cb->setText(text);
    }
    if (!btn || !theme) return;
    btn->setIcon(makeActionIcon(ActionIcon::Check, theme->palette().accentFg));
    btn->setToolTip(QStringLiteral("Copied"));
    QTimer::singleShot(1500, btn, [btn, theme]() {
        btn->setIcon(makeActionIcon(ActionIcon::Copy, theme->palette().textMuted));
        btn->setToolTip(QStringLiteral("Copy"));
    });
}

QString actionButtonCss(const ThemePalette& pal) {
    return QStringLiteral(
        "QPushButton { background: transparent; border: none; border-radius: 6px; padding: 0px; }"
        "QPushButton:hover { background-color: %1; }"
    ).arg(pal.hoverBg.name());
}

class ShimmerStripButton final : public QPushButton {
public:
    explicit ShimmerStripButton(ThemeManager* theme, const QString& text, QWidget* parent = nullptr)
        : QPushButton(text, parent)
        , theme_(theme) {
        shimmer_timer_.setInterval(24);
        connect(&shimmer_timer_, &QTimer::timeout, this, [this]() {
            shimmer_phase_ += 0.025;
            if (shimmer_phase_ > 1.35) {
                shimmer_phase_ = -0.35;
            }
            update();
        });
    }

    void setShimmerActive(bool active) {
        if (shimmer_active_ == active) return;
        shimmer_active_ = active;
        if (active) {
            shimmer_phase_ = -0.35;
            if (isVisible()) {
                shimmer_timer_.start();
            }
        } else {
            shimmer_timer_.stop();
        }
        update();
    }

protected:
    void showEvent(QShowEvent* event) override {
        QPushButton::showEvent(event);
        if (shimmer_active_ && !shimmer_timer_.isActive()) {
            shimmer_timer_.start();
        }
    }

    void hideEvent(QHideEvent* event) override {
        QPushButton::hideEvent(event);
        if (shimmer_timer_.isActive()) {
            shimmer_timer_.stop();
        }
    }

    void paintEvent(QPaintEvent* event) override {
        if (!shimmer_active_ || text().isEmpty() || !theme_) {
            QPushButton::paintEvent(event);
            return;
        }
        QPainter p(this);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        p.setFont(font());

        const auto& pal = theme_->palette();
        const QColor base_col = pal.textMuted;
        const QColor peak_col = pal.textPrimary;

        const qreal w = std::max(1, width());
        QLinearGradient grad(0.0, 0.0, w, 0.0);
        const qreal c = std::clamp(shimmer_phase_, -0.35, 1.35);
        const qreal spread = 0.22;
        grad.setColorAt(0.0, base_col);
        if (c - spread > 0.0 && c - spread < 1.0) grad.setColorAt(c - spread, base_col);
        if (c >= 0.0 && c <= 1.0) grad.setColorAt(c, peak_col);
        if (c + spread > 0.0 && c + spread < 1.0) grad.setColorAt(c + spread, base_col);
        grad.setColorAt(1.0, base_col);

        p.setPen(QPen(QBrush(grad), 1.0));
        p.drawText(rect(), Qt::AlignLeft | Qt::AlignVCenter, text());
    }

private:
    ThemeManager* theme_ = nullptr;
    QTimer shimmer_timer_;
    bool shimmer_active_ = false;
    qreal shimmer_phase_ = -0.35;
};

void configureIconActionButton(QPushButton* btn, ActionIcon kind, const QString& tooltip, const ThemePalette& pal) {
    btn->setText(QString());
    btn->setToolTip(tooltip);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFlat(true);
    btn->setFixedSize(24, 22);
    btn->setIconSize(QSize(14, 14));
    btn->setIcon(makeActionIcon(kind, pal.textMuted));
    btn->setStyleSheet(actionButtonCss(pal));
}

class HoverActionRow final : public QWidget {
public:
    explicit HoverActionRow(QWidget* parent = nullptr)
        : QWidget(parent) {
        setAttribute(Qt::WA_Hover, true);
    }

    void setButtonsWidget(QWidget* buttons) {
        buttons_ = buttons;
        if (buttons_) {
            buttons_->setVisible(!editing_ && underMouse());
        }
    }

    void setEditing(bool editing) {
        editing_ = editing;
        if (buttons_) {
            buttons_->setVisible(!editing_ && underMouse());
        }
    }

protected:
    void enterEvent(QEnterEvent* event) override {
        QWidget::enterEvent(event);
        if (buttons_ && !editing_) {
            buttons_->show();
        }
    }

    void leaveEvent(QEvent* event) override {
        QWidget::leaveEvent(event);
        if (buttons_) {
            buttons_->hide();
        }
    }

private:
    QWidget* buttons_ = nullptr;
    bool editing_ = false;
};

class DotWidget final : public QWidget {
public:
    explicit DotWidget(const QColor& color, QWidget* parent = nullptr)
        : QWidget(parent)
        , color_(color) {
        setFixedSize(14, 18);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
    }

    void setColor(const QColor& color) {
        if (color_ != color) {
            color_ = color;
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent* /*event*/) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(color_);
        p.drawEllipse(QPointF(width() * 0.5, height() * 0.5), 3.4, 3.4);
    }

private:
    QColor color_;
};

class TimelineDrawer final : public QFrame {
public:
    explicit TimelineDrawer(ThemeManager* theme, QWidget* parent = nullptr)
        : QFrame(parent)
        , theme_(theme) {
        setObjectName(QStringLiteral("reactTimeline"));
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QFrame::paintEvent(event);
        const auto* lay = layout();
        if (!lay || lay->count() < 2) return;

        std::vector<QPoint> dot_centers;
        dot_centers.reserve(static_cast<size_t>(lay->count()));
        for (int i = 0; i < lay->count(); ++i) {
            QWidget* w = lay->itemAt(i)->widget();
            if (!w || !w->isVisible()) continue;
            // Each timeline row places its DotWidget at left-top (x=0..14, y=0..18)
            dot_centers.push_back(w->mapTo(this, QPoint(7, 9)));
        }
        if (dot_centers.size() < 2) return;

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, false);
        QPen pen(theme_->palette().border, 1.5, Qt::DotLine);
        pen.setCapStyle(Qt::FlatCap);
        p.setPen(pen);
        for (size_t i = 0; i + 1 < dot_centers.size(); ++i) {
            const QPoint& a = dot_centers[i];
            const QPoint& b = dot_centers[i + 1];
            const int y1 = a.y() + 6;
            const int y2 = b.y() - 6;
            if (y2 > y1) {
                p.drawLine(a.x(), y1, b.x(), y2);
            }
        }
    }

private:
    ThemeManager* theme_ = nullptr;
};

class SystemEventRow final : public QWidget {
public:
    SystemEventRow(ThemeManager* theme, const QString& text, const QString& timestamp, QWidget* parent = nullptr)
        : QWidget(parent)
        , theme_(theme)
        , full_text_(text.trimmed())
        , timestamp_(timestamp.trimmed()) {
        setAttribute(Qt::WA_StyledBackground, false);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(24, 2, 4, 2);
        outer->setSpacing(2);

        header_btn_ = new QPushButton(this);
        header_btn_->setFlat(true);
        header_btn_->setCursor(Qt::PointingHandCursor);
        header_btn_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

        auto* h = new QHBoxLayout(header_btn_);
        h->setContentsMargins(6, 3, 6, 3);
        h->setSpacing(8);

        badge_lbl_ = new QLabel(QStringLiteral("SYSTEM EVENT"), header_btn_);
        h->addWidget(badge_lbl_, 0, Qt::AlignVCenter);

        if (!timestamp_.isEmpty()) {
            time_lbl_ = new QLabel(timestamp_, header_btn_);
            h->addWidget(time_lbl_, 0, Qt::AlignVCenter);
        }

        const QString flat = full_text_.simplified();
        QString preview = flat;
        if (preview.size() > 110) {
            preview = preview.left(109) + QStringLiteral("…");
        }
        expandable_ = (full_text_.contains(QLatin1Char('\n')) || flat.size() > 110);

        preview_lbl_ = new QLabel(preview, header_btn_);
        preview_lbl_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        preview_lbl_->setMinimumWidth(0);
        h->addWidget(preview_lbl_, 1, Qt::AlignVCenter);

        chevron_lbl_ = new QLabel(QStringLiteral("▸"), header_btn_);
        chevron_lbl_->setVisible(expandable_);
        h->addWidget(chevron_lbl_, 0, Qt::AlignVCenter);

        header_btn_->setFixedHeight(24);
        outer->addWidget(header_btn_);

        body_lbl_ = new QLabel(full_text_, this);
        body_lbl_->setWordWrap(true);
        body_lbl_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        body_lbl_->setContentsMargins(8, 2, 8, 6);
        body_lbl_->hide();
        outer->addWidget(body_lbl_);

        if (expandable_) {
            connect(header_btn_, &QPushButton::clicked, this, [this]() {
                expanded_ = !expanded_;
                if (body_lbl_) body_lbl_->setVisible(expanded_);
                if (preview_lbl_) preview_lbl_->setVisible(!expanded_);
                if (chevron_lbl_) {
                    chevron_lbl_->setText(expanded_ ? QStringLiteral("▾") : QStringLiteral("▸"));
                }
                update();
            });
        } else {
            header_btn_->setCursor(Qt::ArrowCursor);
        }

        if (theme_) {
            connect(theme_, &ThemeManager::themeChanged, this, &SystemEventRow::applyTheme);
        }
        applyTheme();
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QWidget::paintEvent(event);
        if (!theme_) return;
        const auto& pal = theme_->palette();
        const bool is_dark = theme_->isDark();

        const QColor node_col = ThemeManager::lerpColor(pal.dreamColor, pal.accentFg, 0.25);
        const QColor line_col = ThemeManager::withAlpha(node_col, is_dark ? 0.36 : 0.32);

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const qreal gx = 11.0;
        const qreal cy = 14.0;

        // Top stub of dotted gutter
        QPen dot_pen(line_col, 1.4, Qt::DotLine, Qt::RoundCap);
        dot_pen.setDashPattern({0.1, 3.8});
        p.setPen(dot_pen);
        if (cy - 7.0 > 1.0) {
            p.drawLine(QPointF(gx, 1.0), QPointF(gx, cy - 7.0));
        }
        // Bottom dotted gutter extending down the full height of the event row
        const qreal bottom = height() - 1.0;
        if (bottom > cy + 7.0) {
            p.drawLine(QPointF(gx, cy + 7.0), QPointF(gx, bottom));
        }

        // Subtle outer halo ring + crisp inner dot
        p.setPen(QPen(ThemeManager::withAlpha(node_col, is_dark ? 0.40 : 0.35), 1.1));
        p.setBrush(ThemeManager::withAlpha(node_col, is_dark ? 0.14 : 0.10));
        p.drawEllipse(QPointF(gx, cy), 4.6, 4.6);

        p.setPen(Qt::NoPen);
        p.setBrush(node_col);
        p.drawEllipse(QPointF(gx, cy), 2.1, 2.1);
    }

private:
    void applyTheme() {
        if (!theme_) return;
        const auto& pal = theme_->palette();
        const bool is_dark = theme_->isDark();
        const QColor tint = ThemeManager::lerpColor(pal.dreamColor, pal.accentFg, 0.25);
        const QColor hover_bg = ThemeManager::withAlpha(tint, is_dark ? 0.08 : 0.06);

        if (header_btn_) {
            header_btn_->setStyleSheet(QStringLiteral(
                "QPushButton { background: transparent; border: none; border-radius: 6px; text-align: left; }"
                "QPushButton:hover { background: %1; }"
            ).arg(expandable_ ? hover_bg.name(QColor::HexArgb) : QStringLiteral("transparent")));
        }
        if (badge_lbl_) {
            badge_lbl_->setStyleSheet(QStringLiteral(
                "QLabel { background: %1; color: %2; border: 1px solid %3; border-radius: 4px; "
                "padding: 1px 5px; font-family: monospace; font-size: 9.5px; font-weight: 600; "
                "letter-spacing: 0.4px; }"
            ).arg(ThemeManager::withAlpha(tint, is_dark ? 0.14 : 0.10).name(QColor::HexArgb),
                  tint.name(),
                  ThemeManager::withAlpha(tint, is_dark ? 0.30 : 0.26).name(QColor::HexArgb)));
        }
        if (time_lbl_) {
            time_lbl_->setStyleSheet(QStringLiteral(
                "QLabel { background: transparent; color: %1; font-family: monospace; font-size: 10px; }"
            ).arg(pal.textMuted.name()));
        }
        if (preview_lbl_) {
            preview_lbl_->setStyleSheet(QStringLiteral(
                "QLabel { background: transparent; color: %1; font-size: 12px; }"
            ).arg(pal.textSecondary.name()));
        }
        if (chevron_lbl_) {
            chevron_lbl_->setStyleSheet(QStringLiteral(
                "QLabel { background: transparent; color: %1; font-size: 11px; }"
            ).arg(pal.textMuted.name()));
        }
        if (body_lbl_) {
            body_lbl_->setStyleSheet(QStringLiteral(
                "QLabel { background: %1; color: %2; border-radius: 6px; font-family: monospace; "
                "font-size: 11.5px; }"
            ).arg(ThemeManager::withAlpha(tint, is_dark ? 0.06 : 0.045).name(QColor::HexArgb),
                  pal.textSecondary.name()));
        }
        update();
    }

    ThemeManager* theme_ = nullptr;
    QString full_text_;
    QString timestamp_;
    bool expandable_ = false;
    bool expanded_ = false;
    QPushButton* header_btn_ = nullptr;
    QLabel* badge_lbl_ = nullptr;
    QLabel* time_lbl_ = nullptr;
    QLabel* preview_lbl_ = nullptr;
    QLabel* chevron_lbl_ = nullptr;
    QLabel* body_lbl_ = nullptr;
};

class ExternalLinkWebPage final : public QWebEnginePage {
public:
    explicit ExternalLinkWebPage(QObject* parent = nullptr)
        : QWebEnginePage(parent) {}

protected:
    bool acceptNavigationRequest(const QUrl& url, NavigationType type, bool /*isMainFrame*/) override {
        if (type == QWebEnginePage::NavigationTypeLinkClicked) {
            QDesktopServices::openUrl(url);
            return false;
        }
        return true;
    }
};

} // namespace

AutoHeightProseBrowser::AutoHeightProseBrowser(QWidget* parent)
    : QWebEngineView(parent) {
    static bool profile_configured = false;
    if (!profile_configured) {
        profile_configured = true;
        if (auto* prof = QWebEngineProfile::defaultProfile()) {
            prof->setHttpCacheType(QWebEngineProfile::MemoryHttpCache);
            prof->setHttpCacheMaximumSize(8 * 1024 * 1024);
            prof->setPersistentCookiesPolicy(QWebEngineProfile::NoPersistentCookies);
        }
    }

    auto* pg = new ExternalLinkWebPage(this);
    setPage(pg);
    pg->setBackgroundColor(Qt::transparent);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setStyleSheet(QStringLiteral("QWebEngineView { background: transparent; border: none; }"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFixedHeight(26);

    pg->settings()->setAttribute(QWebEngineSettings::ShowScrollBars, false);
    pg->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, true);
    installEventFilter(this);

    resize_sync_timer_.setSingleShot(true);
    resize_sync_timer_.setInterval(45);
    connect(&resize_sync_timer_, &QTimer::timeout, this, &AutoHeightProseBrowser::syncHeight);

    QPointer<AutoHeightProseBrowser> self(this);
    connect(pg, &QWebEnginePage::loadFinished, this, [self](bool ok) {
        if (!self || !ok) return;
        self->page_ready_ = true;
        if (self->suspended_ && self->page()) {
            self->page()->setLifecycleState(QWebEnginePage::LifecycleState::Frozen);
            return;
        }
        if (self->has_pending_) {
            self->applyPendingContent();
        }
    });
}

void AutoHeightProseBrowser::setThemePalette(const ThemePalette& pal) {
    pending_pal_ = pal;
    if (!shell_loaded_) return;
    if (page_ready_ && page()) {
        const QString css = MarkdownRenderer::buildThemeCss(pal);
        const QString js_arg = QString::fromUtf8(QJsonDocument(QJsonArray{css}).toJson(QJsonDocument::Compact));
        page()->runJavaScript(QStringLiteral("window.setCielThemeCss(%1[0]); if(window.setCielOrbTheme) window.setCielOrbTheme('%2', %3);")
            .arg(js_arg, pal.accent.name(), pal.mode == ThemeMode::Dark ? QStringLiteral("true") : QStringLiteral("false")));
    }
}

void AutoHeightProseBrowser::pulseStreamingOrb(double tpsHint) {
    if (!page_ready_ || suspended_ || !page()) return;
    if (orb_pulse_timer_.isValid() && orb_pulse_timer_.elapsed() < 55) return;
    orb_pulse_timer_.restart();
    if (tpsHint > 0.1) {
        page()->runJavaScript(QStringLiteral("if(window.cielOrbPulse)window.cielOrbPulse(%1);")
            .arg(QString::number(tpsHint, 'f', 2)));
    } else {
        page()->runJavaScript(QStringLiteral("if(window.cielOrbPulse)window.cielOrbPulse();"));
    }
}

void AutoHeightProseBrowser::setMarkdownContent(const QString& markdown, const ThemePalette& pal, bool streaming) {
    if (shell_loaded_ && !suspended_ && !has_pending_ &&
        markdown == pending_markdown_ && streaming == pending_streaming_) {
        return;
    }
    pending_markdown_ = markdown;
    pending_pal_ = pal;
    pending_streaming_ = streaming;
    has_pending_ = true;

    if (!shell_loaded_) {
        shell_loaded_ = true;
        setHtml(MarkdownRenderer::buildDocumentShell(pal), MarkdownRenderer::katexBaseUrl());
        return;
    }
    if (page_ready_) {
        applyPendingContent();
    }
}

void AutoHeightProseBrowser::setSuspended(bool suspended) {
    if (suspended_ == suspended) return;
    suspended_ = suspended;
    if (suspended) {
        resize_sync_timer_.stop();
        if (page_ready_ && page()) {
            page()->setLifecycleState(QWebEnginePage::LifecycleState::Frozen);
        }
    } else {
        if (page_ready_ && page()) {
            page()->setLifecycleState(QWebEnginePage::LifecycleState::Active);
            if (has_pending_) {
                applyPendingContent();
            } else if (needsHeightSync()) {
                resize_sync_timer_.start();
            }
        }
    }
}

void AutoHeightProseBrowser::applyPendingContent() {
    if (!has_pending_ || !page_ready_ || suspended_ || !page()) return;
    if (render_in_flight_) {
        render_queued_after_flight_ = true;
        return;
    }
    render_in_flight_ = true;
    render_queued_after_flight_ = false;
    has_pending_ = false;
    const QString frag = MarkdownRenderer::toHtmlFragment(pending_markdown_, pending_streaming_);
    const QString js_arg = QString::fromUtf8(QJsonDocument(QJsonArray{frag}).toJson(QJsonDocument::Compact));
    QPointer<AutoHeightProseBrowser> self(this);
    page()->runJavaScript(
        QStringLiteral("(function(){ var r = window.renderCielContent(%1[0]); if (!r) return null; r.vw = document.documentElement.clientWidth; return r; })();").arg(js_arg),
        [self](const QVariant& res) {
            if (!self) return;
            self->render_in_flight_ = false;
            const QVariantMap m = res.toMap();
            const int vw = m.value(QStringLiteral("vw"), 0).toInt();
            const int w = self->width();
            if (w <= 32 || vw <= 32 || std::abs(vw - w) > 48) {
                if (self->sync_retry_count_ < 6) {
                    ++self->sync_retry_count_;
                    self->resize_sync_timer_.start();
                }
            } else {
                self->sync_retry_count_ = 0;
                self->last_synced_width_ = w;
                const int h = m.value(QStringLiteral("h"), 26).toInt();
                const int target = std::max(26, h + 4);
                if (self->height() != target) {
                    self->setFixedHeight(target);
                    self->updateGeometry();
                }
            }
            const double cx = m.value(QStringLiteral("cx"), -1.0).toDouble();
            const double cy = m.value(QStringLiteral("cy"), -1.0).toDouble();
            if (cx >= 0.0 && cy >= 0.0) {
                self->last_cursor_pos_ = QPointF(cx, cy);
                self->has_cursor_pos_ = true;
            } else {
                self->has_cursor_pos_ = false;
            }
            emit self->contentLayoutUpdated();
            if (self->render_queued_after_flight_ && self->has_pending_ && !self->suspended_) {
                self->applyPendingContent();
            }
        }
    );
}

void AutoHeightProseBrowser::syncHeight() {
    if (!page_ready_ || suspended_ || !isVisible() || width() <= 32 || !page()) return;
    QPointer<AutoHeightProseBrowser> self(this);
    page()->runJavaScript(
        QStringLiteral("(function(){ var el = document.getElementById('content'); return { h: el ? Math.ceil(el.getBoundingClientRect().height) : 26, vw: document.documentElement.clientWidth }; })();"),
        [self](const QVariant& res) {
            if (!self || self->suspended_ || !self->isVisible()) return;
            const QVariantMap m = res.toMap();
            const int vw = m.value(QStringLiteral("vw"), 0).toInt();
            const int w = self->width();
            if (w <= 32 || vw <= 32 || std::abs(vw - w) > 48) {
                if (self->sync_retry_count_ < 6) {
                    ++self->sync_retry_count_;
                    self->resize_sync_timer_.start();
                }
                return;
            }
            self->sync_retry_count_ = 0;
            self->last_synced_width_ = w;
            const int target = std::max(26, m.value(QStringLiteral("h"), 26).toInt() + 4);
            if (self->height() != target) {
                self->setFixedHeight(target);
                self->updateGeometry();
                emit self->contentLayoutUpdated();
            }
        }
    );
}

void AutoHeightProseBrowser::showEvent(QShowEvent* event) {
    QWebEngineView::showEvent(event);
    if (page_ready_ && !suspended_ && needsHeightSync()) {
        resize_sync_timer_.start();
    }
}

void AutoHeightProseBrowser::resizeEvent(QResizeEvent* event) {
    QWebEngineView::resizeEvent(event);
    if (page_ready_ && !suspended_ && event && event->size().width() > 32 &&
        event->size().width() != last_synced_width_) {
        sync_retry_count_ = 0;
        resize_sync_timer_.start();
    }
}

void AutoHeightProseBrowser::wheelEvent(QWheelEvent* event) {
    event->ignore();
}

bool AutoHeightProseBrowser::eventFilter(QObject* watched, QEvent* event) {
    if (!event) return QWebEngineView::eventFilter(watched, event);
    if (event->type() == QEvent::Wheel && parentWidget() && !forwarding_wheel_) {
        forwarding_wheel_ = true;
        QCoreApplication::sendEvent(parentWidget(), event);
        forwarding_wheel_ = false;
        return true;
    }
    if (event->type() == QEvent::ChildAdded) {
        auto* ce = static_cast<QChildEvent*>(event);
        if (ce->child() && ce->child()->isWidgetType()) {
            ce->child()->installEventFilter(this);
        }
    }
    return QWebEngineView::eventFilter(watched, event);
}

// ============================================================================
// ToolCallCard (Slick collapsible tool call boundary)
// ============================================================================
ToolCallCard::ToolCallCard(ThemeManager* theme, const QString& description, const QString& command, const QString& timestamp, QWidget* parent)
    : QFrame(parent)
    , theme_(theme) {
    setObjectName(QStringLiteral("toolCallCard"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    base_title_ = !description.trimmed().isEmpty()
        ? description.trimmed()
        : command.simplified().left(56);
    if (base_title_.isEmpty()) {
        base_title_ = QStringLiteral("Running tool");
    }

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    header_btn_ = new QPushButton(this);
    header_btn_->setCursor(Qt::PointingHandCursor);
    header_btn_->setMinimumHeight(24);
    auto* hdr = new QHBoxLayout(header_btn_);
    hdr->setContentsMargins(0, 2, 4, 2);
    hdr->setSpacing(10);

    auto* dot = new DotWidget(theme_->palette().toolColor, header_btn_);
    dot_widget_ = dot;
    icon_label_ = new QLabel(header_btn_);
    icon_label_->hide();

    title_label_ = new QLabel(base_title_, header_btn_);
    title_label_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    diff_summary_label_ = new QLabel(header_btn_);
    diff_summary_label_->setTextFormat(Qt::RichText);
    diff_summary_label_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    diff_summary_label_->hide();

    time_label_ = new QLabel(timestamp, header_btn_);
    time_label_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

    chevron_label_ = new QLabel(QStringLiteral("›"), header_btn_);
    chevron_label_->setFixedWidth(14);
    chevron_label_->setAlignment(Qt::AlignCenter);

    hdr->addWidget(dot, 0, Qt::AlignTop);
    hdr->addWidget(title_label_, 1);
    hdr->addWidget(diff_summary_label_);
    hdr->addWidget(time_label_);
    hdr->addWidget(chevron_label_);
    root->addWidget(header_btn_);

    body_widget_ = new QWidget(this);
    body_widget_->hide();
    body_layout_ = new QVBoxLayout(body_widget_);
    body_layout_->setContentsMargins(24, 4, 4, 6);
    body_layout_->setSpacing(6);

    detail_edit_ = new QPlainTextEdit(body_widget_);
    detail_edit_->setReadOnly(true);
    detail_edit_->setFrameShape(QFrame::NoFrame);
    detail_edit_->setFixedHeight(34);
    detail_edit_->installEventFilter(this);
    command_text_ = command.trimmed();
    refreshDetailText();
    body_layout_->addWidget(detail_edit_);

    diff_layout_ = new QVBoxLayout();
    diff_layout_->setContentsMargins(0, 0, 0, 0);
    diff_layout_->setSpacing(6);
    body_layout_->addLayout(diff_layout_);
    root->addWidget(body_widget_);

    connect(header_btn_, &QPushButton::clicked, this, &ToolCallCard::toggleExpanded);
    connect(theme_, &ThemeManager::themeChanged, this, &ToolCallCard::applyTheme);
    applyTheme();
}

void ToolCallCard::refreshDetailText() {
    QString combined;
    if (!command_text_.isEmpty()) {
        combined = QStringLiteral(">>> ") + command_text_;
    }
    if (!output_text_.isEmpty()) {
        if (!combined.isEmpty()) combined += QLatin1Char('\n');
        combined += output_text_;
    }
    // setPlainText() replaces the whole document and would snap the view back to the
    // top on every streamed chunk. Preserve position: follow the bottom when the user
    // was already there, otherwise keep their scroll offset (content above is stable).
    QScrollBar* sb = detail_edit_->verticalScrollBar();
    const int prev_value = sb->value();
    const bool follow_bottom = sb->value() >= sb->maximum() - 2;
    detail_edit_->setPlainText(combined);
    syncDetailHeight();
    if (follow_bottom) {
        sb->setValue(sb->maximum());
    } else if (prev_value > 0) {
        sb->setValue(std::min(prev_value, sb->maximum()));
    }
}

void ToolCallCard::syncDetailHeight() {
    if (!detail_edit_ || !detail_edit_->document() || detail_edit_->width() <= 32) {
        return;
    }
    // QPlainTextDocumentLayout::documentSize().height() is in visual lines, not pixels.
    const qreal visual_lines = std::max<qreal>(1.0, detail_edit_->document()->documentLayout()->documentSize().height());
    const int line_h = std::max(16, detail_edit_->fontMetrics().lineSpacing());
    const int content_h = static_cast<int>(std::ceil(visual_lines * line_h)) + 18;
    const int h = std::clamp(content_h, 40, 320);
    if (detail_edit_->height() != h) {
        detail_edit_->setFixedHeight(h);
    }
}

void ToolCallCard::showEvent(QShowEvent* event) {
    QFrame::showEvent(event);
    if (expanded_ && body_widget_ && body_widget_->isVisible()) {
        QTimer::singleShot(0, this, [this]() { syncDetailHeight(); });
    }
}

void ToolCallCard::resizeEvent(QResizeEvent* event) {
    QFrame::resizeEvent(event);
}

bool ToolCallCard::eventFilter(QObject* watched, QEvent* event) {
    if (watched == detail_edit_ && event && event->type() == QEvent::Resize) {
        if (expanded_ && body_widget_ && body_widget_->isVisible()) {
            syncDetailHeight();
        }
    }
    return QFrame::eventFilter(watched, event);
}

void ToolCallCard::updateMeta(const QString& description, const QString& command) {
    const QString clean_desc = description.trimmed();
    const QString clean_cmd = command.trimmed();
    if (!clean_desc.isEmpty()) {
        base_title_ = clean_desc;
    } else if (!clean_cmd.isEmpty()) {
        base_title_ = clean_cmd.simplified().left(56);
    }
    title_label_->setText(base_title_);

    if (!clean_cmd.isEmpty() && clean_cmd != command_text_) {
        command_text_ = clean_cmd;
        refreshDetailText();
    }
}

void ToolCallCard::appendOutput(const QString& chunk) {
    if (chunk.isEmpty()) return;
    output_text_ += chunk;
    if (expanded_) {
        detail_dirty_ = false;
        refreshDetailText();
    } else {
        detail_dirty_ = true;
    }
}

void ToolCallCard::setDiffs(const QVector<ToolDiffItem>& diffs) {
    diffs_ = diffs;
    updateDiffSummary();
    if (expanded_) {
        diffs_dirty_ = false;
        rebuildDiffWidgets();
    } else {
        // Defer building the (potentially large) diff widgets until the user
        // expands the card; the header badge above is already updated.
        diffs_dirty_ = true;
    }
}

void ToolCallCard::updateDiffSummary() {
    if (diffs_.isEmpty()) {
        diff_summary_label_->hide();
        return;
    }

    const auto& pal = theme_->palette();
    const bool dark = (pal.mode == ThemeMode::Dark);
    const QString add_fg = dark ? QStringLiteral("#4ade80") : QStringLiteral("#15803d");
    const QString del_fg = dark ? QStringLiteral("#f87171") : QStringLiteral("#b91c1c");

    int total_add = 0;
    int total_del = 0;
    for (const auto& d : diffs_) {
        total_add += d.addedLines;
        total_del += d.removedLines;
    }

    const QString file_tag = (diffs_.size() == 1)
        ? QFileInfo(diffs_.front().path).fileName().toHtmlEscaped()
        : QStringLiteral("%1 files").arg(diffs_.size());
    diff_summary_label_->setText(QStringLiteral(
        "%1 <span style='color:%2;'>+%3</span> <span style='color:%4;'>-%5</span>")
        .arg(file_tag, add_fg)
        .arg(total_add)
        .arg(del_fg)
        .arg(total_del));
    diff_summary_label_->show();
}

void ToolCallCard::rebuildDiffWidgets() {
    while (diff_layout_->count() > 0) {
        QLayoutItem* item = diff_layout_->takeAt(0);
        if (item->widget()) {
            item->widget()->deleteLater();
        }
        delete item;
    }

    if (diffs_.isEmpty()) {
        return;
    }

    const auto& pal = theme_->palette();
    const bool dark = (pal.mode == ThemeMode::Dark);
    const QString add_fg = dark ? QStringLiteral("#4ade80") : QStringLiteral("#15803d");
    const QString del_fg = dark ? QStringLiteral("#f87171") : QStringLiteral("#b91c1c");
    const QColor add_bg = dark ? QColor(34, 197, 94, 34) : QColor(34, 197, 94, 28);
    const QColor del_bg = dark ? QColor(239, 68, 68, 34) : QColor(239, 68, 68, 28);
    const QColor hunk_bg = dark ? QColor(99, 102, 241, 30) : QColor(99, 102, 241, 20);
    const QColor hunk_fg = dark ? QColor(165, 180, 252) : QColor(79, 70, 229);

    for (const auto& d : diffs_) {
        auto* card = new QFrame(body_widget_);
        card->setStyleSheet(QStringLiteral(
            "QFrame { background-color: %1; border: 1px solid %2; border-radius: 8px; }"
        ).arg(pal.windowBg.name(), pal.borderSubtle.name()));
        auto* cl = new QVBoxLayout(card);
        cl->setContentsMargins(0, 0, 0, 0);
        cl->setSpacing(0);

        auto* hdr = new QWidget(card);
        hdr->setStyleSheet(QStringLiteral(
            "background-color: %1; border-bottom: 1px solid %2; border-top-left-radius: 8px; border-top-right-radius: 8px;"
        ).arg(pal.surfaceBg.name(), pal.borderSubtle.name()));
        auto* hl = new QHBoxLayout(hdr);
        hl->setContentsMargins(8, 4, 8, 4);
        hl->setSpacing(6);

        const QString status_txt = d.isNew ? QStringLiteral("NEW")
            : (d.isDeleted ? QStringLiteral("DEL") : QStringLiteral("MOD"));
        const QString status_col = d.isNew ? add_fg : (d.isDeleted ? del_fg : pal.accent.name());
        auto* badge = new QLabel(status_txt, hdr);
        badge->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-family: monospace; font-size: 10px; font-weight: 700; color: %1;"
        ).arg(status_col));

        auto* path_lbl = new QLabel(d.path, hdr);
        path_lbl->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-family: \"JetBrains Mono\", \"Fira Code\", monospace; "
            "font-size: 11px; font-weight: 600; color: %1;"
        ).arg(pal.textPrimary.name()));

        auto* counts_lbl = new QLabel(
            QStringLiteral("<span style='color:%1;'>+%2</span> <span style='color:%3;'>-%4</span>")
                .arg(add_fg).arg(d.addedLines).arg(del_fg).arg(d.removedLines),
            hdr);
        counts_lbl->setTextFormat(Qt::RichText);
        counts_lbl->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-family: monospace; font-size: 11px; font-weight: 600;"));

        hl->addWidget(badge);
        hl->addWidget(path_lbl, 1);
        hl->addWidget(counts_lbl);
        cl->addWidget(hdr);

        auto* diff_view = new QPlainTextEdit(card);
        diff_view->setReadOnly(true);
        diff_view->setFrameShape(QFrame::NoFrame);
        diff_view->setLineWrapMode(QPlainTextEdit::NoWrap);
        diff_view->setStyleSheet(QStringLiteral(
            "QPlainTextEdit { background: transparent; border: none; padding: 4px 6px; "
            "font-family: \"JetBrains Mono\", \"Fira Code\", monospace; font-size: 11px; color: %1; }"
        ).arg(pal.textSecondary.name()));

        if (d.isBinary) {
            diff_view->setPlainText(QStringLiteral("(binary file modified)"));
        } else if (d.diff.trimmed().isEmpty()) {
            diff_view->setPlainText(QStringLiteral("(no textual diff)"));
        } else {
            // Cap rendered lines so one huge diff cannot churn the GUI thread;
            // the header badge and per-file counts always reflect the full diff.
            QStringList lines = d.diff.split(QLatin1Char('\n'));
            bool truncated = false;
            if (lines.size() > static_cast<qsizetype>(kMaxDiffLines)) {
                truncated = true;
                lines.erase(lines.begin() + kMaxDiffLines, lines.end());
                lines << QStringLiteral("[... diff truncated: showing first %1 lines ...]").arg(kMaxDiffLines);
            }
            QTextCursor cur(diff_view->document());
            cur.beginEditBlock();
            for (int i = 0; i < lines.size(); ++i) {
                const QString& ln = lines[i];
                if (i > 0) cur.insertBlock();
                QTextBlockFormat bf;
                QTextCharFormat cf;
                if (ln.startsWith(QLatin1String("@@"))) {
                    bf.setBackground(hunk_bg);
                    cf.setForeground(hunk_fg);
                    cf.setFontWeight(QFont::DemiBold);
                } else if (ln.startsWith(QLatin1Char('+')) && !ln.startsWith(QLatin1String("+++"))) {
                    bf.setBackground(add_bg);
                    cf.setForeground(QColor(add_fg));
                } else if (ln.startsWith(QLatin1Char('-')) && !ln.startsWith(QLatin1String("---"))) {
                    bf.setBackground(del_bg);
                    cf.setForeground(QColor(del_fg));
                } else if (ln.startsWith(QLatin1String("+++")) || ln.startsWith(QLatin1String("---"))
                           || (truncated && ln.startsWith(QLatin1String("[...")))) {
                    cf.setForeground(pal.textMuted);
                } else {
                    cf.setForeground(pal.textSecondary);
                }
                cur.setBlockFormat(bf);
                cur.setCharFormat(cf);
                cur.insertText(ln);
            }
            cur.endEditBlock();
        }

        const int line_cnt = std::max(1, diff_view->document()->blockCount());
        const int line_h = std::max(15, diff_view->fontMetrics().lineSpacing());
        diff_view->setFixedHeight(std::clamp(line_cnt * line_h + 14, 34, 240));
        cl->addWidget(diff_view);

        diff_layout_->addWidget(card);
    }
}

void ToolCallCard::setFinished(bool ok) {
    finished_ = true;
    ok_ = ok;
    title_label_->setText(base_title_);
    applyTheme();
}

void ToolCallCard::toggleExpanded() {
    expanded_ = !expanded_;
    if (expanded_) {
        if (detail_dirty_) {
            detail_dirty_ = false;
            refreshDetailText();
        }
        if (diffs_dirty_) {
            diffs_dirty_ = false;
            rebuildDiffWidgets();
        }
    }
    body_widget_->setVisible(expanded_);
    if (expanded_) {
        syncDetailHeight();
        QTimer::singleShot(0, this, &ToolCallCard::syncDetailHeight);
    }
    chevron_label_->setText(expanded_ ? QStringLiteral("⌄") : QStringLiteral("›"));
}

void ToolCallCard::applyTheme() {
    const auto& pal = theme_->palette();
    setStyleSheet(QStringLiteral("#toolCallCard { background: transparent; border: none; }"));

    // Diff card colors are baked into per-widget stylesheets; re-render any
    // visible diff widgets (or mark them dirty if collapsed) on theme change.
    if (!diffs_.isEmpty() && expanded_) {
        diffs_dirty_ = false;
        rebuildDiffWidgets();
    } else if (!diffs_.isEmpty()) {
        diffs_dirty_ = true;
    }

    header_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background-color: %1;
            border: none;
            border-radius: 8px;
            text-align: left;
            padding: 2px 6px;
        }
        QPushButton:hover {
            background-color: %2;
        }
    )").arg(pal.hoverBg.name(), pal.borderSubtle.name()));

    const QColor dot_col = !finished_
        ? pal.reasoningColor
        : (ok_ ? pal.toolColor : pal.dangerColor);
    if (dot_widget_) {
        static_cast<DotWidget*>(dot_widget_)->setColor(dot_col);
    }

    QFont title_font = title_label_->font();
    title_font.setStrikeOut(finished_ && !ok_);
    title_label_->setFont(title_font);
    title_label_->setStyleSheet(QStringLiteral("background: transparent; font-size: 12.5px; font-weight: 400; color: %1;")
        .arg((finished_ && !ok_) ? pal.textMuted.name() : pal.textSecondary.name()));
    diff_summary_label_->setStyleSheet(QStringLiteral(
        "background-color: %1; border: 1px solid %2; border-radius: 5px; padding: 1px 6px; "
        "font-family: \"JetBrains Mono\", \"Fira Code\", monospace; font-size: 10.5px; font-weight: 600; color: %3;"
    ).arg(pal.surfaceBg.name(), pal.borderSubtle.name(), pal.textSecondary.name()));
    time_label_->setStyleSheet(QStringLiteral("background: transparent; font-family: monospace; font-size: 10.5px; color: %1;").arg(pal.textMuted.name()));
    chevron_label_->setStyleSheet(QStringLiteral("background: transparent; font-size: 12px; color: %1;").arg(pal.textMuted.name()));

    detail_edit_->setStyleSheet(QStringLiteral(R"(
        QPlainTextEdit {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 8px;
            padding: 8px 10px;
            font-family: "JetBrains Mono", "Fira Code", monospace;
            font-size: 11.5px;
        }
    )").arg(pal.windowBg.name(), pal.textSecondary.name(), pal.border.name()));
}

// ============================================================================
// OutsideWorkspaceConfirmCard
// ============================================================================
OutsideWorkspaceConfirmCard::OutsideWorkspaceConfirmCard(
    ThemeManager* theme,
    quint64 request_id,
    const QString& action,
    const QString& path,
    const QString& workspace,
    QWidget* parent)
    : QFrame(parent)
    , theme_(theme)
    , request_id_(request_id)
    , action_(action.trimmed().isEmpty() ? QStringLiteral("modify") : action.trimmed())
    , path_(path)
    , workspace_(workspace) {
    setObjectName(QStringLiteral("outsideWorkspaceConfirmCard"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 8, 10, 8);
    root->setSpacing(6);

    header_btn_ = new QPushButton(this);
    header_btn_->setCursor(Qt::ArrowCursor);
    header_btn_->setMinimumHeight(24);
    auto* hdr = new QHBoxLayout(header_btn_);
    hdr->setContentsMargins(2, 2, 2, 2);
    hdr->setSpacing(8);

    auto* dot = new DotWidget(theme_->palette().reasoningColor, header_btn_);
    dot_widget_ = dot;

    title_label_ = new QLabel(header_btn_);
    title_label_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    title_label_->setToolTip(path_);

    status_badge_ = new QLabel(header_btn_);
    status_badge_->setAlignment(Qt::AlignCenter);

    chevron_label_ = new QLabel(QStringLiteral("›"), header_btn_);
    chevron_label_->setFixedWidth(14);
    chevron_label_->setAlignment(Qt::AlignCenter);
    chevron_label_->hide();

    hdr->addWidget(dot, 0, Qt::AlignVCenter);
    hdr->addWidget(title_label_, 1);
    hdr->addWidget(status_badge_);
    hdr->addWidget(chevron_label_);
    root->addWidget(header_btn_);

    body_widget_ = new QWidget(this);
    auto* body_lay = new QVBoxLayout(body_widget_);
    body_lay->setContentsMargins(22, 2, 2, 2);
    body_lay->setSpacing(8);

    auto* details_box = new QFrame(body_widget_);
    details_box->setObjectName(QStringLiteral("confirmDetailsBox"));
    auto* grid = new QGridLayout(details_box);
    grid->setContentsMargins(8, 6, 8, 6);
    grid->setHorizontalSpacing(10);
    grid->setVerticalSpacing(4);
    grid->setColumnStretch(1, 1);

    auto addRow = [&](int row, const QString& key, QLabel*& val_lbl) {
        auto* k = new QLabel(key, details_box);
        k->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        field_key_labels_.push_back(k);

        val_lbl = new QLabel(details_box);
        val_lbl->setWordWrap(true);
        val_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        grid->addWidget(k, row, 0);
        grid->addWidget(val_lbl, row, 1);
    };

    addRow(0, QStringLiteral("ACTION"), action_val_label_);
    addRow(1, QStringLiteral("TARGET"), path_val_label_);
    addRow(2, QStringLiteral("WORKSPACE"), workspace_val_label_);
    action_val_label_->setText(action_);
    path_val_label_->setText(path_.isEmpty() ? QStringLiteral("(unknown)") : path_);
    workspace_val_label_->setText(workspace_.isEmpty() ? QStringLiteral("(none)") : workspace_);
    body_lay->addWidget(details_box);

    actions_row_ = new QWidget(body_widget_);
    auto* act_h = new QHBoxLayout(actions_row_);
    act_h->setContentsMargins(0, 2, 0, 0);
    act_h->setSpacing(8);
    act_h->addStretch(1);

    deny_btn_ = new QPushButton(QStringLiteral("Deny"), actions_row_);
    deny_btn_->setCursor(Qt::PointingHandCursor);
    deny_btn_->setToolTip(QStringLiteral("Block this outside-workspace action"));

    allow_btn_ = new QPushButton(QStringLiteral("Allow once"), actions_row_);
    allow_btn_->setCursor(Qt::PointingHandCursor);
    allow_btn_->setToolTip(QStringLiteral("Allow for this tool call only"));

    allow_thread_btn_ = new QPushButton(QStringLiteral("Allow in thread"), actions_row_);
    allow_thread_btn_->setCursor(Qt::PointingHandCursor);
    allow_thread_btn_->setToolTip(QStringLiteral("Allow this path for all tool calls in the current thread"));

    act_h->addWidget(allow_thread_btn_);
    act_h->addWidget(deny_btn_);
    act_h->addWidget(allow_btn_);
    body_lay->addWidget(actions_row_);

    root->addWidget(body_widget_);

    connect(header_btn_, &QPushButton::clicked, this, &OutsideWorkspaceConfirmCard::toggleExpanded);
    connect(deny_btn_, &QPushButton::clicked, this, [this]() { resolve(State::Denied); });
    connect(allow_btn_, &QPushButton::clicked, this, [this]() { resolve(State::AllowedCall); });
    connect(allow_thread_btn_, &QPushButton::clicked, this, [this]() { resolve(State::AllowedThread); });
    connect(theme_, &ThemeManager::themeChanged, this, &OutsideWorkspaceConfirmCard::applyTheme);

    applyTheme();
}

OutsideWorkspaceConfirmCard::~OutsideWorkspaceConfirmCard() {
    if (state_ == State::Pending) {
        state_ = State::Denied;
        emit decisionMade(request_id_, false, false);
    }
}

void OutsideWorkspaceConfirmCard::resolve(State state, bool emit_signal) {
    if (state_ != State::Pending || state == State::Pending) {
        return;
    }
    state_ = state;
    deny_btn_->setEnabled(false);
    allow_btn_->setEnabled(false);
    allow_thread_btn_->setEnabled(false);
    actions_row_->hide();

    expanded_ = false;
    body_widget_->hide();
    chevron_label_->setText(QStringLiteral("›"));
    chevron_label_->show();
    header_btn_->setCursor(Qt::PointingHandCursor);

    applyTheme();
    collapseIntoCoT();

    if (emit_signal) {
        const bool approved = (state_ == State::AllowedCall || state_ == State::AllowedThread);
        const bool allow_in_thread = (state_ == State::AllowedThread);
        emit decisionMade(request_id_, approved, allow_in_thread);
    }
}

void OutsideWorkspaceConfirmCard::toggleExpanded() {
    if (state_ == State::Pending) {
        return;
    }
    expanded_ = !expanded_;
    body_widget_->setVisible(expanded_);
    chevron_label_->setText(expanded_ ? QStringLiteral("⌄") : QStringLiteral("›"));
}

void OutsideWorkspaceConfirmCard::collapseIntoCoT() {
    if (!cot_drawer_ || !cot_timeline_) {
        return;
    }
    QWidget* pw = parentWidget();
    if (pw == cot_drawer_) {
        return;
    }
    if (pw && pw->layout()) {
        pw->layout()->removeWidget(this);
    }
    setParent(cot_drawer_);
    cot_timeline_->addWidget(this);
    // Tighten margins so the header dot lands on the drawer's rail column (x=7)
    if (auto* root_lay = qobject_cast<QVBoxLayout*>(layout())) {
        root_lay->setContentsMargins(2, 4, 8, 4);
    }
    if (header_btn_ && header_btn_->layout()) {
        header_btn_->layout()->setContentsMargins(0, 2, 2, 2);
    }
}

void OutsideWorkspaceConfirmCard::applyTheme() {
    const auto& pal = theme_->palette();
    // Design tokens: pending = neutral slate border + amber dot; the decision paints
    // the border - green (toolColor) when allowed, amber (reasoningColor) when denied.
    const QColor pending_border = ThemeManager::withAlpha(pal.textMuted, 0.45);
    const QColor border_col = (state_ == State::Pending)
        ? pending_border
        : (state_ == State::Denied ? pal.reasoningColor : pal.toolColor);
    setStyleSheet(QStringLiteral(
        "#outsideWorkspaceConfirmCard { background-color: %1; border: 1px solid %2; border-radius: 12px; }"
    ).arg(pal.surfaceBg.name(), border_col.name(QColor::HexArgb)));

    const QString hdr_hover = (state_ == State::Pending) ? QStringLiteral("transparent") : pal.hoverBg.name();
    header_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background: transparent;
            border: none;
            border-radius: 6px;
            text-align: left;
        }
        QPushButton:hover {
            background-color: %1;
        }
    )").arg(hdr_hover));

    const QColor dot_col = (state_ == State::Denied || state_ == State::Pending)
        ? pal.reasoningColor
        : pal.toolColor;
    if (dot_widget_) {
        static_cast<DotWidget*>(dot_widget_)->setColor(dot_col);
    }

    const QString file_name = QFileInfo(path_).fileName();
    const QString short_target = file_name.isEmpty() ? path_ : file_name;
    QString title_text;
    QString badge_text;
    QColor badge_fg;
    switch (state_) {
    case State::Pending:
        title_text = QStringLiteral("Confirm outside-workspace %1").arg(action_);
        badge_text = QStringLiteral("PENDING");
        badge_fg = pal.reasoningColor;
        break;
    case State::AllowedCall:
        title_text = QStringLiteral("Allowed (this call) · %1 · %2").arg(action_, short_target);
        badge_text = QStringLiteral("ALLOWED");
        badge_fg = pal.toolColor;
        break;
    case State::AllowedThread:
        title_text = QStringLiteral("Allowed in thread · %1 · %2").arg(action_, short_target);
        badge_text = QStringLiteral("THREAD");
        badge_fg = pal.accentFg;
        break;
    case State::Denied:
        title_text = QStringLiteral("Denied · %1 · %2").arg(action_, short_target);
        badge_text = QStringLiteral("DENIED");
        badge_fg = pal.reasoningColor;
        break;
    }

    QFont title_font = title_label_->font();
    title_font.setStrikeOut(state_ == State::Denied);
    title_label_->setFont(title_font);
    title_label_->setText(title_text);
    const QColor title_col = (state_ == State::Pending)
        ? pal.textPrimary
        : (state_ == State::Denied ? pal.textMuted : pal.textSecondary);
    title_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-size: 13px; font-weight: %1; color: %2;"
    ).arg(state_ == State::Pending ? 600 : 400).arg(title_col.name()));

    status_badge_->setText(badge_text);
    status_badge_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-size: 10px; font-weight: 700; color: %1;"
    ).arg(badge_fg.name()));
    chevron_label_->setStyleSheet(QStringLiteral("background: transparent; border: none; font-size: 12px; color: %1;").arg(pal.textMuted.name()));

    if (auto* details_box = body_widget_->findChild<QFrame*>(QStringLiteral("confirmDetailsBox"))) {
        details_box->setStyleSheet(QStringLiteral(
            "#confirmDetailsBox { background-color: %1; border: none; border-radius: 8px; }"
        ).arg(pal.elevatedBg.name()));
    }
    for (QLabel* k : field_key_labels_) {
        k->setStyleSheet(QStringLiteral(
            "background: transparent; border: none; font-size: 10px; font-weight: 600; color: %1;"
        ).arg(pal.textMuted.name()));
    }
    action_val_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: \"JetBrains Mono\", \"Fira Code\", monospace; "
        "font-size: 11.5px; color: %1;"
    ).arg(pal.textSecondary.name()));
    path_val_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: \"JetBrains Mono\", \"Fira Code\", monospace; "
        "font-size: 11.5px; color: %1;"
    ).arg(pal.textSecondary.name()));
    workspace_val_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: \"JetBrains Mono\", \"Fira Code\", monospace; "
        "font-size: 11px; color: %1;"
    ).arg(pal.textMuted.name()));

    deny_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; color: %1; border: 1px solid %2; "
        "border-radius: 8px; padding: 4px 12px; font-size: 12px; font-weight: 500; }"
        "QPushButton:hover { background-color: %3; }"
    ).arg(pal.dangerColor.name(), pal.border.name(), pal.hoverBg.name()));

    allow_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: 1px solid %3; "
        "border-radius: 8px; padding: 4px 12px; font-size: 12px; font-weight: 500; }"
        "QPushButton:hover { background-color: %4; }"
    ).arg(pal.elevatedBg.name(), pal.textPrimary.name(), pending_border.name(QColor::HexArgb), pal.hoverBg.name()));

    allow_thread_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; color: %1; border: none; "
        "padding: 4px 8px; font-size: 12px; font-weight: 500; }"
        "QPushButton:hover { color: %2; }"
    ).arg(pal.textMuted.name(), pal.textPrimary.name()));
}

// ============================================================================
// ChatView
// ============================================================================
ChatView::ChatView(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    render_throttle_.setInterval(36); // Adaptive markdown re-render during fast token bursts
    render_throttle_.setSingleShot(true);
    connect(&render_throttle_, &QTimer::timeout, this, &ChatView::flushMarkdownRender);

    reasoning_render_throttle_.setInterval(85);
    reasoning_render_throttle_.setSingleShot(true);
    connect(&reasoning_render_throttle_, &QTimer::timeout, this, [this]() {
        if (!active_turn_.reasoning_dirty || !active_turn_.active_reasoning_label) return;
        if (!active_turn_.react_drawer || !active_turn_.react_drawer->isVisible()) return;
        active_turn_.reasoning_dirty = false;
        const QString trimmed = active_turn_.active_reasoning_text.trimmed();
        const qsizetype sep = trimmed.lastIndexOf(QStringLiteral("\n\n"));
        const QString current_para = (sep >= 0) ? trimmed.mid(sep + 2).trimmed() : trimmed;
        active_turn_.active_reasoning_label->setText(current_para.isEmpty() ? trimmed : current_para);
    });

    orb_sync_timer_.setSingleShot(true);
    orb_sync_timer_.setInterval(0);
    connect(&orb_sync_timer_, &QTimer::timeout, this, [this]() {
        if (orb_sync_snap_) {
            snap_orb_on_layout_ = true;
            orb_sync_snap_ = false;
        }
        syncOrbPosition();
    });

    smooth_scroll_timer_.setInterval(16); // ~60 Hz smooth autoscroll
    connect(&smooth_scroll_timer_, &QTimer::timeout, this, &ChatView::tickSmoothScroll);

    relayout_timer_.setSingleShot(true);
    relayout_timer_.setInterval(50);
    connect(&relayout_timer_, &QTimer::timeout, this, [this]() {
        if (!isVisible()) return;
        updateVisibleProseState();
        if (thread_container_) {
            const auto code_blocks = thread_container_->findChildren<CodeBlockWidget*>();
            for (CodeBlockWidget* cb : code_blocks) {
                if (cb && cb->isVisible()) {
                    cb->syncHeight();
                }
            }
        }
        if (composer_) {
            composer_->updateGeometry();
        }
        if (!is_empty_mode_ && auto_scroll_enabled_) {
            scrollToBottom(false);
        }
        scheduleOrbSync(true);
    });

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // 1. Empty / New Chat Stage (Orb + Greeting + Centered Composer)
    empty_stage_ = new QWidget(this);
    auto* empty_outer = new QVBoxLayout(empty_stage_);
    empty_outer->setContentsMargins(24, 16, 24, 24);
    empty_outer->addStretch(2);

    auto* hero_col = new QWidget(empty_stage_);
    hero_col->setMaximumWidth(760);
    hero_col->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto* hero_lay = new QVBoxLayout(hero_col);
    hero_lay->setContentsMargins(0, 0, 0, 0);
    hero_lay->setSpacing(14);
    hero_lay->setAlignment(Qt::AlignHCenter);

    hero_orb_anchor_ = new QWidget(hero_col);
    hero_orb_anchor_->setFixedSize(64, 64);
    hero_lay->addWidget(hero_orb_anchor_, 0, Qt::AlignHCenter);

    greeting_label_ = new QLabel(QStringLiteral("What's on your mind?"), hero_col);
    greeting_label_->setAlignment(Qt::AlignCenter);
    greeting_label_->setStyleSheet(QStringLiteral("font-size: 26px; font-weight: 600; letter-spacing: -0.3px;"));
    hero_lay->addWidget(greeting_label_);

    empty_composer_slot_ = new QVBoxLayout();
    empty_composer_slot_->setContentsMargins(0, 8, 0, 0);
    hero_lay->addLayout(empty_composer_slot_);

    auto* hero_wrap = new QHBoxLayout();
    hero_wrap->addStretch(0);
    hero_wrap->addWidget(hero_col, 1);
    hero_wrap->addStretch(0);
    empty_outer->addLayout(hero_wrap);
    empty_outer->addStretch(3);

    root->addWidget(empty_stage_, 1);

    // 2. Active Conversation ScrollArea
    scroll_area_ = new QScrollArea(this);
    scroll_area_->setFrameShape(QFrame::NoFrame);
    scroll_area_->setWidgetResizable(true);
    scroll_area_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll_area_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto* scroll_content = new QWidget(scroll_area_);
    auto* scroll_h = new QHBoxLayout(scroll_content);
    scroll_h->setContentsMargins(24, 16, 24, 24);
    scroll_h->addStretch(0);

    thread_container_ = new QWidget(scroll_content);
    thread_container_->setMaximumWidth(760);
    thread_container_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    thread_layout_ = new QVBoxLayout(thread_container_);
    thread_layout_->setContentsMargins(0, 0, 0, 0);
    thread_layout_->setSpacing(18);
    thread_layout_->addStretch(1);

    scroll_h->addWidget(thread_container_, 1);
    scroll_h->addStretch(0);
    scroll_area_->setWidget(scroll_content);

    root->addWidget(scroll_area_, 1);

    // 3. Bottom Composer Dock (for active chats)
    bottom_dock_ = new QWidget(this);
    auto* dock_h = new QHBoxLayout(bottom_dock_);
    dock_h->setContentsMargins(24, 6, 24, 16);
    dock_h->addStretch(0);

    auto* dock_inner = new QWidget(bottom_dock_);
    dock_inner->setMaximumWidth(760);
    dock_inner->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto* dock_inner_v = new QVBoxLayout(dock_inner);
    dock_inner_v->setContentsMargins(0, 0, 0, 0);
    dock_inner_v->setSpacing(6);

    queued_steering_banner_ = new QFrame(dock_inner);
    queued_steering_banner_->setObjectName(QStringLiteral("queuedSteeringBanner"));
    auto* steer_h = new QHBoxLayout(queued_steering_banner_);
    steer_h->setContentsMargins(10, 5, 6, 5);
    steer_h->setSpacing(8);
    queued_steering_label_ = new QLabel(queued_steering_banner_);
    queued_steering_label_->setWordWrap(true);
    steer_h->addWidget(queued_steering_label_, 1);
    queued_steering_cancel_btn_ = new QPushButton(QStringLiteral("Cancel"), queued_steering_banner_);
    queued_steering_cancel_btn_->setCursor(Qt::PointingHandCursor);
    queued_steering_cancel_btn_->setToolTip(QStringLiteral("Cancel queued steering message(s)"));
    connect(queued_steering_cancel_btn_, &QPushButton::clicked, this, [this]() {
        queued_steering_previews_.clear();
        queued_steering_files_.clear();
        if (queued_steering_banner_) {
            queued_steering_banner_->hide();
        }
        emit cancelQueuedSteeringRequested();
    });
    steer_h->addWidget(queued_steering_cancel_btn_, 0, Qt::AlignVCenter);
    queued_steering_banner_->hide();
    dock_inner_v->addWidget(queued_steering_banner_);

    bottom_composer_slot_ = new QVBoxLayout();
    bottom_composer_slot_->setContentsMargins(0, 0, 0, 0);
    dock_inner_v->addLayout(bottom_composer_slot_);
    dock_h->addWidget(dock_inner, 1);
    dock_h->addStretch(0);

    root->addWidget(bottom_dock_);

    // Shared ComposerBar
    composer_ = new ComposerBar(theme_, this);

    // Pre-warm WebEngine RHI/GL surface on the top-level window so opening a chat never recreates it
    web_warmup_ = new QWebEngineView(this);
    web_warmup_->setFixedSize(1, 1);
    web_warmup_->move(-10, -10);
    web_warmup_->setAttribute(Qt::WA_TransparentForMouseEvents, true);

    // Translucent TransformerOrbWidget overlay (self-sized around orb center)
    orb_ = new TransformerOrbWidget(theme_, this);
    orb_->setGeometry(0, 0, 1, 1);

    QScrollBar* vsb = scroll_area_->verticalScrollBar();
    connect(vsb, &QScrollBar::valueChanged, this, [this, vsb](int val) {
        if (!programmatic_scroll_) {
            auto_scroll_enabled_ = (vsb->maximum() - val <= 36);
            if (!auto_scroll_enabled_) {
                smooth_scroll_timer_.stop();
            }
            scroll_pos_ = static_cast<double>(val);
        }
        syncOrbPosition();
        relayoutAfterWindowChange();
    });
    connect(vsb, &QScrollBar::rangeChanged, this, [this, vsb](int /*min*/, int max) {
        if (auto_scroll_enabled_ && max > vsb->value()) {
            if (!smooth_scroll_timer_.isActive()) {
                scroll_pos_ = static_cast<double>(vsb->value());
                smooth_scroll_timer_.start();
            }
        }
    });
    scroll_area_->viewport()->installEventFilter(this);

    connect(theme_, &ThemeManager::themeChanged, this, &ChatView::applyTheme);
    applyTheme();
    showEmptyState();
}

void ChatView::setLayoutEmptyMode(bool empty) {
    is_empty_mode_ = empty;
    empty_stage_->setVisible(empty);
    scroll_area_->setVisible(!empty);
    bottom_dock_->setVisible(!empty);

    if (empty) {
        bottom_composer_slot_->removeWidget(composer_);
        empty_composer_slot_->addWidget(composer_);
    } else {
        empty_composer_slot_->removeWidget(composer_);
        bottom_composer_slot_->addWidget(composer_);
    }
    composer_->show();
    QTimer::singleShot(0, this, &ChatView::syncOrbPosition);
}

void ChatView::showEmptyState() {
    clearThread();
    const int hour = QTime::currentTime().hour();
    if (hour >= 5 && hour < 12) {
        greeting_label_->setText(QStringLiteral("Good morning"));
    } else if (hour >= 12 && hour < 17) {
        greeting_label_->setText(QStringLiteral("What's on your mind?"));
    } else {
        greeting_label_->setText(QStringLiteral("How can I help tonight?"));
    }
    setLayoutEmptyMode(true);
    orb_->setState(OrbState::Resting);
    QTimer::singleShot(10, this, [this]() {
        if (is_empty_mode_) {
            const QPoint center = hero_orb_anchor_->mapTo(this, hero_orb_anchor_->rect().center());
            orb_->setTargetPosition(center, true);
        }
    });
    composer_->focusInput();
}

void ChatView::loadMessages(const QVector<ChatMessageItem>& messages) {
    clearThread();
    if (messages.isEmpty()) {
        showEmptyState();
        return;
    }
    setLayoutEmptyMode(false);
    orb_->setState(OrbState::Vanished);

    const auto& pal = theme_->palette();
    size_t last_user_idx = 0;
    QString last_user_text;
    QStringList last_user_images;
    bool has_open_turn = false;
    AssistantTurnWidgets open_turn;
    QString open_turn_raw;
    double open_turn_tps = 0.0;

    for (const auto& m : messages) {
        if (m.role == QStringLiteral("compaction")) {
            // A compaction marker closes the current assistant turn so any
            // following messages start a fresh block.
            has_open_turn = false;
            open_turn = {};
            open_turn_raw.clear();
            open_turn_tps = 0.0;
            appendCompactionDivider(m.text, m.summaryEvent, m.coveredCount, m.compactedAt);
            continue;
        }
        if (m.role == QStringLiteral("system_event")) {
            has_open_turn = false;
            open_turn = {};
            open_turn_raw.clear();
            open_turn_tps = 0.0;
            appendSystemEventRow(m.text, m.summaryEvent);
            continue;
        }
        if (m.role == QStringLiteral("user")) {
            has_open_turn = false;
            open_turn = {};
            open_turn_raw.clear();
            open_turn_tps = 0.0;
            last_user_idx = next_user_turn_idx_++;
            last_user_text = m.text;
            last_user_images = m.images;
            appendUserBubble(m.text, m.images, last_user_idx);
        } else {
            if (!has_open_turn) {
                open_turn = appendAssistantBlock(m.summaryEvent, last_user_idx, last_user_text, last_user_images);
                has_open_turn = true;
            } else {
                appendAssistantSegment(open_turn, m.summaryEvent);
            }
            if (!m.text.isEmpty()) {
                if (!open_turn_raw.isEmpty()) open_turn_raw += QStringLiteral("\n\n");
                open_turn_raw += m.text;
            }
            if (m.tps > 0.1) {
                open_turn_tps = m.tps;
            }
            open_turn.raw_text = open_turn_raw;
            open_turn.container->setProperty("raw_text", open_turn_raw);
            open_turn.event_orb_anchor->hide();
            if (!m.reactEvents.isEmpty()) {
                open_turn.event_chevron->show();
                // Lazy: build tool cards / reasoning nodes on first drawer
                // expand instead of eagerly for every historical turn.
                open_turn.react_drawer->setProperty("pendingReactEvents",
                                                    QVariant::fromValue(m.reactEvents));
            }
            if (m.text.contains(QStringLiteral("```"))) {
                AutoHeightProseBrowser* existing = open_turn.prose.data();
                open_turn.prose = nullptr;
                populateMarkdownSegments(open_turn.content_layout, open_turn.container, m.text, existing);
            } else if (!m.text.isEmpty()) {
                open_turn.prose->setMarkdownContent(m.text, pal);
            } else {
                open_turn.prose->hide();
            }
            if (open_turn.speed_label) {
                open_turn.speed_label->setText(open_turn_tps > 0.1
                    ? QStringLiteral("%1 t/s").arg(open_turn_tps, 0, 'f', 1)
                    : QStringLiteral("-- t/s"));
            }
            if (open_turn.action_bar) {
                open_turn.action_bar->show();
            }
        }
    }
    QTimer::singleShot(15, this, [this]() { scrollToBottom(false); });
    composer_->focusInput();
}

void ChatView::prepareForShutdown() {
    clearThread();
    if (web_warmup_) {
        delete web_warmup_;
        web_warmup_ = nullptr;
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void ChatView::denyPendingConfirmCards() {
    const auto keys = pending_confirm_cards_.keys();
    for (quint64 rid : keys) {
        if (auto card = pending_confirm_cards_.take(rid)) {
            card->resolve(OutsideWorkspaceConfirmCard::State::Denied);
        }
    }
}

void ChatView::clearThread() {
    stopActiveTts(true);
    tts_buttons_.clear();
    denyPendingConfirmCards();
    render_throttle_.stop();
    render_dirty_ = false;
    smooth_scroll_timer_.stop();
    auto_scroll_enabled_ = true;
    scroll_pos_ = 0.0;
    is_generating_ = false;
    queued_steering_previews_.clear();
    queued_steering_files_.clear();
    if (queued_steering_banner_) {
        queued_steering_banner_->hide();
    }
    next_user_turn_idx_ = 0;
    active_turn_ = {};
    active_tools_.clear();
    active_prose_raw_.clear();
    full_turn_prose_raw_.clear();
    has_emitted_prose_ = false;
    prose_streaming_active_ = false;
    reasoning_segment_ended_ = false;
    compact_row_.clear();
    compact_orb_anchor_.clear();
    compact_dot_.clear();
    compact_strip_.clear();
    compact_time_.clear();
    dream_row_.clear();
    dream_orb_anchor_.clear();
    dream_dot_.clear();
    dream_strip_.clear();
    dream_time_.clear();
    is_dreaming_ = false;
    while (thread_layout_->count() > 1) {
        QLayoutItem* item = thread_layout_->takeAt(0);
        if (item->widget()) {
            item->widget()->deleteLater();
        }
        delete item;
    }
}

void ChatView::truncateThreadFromWidget(QWidget* from_widget) {
    if (!from_widget) return;
    const int idx = thread_layout_->indexOf(from_widget);
    if (idx < 0) return;
    while (thread_layout_->count() - 1 > idx) {
        QLayoutItem* item = thread_layout_->takeAt(idx);
        if (QWidget* w = item->widget()) {
            const auto keys = pending_confirm_cards_.keys();
            for (quint64 rid : keys) {
                auto card = pending_confirm_cards_.value(rid);
                if (card && (card == w || w->isAncestorOf(card))) {
                    pending_confirm_cards_.remove(rid);
                    card->resolve(OutsideWorkspaceConfirmCard::State::Denied);
                }
            }
            w->deleteLater();
        }
        delete item;
    }
}

void ChatView::appendUserBubble(const QString& text,
                                const QStringList& image_data_uris,
                                size_t user_turn_idx,
                                const QStringList& attached_files) {
    const auto& pal = theme_->palette();

    auto* row = new HoverActionRow(thread_container_);
    auto* v = new QVBoxLayout(row);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(3);

    auto* h = new QHBoxLayout();
    h->setContentsMargins(0, 0, 0, 0);
    h->addStretch(1);

    auto* bubble = new QFrame(row);
    bubble->setMaximumWidth(560);
    bubble->setStyleSheet(QStringLiteral(
        "QFrame { background-color: %1; border-radius: 16px; border-top-right-radius: 4px; }"
    ).arg(pal.userBubbleBg.name()));
    auto* b_lay = new QVBoxLayout(bubble);
    b_lay->setContentsMargins(14, 10, 14, 10);
    b_lay->setSpacing(8);

    if (!image_data_uris.isEmpty()) {
        auto* imgs_row = new QHBoxLayout();
        imgs_row->setContentsMargins(0, 0, 0, 0);
        imgs_row->setSpacing(8);
        for (const QString& uri : image_data_uris) {
            if (uri == QStringLiteral("placeholder:image") ||
                uri == QStringLiteral("placeholder:audio") ||
                uri.startsWith(QLatin1String("data:audio/")) ||
                uri == QStringLiteral("placeholder:video") ||
                uri.startsWith(QLatin1String("data:video/"))) {
                QString badge_text = QStringLiteral("🖼 Image");
                if (uri == QStringLiteral("placeholder:audio") || uri.startsWith(QLatin1String("data:audio/"))) {
                    badge_text = QStringLiteral("🎵 Audio");
                } else if (uri == QStringLiteral("placeholder:video") || uri.startsWith(QLatin1String("data:video/"))) {
                    badge_text = QStringLiteral("🎬 Video");
                }
                auto* badge = new QLabel(badge_text, bubble);
                badge->setStyleSheet(QStringLiteral(
                    "background-color: rgba(255, 255, 255, 0.18); color: %1; border-radius: 7px; "
                    "padding: 3px 8px; font-size: 11.5px; font-weight: 500;"
                ).arg(pal.userBubbleText.name()));
                imgs_row->addWidget(badge);
                continue;
            }
            QPixmap pix;
            if (uri.startsWith(QLatin1String("data:image/"))) {
                const qsizetype comma = uri.indexOf(QLatin1String("base64,"));
                if (comma < 0) continue;
                const QByteArray raw = QByteArray::fromBase64(uri.mid(comma + 7).toLatin1());
                if (!pix.loadFromData(raw)) continue;
            } else {
                if (!pix.load(uri)) continue;
            }

            const QPixmap scaled = pix.scaled(240, 180, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            auto* img_lbl = new QLabel(bubble);
            img_lbl->setPixmap(scaled);
            img_lbl->setStyleSheet(QStringLiteral("background: transparent; border-radius: 8px;"));
            imgs_row->addWidget(img_lbl);
        }
        imgs_row->addStretch(1);
        b_lay->addLayout(imgs_row);
    }

    if (!attached_files.isEmpty()) {
        auto* files_row = new QHBoxLayout();
        files_row->setContentsMargins(0, 0, 0, 0);
        files_row->setSpacing(6);
        for (const QString& path : attached_files) {
            const QString fname = QFileInfo(path).fileName();
            auto* badge = new QLabel(QStringLiteral("📎 %1").arg(fname.isEmpty() ? path : fname), bubble);
            badge->setToolTip(path);
            badge->setStyleSheet(QStringLiteral(
                "background-color: rgba(255, 255, 255, 0.18); color: %1; border-radius: 7px; "
                "padding: 3px 8px; font-size: 11.5px; font-weight: 500;"
            ).arg(pal.userBubbleText.name()));
            files_row->addWidget(badge);
        }
        files_row->addStretch(1);
        b_lay->addLayout(files_row);
    }

    QLabel* text_lbl = nullptr;
    if (!text.trimmed().isEmpty()) {
        text_lbl = new QLabel(text, bubble);
        text_lbl->setWordWrap(true);
        text_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        text_lbl->setStyleSheet(QStringLiteral(
            "QLabel { background: transparent; color: %1; font-size: 14.5px; line-height: 1.45; }"
        ).arg(pal.userBubbleText.name()));
        b_lay->addWidget(text_lbl);
    }

    // Inline editor (hidden until user clicks Edit)
    auto* edit_box = new QWidget(bubble);
    edit_box->hide();
    auto* edit_lay = new QVBoxLayout(edit_box);
    edit_lay->setContentsMargins(0, 0, 0, 0);
    edit_lay->setSpacing(6);

    auto* edit_input = new QPlainTextEdit(edit_box);
    edit_input->setPlainText(text);
    edit_input->setMinimumWidth(280);
    edit_input->setMinimumHeight(58);
    edit_input->setMaximumHeight(160);
    edit_input->setStyleSheet(QStringLiteral(
        "QPlainTextEdit { background-color: %1; color: %2; border: 1px solid %3; "
        "border-radius: 8px; padding: 6px 8px; font-size: 13.5px; }"
    ).arg(pal.surfaceBg.name(), pal.textPrimary.name(), pal.border.name()));
    edit_lay->addWidget(edit_input);

    auto* edit_btns = new QHBoxLayout();
    edit_btns->setContentsMargins(0, 0, 0, 0);
    edit_btns->setSpacing(6);
    edit_btns->addStretch(1);

    auto* cancel_edit_btn = new QPushButton(QStringLiteral("Cancel"), edit_box);
    cancel_edit_btn->setCursor(Qt::PointingHandCursor);
    cancel_edit_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: none; border-radius: 6px; "
        "padding: 4px 10px; font-size: 11.5px; font-weight: 500; }"
        "QPushButton:hover { background-color: %3; }"
    ).arg(pal.surfaceBg.name(), pal.textSecondary.name(), pal.hoverBg.name()));

    auto* save_edit_btn = new QPushButton(QStringLiteral("Save & Send"), edit_box);
    save_edit_btn->setCursor(Qt::PointingHandCursor);
    save_edit_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: none; border-radius: 6px; "
        "padding: 4px 10px; font-size: 11.5px; font-weight: 600; }"
    ).arg(pal.accent.name(), pal.accentText.name()));

    edit_btns->addWidget(cancel_edit_btn);
    edit_btns->addWidget(save_edit_btn);
    edit_lay->addLayout(edit_btns);
    b_lay->addWidget(edit_box);

    h->addWidget(bubble, 0, Qt::AlignRight);
    v->addLayout(h);

    // Fixed-height hover action bar below the user bubble (prevents layout jump)
    auto* action_bar = new QWidget(row);
    action_bar->setFixedHeight(22);
    auto* action_bar_lay = new QHBoxLayout(action_bar);
    action_bar_lay->setContentsMargins(0, 0, 2, 0);
    action_bar_lay->setSpacing(0);
    action_bar_lay->addStretch(1);

    auto* action_buttons = new QWidget(action_bar);
    action_buttons->hide();
    auto* btns_lay = new QHBoxLayout(action_buttons);
    btns_lay->setContentsMargins(0, 0, 0, 0);
    btns_lay->setSpacing(4);

    auto* copy_btn = new QPushButton(action_buttons);
    configureIconActionButton(copy_btn, ActionIcon::Copy, QStringLiteral("Copy"), pal);

    auto* edit_btn = new QPushButton(action_buttons);
    configureIconActionButton(edit_btn, ActionIcon::Edit, QStringLiteral("Edit"), pal);

    btns_lay->addWidget(copy_btn);
    btns_lay->addWidget(edit_btn);
    action_bar_lay->addWidget(action_buttons);
    v->addWidget(action_bar);

    row->setButtonsWidget(action_buttons);

    connect(theme_, &ThemeManager::themeChanged, row, [this, copy_btn, edit_btn, bubble, text_lbl]() {
        const auto& p = theme_->palette();
        const QString css = actionButtonCss(p);
        copy_btn->setStyleSheet(css);
        copy_btn->setIcon(makeActionIcon(ActionIcon::Copy, p.textMuted));
        edit_btn->setStyleSheet(css);
        edit_btn->setIcon(makeActionIcon(ActionIcon::Edit, p.textMuted));
        bubble->setStyleSheet(QStringLiteral(
            "QFrame { background-color: %1; border-radius: 16px; border-top-right-radius: 4px; }"
        ).arg(p.userBubbleBg.name()));
        if (text_lbl) {
            text_lbl->setStyleSheet(QStringLiteral(
                "QLabel { background: transparent; color: %1; font-size: 14.5px; line-height: 1.45; }"
            ).arg(p.userBubbleText.name()));
        }
    });

    connect(copy_btn, &QPushButton::clicked, row, [this, text, copy_btn]() {
        copyTextWithFeedback(text, copy_btn, theme_);
    });

    connect(edit_btn, &QPushButton::clicked, row, [this, row, text, text_lbl, edit_box, edit_input]() {
        if (is_generating_) return;
        row->setEditing(true);
        if (text_lbl) text_lbl->hide();
        edit_input->setPlainText(text);
        edit_box->show();
        edit_input->setFocus();
    });

    connect(cancel_edit_btn, &QPushButton::clicked, row, [row, text_lbl, edit_box]() {
        edit_box->hide();
        if (text_lbl) text_lbl->show();
        row->setEditing(false);
    });

    connect(save_edit_btn, &QPushButton::clicked, row, [this, row, edit_input, user_turn_idx, image_data_uris]() {
        if (is_generating_) return;
        const QString new_text = edit_input->toPlainText().trimmed();
        if (new_text.isEmpty() && image_data_uris.isEmpty()) return;
        truncateThreadFromWidget(row);
        next_user_turn_idx_ = user_turn_idx;
        beginUserAndAssistantTurn(new_text, image_data_uris);
        emit editUserTurnRequested(user_turn_idx, new_text, image_data_uris);
    });

    thread_layout_->insertWidget(thread_layout_->count() - 1, row);
}

QLabel* ChatView::appendThoughtTimelineNode(QWidget* drawer, QVBoxLayout* timeline_layout, const QString& title, const QString& text) {
    const auto& pal = theme_->palette();
    auto* node = new QWidget(drawer);
    auto* row_lay = new QHBoxLayout(node);
    row_lay->setContentsMargins(0, 1, 0, 1);
    row_lay->setSpacing(10);

    auto* dot = new DotWidget(pal.textMuted, node);
    row_lay->addWidget(dot, 0, Qt::AlignTop);

    auto* content = new QWidget(node);
    auto* content_lay = new QVBoxLayout(content);
    content_lay->setContentsMargins(0, 0, 0, 0);
    content_lay->setSpacing(2);

    if (!title.isEmpty() && title != QStringLiteral("Thought")) {
        auto* kind = new QLabel(title, content);
        kind->setStyleSheet(QStringLiteral("font-size: 12px; font-weight: 500; color: %1;").arg(pal.textMuted.name()));
        content_lay->addWidget(kind);
    }

    auto* body = new QLabel(text, content);
    body->setWordWrap(true);
    body->setTextInteractionFlags(Qt::TextBrowserInteraction);
    body->setStyleSheet(QStringLiteral("font-size: 12.5px; color: %1; line-height: 1.45;").arg(pal.textSecondary.name()));
    QObject::connect(body, &QLabel::linkActivated, body, [this, body](const QString& href) {
        if (href != QLatin1String("#cot_toggle")) return;
        const QString full = body->property("cotFullText").toString();
        if (full.isEmpty()) return;
        renderReasoningBody(body, full, !body->property("cotExpanded").toBool());
    });
    content_lay->addWidget(body);

    row_lay->addWidget(content, 1);
    timeline_layout->addWidget(node);
    return body;
}

void ChatView::renderReasoningBody(QLabel* body, const QString& full, bool expanded) {
    const auto& pal = theme_->palette();
    body->setProperty("cotFullText", full);
    body->setProperty("cotExpanded", expanded);
    body->setTextFormat(Qt::RichText);

    const QString link = QStringLiteral(
        " <a href=\"#cot_toggle\" style=\"color:%1; text-decoration:none; font-weight:600;\">[..]</a>")
        .arg(pal.textMuted.name());

    if (expanded) {
        QString html = QString(full.toHtmlEscaped());
        html.replace(QLatin1Char('\n'), QStringLiteral("<br/>"));
        body->setText(html + link);
        return;
    }

    // Collapsed: show a portion of the FIRST paragraph only.
    QString para = full;
    const qsizetype psep = para.indexOf(QStringLiteral("\n\n"));
    if (psep >= 0) para = para.left(psep);
    para = para.simplified();
    if (para.size() > 180) {
        para.truncate(180);
        const int sp = para.lastIndexOf(QLatin1Char(' '));
        if (sp > 80) para = para.left(sp);
        para += QStringLiteral("\u2026");
    }
    body->setText(para.toHtmlEscaped() + link);
}

void ChatView::applyReasoningTracePolicy(QLabel* body, bool drawer_open) {
    if (!body || body->property("cotPolicyApplied").toBool()) return;
    body->setProperty("cotPolicyApplied", true);
    const QString full = body->text();
    qsizetype paras = 1;
    for (qsizetype i = 0; (i = full.indexOf(QStringLiteral("\n\n"), i)) >= 0; ++i) ++paras;
    const bool long_trace = full.size() > 480 || paras > 3;
    if (!long_trace) return;
    // If the drawer is open the user is actively reading: keep the full trace
    // visible (with a [..] collapse affordance). Otherwise start collapsed.
    renderReasoningBody(body, full, drawer_open);
}

ChatView::AssistantTurnWidgets ChatView::appendAssistantBlock(const QString& summary_event,
                                                              size_t user_turn_idx,
                                                              const QString& user_text,
                                                              const QStringList& user_images) {
    const auto& pal = theme_->palette();

    auto* container = new QWidget(thread_container_);
    auto* lay = new QVBoxLayout(container);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(8);

    auto* segments_layout = new QVBoxLayout();
    segments_layout->setContentsMargins(0, 0, 0, 0);
    segments_layout->setSpacing(8);
    lay->addLayout(segments_layout);

    auto* action_bar = new QWidget(container);
    auto* action_lay = new QHBoxLayout(action_bar);
    action_lay->setContentsMargins(0, 2, 0, 0);
    action_lay->setSpacing(6);

    auto* copy_btn = new QPushButton(action_bar);
    configureIconActionButton(copy_btn, ActionIcon::Copy, QStringLiteral("Copy"), pal);

    auto* retry_btn = new QPushButton(action_bar);
    configureIconActionButton(retry_btn, ActionIcon::Retry, QStringLiteral("Retry"), pal);

    auto* tts_btn = new QPushButton(action_bar);
    configureIconActionButton(tts_btn, ActionIcon::Play, QStringLiteral("Read aloud"), pal);
    tts_btn->setVisible(tts_supported_);
    tts_buttons_.push_back(tts_btn);

    auto* speed_label = new QLabel(QStringLiteral("-- t/s"), action_bar);
    speed_label->setStyleSheet(QStringLiteral(
        "background: transparent; font-family: monospace; font-size: 11px; color: %1; padding-left: 4px;"
    ).arg(pal.textMuted.name()));

    action_lay->addWidget(copy_btn);
    action_lay->addWidget(retry_btn);
    action_lay->addWidget(tts_btn);
    action_lay->addWidget(speed_label);
    action_lay->addStretch(1);
    action_bar->hide();
    lay->addWidget(action_bar);

    connect(theme_, &ThemeManager::themeChanged, container, [this, copy_btn, retry_btn, tts_btn, speed_label]() {
        const auto& p = theme_->palette();
        const QString css = actionButtonCss(p);
        copy_btn->setStyleSheet(css);
        copy_btn->setIcon(makeActionIcon(ActionIcon::Copy, p.textMuted));
        retry_btn->setStyleSheet(css);
        retry_btn->setIcon(makeActionIcon(ActionIcon::Retry, p.textMuted));
        tts_btn->setStyleSheet(css);
        const TtsPlaybackState st = (active_tts_btn_ == tts_btn) ? tts_state_ : TtsPlaybackState::Idle;
        updateTtsButtonVisual(tts_btn, st);
        speed_label->setStyleSheet(QStringLiteral(
            "background: transparent; font-family: monospace; font-size: 11px; color: %1; padding-left: 4px;"
        ).arg(p.textMuted.name()));
    });

    connect(copy_btn, &QPushButton::clicked, container, [this, container, copy_btn]() {
        copyTextWithFeedback(container->property("raw_text").toString(), copy_btn, theme_);
    });

    connect(retry_btn, &QPushButton::clicked, container, [this, container, user_turn_idx, user_text, user_images]() {
        if (is_generating_) return;
        truncateThreadFromWidget(container);
        next_user_turn_idx_ = user_turn_idx + 1;
        beginAssistantTurnOnly(user_turn_idx, user_text, user_images);
        emit retryAssistantTurnRequested(user_turn_idx, user_text, user_images);
    });

    connect(tts_btn, &QPushButton::clicked, container, [this, container, tts_btn]() {
        if (active_tts_btn_ == tts_btn && tts_state_ != TtsPlaybackState::Idle) {
            stopActiveTts(true);
            return;
        }
        stopActiveTts(true);
        const QString raw = container->property("raw_text").toString();
        if (raw.trimmed().isEmpty()) {
            return;
        }
        active_tts_request_id_ = ++next_tts_request_id_;
        active_tts_btn_ = tts_btn;
        tts_state_ = TtsPlaybackState::Loading;
        updateTtsButtonVisual(tts_btn, TtsPlaybackState::Loading);
        emit ttsRequested(active_tts_request_id_, raw);
    });

    AssistantTurnWidgets w;
    w.container = container;
    w.segments_layout = segments_layout;
    w.action_bar = action_bar;
    w.copy_btn = copy_btn;
    w.retry_btn = retry_btn;
    w.tts_btn = tts_btn;
    w.speed_label = speed_label;
    w.user_turn_idx = user_turn_idx;
    w.user_text = user_text;
    w.user_images = user_images;

    appendAssistantSegment(w, summary_event);
    thread_layout_->insertWidget(thread_layout_->count() - 1, container);
    return w;
}

void ChatView::appendAssistantSegment(AssistantTurnWidgets& turn, const QString& summary_event) {
    const auto& pal = theme_->palette();
    auto* seg = new QWidget(turn.container);
    auto* lay = new QVBoxLayout(seg);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(8);

    auto* event_row = new QWidget(seg);
    auto* ev_h = new QHBoxLayout(event_row);
    ev_h->setContentsMargins(0, 2, 0, 2);
    ev_h->setSpacing(6);

    auto* orb_anchor = new QWidget(event_row);
    orb_anchor->setFixedSize(26, 26);
    ev_h->addWidget(orb_anchor);

    auto* strip = new ShimmerStripButton(theme_, summary_event, event_row);
    strip->setCursor(Qt::PointingHandCursor);
    strip->setFlat(true);
    strip->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; text-align: left; padding: 0; "
        "font-size: 13px; font-weight: 400; color: %1; }"
        "QPushButton:hover { color: %2; }"
    ).arg(pal.textSecondary.name(), pal.textPrimary.name()));
    strip->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    ev_h->addWidget(strip);

    auto* chevron = new QLabel(QStringLiteral("›"), event_row);
    chevron->setStyleSheet(QStringLiteral("background: transparent; font-size: 13px; color: %1; padding-left: 2px;").arg(pal.textMuted.name()));
    chevron->hide();
    ev_h->addWidget(chevron);
    ev_h->addStretch(1);

    event_row->setVisible(!summary_event.isEmpty());
    lay->addWidget(event_row);

    auto* react_drawer = new TimelineDrawer(theme_, seg);
    react_drawer->setStyleSheet(QStringLiteral(
        "#reactTimeline { background-color: %1; border: 1px solid %2; border-radius: 12px; }"
    ).arg(pal.surfaceBg.name(), pal.border.name()));
    auto* timeline_layout = new QVBoxLayout(react_drawer);
    timeline_layout->setContentsMargins(14, 12, 14, 12);
    timeline_layout->setSpacing(8);

    react_drawer->hide();
    lay->addWidget(react_drawer);

    auto* confirm_layout = new QVBoxLayout();
    confirm_layout->setContentsMargins(0, 0, 0, 0);
    confirm_layout->setSpacing(8);
    lay->addLayout(confirm_layout);

    auto* content_layout = new QVBoxLayout();
    content_layout->setContentsMargins(0, 0, 0, 0);
    content_layout->setSpacing(10);

    auto* prose = new AutoHeightProseBrowser(seg);
    if (web_warmup_) {
        web_warmup_->hide();
        web_warmup_->deleteLater();
        web_warmup_ = nullptr;
    }
    connect(prose, &AutoHeightProseBrowser::contentLayoutUpdated, this, &ChatView::syncOrbPosition);
    connect(theme_, &ThemeManager::themeChanged, prose, [this, prose]() {
        prose->setThemePalette(theme_->palette());
    });
    content_layout->addWidget(prose);
    lay->addLayout(content_layout);

    connect(strip, &QPushButton::clicked, seg, [this, react_drawer, chevron, timeline_layout]() {
        const QVariant pending = react_drawer->property("pendingReactEvents");
        if (pending.canConvert<QVector<ReActEventItem>>() && timeline_layout->count() == 0) {
            buildReactDrawerContents(react_drawer, timeline_layout,
                                     pending.value<QVector<ReActEventItem>>());
            react_drawer->setProperty("pendingReactEvents", QVariant());
        }
        if (timeline_layout->count() == 0) return;
        const bool next = !react_drawer->isVisible();
        if (next && active_turn_.react_drawer == react_drawer &&
            active_turn_.active_reasoning_label) {
            // Expanding mid-segment: show the full trace so far, not just the
            // tail paragraph the live renderer may have left on the label.
            active_turn_.reasoning_dirty = false;
            active_turn_.active_reasoning_label->setText(active_turn_.active_reasoning_text.trimmed());
        }
        react_drawer->setVisible(next);
        chevron->setText(next ? QStringLiteral("⌄") : QStringLiteral("›"));
    });

    turn.segments_layout->addWidget(seg);
    turn.event_row = event_row;
    turn.event_orb_anchor = orb_anchor;
    turn.event_strip = strip;
    turn.event_chevron = chevron;
    turn.react_drawer = react_drawer;
    turn.timeline_layout = timeline_layout;
    turn.active_reasoning_label = nullptr;
    turn.active_reasoning_text.clear();
    turn.confirm_layout = confirm_layout;
    turn.content_layout = content_layout;
    turn.prose = prose;
    turn.react_expanded = false;
}

void ChatView::finalizeActiveSegmentProse() {
    render_throttle_.stop();
    reasoning_render_throttle_.stop();
    render_dirty_ = false;
    if (active_turn_.prose && active_turn_.content_layout) {
        if (active_prose_raw_.contains(QStringLiteral("```"))) {
            AutoHeightProseBrowser* existing = active_turn_.prose.data();
            active_turn_.prose = nullptr;
            populateMarkdownSegments(active_turn_.content_layout, active_turn_.container, active_prose_raw_, existing);
        } else if (active_prose_raw_.isEmpty()) {
            active_turn_.prose->hide();
        } else {
            active_turn_.prose->setMarkdownContent(active_prose_raw_, theme_->palette(), false);
        }
    }
    if (!active_prose_raw_.isEmpty()) {
        if (!full_turn_prose_raw_.isEmpty()) {
            full_turn_prose_raw_ += QStringLiteral("\n\n");
        }
        full_turn_prose_raw_ += active_prose_raw_;
    }
    active_prose_raw_.clear();
    has_emitted_prose_ = false;
    prose_streaming_active_ = false;
}

void ChatView::startNewSegmentIfNeeded() {
    if (!has_emitted_prose_ || !active_turn_.segments_layout) return;
    finalizeActiveSegmentProse();
    appendAssistantSegment(active_turn_, QString());
    active_turn_.event_row->show();
    active_turn_.event_orb_anchor->show();
    active_turn_.react_drawer->hide();
    reasoning_ms_ = 0;
    in_reasoning_ = false;
    tool_call_count_ = 0;
    reasoning_segment_ended_ = false;
    snap_orb_on_layout_ = true;
    QTimer::singleShot(0, this, &ChatView::syncOrbPosition);
}

void ChatView::populateMarkdownSegments(QVBoxLayout* target_layout, QWidget* parent, const QString& markdown, AutoHeightProseBrowser* existing_prose) {
    const auto& pal = theme_->palette();
    const auto segments = MarkdownRenderer::splitBlocks(markdown);
    bool reused_existing = false;
    if (existing_prose && target_layout) {
        target_layout->removeWidget(existing_prose);
    }
    for (const auto& seg : segments) {
        if (seg.isCode) {
            auto* code_card = new CodeBlockWidget(seg.language, seg.content, theme_, parent);
            target_layout->addWidget(code_card);
        } else if (existing_prose && !reused_existing) {
            reused_existing = true;
            existing_prose->show();
            existing_prose->setMarkdownContent(seg.content, pal, false);
            target_layout->addWidget(existing_prose);
        } else {
            auto* prose = new AutoHeightProseBrowser(parent);
            connect(theme_, &ThemeManager::themeChanged, prose, [this, prose]() {
                prose->setThemePalette(theme_->palette());
            });
            prose->setMarkdownContent(seg.content, pal, false);
            target_layout->addWidget(prose);
        }
    }
    if (existing_prose && !reused_existing) {
        existing_prose->hide();
        existing_prose->deleteLater();
    }
}

void ChatView::beginUserAndAssistantTurn(const QString& user_text,
                                             const QStringList& image_data_uris,
                                             const QStringList& attached_files) {
    if (is_empty_mode_) {
        setLayoutEmptyMode(false);
    }

    const size_t uidx = next_user_turn_idx_++;
    appendUserBubble(user_text, image_data_uris, uidx, attached_files);
    beginAssistantTurnOnly(uidx, user_text, image_data_uris);
}

void ChatView::beginSystemEventTurn() {
    if (is_generating_ && active_turn_.container) {
        return;
    }
    if (is_empty_mode_) {
        setLayoutEmptyMode(false);
    }
    const size_t uidx = next_user_turn_idx_ > 0 ? (next_user_turn_idx_ - 1) : 0;
    beginAssistantTurnOnly(uidx, QString(), {});
    if (active_turn_.retry_btn) {
        active_turn_.retry_btn->hide();
    }
}

void ChatView::queueSteeringMessage(const QString& user_text,
                                    const QStringList& /*image_data_uris*/,
                                    const QStringList& attached_files) {
    QString preview = user_text.simplified();
    if (preview.isEmpty() && !attached_files.isEmpty()) {
        preview = QStringLiteral("[%1 file(s)]").arg(attached_files.size());
    }
    if (preview.size() > 72) {
        preview = preview.left(71) + QStringLiteral("…");
    }
    if (!preview.isEmpty()) {
        queued_steering_previews_.push_back(preview);
    }
    for (const QString& f : attached_files) {
        if (!f.isEmpty() && !queued_steering_files_.contains(f)) {
            queued_steering_files_.push_back(f);
        }
    }
    if (queued_steering_banner_ && queued_steering_label_) {
        const QString latest = queued_steering_previews_.isEmpty()
            ? QStringLiteral("Message queued")
            : queued_steering_previews_.last();
        queued_steering_label_->setText(
            QStringLiteral("Queued steering (%1): %2")
                .arg(std::max<qsizetype>(1, queued_steering_previews_.size()))
                .arg(latest)
        );
        queued_steering_banner_->show();
    }
}

void ChatView::onSteeringApplied(const QString& user_text,
                                 const QStringList& image_data_uris) {
    const QStringList files = queued_steering_files_;
    queued_steering_previews_.clear();
    queued_steering_files_.clear();
    if (queued_steering_banner_) {
        queued_steering_banner_->hide();
    }
    if (is_empty_mode_) {
        setLayoutEmptyMode(false);
    }
    render_throttle_.stop();
    render_dirty_ = false;
    reasoning_render_throttle_.stop();
    active_tools_.clear();

    if (active_turn_.container) {
        const bool empty_turn = !has_emitted_prose_
            && active_prose_raw_.isEmpty()
            && full_turn_prose_raw_.isEmpty()
            && reasoning_ms_ == 0
            && !in_reasoning_
            && tool_call_count_ == 0
            && !active_turn_.active_reasoning_label;
        if (empty_turn) {
            QWidget* orphan = active_turn_.container.data();
            thread_layout_->removeWidget(orphan);
            orphan->hide();
            orphan->deleteLater();
            active_turn_ = {};
        } else {
            // Show the action bar on the in-progress block: the drained
            // steering message lands right below it, and a completed-exchange
            // look keeps the transcript consistent.
            finalizeActiveTurnVisuals(live_server_tps_, true);
        }
    }

    const size_t uidx = next_user_turn_idx_++;
    appendUserBubble(user_text, image_data_uris, uidx, files);
    beginAssistantTurnOnly(uidx, user_text, image_data_uris);
    if (composer_) {
        composer_->setGenerating(true);
    }
    scrollToBottom(true);
}

void ChatView::beginAssistantTurnOnly(size_t user_turn_idx, const QString& user_text, const QStringList& user_images) {
    is_generating_ = true;
    active_turn_ = appendAssistantBlock(QString(), user_turn_idx, user_text, user_images);
    active_turn_.event_row->show();
    active_turn_.event_orb_anchor->show();
    active_turn_.react_drawer->hide();
    if (active_turn_.action_bar) active_turn_.action_bar->hide();
    active_prose_raw_.clear();
    full_turn_prose_raw_.clear();
    has_emitted_prose_ = false;
    prose_streaming_active_ = false;
    reasoning_segment_ended_ = false;

    turn_timer_.restart();
    reasoning_ms_ = 0;
    in_reasoning_ = false;
    tool_call_count_ = 0;
    live_server_tps_ = 0.0;

    orb_->setState(OrbState::Prefill);
    scrollToBottom();
    QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
}

void ChatView::onTimingsUpdated(int /*cacheTokens*/, int /*promptTokens*/, double /*promptTps*/, int /*predictedTokens*/, double predictedTps) {
    if (predictedTps > 0.0) {
        live_server_tps_ = predictedTps;
        if (orb_) {
            orb_->setServerTps(predictedTps);
        }
    }
}

void ChatView::onPromptProgress(int processed, int total, int cache) {
    if (!active_turn_.event_strip) return;
    static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(false);
    if (total > 0 && processed < total) {
        const int pct = std::clamp(processed * 100 / total, 0, 100);
        QString metrix = QStringLiteral("%1% (%2/%3").arg(pct).arg(processed).arg(total);
        if (cache > 0) {
            metrix += QStringLiteral(", kv:%1").arg(cache);
        }
        metrix += QLatin1Char(')');
        active_turn_.event_strip->setText(metrix);
    } else {
        active_turn_.event_strip->setText(QString());
        if (active_turn_.event_chevron) active_turn_.event_chevron->hide();
    }
    active_turn_.event_row->show();
    active_turn_.event_orb_anchor->show();
    if (orb_->state() != OrbState::Prefill) {
        orb_->setState(OrbState::Prefill);
    }
    orb_->onPrefillProgress(processed, total, cache);
    syncOrbPosition();
}

void ChatView::onReasoningCleared() {
    reasoning_segment_ended_ = true;
}

void ChatView::onReasoningDelta(const QString& delta) {
    if (!active_turn_.event_strip) return;
    startNewSegmentIfNeeded();
    static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(false);
    if (!in_reasoning_) {
        in_reasoning_ = true;
        reasoning_timer_.restart();
    }
    if (reasoning_segment_ended_ || !active_turn_.active_reasoning_label) {
        reasoning_segment_ended_ = false;
        active_turn_.active_reasoning_text.clear();

        active_turn_.active_reasoning_label = appendThoughtTimelineNode(
            active_turn_.react_drawer, active_turn_.timeline_layout, QString(), QString()
        );
        if (active_turn_.event_chevron) {
            active_turn_.event_chevron->show();
        }
    }

    active_turn_.active_reasoning_text += delta;
    auto currentStreamingParagraph = [](const QString& full_text) -> QString {
        const QString trimmed = full_text.trimmed();
        const qsizetype sep = trimmed.lastIndexOf(QStringLiteral("\n\n"));
        if (sep < 0) return trimmed;
        const QString tail = trimmed.mid(sep + 2).trimmed();
        return tail.isEmpty() ? trimmed : tail;
    };
    if (active_turn_.react_drawer && active_turn_.react_drawer->isVisible()) {
        active_turn_.reasoning_dirty = true;
        if (!reasoning_render_throttle_.isActive()) {
            active_turn_.reasoning_dirty = false;
            active_turn_.active_reasoning_label->setText(
                currentStreamingParagraph(active_turn_.active_reasoning_text));
            reasoning_render_throttle_.start();
        }
    } else {
        active_turn_.reasoning_dirty = true;
    }

    // One-line preview of the CURRENT streaming paragraph only (prevents clutter from long traces)
    QString one_line = currentStreamingParagraph(active_turn_.active_reasoning_text);
    one_line.replace(QLatin1Char('\n'), QLatin1Char(' '));
    one_line.replace(QLatin1Char('\r'), QLatin1Char(' '));
    one_line = one_line.simplified();
    if (one_line.size() > 78) {
        one_line = QStringLiteral("…") + one_line.right(77);
    }
    active_turn_.event_strip->setText(one_line);
    active_turn_.event_row->show();
    active_turn_.event_orb_anchor->show();
    if (active_turn_.prose && active_prose_raw_.isEmpty()) {
        active_turn_.prose->hide();
    }

    if (orb_->state() != OrbState::Reasoning) {
        if (orb_->state() == OrbState::Vanished) {
            snap_orb_on_layout_ = true;
        }
        orb_->setState(OrbState::Reasoning);
    }
    orb_->onTokenChunk();
    syncOrbPosition();
    if (snap_orb_on_layout_) {
        QTimer::singleShot(0, this, &ChatView::syncOrbPosition);
    }
}

void ChatView::onToolStart(qulonglong call_idx, const QString& description, const QString& command) {
    if (!active_turn_.event_strip) return;
    startNewSegmentIfNeeded();
    if (in_reasoning_) {
        reasoning_ms_ += reasoning_timer_.elapsed();
        in_reasoning_ = false;
    }
    if (active_turn_.active_reasoning_label) {
        // Always flush the FULL segment text at segment end. Live renders only
        // show the tail paragraph (clutter prevention) and the render throttle
        // consumes reasoning_dirty, so gating the flush on dirty would leave
        // the node stuck showing just the last paragraph.
        active_turn_.reasoning_dirty = false;
        active_turn_.active_reasoning_label->setText(active_turn_.active_reasoning_text.trimmed());
        applyReasoningTracePolicy(active_turn_.active_reasoning_label,
                                  active_turn_.react_drawer && active_turn_.react_drawer->isVisible());
    }
    reasoning_render_throttle_.stop();
    // Close current reasoning node so subsequent reasoning after this tool creates a new timeline entry
    active_turn_.active_reasoning_label = nullptr;
    active_turn_.active_reasoning_text.clear();
    ++tool_call_count_;

    const QString ts = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    auto* card = new ToolCallCard(theme_, description, command, ts, active_turn_.react_drawer);
    active_turn_.timeline_layout->addWidget(card);
    active_tools_.insert(call_idx, card);
    if (active_turn_.event_chevron) {
        active_turn_.event_chevron->show();
    }

    const QString label = !description.trimmed().isEmpty() ? description.trimmed() : command.simplified().left(48);
    active_turn_.event_strip->setText(label);
    static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(true);
    active_turn_.event_row->show();
    active_turn_.event_orb_anchor->show();
    if (active_turn_.prose && active_prose_raw_.isEmpty()) {
        active_turn_.prose->hide();
    }

    if (orb_->state() != OrbState::ToolCalling) {
        if (orb_->state() == OrbState::Vanished) {
            snap_orb_on_layout_ = true;
        }
        orb_->setState(OrbState::ToolCalling);
    }
    orb_->onTokenChunk();
    syncOrbPosition();
    if (snap_orb_on_layout_) {
        QTimer::singleShot(0, this, &ChatView::syncOrbPosition);
    }
    scrollToBottom();
}

void ChatView::onToolUpdate(qulonglong call_idx, const QString& description, const QString& command) {
    if (auto card = active_tools_.value(call_idx)) {
        card->updateMeta(description, command);
    }
    if (active_turn_.event_strip && orb_->state() == OrbState::ToolCalling) {
        const QString label = !description.trimmed().isEmpty() ? description.trimmed() : command.simplified().left(48);
        if (!label.isEmpty()) {
            active_turn_.event_strip->setText(label);
        }
        orb_->onTokenChunk();
    }
}

void ChatView::onToolOutput(qulonglong call_idx, const QString& chunk) {
    if (auto card = active_tools_.value(call_idx)) {
        card->appendOutput(chunk);
    }
}

void ChatView::onToolDiffs(qulonglong call_idx, const QVector<ToolDiffItem>& diffs) {
    if (auto card = active_tools_.value(call_idx)) {
        card->setDiffs(diffs);
    }
}

void ChatView::onToolEnd(qulonglong call_idx, bool ok) {
    if (auto card = active_tools_.value(call_idx)) {
        card->setFinished(ok);
    }
    if (active_turn_.event_strip) {
        active_turn_.event_strip->setText(QStringLiteral("Processing tool output..."));
    }
}

void ChatView::onOutsideWorkspaceConfirmRequested(quint64 request_id,
                                                  const QString& action,
                                                  const QString& path,
                                                  const QString& workspace) {
    if (is_empty_mode_) {
        setLayoutEmptyMode(false);
    }
    QWidget* parent_w = active_turn_.container ? active_turn_.container.data() : thread_container_;
    auto* card = new OutsideWorkspaceConfirmCard(theme_, request_id, action, path, workspace, parent_w);
    pending_confirm_cards_.insert(request_id, card);
    card->setCoTDrawerTarget(active_turn_.react_drawer.data(), active_turn_.timeline_layout);
    connect(card, &OutsideWorkspaceConfirmCard::decisionMade, this,
            [this](quint64 rid, bool approved, bool allow_in_thread) {
        pending_confirm_cards_.remove(rid);
        if (approved && active_turn_.event_strip && is_generating_) {
            active_turn_.event_strip->setText(QStringLiteral("Running tool..."));
            static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(true);
        } else if (!approved && pending_confirm_cards_.isEmpty()
                   && active_turn_.event_strip && is_generating_) {
            static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(false);
            active_turn_.event_strip->setText(QStringLiteral("Confirmation denied"));
        }
        if (active_turn_.event_chevron && active_turn_.timeline_layout
            && active_turn_.timeline_layout->count() > 0) {
            active_turn_.event_chevron->show();
        }
        emit outsideWorkspaceConfirmResolved(rid, approved, allow_in_thread);
    });

    if (active_turn_.confirm_layout) {
        active_turn_.confirm_layout->addWidget(card);
    } else if (thread_layout_) {
        thread_layout_->insertWidget(thread_layout_->count() - 1, card);
    }

    if (active_turn_.event_strip) {
        static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(false);
        active_turn_.event_strip->setText(QStringLiteral("Waiting for confirmation..."));
        active_turn_.event_row->show();
    }
    scrollToBottom();
    QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
}

void ChatView::resolveOutsideWorkspaceConfirmFromRemote(quint64 request_id,
                                                        bool approved,
                                                        bool allow_in_thread) {
    auto card = pending_confirm_cards_.take(request_id);
    if (!card) {
        return;
    }
    const auto new_state = !approved
        ? OutsideWorkspaceConfirmCard::State::Denied
        : (allow_in_thread
            ? OutsideWorkspaceConfirmCard::State::AllowedThread
            : OutsideWorkspaceConfirmCard::State::AllowedCall);
    card->resolve(new_state, false);
    if (approved && pending_confirm_cards_.isEmpty() && active_turn_.event_strip && is_generating_) {
        active_turn_.event_strip->setText(QStringLiteral("Running tool..."));
        static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(true);
    }
    if (active_turn_.event_chevron && active_turn_.timeline_layout
        && active_turn_.timeline_layout->count() > 0) {
        active_turn_.event_chevron->show();
    }
}

void ChatView::onProseStart() {
    has_emitted_prose_ = true;
    if (in_reasoning_) {
        reasoning_ms_ += reasoning_timer_.elapsed();
        in_reasoning_ = false;
    }
    if (active_turn_.event_strip) {
        static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(false);
        active_turn_.event_orb_anchor->hide();
        if (active_turn_.active_reasoning_label) {
            // Always flush the FULL segment text at segment end. Live renders only
            // show the tail paragraph (clutter prevention) and the render throttle
            // consumes reasoning_dirty, so gating the flush on dirty would leave
            // the node stuck showing just the last paragraph.
            active_turn_.reasoning_dirty = false;
            active_turn_.active_reasoning_label->setText(active_turn_.active_reasoning_text.trimmed());
            applyReasoningTracePolicy(active_turn_.active_reasoning_label,
                                      active_turn_.react_drawer && active_turn_.react_drawer->isVisible());
        }
        reasoning_render_throttle_.stop();
        active_turn_.active_reasoning_label = nullptr;
        active_turn_.active_reasoning_text.clear();
        if (active_turn_.react_drawer) {
            active_turn_.react_drawer->hide();
        }
        if (active_turn_.event_chevron) {
            active_turn_.event_chevron->setText(QStringLiteral("›"));
        }
        const bool has_timeline_items = active_turn_.timeline_layout && active_turn_.timeline_layout->count() > 0;
        QStringList parts;
        if (reasoning_ms_ > 300) {
            parts << QStringLiteral("Thought for %1s").arg(std::max<qint64>(1, reasoning_ms_ / 1000));
        } else if (reasoning_ms_ > 0 || (has_timeline_items && tool_call_count_ == 0)) {
            parts << QStringLiteral("Thought");
        }
        if (tool_call_count_ > 0) {
            parts << QStringLiteral("%1 tool %2").arg(tool_call_count_).arg(tool_call_count_ == 1 ? QStringLiteral("call") : QStringLiteral("calls"));
        }
        if (parts.isEmpty()) {
            active_turn_.event_row->hide();
            if (active_turn_.event_chevron) active_turn_.event_chevron->hide();
        } else {
            active_turn_.event_strip->setText(parts.join(QStringLiteral(" · ")));
            if (active_turn_.event_chevron) active_turn_.event_chevron->show();
            active_turn_.event_row->show();
        }
    }
    if (active_turn_.prose) {
        active_turn_.prose->show();
    }
    prose_streaming_active_ = true;
    orb_->setState(OrbState::Vanished);
    syncOrbPosition();
}

void ChatView::onProseDelta(const QString& delta) {
    if (!active_turn_.prose) return;
    if (!prose_streaming_active_) {
        onProseStart();
    }
    has_emitted_prose_ = true;
    active_prose_raw_ += delta;
    render_dirty_ = true;
    // Scale render throttle with document length so long responses never stall Chromium.
    const qsizetype len = active_prose_raw_.size();
    const int interval = (len > 12000) ? 110 : ((len > 4000) ? 65 : 36);
    if (render_throttle_.interval() != interval) {
        render_throttle_.setInterval(interval);
    }
    if (!render_throttle_.isActive()) {
        flushMarkdownRender();
        render_throttle_.start();
    }
    active_turn_.prose->pulseStreamingOrb(live_server_tps_);
}

void ChatView::flushMarkdownRender() {
    if (!render_dirty_ || !active_turn_.prose) return;
    render_dirty_ = false;
    active_turn_.prose->setMarkdownContent(active_prose_raw_, theme_->palette(), true);
    if (orb_ && orb_->state() != OrbState::Vanished) {
        syncOrbPosition();
    }
}

void ChatView::onProseEnd() {
    prose_streaming_active_ = false;
    render_throttle_.stop();
    render_dirty_ = false;
    if (active_turn_.prose && !active_prose_raw_.contains(QStringLiteral("```"))) {
        active_turn_.prose->setMarkdownContent(active_prose_raw_, theme_->palette(), false);
    }
}

void ChatView::finalizeActiveTurnVisuals(double tps, bool show_action_bar) {
    finalizeActiveSegmentProse();
    if (in_reasoning_) {
        reasoning_ms_ += reasoning_timer_.elapsed();
        in_reasoning_ = false;
    }
    if (active_turn_.event_strip) {
        static_cast<ShimmerStripButton*>(active_turn_.event_strip.data())->setShimmerActive(false);
        active_turn_.event_orb_anchor->hide();
        if (active_turn_.active_reasoning_label) {
            // Always flush the FULL segment text at segment end. Live renders only
            // show the tail paragraph (clutter prevention) and the render throttle
            // consumes reasoning_dirty, so gating the flush on dirty would leave
            // the node stuck showing just the last paragraph.
            active_turn_.reasoning_dirty = false;
            active_turn_.active_reasoning_label->setText(active_turn_.active_reasoning_text.trimmed());
            applyReasoningTracePolicy(active_turn_.active_reasoning_label,
                                      active_turn_.react_drawer && active_turn_.react_drawer->isVisible());
        }
        reasoning_render_throttle_.stop();
        active_turn_.active_reasoning_label = nullptr;
        active_turn_.active_reasoning_text.clear();
        if (active_turn_.react_drawer) {
            active_turn_.react_drawer->hide();
        }
        const bool has_timeline_items = active_turn_.timeline_layout && active_turn_.timeline_layout->count() > 0;
        QStringList parts;
        if (reasoning_ms_ > 300) {
            parts << QStringLiteral("Thought for %1s").arg(std::max<qint64>(1, reasoning_ms_ / 1000));
        } else if (reasoning_ms_ > 0 || (has_timeline_items && tool_call_count_ == 0)) {
            parts << QStringLiteral("Thought");
        }
        if (tool_call_count_ > 0) {
            parts << QStringLiteral("%1 tool %2").arg(tool_call_count_).arg(tool_call_count_ == 1 ? QStringLiteral("call") : QStringLiteral("calls"));
        }
        if (parts.isEmpty()) {
            active_turn_.event_row->hide();
            if (active_turn_.event_chevron) active_turn_.event_chevron->hide();
        } else {
            active_turn_.event_strip->setText(parts.join(QStringLiteral(" · ")));
            if (active_turn_.event_chevron) active_turn_.event_chevron->show();
            active_turn_.event_row->show();
        }
    }
    if (active_turn_.container) {
        active_turn_.container->setProperty("raw_text", full_turn_prose_raw_);
    }
    if (show_action_bar) {
        if (active_turn_.speed_label) {
            active_turn_.speed_label->setText(tps > 0.1
                ? QStringLiteral("%1 t/s").arg(tps, 0, 'f', 1)
                : QStringLiteral("-- t/s"));
        }
        if (active_turn_.action_bar) {
            active_turn_.action_bar->show();
        }
    }
}

void ChatView::onTurnFinished(double tps) {
    denyPendingConfirmCards();
    is_generating_ = false;
    queued_steering_previews_.clear();
    queued_steering_files_.clear();
    if (queued_steering_banner_) {
        queued_steering_banner_->hide();
    }
    finalizeActiveTurnVisuals(tps, true);
    orb_->setState(OrbState::Vanished);
    active_turn_ = {};
    active_tools_.clear();
}

void ChatView::onCompactStart(const QString& reason) {
    if (is_empty_mode_) return;
    if (active_turn_.container) {
        finalizeActiveTurnVisuals(0.0, false);
    }
    if (compact_row_) {
        compact_row_->hide();
        compact_row_->deleteLater();
        compact_row_.clear();
        compact_orb_anchor_.clear();
        compact_dot_.clear();
        compact_strip_.clear();
        compact_time_.clear();
    }
    const auto& pal = theme_->palette();

    QWidget* parent_w = active_turn_.container ? active_turn_.container.data() : thread_container_;
    auto* row = new QWidget(parent_w);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(0, 2, 4, 2);
    h->setSpacing(6);

    auto* orb_anchor = new QWidget(row);
    orb_anchor->setFixedSize(26, 26);
    h->addWidget(orb_anchor);

    auto* dot = new DotWidget(pal.compactingColor, row);
    dot->hide();
    h->addWidget(dot);

    const QString label = reason.trimmed().isEmpty()
        ? QStringLiteral("Compacting context")
        : QStringLiteral("Compacting context (%1)").arg(reason.trimmed());
    auto* strip = new ShimmerStripButton(theme_, label, row);
    strip->setFlat(true);
    strip->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; text-align: left; padding: 0; "
        "font-size: 13px; font-weight: 400; color: %1; }"
    ).arg(pal.textSecondary.name()));
    strip->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    strip->setShimmerActive(true);
    h->addWidget(strip);
    h->addStretch(1);

    auto* time_lbl = new QLabel(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), row);
    time_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; font-family: monospace; font-size: 10.5px; color: %1;"
    ).arg(pal.textMuted.name()));
    h->addWidget(time_lbl);

    if (active_turn_.segments_layout) {
        active_turn_.segments_layout->addWidget(row);
    } else {
        thread_layout_->insertWidget(thread_layout_->count() - 1, row);
    }

    compact_row_ = row;
    compact_orb_anchor_ = orb_anchor;
    compact_dot_ = dot;
    compact_strip_ = strip;
    compact_time_ = time_lbl;
    compact_timer_.restart();

    orb_->setState(OrbState::Compacting);
    QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
    scrollToBottom();
}

void ChatView::onCompactToken() {
    if (orb_ && orb_->state() == OrbState::Compacting) {
        orb_->onTokenChunk();
    }
}

void ChatView::onCompactEnd() {
    if (compact_strip_) {
        static_cast<ShimmerStripButton*>(compact_strip_.data())->setShimmerActive(false);
        const qint64 secs = std::max<qint64>(1, compact_timer_.elapsed() / 1000);
        compact_strip_->setText(QStringLiteral("Compacted context · %1s").arg(secs));
    }
    if (compact_orb_anchor_) {
        compact_orb_anchor_->hide();
    }
    if (compact_dot_) {
        compact_dot_->show();
    }
    if (is_generating_) {
        orb_->setState(OrbState::Prefill);
        QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
    } else {
        orb_->setState(OrbState::Vanished);
    }
}

QWidget* ChatView::appendCompactionDivider(const QString& summary, const QString& reason, int covered_count, const QString& compacted_at) {
    if (!thread_layout_) return nullptr;
    const auto& pal = theme_->palette();

    auto* row = new QWidget(thread_container_);
    auto* v = new QVBoxLayout(row);
    v->setContentsMargins(32, 4, 4, 4);
    v->setSpacing(0);

    QString head = QStringLiteral("Compacted %1 message%2")
                       .arg(covered_count)
                       .arg(covered_count == 1 ? QString() : QStringLiteral("s"));
    if (!reason.trimmed().isEmpty()) {
        head += QStringLiteral(" · ") + reason.trimmed();
    }

    auto* title_lbl = new QLabel(head, row);
    title_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; font-family: monospace; font-size: 10.5px; color: %1;"
    ).arg(pal.textSecondary.name()));

    int nl = summary.indexOf(QLatin1Char('\n'));
    QString snippet = (nl >= 0 ? summary.left(nl) : summary).trimmed();
    if (snippet.length() > 96) {
        snippet = snippet.left(96) + QStringLiteral("…");
    }
    QString meta = compacted_at.isEmpty() ? QStringLiteral("compacted") : compacted_at;
    if (!snippet.isEmpty()) {
        meta += QStringLiteral(" · ") + snippet;
    }

    auto* meta_lbl = new QLabel(meta, row);
    meta_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; font-family: monospace; font-size: 10.5px; color: %1;"
    ).arg(pal.textMuted.name()));

    if (!summary.isEmpty()) {
        title_lbl->setToolTip(summary);
        meta_lbl->setToolTip(summary);
    }

    v->addWidget(title_lbl);
    v->addWidget(meta_lbl);
    thread_layout_->insertWidget(thread_layout_->count() - 1, row);
    return row;
}

void ChatView::onCompacted(const QString& summary, const QString& reason, int covered_count, const QString& compacted_at) {
    if (is_empty_mode_) return;
    const bool was_generating = is_generating_;
    size_t saved_uidx = 0;
    QString saved_user_text;
    QStringList saved_user_images;
    if (active_turn_.container) {
        saved_uidx = active_turn_.user_turn_idx;
        saved_user_text = active_turn_.user_text;
        saved_user_images = active_turn_.user_images;
        finalizeActiveTurnVisuals(live_server_tps_, false);
    }
    // Replace the transient "Compacting / Compacted context · Xs" row in place so we
    // never show two stacked compaction notices or shift it below post-compaction prose.
    int insert_idx = -1;
    if (compact_row_) {
        if (thread_layout_) {
            insert_idx = thread_layout_->indexOf(compact_row_);
            thread_layout_->removeWidget(compact_row_);
        }
        compact_row_->hide();
        compact_row_->deleteLater();
        compact_row_.clear();
        compact_orb_anchor_.clear();
        compact_dot_.clear();
        compact_strip_.clear();
        compact_time_.clear();
    }
    QWidget* divider = appendCompactionDivider(summary, reason, covered_count, compacted_at);
    if (divider && thread_layout_ && insert_idx >= 0) {
        thread_layout_->removeWidget(divider);
        thread_layout_->insertWidget(insert_idx, divider);
    }
    if (was_generating) {
        beginAssistantTurnOnly(saved_uidx, saved_user_text, saved_user_images);
    }
    scrollToBottom();
}

void ChatView::onErrorNotice(const QString& text) {
    if (active_turn_.event_strip) {
        active_turn_.event_strip->setText(text);
        active_turn_.event_row->show();
    }
}

QWidget* ChatView::appendSystemEventRow(const QString& text, const QString& timestamp) {
    if (!thread_layout_ || text.trimmed().isEmpty()) return nullptr;
    auto* row = new SystemEventRow(theme_, text, timestamp, thread_container_);
    thread_layout_->insertWidget(thread_layout_->count() - 1, row);
    return row;
}

void ChatView::onSystemEvent(const QString& text, const QString& timestamp) {
    if (text.trimmed().isEmpty()) return;
    if (is_empty_mode_) {
        setLayoutEmptyMode(false);
    }
    const bool was_generating = is_generating_;
    render_throttle_.stop();
    render_dirty_ = false;
    reasoning_render_throttle_.stop();
    active_tools_.clear();

    if (active_turn_.container) {
        const bool empty_turn = !has_emitted_prose_
            && active_prose_raw_.isEmpty()
            && full_turn_prose_raw_.isEmpty()
            && reasoning_ms_ == 0
            && !in_reasoning_
            && tool_call_count_ == 0
            && !active_turn_.active_reasoning_label
            && (!active_turn_.timeline_layout || active_turn_.timeline_layout->count() == 0);
        if (empty_turn) {
            QWidget* orphan = active_turn_.container.data();
            thread_layout_->removeWidget(orphan);
            orphan->hide();
            orphan->deleteLater();
        } else {
            finalizeActiveTurnVisuals(0.0, false);
        }
        active_turn_ = {};
    }
    const QString ts = timestamp.trimmed().isEmpty()
        ? QTime::currentTime().toString(QStringLiteral("HH:mm:ss"))
        : timestamp.trimmed();
    appendSystemEventRow(text, ts);
    if (was_generating) {
        beginSystemEventTurn();
        if (composer_) {
            composer_->setGenerating(true);
        }
    }
    scrollToBottom(true);
}

void ChatView::onDreamStart() {
    if (is_dreaming_ && dream_row_) {
        dream_timer_.restart();
        if (dream_strip_) {
            dream_strip_->setText(QStringLiteral("Dreaming..."));
            static_cast<ShimmerStripButton*>(dream_strip_.data())->setShimmerActive(true);
        }
        if (dream_dot_) dream_dot_->hide();
        if (dream_orb_anchor_) dream_orb_anchor_->show();
        if (dream_time_) {
            dream_time_->setText(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")));
        }
        orb_->setState(OrbState::Dreaming);
        QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
        return;
    }

    is_dreaming_ = true;
    dream_timer_.restart();

    if (is_empty_mode_) {
        orb_->setState(OrbState::Dreaming);
        QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
        return;
    }

    // Collapse consecutive back-to-back dream rows into a single notice.
    if (dream_row_ && thread_layout_ && thread_layout_->count() >= 2) {
        QWidget* last_w = thread_layout_->itemAt(thread_layout_->count() - 2)->widget();
        if (last_w == dream_row_.data()) {
            thread_layout_->removeWidget(dream_row_);
            dream_row_->hide();
            dream_row_->deleteLater();
            dream_row_.clear();
            dream_orb_anchor_.clear();
            dream_dot_.clear();
            dream_strip_.clear();
            dream_time_.clear();
        }
    }

    const auto& pal = theme_->palette();
    auto* row = new QWidget(thread_container_);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(0, 2, 4, 2);
    h->setSpacing(6);

    auto* orb_anchor = new QWidget(row);
    orb_anchor->setFixedSize(26, 26);
    h->addWidget(orb_anchor);

    auto* dot = new DotWidget(pal.dreamColor, row);
    dot->hide();
    h->addWidget(dot);

    auto* strip = new ShimmerStripButton(theme_, QStringLiteral("Dreaming..."), row);
    strip->setFlat(true);
    strip->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; text-align: left; padding: 0; "
        "font-size: 13px; font-weight: 400; color: %1; }"
    ).arg(pal.textSecondary.name()));
    strip->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    strip->setShimmerActive(true);
    h->addWidget(strip);
    h->addStretch(1);

    auto* time_lbl = new QLabel(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), row);
    time_lbl->setStyleSheet(QStringLiteral(
        "background: transparent; font-family: monospace; font-size: 10.5px; color: %1;"
    ).arg(pal.textMuted.name()));
    h->addWidget(time_lbl);

    if (active_turn_.segments_layout) {
        active_turn_.segments_layout->addWidget(row);
    } else {
        thread_layout_->insertWidget(thread_layout_->count() - 1, row);
    }

    dream_row_ = row;
    dream_orb_anchor_ = orb_anchor;
    dream_dot_ = dot;
    dream_strip_ = strip;
    dream_time_ = time_lbl;

    orb_->setState(OrbState::Dreaming);
    QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
    scrollToBottom();
}

void ChatView::onDreamStatus(const QString& status) {
    if (!is_dreaming_ || status.trimmed().isEmpty()) return;
    if (dream_strip_) {
        dream_strip_->setText(status.trimmed());
    }
}

void ChatView::onDreamToken() {
    if (orb_ && is_dreaming_) {
        orb_->onTokenChunk();
    }
}

void ChatView::onDreamEnd() {
    is_dreaming_ = false;
    if (dream_strip_) {
        static_cast<ShimmerStripButton*>(dream_strip_.data())->setShimmerActive(false);
        const qint64 secs = std::max<qint64>(1, dream_timer_.elapsed() / 1000);
        dream_strip_->setText(QStringLiteral("Dreamed · %1s").arg(secs));
    }
    if (dream_orb_anchor_) {
        dream_orb_anchor_->hide();
    }
    if (dream_dot_) {
        dream_dot_->show();
    }
    if (is_empty_mode_) {
        orb_->setState(OrbState::Resting);
        QTimer::singleShot(10, this, &ChatView::syncOrbPosition);
    } else {
        orb_->setState(is_generating_ ? OrbState::Prefill : OrbState::Vanished);
    }
}

void ChatView::syncOrbPosition() {
    if (!orb_) return;
    if (is_empty_mode_) {
        const QPoint center = hero_orb_anchor_->mapTo(this, hero_orb_anchor_->rect().center());
        orb_->setTargetPosition(center, false);
        return;
    }

    auto placeOrbInScrollViewport = [&](const QPoint& center, bool snap) {
        if (!scroll_area_ || !scroll_area_->viewport()) {
            orb_->setTargetPosition(center, snap);
            return;
        }
        const QRect vp_rect(
            scroll_area_->viewport()->mapTo(this, QPoint(0, 0)),
            scroll_area_->viewport()->size()
        );
        const bool in_vp = center.y() >= vp_rect.top() && center.y() <= vp_rect.bottom();
        if (in_vp) {
            if (!orb_->isVisible()) {
                orb_->show();
                orb_->raise();
            }
            orb_->setTargetPosition(center, snap);
        } else {
            orb_->hide();
        }
    };

    const OrbState st = orb_->state();
    if (st == OrbState::Compacting) {
        if (compact_orb_anchor_ && compact_orb_anchor_->isVisible()) {
            const QPoint center = compact_orb_anchor_->mapTo(this, compact_orb_anchor_->rect().center());
            placeOrbInScrollViewport(center, false);
        }
        return;
    }
    if (st == OrbState::Dreaming) {
        if (dream_orb_anchor_ && dream_orb_anchor_->isVisible()) {
            const QPoint center = dream_orb_anchor_->mapTo(this, dream_orb_anchor_->rect().center());
            placeOrbInScrollViewport(center, false);
        }
        return;
    }
    if (!active_turn_.prose) return;
    if (st == OrbState::Prefill || st == OrbState::Reasoning || st == OrbState::ToolCalling) {
        if (active_turn_.event_orb_anchor && active_turn_.event_orb_anchor->isVisible()) {
            const QPoint center = active_turn_.event_orb_anchor->mapTo(this, active_turn_.event_orb_anchor->rect().center());
            const bool laid_out = active_turn_.event_orb_anchor->height() > 0 && center.y() > 0;
            const bool snap = snap_orb_on_layout_ && laid_out;
            if (snap) {
                snap_orb_on_layout_ = false;
            }
            placeOrbInScrollViewport(center, snap);
        }
    } else if (st == OrbState::Streaming && !prose_streaming_active_) {
        if (active_turn_.prose->hasCursorPos()) {
            const QPointF cp = active_turn_.prose->lastCursorPos();
            const QPoint cursor_center = active_turn_.prose->mapTo(
                this, QPoint(qRound(cp.x()) + 10, qRound(cp.y()))
            );
            placeOrbInScrollViewport(cursor_center, false);
        }
    }
}

void ChatView::scrollToBottom(bool smooth) {
    auto_scroll_enabled_ = true;
    QScrollBar* sb = scroll_area_->verticalScrollBar();
    const int target = sb->maximum();
    if (!smooth) {
        smooth_scroll_timer_.stop();
        programmatic_scroll_ = true;
        sb->setValue(target);
        programmatic_scroll_ = false;
        scroll_pos_ = static_cast<double>(sb->value());
        return;
    }
    if (sb->value() < target && !smooth_scroll_timer_.isActive()) {
        scroll_pos_ = static_cast<double>(sb->value());
        smooth_scroll_timer_.start();
    }
}

void ChatView::tickSmoothScroll() {
    QScrollBar* sb = scroll_area_->verticalScrollBar();
    const int target = sb->maximum();
    if (!auto_scroll_enabled_ || std::abs(static_cast<double>(target) - scroll_pos_) <= 1.0) {
        programmatic_scroll_ = true;
        if (auto_scroll_enabled_) {
            sb->setValue(target);
        }
        programmatic_scroll_ = false;
        scroll_pos_ = static_cast<double>(sb->value());
        smooth_scroll_timer_.stop();
        return;
    }
    constexpr double dt = 0.016;
    scroll_pos_ += (static_cast<double>(target) - scroll_pos_) * (1.0 - std::exp(-14.0 * dt));
    programmatic_scroll_ = true;
    sb->setValue(static_cast<int>(std::round(scroll_pos_)));
    programmatic_scroll_ = false;
}

void ChatView::scheduleOrbSync(bool snap) {
    if (snap) {
        orb_sync_snap_ = true;
    }
    if (!orb_sync_timer_.isActive()) {
        orb_sync_timer_.start();
    }
}

void ChatView::relayoutAfterWindowChange() {
    relayout_timer_.start();
}

void ChatView::updateVisibleProseState() {
    if (!scroll_area_ || !thread_container_) return;
    const QRect vp = scroll_area_->viewport()->rect();
    // Active window: the viewport plus one viewport of margin above and below,
    // so pages are unfrozen before they scroll into view.
    const QRect window(vp.left(), vp.top() - vp.height(), vp.width(), vp.height() * 3);

    const auto browsers = thread_container_->findChildren<AutoHeightProseBrowser*>();
    for (AutoHeightProseBrowser* browser : browsers) {
        if (!browser || !browser->isVisible()) continue;
        // The actively streaming turn always stays active.
        bool near = (active_turn_.prose.data() == browser);
        if (!near) {
            const QPoint tl = browser->mapTo(scroll_area_->viewport(), QPoint(0, 0));
            const QRect r(tl, browser->size());
            // Height not established yet (fresh/unsynced): treat as near so it
            // can render and report a real height instead of deadlocking frozen.
            near = (r.height() <= 0) || r.intersects(window);
        }
        if (near) {
            browser->setSuspended(false);
            if (browser->needsHeightSync()) {
                browser->syncHeight();
            }
        } else {
            browser->setSuspended(true);
        }
    }
}

void ChatView::buildReactDrawerContents(QWidget* drawer, QVBoxLayout* timeline_layout,
                                        const QVector<ReActEventItem>& events) {
    for (const auto& ev : events) {
        if (ev.isTool) {
            auto* card = new ToolCallCard(theme_, ev.title, ev.command, ev.timestamp, drawer);
            if (!ev.output.isEmpty()) {
                card->appendOutput(ev.output);
            }
            if (!ev.diffs.isEmpty()) {
                card->setDiffs(ev.diffs);
            }
            card->setFinished(ev.ok);
            timeline_layout->addWidget(card);
        } else {
            auto* th_body = appendThoughtTimelineNode(drawer, timeline_layout, ev.title, ev.output);
            applyReasoningTracePolicy(th_body, false);
        }
    }
}

void ChatView::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    updateVisibleProseState();
    relayout_timer_.start();
    scheduleOrbSync(true);
}

void ChatView::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    relayout_timer_.stop();
    smooth_scroll_timer_.stop();
    if (thread_container_) {
        const auto browsers = thread_container_->findChildren<AutoHeightProseBrowser*>();
        for (AutoHeightProseBrowser* browser : browsers) {
            if (browser) {
                browser->setSuspended(true);
            }
        }
    }
}

void ChatView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    scheduleOrbSync(false);
}

void ChatView::keyPressEvent(QKeyEvent* event) {
    if (event && !event->text().isEmpty() &&
        !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) &&
        composer_ && composer_->isVisible()) {
        composer_->forwardKeyPress(event);
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

bool ChatView::eventFilter(QObject* watched, QEvent* event) {
    if (watched == scroll_area_->viewport() && event->type() == QEvent::Resize) {
        scheduleOrbSync(false);
    }
    return QWidget::eventFilter(watched, event);
}

void ChatView::applyTheme() {
    const auto& pal = theme_->palette();
    setStyleSheet(QStringLiteral("ChatView { background-color: %1; }").arg(pal.windowBg.name()));
    scroll_area_->setStyleSheet(QStringLiteral("QScrollArea, QScrollArea > QWidget > QWidget { background: transparent; }"));
    greeting_label_->setStyleSheet(QStringLiteral("font-size: 26px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
    if (queued_steering_banner_) {
        queued_steering_banner_->setStyleSheet(QStringLiteral(
            "#queuedSteeringBanner { background-color: %1; border: 1px solid %2; border-radius: 9px; }"
            "#queuedSteeringBanner QLabel { color: %3; font-size: 12px; background: transparent; border: none; }"
            "#queuedSteeringBanner QPushButton { background-color: transparent; color: %3; border: 1px solid %2; "
            "border-radius: 6px; padding: 2px 8px; font-size: 11px; font-weight: 500; }"
            "#queuedSteeringBanner QPushButton:hover { background-color: %4; color: %5; }"
        ).arg(pal.surfaceBg.name(), pal.borderSubtle.name(), pal.textSecondary.name(),
              pal.hoverBg.name(), pal.textPrimary.name()));
    }
}

ChatView::~ChatView() {
    stopActiveTts(true);
}

void ChatView::setTtsSupported(bool supported) {
    tts_supported_ = supported;
    if (!supported) {
        stopActiveTts(true);
    }
    for (int i = tts_buttons_.size() - 1; i >= 0; --i) {
        if (auto* btn = tts_buttons_[i].data()) {
            btn->setVisible(supported);
        } else {
            tts_buttons_.removeAt(i);
        }
    }
}

void ChatView::updateTtsButtonVisual(QPushButton* btn, TtsPlaybackState state) {
    if (!btn || !theme_) return;
    const auto& pal = theme_->palette();
    switch (state) {
    case TtsPlaybackState::Idle:
        btn->setIcon(makeActionIcon(ActionIcon::Play, pal.textMuted));
        btn->setToolTip(QStringLiteral("Read aloud"));
        break;
    case TtsPlaybackState::Loading:
        btn->setIcon(makeActionIcon(ActionIcon::Stop, pal.accentFg));
        btn->setToolTip(QStringLiteral("Synthesizing speech… (click to cancel)"));
        break;
    case TtsPlaybackState::Playing:
        btn->setIcon(makeActionIcon(ActionIcon::Stop, pal.accentFg));
        btn->setToolTip(QStringLiteral("Stop playback"));
        break;
    }
}

void ChatView::stopActiveTts(bool cancel_remote) {
    if (cancel_remote && active_tts_request_id_ != 0 && tts_state_ == TtsPlaybackState::Loading) {
        emit cancelTtsRequested(active_tts_request_id_);
    }
    if (tts_audio_sink_) {
        QObject::disconnect(tts_audio_sink_.get(), nullptr, this, nullptr);
        tts_audio_sink_->stop();
        // Defer deletion until the current event-loop / audio-backend signal unwinds.
        tts_audio_sink_.release()->deleteLater();
    }
    if (tts_audio_buffer_) {
        tts_audio_buffer_->close();
        tts_audio_buffer_.reset();
    }
    if (active_tts_btn_) {
        updateTtsButtonVisual(active_tts_btn_, TtsPlaybackState::Idle);
    }
    active_tts_btn_.clear();
    active_tts_request_id_ = 0;
    tts_state_ = TtsPlaybackState::Idle;
}

void ChatView::onTtsAudioReady(quint64 request_id, const QByteArray& wav_data) {
    if (request_id != active_tts_request_id_ || !active_tts_btn_) {
        return;
    }

    QAudioFormat fmt;
    int data_offset = 0;
    int data_size = 0;
    if (!parseWavPcm(wav_data, fmt, data_offset, data_size)) {
        onTtsFailed(request_id, QStringLiteral("Unsupported or invalid WAV audio from server."));
        return;
    }

    const QByteArray pcm_data = wav_data.mid(data_offset, data_size);
    tts_audio_buffer_ = std::make_unique<QBuffer>();
    tts_audio_buffer_->setData(pcm_data);
    tts_audio_buffer_->open(QIODevice::ReadOnly);

    const QAudioDevice dev = QMediaDevices::defaultAudioOutput();
    if (dev.isNull()) {
        onTtsFailed(request_id, QStringLiteral("No audio output device available."));
        return;
    }

    tts_audio_sink_ = std::make_unique<QAudioSink>(dev, fmt);
    connect(tts_audio_sink_.get(), &QAudioSink::stateChanged, this, [this, request_id](QAudio::State state) {
        if (request_id != active_tts_request_id_) return;
        if (state == QAudio::IdleState || state == QAudio::StoppedState) {
            stopActiveTts(false);
        }
    }, Qt::QueuedConnection);

    tts_state_ = TtsPlaybackState::Playing;
    updateTtsButtonVisual(active_tts_btn_, TtsPlaybackState::Playing);
    tts_audio_sink_->start(tts_audio_buffer_.get());
}

void ChatView::onTtsFailed(quint64 request_id, const QString& error) {
    if (request_id != active_tts_request_id_) {
        return;
    }
    QPointer<QPushButton> btn = active_tts_btn_;
    stopActiveTts(false);
    if (btn && !error.isEmpty()) {
        btn->setToolTip(error);
        QTimer::singleShot(3000, btn, [this, btn]() {
            if (btn && active_tts_btn_ != btn) {
                btn->setToolTip(QStringLiteral("Read aloud"));
            }
        });
    }
}

} // namespace ciel::studio
