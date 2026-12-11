#include "ui/theme_manager.hpp"

#include <QApplication>
#include <QPalette>
#include <QSettings>
#include <QStyleHints>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

ThemeManager::ThemeManager(QObject* parent)
    : QObject(parent) {
    system_highlight_ = detectSystemHighlight();

    QSettings settings;
    const int saved_pref = settings.value(QStringLiteral("appearance/theme"), static_cast<int>(ThemePreference::Auto)).toInt();
    if (saved_pref >= static_cast<int>(ThemePreference::Auto) && saved_pref <= static_cast<int>(ThemePreference::Light)) {
        preference_ = static_cast<ThemePreference>(saved_pref);
    }
    const int saved_acc = settings.value(QStringLiteral("appearance/accent"), static_cast<int>(AccentPreset::System)).toInt();
    if (saved_acc >= static_cast<int>(AccentPreset::System) && saved_acc <= static_cast<int>(AccentPreset::Amber)) {
        accent_preset_ = static_cast<AccentPreset>(saved_acc);
    }

    mode_ = resolveMode();

#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    if (qApp && qApp->styleHints()) {
        connect(qApp->styleHints(), &QStyleHints::colorSchemeChanged, this, [this](Qt::ColorScheme) {
            if (preference_ == ThemePreference::Auto) {
                const ThemeMode next = resolveMode();
                if (next != mode_) {
                    mode_ = next;
                    rebuildPalette();
                    emit themeChanged();
                }
            }
        });
    }
#endif
    rebuildPalette();
}

ThemeMode ThemeManager::resolveMode() const {
    if (preference_ == ThemePreference::Dark) return ThemeMode::Dark;
    if (preference_ == ThemePreference::Light) return ThemeMode::Light;
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    if (qApp && qApp->styleHints()) {
        if (qApp->styleHints()->colorScheme() == Qt::ColorScheme::Light) {
            return ThemeMode::Light;
        }
    }
#endif
    return ThemeMode::Dark;
}

void ThemeManager::setPreference(ThemePreference pref) {
    if (preference_ == pref && resolveMode() == mode_) return;
    preference_ = pref;
    QSettings settings;
    settings.setValue(QStringLiteral("appearance/theme"), static_cast<int>(preference_));
    const ThemeMode next = resolveMode();
    if (next != mode_) {
        mode_ = next;
        rebuildPalette();
        emit themeChanged();
    }
}

void ThemeManager::setMode(ThemeMode mode) {
    setPreference(mode == ThemeMode::Dark ? ThemePreference::Dark : ThemePreference::Light);
}

void ThemeManager::toggleMode() {
    setMode(mode_ == ThemeMode::Dark ? ThemeMode::Light : ThemeMode::Dark);
}

void ThemeManager::setAccentPreset(AccentPreset preset) {
    if (accent_preset_ == preset) return;
    accent_preset_ = preset;
    QSettings settings;
    settings.setValue(QStringLiteral("appearance/accent"), static_cast<int>(accent_preset_));
    rebuildPalette();
    emit themeChanged();
}

void ThemeManager::refreshSystemAccent() {
    const QColor detected = detectSystemHighlight();
    if (detected == system_highlight_) return;
    system_highlight_ = detected;
    if (accent_preset_ == AccentPreset::System) {
        rebuildPalette();
        emit themeChanged();
    }
}

QColor ThemeManager::detectSystemHighlight() const {
    if (qApp) {
        const QPalette sys_pal = qApp->palette();
        const QColor hl = sys_pal.color(QPalette::Active, QPalette::Highlight);
        if (hl.isValid() && hl.alpha() > 0 && hl != QColor(0, 0, 0)) {
            return hl;
        }
    }
    return QColor(61, 174, 233); // KDE Breeze Blue #3daee9 fallback
}

QColor ThemeManager::lerpColor(const QColor& a, const QColor& b, double t) noexcept {
    const double u = std::clamp(t, 0.0, 1.0);
    return QColor::fromRgbF(
        static_cast<float>(a.redF() + (b.redF() - a.redF()) * u),
        static_cast<float>(a.greenF() + (b.greenF() - a.greenF()) * u),
        static_cast<float>(a.blueF() + (b.blueF() - a.blueF()) * u),
        static_cast<float>(a.alphaF() + (b.alphaF() - a.alphaF()) * u)
    );
}

QColor ThemeManager::withAlpha(const QColor& c, double alpha01) noexcept {
    QColor out = c;
    out.setAlphaF(static_cast<float>(std::clamp(alpha01, 0.0, 1.0)));
    return out;
}

QColor ThemeManager::presetColor(AccentPreset preset, const QColor& system_highlight) {
    switch (preset) {
    case AccentPreset::System:
        return system_highlight.isValid() ? system_highlight : QColor(61, 174, 233);
    case AccentPreset::Breeze:
        return QColor(61, 174, 233); // #3daee9
    case AccentPreset::Violet:
        return QColor(142, 68, 173); // #8e44ad
    case AccentPreset::Emerald:
        return QColor(39, 174, 96); // #27ae60
    case AccentPreset::Amber:
        return QColor(230, 126, 34); // #e67e22
    }
    return QColor(61, 174, 233);
}

QString ThemeManager::presetName(AccentPreset preset) {
    switch (preset) {
    case AccentPreset::System:  return QStringLiteral("Auto (System)");
    case AccentPreset::Breeze:  return QStringLiteral("Breeze Blue");
    case AccentPreset::Violet:  return QStringLiteral("Plasma Violet");
    case AccentPreset::Emerald: return QStringLiteral("Oxygen Emerald");
    case AccentPreset::Amber:   return QStringLiteral("Warm Amber");
    }
    return QStringLiteral("System");
}

void ThemeManager::rebuildPalette() {
    palette_.mode = mode_;
    palette_.accent = presetColor(accent_preset_, system_highlight_);
    palette_.accentHover = palette_.accent.lighter(112);

    // Pick crisp foreground contrast on accent (linearized WCAG relative luminance;
    // keep white text on medium-saturated accents like Breeze/teal, switching to dark only on very light pastels)
    auto relativeLuminance = [](const QColor& c) {
        auto linearize = [](double v) {
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linearize(c.redF())
             + 0.7152 * linearize(c.greenF())
             + 0.0722 * linearize(c.blueF());
    };
    const double lum = relativeLuminance(palette_.accent);
    palette_.accentText = lum > 0.65 ? QColor(15, 23, 42) : QColor(255, 255, 255);

    // Ensure accentFg has >= 4.5:1 WCAG contrast when rendered as text/icons on surfaceBg/elevatedBg.
    palette_.accentFg = palette_.accent;
    if (mode_ == ThemeMode::Dark && lum < 0.30) {
        float h = 0.0f, s = 0.0f, l = 0.0f, a = 1.0f;
        palette_.accent.getHslF(&h, &s, &l, &a);
        if (h < 0.0f) { h = 0.0f; s = 0.0f; }
        for (int step = 0; step < 24 && relativeLuminance(palette_.accentFg) < 0.30; ++step) {
            l = std::min(0.92f, l + 0.03f);
            palette_.accentFg = QColor::fromHslF(h, s, l, a);
        }
    } else if (mode_ == ThemeMode::Light && lum > 0.18) {
        float h = 0.0f, s = 0.0f, l = 0.0f, a = 1.0f;
        palette_.accent.getHslF(&h, &s, &l, &a);
        if (h < 0.0f) { h = 0.0f; s = 0.0f; }
        for (int step = 0; step < 24 && relativeLuminance(palette_.accentFg) > 0.18; ++step) {
            l = std::max(0.12f, l - 0.03f);
            palette_.accentFg = QColor::fromHslF(h, s, l, a);
        }
    }

    if (mode_ == ThemeMode::Dark) {
        palette_.windowBg     = QColor(18, 19, 22);     // #121316
        palette_.sidebarBg    = QColor(23, 24, 28);     // #17181c
        palette_.surfaceBg    = QColor(27, 29, 35);     // #1b1d23
        palette_.elevatedBg   = QColor(32, 34, 41);     // #202229
        palette_.hoverBg      = QColor(42, 45, 54);     // #2a2d36
        palette_.border       = QColor(48, 52, 62);     // #30343e
        palette_.borderSubtle = QColor(36, 39, 46);     // #24272e

        palette_.textPrimary   = QColor(241, 245, 249); // #f1f5f9
        palette_.textSecondary = QColor(180, 188, 200); // #b4bcc8
        palette_.textMuted     = QColor(122, 132, 148); // #7a8494

        palette_.userBubbleBg   = palette_.accent;
        palette_.userBubbleText = palette_.accentText;
    } else {
        palette_.windowBg     = QColor(248, 250, 252); // #f8fafc
        palette_.sidebarBg    = QColor(244, 244, 242); // #f4f4f2
        palette_.surfaceBg    = QColor(255, 255, 255); // #ffffff
        palette_.elevatedBg   = QColor(255, 255, 255);
        palette_.hoverBg      = QColor(232, 236, 241); // #e8ecf1
        palette_.border       = QColor(220, 225, 232); // #dce1e8
        palette_.borderSubtle = QColor(235, 238, 243); // #ebeef3

        palette_.textPrimary   = QColor(15, 23, 42);   // #0f172a
        palette_.textSecondary = QColor(71, 85, 105);  // #475569
        palette_.textMuted     = QColor(125, 137, 154);// #7d899a

        palette_.userBubbleBg   = palette_.accent;
        palette_.userBubbleText = palette_.accentText;
    }
}

void ThemeManager::applyToApplication(QApplication* app) const {
    if (!app) return;

    QPalette pal;
    pal.setColor(QPalette::Window, palette_.windowBg);
    pal.setColor(QPalette::WindowText, palette_.textPrimary);
    pal.setColor(QPalette::Base, palette_.surfaceBg);
    pal.setColor(QPalette::AlternateBase, palette_.sidebarBg);
    pal.setColor(QPalette::ToolTipBase, palette_.elevatedBg);
    pal.setColor(QPalette::ToolTipText, palette_.textPrimary);
    pal.setColor(QPalette::Text, palette_.textPrimary);
    pal.setColor(QPalette::Button, palette_.surfaceBg);
    pal.setColor(QPalette::ButtonText, palette_.textPrimary);
    pal.setColor(QPalette::Highlight, palette_.accent);
    pal.setColor(QPalette::HighlightedText, palette_.accentText);
    pal.setColor(QPalette::PlaceholderText, palette_.textMuted);
    app->setPalette(pal);

    const QString scrollThumb = mode_ == ThemeMode::Dark
        ? QStringLiteral("rgba(110, 122, 140, 0.38)")
        : QStringLiteral("rgba(148, 163, 184, 0.50)");
    const QString scrollThumbHover = mode_ == ThemeMode::Dark
        ? QStringLiteral("rgba(140, 152, 170, 0.58)")
        : QStringLiteral("rgba(100, 116, 139, 0.70)");

    const QString qss = QStringLiteral(R"(
        QWidget {
            font-family: "Inter", "Noto Sans", "Segoe UI", sans-serif;
            color: %1;
        }
        QScrollBar:vertical {
            background: transparent;
            width: 6px;
            margin: 2px 0;
        }
        QScrollBar::handle:vertical {
            background: %2;
            border-radius: 3px;
            min-height: 28px;
        }
        QScrollBar::handle:vertical:hover {
            background: %3;
        }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical,
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {
            background: transparent;
            height: 0px;
        }
        QScrollBar:horizontal {
            background: transparent;
            height: 6px;
            margin: 0 2px;
        }
        QScrollBar::handle:horizontal {
            background: %2;
            border-radius: 3px;
            min-width: 28px;
        }
        QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal,
        QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal {
            background: transparent;
            width: 0px;
        }
        QToolTip {
            background-color: %4;
            color: %1;
            border: 1px solid %5;
            border-radius: 8px;
            padding: 5px 9px;
            font-size: 12px;
        }
    )").arg(
        palette_.textPrimary.name(),
        scrollThumb,
        scrollThumbHover,
        palette_.elevatedBg.name(),
        palette_.border.name()
    );

    app->setStyleSheet(qss);
}

} // namespace ciel::studio
