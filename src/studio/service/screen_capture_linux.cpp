#include "service/screen_capture_service.hpp"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QUrl>
#include <QVariantMap>

namespace ciel::studio {

namespace {

constexpr auto kPortalService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kScreenshotIface = "org.freedesktop.portal.Screenshot";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";

QString randomToken(const char* prefix) {
    const quint32 r1 = QRandomGenerator::global()->generate();
    const quint32 r2 = QRandomGenerator::global()->generate();
    return QStringLiteral("%1_%2_%3")
        .arg(QLatin1String(prefix))
        .arg(r1, 8, 16, QLatin1Char('0'))
        .arg(r2, 8, 16, QLatin1Char('0'));
}

class LinuxScreenCaptureBackend final : public IScreenCaptureBackend {
    Q_OBJECT

public:
    explicit LinuxScreenCaptureBackend(QObject* parent = nullptr)
        : IScreenCaptureBackend(parent) {
        bus_ = QDBusConnection::sessionBus();
        portal_available_ = checkPortalAvailable();
        spectacle_path_ = QStandardPaths::findExecutable(QStringLiteral("spectacle"));
        grim_path_ = QStandardPaths::findExecutable(QStringLiteral("grim"));
    }

    ~LinuxScreenCaptureBackend() override {
        cleanupTempFile();
        disconnectPortalRequest();
    }

    [[nodiscard]] bool isSupported() const override {
        return portal_available_ || !spectacle_path_.isEmpty() || !grim_path_.isEmpty();
    }

    [[nodiscard]] bool isBusy() const override { return busy_; }

    [[nodiscard]] QString backendName() const override {
        if (portal_available_) return QStringLiteral("xdg-desktop-portal");
        if (!spectacle_path_.isEmpty()) return QStringLiteral("spectacle");
        if (!grim_path_.isEmpty()) return QStringLiteral("grim");
        return QStringLiteral("unavailable");
    }

    void captureFullScreen() override {
        if (busy_) {
            return;
        }
        if (!isSupported()) {
            emit captureFailed(QStringLiteral("No screenshot backend available (portal, spectacle, or grim)."));
            return;
        }
        busy_ = true;
        if (portal_available_) {
            captureViaPortal();
        } else {
            captureViaCliFallback();
        }
    }

private slots:
    void onPortalResponse(uint code, const QVariantMap& results) {
        disconnectPortalRequest();
        if (code != 0) {
            // Try CLI fallback if portal was denied or failed non-interactively
            if (!spectacle_path_.isEmpty() || !grim_path_.isEmpty()) {
                captureViaCliFallback();
                return;
            }
            busy_ = false;
            emit captureFailed(QStringLiteral("Screenshot capture was cancelled or denied."));
            return;
        }
        const QString uri_str = results.value(QStringLiteral("uri")).toString();
        const QUrl uri(uri_str);
        const QString local_path = uri.isLocalFile() ? uri.toLocalFile() : uri_str;
        finishFromFile(local_path, true);
    }

private:
    bool checkPortalAvailable() const {
        if (!bus_.isConnected()) {
            return false;
        }
        QDBusInterface iface(QString::fromLatin1(kPortalService),
                             QString::fromLatin1(kPortalPath),
                             QString::fromLatin1(kScreenshotIface),
                             bus_);
        return iface.isValid();
    }

    void disconnectPortalRequest() {
        if (request_path_.isEmpty()) {
            return;
        }
        bus_.disconnect(QString::fromLatin1(kPortalService),
                        request_path_,
                        QString::fromLatin1(kRequestIface),
                        QStringLiteral("Response"),
                        this,
                        SLOT(onPortalResponse(uint,QVariantMap)));
        request_path_.clear();
    }

    void cleanupTempFile() {
        if (!temp_path_.isEmpty()) {
            QFile::remove(temp_path_);
            temp_path_.clear();
        }
    }

    void finishFromFile(const QString& path, bool remove_file) {
        CapturedScreenImage img;
        QString err;
        const bool ok = loadCapturedPngFile(path, img, err);
        if (remove_file && !path.isEmpty()) {
            QFile::remove(path);
        }
        if (path == temp_path_) {
            temp_path_.clear();
        }
        busy_ = false;
        if (ok) {
            emit captureSucceeded(img);
        } else {
            emit captureFailed(err);
        }
    }

    void captureViaPortal() {
        const QString handle_token = randomToken("ciel_shot");
        const QString sender = bus_.baseService().mid(1).replace(QLatin1Char('.'), QLatin1Char('_'));
        request_path_ = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2")
                            .arg(sender, handle_token);

        bus_.connect(QString::fromLatin1(kPortalService),
                     request_path_,
                     QString::fromLatin1(kRequestIface),
                     QStringLiteral("Response"),
                     this,
                     SLOT(onPortalResponse(uint,QVariantMap)));

        QVariantMap options;
        options.insert(QStringLiteral("handle_token"), handle_token);
        options.insert(QStringLiteral("interactive"), false);
        options.insert(QStringLiteral("modal"), false);

        QDBusMessage call = QDBusMessage::createMethodCall(
            QString::fromLatin1(kPortalService),
            QString::fromLatin1(kPortalPath),
            QString::fromLatin1(kScreenshotIface),
            QStringLiteral("Screenshot"));
        call << QString() // parent_window
             << options;

        auto* watcher = new QDBusPendingCallWatcher(bus_.asyncCall(call), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher]() {
            watcher->deleteLater();
            QDBusPendingReply<QDBusObjectPath> reply = *watcher;
            if (reply.isError()) {
                disconnectPortalRequest();
                if (!spectacle_path_.isEmpty() || !grim_path_.isEmpty()) {
                    captureViaCliFallback();
                    return;
                }
                busy_ = false;
                emit captureFailed(QStringLiteral("Screenshot portal failed: %1").arg(reply.error().message()));
                return;
            }
            const QString actual = reply.value().path();
            if (!actual.isEmpty() && actual != request_path_) {
                disconnectPortalRequest();
                request_path_ = actual;
                bus_.connect(QString::fromLatin1(kPortalService),
                             request_path_,
                             QString::fromLatin1(kRequestIface),
                             QStringLiteral("Response"),
                             this,
                             SLOT(onPortalResponse(uint,QVariantMap)));
            }
        });
    }

    void captureViaCliFallback() {
        cleanupTempFile();
        temp_path_ = QDir::temp().filePath(randomToken("ciel_quick_ask") + QStringLiteral(".png"));

        QString program;
        QStringList args;
        if (!spectacle_path_.isEmpty()) {
            program = spectacle_path_;
            args = {QStringLiteral("-b"), QStringLiteral("-n"), QStringLiteral("-f"), QStringLiteral("-o"), temp_path_};
        } else if (!grim_path_.isEmpty()) {
            program = grim_path_;
            args = {temp_path_};
        } else {
            busy_ = false;
            emit captureFailed(QStringLiteral("No fallback screenshot tool (spectacle/grim) found."));
            return;
        }

        auto* proc = new QProcess(this);
        connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, [this, proc](int exit_code, QProcess::ExitStatus status) {
            proc->deleteLater();
            if (status != QProcess::NormalExit || exit_code != 0) {
                cleanupTempFile();
                busy_ = false;
                emit captureFailed(QStringLiteral("Screenshot tool failed with exit code %1.").arg(exit_code));
                return;
            }
            finishFromFile(temp_path_, true);
        });
        connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
            proc->deleteLater();
            cleanupTempFile();
            busy_ = false;
            emit captureFailed(QStringLiteral("Failed to launch screenshot tool."));
        });
        proc->start(program, args);
    }

    QDBusConnection bus_ = QDBusConnection::sessionBus();
    bool portal_available_ = false;
    bool busy_ = false;
    QString spectacle_path_;
    QString grim_path_;
    QString request_path_;
    QString temp_path_;
};

} // namespace

std::unique_ptr<IScreenCaptureBackend> createScreenCaptureBackend(QObject* parent) {
    return std::make_unique<LinuxScreenCaptureBackend>(parent);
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

#include "screen_capture_linux.moc"
