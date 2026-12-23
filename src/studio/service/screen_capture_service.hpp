#pragma once

#include <QByteArray>
#include <QObject>
#include <QPixmap>
#include <QString>

#include <memory>

namespace ciel::studio {

struct CapturedScreenImage {
    QString dataUri;      // data:image/png;base64,...
    QPixmap preview;      // scaled thumbnail for UI chips
    int width = 0;
    int height = 0;
};

/// Platform-independent interface for capturing the current screen content.
/// Linux implements this via xdg-desktop-portal Screenshot with spectacle/grim fallback.
/// Windows / macOS currently use a stub backend reporting "not implemented".
class IScreenCaptureBackend : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    ~IScreenCaptureBackend() override = default;

    [[nodiscard]] virtual bool isSupported() const = 0;
    [[nodiscard]] virtual bool isBusy() const = 0;
    [[nodiscard]] virtual QString backendName() const = 0;

    virtual void captureFullScreen() = 0;

signals:
    void captureSucceeded(const ciel::studio::CapturedScreenImage& image);
    void captureFailed(const QString& error);
};

/// Creates the platform-appropriate screen capture backend (Linux portal/fallback or non-Linux stub).
[[nodiscard]] std::unique_ptr<IScreenCaptureBackend> createScreenCaptureBackend(QObject* parent = nullptr);

/// Helper to build a data URI + thumbnail from a PNG file on disk (returns false on failure).
[[nodiscard]] bool loadCapturedPngFile(const QString& file_path,
                                       CapturedScreenImage& out,
                                       QString& error_out);

} // namespace ciel::studio
