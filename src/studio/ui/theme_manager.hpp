#pragma once

#include <QColor>
#include <QObject>
#include <QString>

class QApplication;

namespace ciel::studio {

enum class ThemeMode {
    Dark,
    Light
};

enum class ThemePreference {
    Auto,
    Dark,
    Light
};

enum class AccentPreset {
    System,
    Breeze,
    Violet,
    Emerald,
    Amber
};

struct ThemePalette {
    ThemeMode mode = ThemeMode::Dark;
    QColor accent;
    QColor accentHover;
    QColor accentText;
    QColor accentFg;

    QColor windowBg;
    QColor sidebarBg;
    QColor surfaceBg;
    QColor elevatedBg;
    QColor hoverBg;
    QColor border;
    QColor borderSubtle;

    QColor textPrimary;
    QColor textSecondary;
    QColor textMuted;

    QColor userBubbleBg;
    QColor userBubbleText;

    QColor prefillColor{168, 85, 247};
    QColor reasoningColor{217, 161, 92};
    QColor toolColor{110, 192, 139};
    QColor dangerColor{224, 108, 95};
    QColor compactingColor{236, 72, 153};
    QColor dreamColor{129, 140, 248};
};

class ThemeManager final : public QObject {
    Q_OBJECT

public:
    explicit ThemeManager(QObject* parent = nullptr);

    [[nodiscard]] ThemeMode mode() const noexcept { return mode_; }
    [[nodiscard]] ThemePreference preference() const noexcept { return preference_; }
    [[nodiscard]] bool isDark() const noexcept { return mode_ == ThemeMode::Dark; }
    [[nodiscard]] AccentPreset accentPreset() const noexcept { return accent_preset_; }
    [[nodiscard]] const ThemePalette& palette() const noexcept { return palette_; }
    [[nodiscard]] QColor accentColor() const noexcept { return palette_.accent; }

    void setPreference(ThemePreference pref);
    void setMode(ThemeMode mode);
    void toggleMode();
    void setAccentPreset(AccentPreset preset);
    void refreshSystemAccent();

    void applyToApplication(QApplication* app) const;

    [[nodiscard]] static QColor lerpColor(const QColor& a, const QColor& b, double t) noexcept;
    [[nodiscard]] static QColor withAlpha(const QColor& c, double alpha01) noexcept;
    [[nodiscard]] static QColor presetColor(AccentPreset preset, const QColor& system_highlight);
    [[nodiscard]] static QString presetName(AccentPreset preset);

signals:
    void themeChanged();

protected:
    // Watches qApp for native palette changes so the System accent preset
    // tracks the desktop accent live (not just at startup).
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void rebuildPalette();
    [[nodiscard]] ThemeMode resolveMode() const;
    [[nodiscard]] QColor detectSystemHighlight() const;

    mutable bool applying_own_palette_ = false;

    ThemePreference preference_ = ThemePreference::Auto;
    ThemeMode mode_ = ThemeMode::Dark;
    AccentPreset accent_preset_ = AccentPreset::System;
    QColor system_highlight_{61, 174, 233}; // Breeze Blue fallback (#3daee9)
    ThemePalette palette_;
};

} // namespace ciel::studio
