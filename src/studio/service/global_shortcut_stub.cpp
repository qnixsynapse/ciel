#include "service/global_shortcut_controller.hpp"

#include <QStringList>

namespace ciel::studio {

namespace {

class StubGlobalShortcutBackend final : public IGlobalShortcutBackend {
public:
    explicit StubGlobalShortcutBackend(QObject* parent = nullptr)
        : IGlobalShortcutBackend(parent) {}

    [[nodiscard]] bool isSupported() const override { return false; }
    [[nodiscard]] bool isRegistered() const override { return false; }
    [[nodiscard]] QString backendName() const override { return QStringLiteral("not-implemented"); }
    [[nodiscard]] QString statusMessage() const override {
        return QStringLiteral("Global shortcuts are not yet implemented on this OS.");
    }

    void setShortcut(const QString& /*preferred_shortcut*/) override {}
    void setEnabled(bool /*enabled*/) override {
        emit registrationChanged(false, statusMessage());
    }
};

} // namespace

std::unique_ptr<IGlobalShortcutBackend> createGlobalShortcutBackend(QObject* parent) {
    return std::make_unique<StubGlobalShortcutBackend>(parent);
}

QString toPortalShortcutTrigger(const QString& qt_shortcut) {
    const QStringList parts = qt_shortcut.split(QLatin1Char('+'), Qt::SkipEmptyParts);
    QStringList out;
    out.reserve(parts.size());
    for (const QString& raw : parts) {
        const QString token = raw.trimmed();
        const QString lower = token.toLower();
        if (lower == QLatin1String("meta") || lower == QLatin1String("super") || lower == QLatin1String("logo")) {
            out.push_back(QStringLiteral("LOGO"));
        } else if (lower == QLatin1String("ctrl") || lower == QLatin1String("control")) {
            out.push_back(QStringLiteral("CTRL"));
        } else if (lower == QLatin1String("alt")) {
            out.push_back(QStringLiteral("ALT"));
        } else if (lower == QLatin1String("shift")) {
            out.push_back(QStringLiteral("SHIFT"));
        } else if (lower == QLatin1String("space")) {
            out.push_back(QStringLiteral("space"));
        } else {
            out.push_back(token);
        }
    }
    return out.join(QLatin1Char('+'));
}

} // namespace ciel::studio
