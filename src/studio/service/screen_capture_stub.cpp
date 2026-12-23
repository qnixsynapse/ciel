#include "service/screen_capture_service.hpp"

#include <QFile>
#include <QImage>

namespace ciel::studio {

namespace {

class StubScreenCaptureBackend final : public IScreenCaptureBackend {
public:
    explicit StubScreenCaptureBackend(QObject* parent = nullptr)
        : IScreenCaptureBackend(parent) {}

    [[nodiscard]] bool isSupported() const override { return false; }
    [[nodiscard]] bool isBusy() const override { return false; }
    [[nodiscard]] QString backendName() const override { return QStringLiteral("not-implemented"); }

    void captureFullScreen() override {
        emit captureFailed(QStringLiteral("Screen capture is not yet implemented on this OS."));
    }
};

} // namespace

std::unique_ptr<IScreenCaptureBackend> createScreenCaptureBackend(QObject* parent) {
    return std::make_unique<StubScreenCaptureBackend>(parent);
}

bool loadCapturedPngFile(const QString& file_path,
                         CapturedScreenImage& out,
                         QString& error_out) {
    QFile file(file_path);
    if (!file.open(QIODevice::ReadOnly)) {
        error_out = QStringLiteral("Failed to read captured screenshot.");
        return false;
    }
    const QByteArray bytes = file.readAll();
    file.close();
    if (bytes.isEmpty()) {
        error_out = QStringLiteral("Captured screenshot is empty.");
        return false;
    }
    QImage img;
    if (!img.loadFromData(bytes, "PNG")) {
        error_out = QStringLiteral("Captured screenshot is not a valid PNG.");
        return false;
    }
    out.width = img.width();
    out.height = img.height();
    out.preview = QPixmap::fromImage(img.scaled(120, 72, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    out.dataUri = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(bytes.toBase64());
    return true;
}

} // namespace ciel::studio
