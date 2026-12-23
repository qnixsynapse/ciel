#include "service/global_shortcut_controller.hpp"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QRandomGenerator>
#include <QStringList>
#include <QVariantMap>

namespace ciel::studio {

namespace {

constexpr auto kPortalService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kGlobalShortcutsIface = "org.freedesktop.portal.GlobalShortcuts";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";
constexpr auto kSessionIface = "org.freedesktop.portal.Session";
constexpr auto kShortcutId = "ciel-quick-ask";

struct PortalShortcutSpec {
    QString id;
    QVariantMap options;
};

QDBusArgument& operator<<(QDBusArgument& arg, const PortalShortcutSpec& spec) {
    arg.beginStructure();
    arg << spec.id << spec.options;
    arg.endStructure();
    return arg;
}

const QDBusArgument& operator>>(const QDBusArgument& arg, PortalShortcutSpec& spec) {
    arg.beginStructure();
    arg >> spec.id >> spec.options;
    arg.endStructure();
    return arg;
}

QString randomToken(const char* prefix) {
    const quint32 r1 = QRandomGenerator::global()->generate();
    const quint32 r2 = QRandomGenerator::global()->generate();
    return QStringLiteral("%1_%2_%3")
        .arg(QLatin1String(prefix))
        .arg(r1, 8, 16, QLatin1Char('0'))
        .arg(r2, 8, 16, QLatin1Char('0'));
}

class LinuxGlobalShortcutBackend final : public IGlobalShortcutBackend {
    Q_OBJECT

public:
    explicit LinuxGlobalShortcutBackend(QObject* parent = nullptr)
        : IGlobalShortcutBackend(parent) {
        qDBusRegisterMetaType<PortalShortcutSpec>();
        qDBusRegisterMetaType<QList<PortalShortcutSpec>>();
        bus_ = QDBusConnection::sessionBus();
        supported_ = checkPortalAvailable();
        if (supported_) {
            bus_.connect(QString::fromLatin1(kPortalService),
                         QString::fromLatin1(kPortalPath),
                         QString::fromLatin1(kGlobalShortcutsIface),
                         QStringLiteral("Activated"),
                         this,
                         SLOT(onPortalActivated(QDBusObjectPath,QString,qulonglong,QVariantMap)));
        } else {
            status_ = QStringLiteral("GlobalShortcuts portal unavailable. Bind `ciel-studio --quick-ask` in system settings.");
        }
    }

    ~LinuxGlobalShortcutBackend() override {
        closeSession();
    }

    [[nodiscard]] bool isSupported() const override { return supported_; }
    [[nodiscard]] bool isRegistered() const override { return registered_; }
    [[nodiscard]] QString backendName() const override { return QStringLiteral("xdg-desktop-portal"); }
    [[nodiscard]] QString statusMessage() const override { return status_; }

    void setShortcut(const QString& preferred_shortcut) override {
        const QString trimmed = preferred_shortcut.trimmed().isEmpty()
            ? QStringLiteral("Meta+Shift+Space")
            : preferred_shortcut.trimmed();
        if (shortcut_ == trimmed) {
            return;
        }
        shortcut_ = trimmed;
        if (enabled_ && supported_) {
            closeSession();
            startSessionAndBind();
        }
    }

    void setEnabled(bool enabled) override {
        if (enabled_ == enabled && (enabled ? (registered_ || in_flight_) : !registered_)) {
            return;
        }
        enabled_ = enabled;
        if (!enabled_) {
            closeSession();
            status_ = QStringLiteral("Quick Ask global shortcut disabled.");
            emit registrationChanged(false, status_);
            return;
        }
        if (!supported_) {
            status_ = QStringLiteral("GlobalShortcuts portal unavailable. Bind `ciel-studio --quick-ask` in system settings.");
            emit registrationChanged(false, status_);
            return;
        }
        startSessionAndBind();
    }

private slots:
    void onCreateSessionResponse(uint code, const QVariantMap& results) {
        disconnectRequestPath(create_req_path_);
        in_flight_ = false;
        if (!enabled_) {
            return;
        }
        if (code != 0) {
            status_ = QStringLiteral("Shortcut portal denied session creation (bind `ciel-studio --quick-ask` manually).");
            registered_ = false;
            emit registrationChanged(false, status_);
            return;
        }
        session_handle_ = results.value(QStringLiteral("session_handle")).toString();
        if (session_handle_.isEmpty()) {
            status_ = QStringLiteral("Shortcut portal returned an empty session handle.");
            registered_ = false;
            emit registrationChanged(false, status_);
            return;
        }
        bindShortcuts();
    }

    void onBindShortcutsResponse(uint code, const QVariantMap& /*results*/) {
        disconnectRequestPath(bind_req_path_);
        in_flight_ = false;
        if (!enabled_) {
            closeSession();
            return;
        }
        if (code == 0) {
            registered_ = true;
            status_ = QStringLiteral("Registered via xdg-desktop-portal (%1).").arg(shortcut_);
        } else {
            registered_ = false;
            status_ = QStringLiteral("Shortcut binding declined or cancelled (you can bind `ciel-studio --quick-ask`).");
        }
        emit registrationChanged(registered_, status_);
    }

    void onPortalActivated(const QDBusObjectPath& session_handle,
                           const QString& shortcut_id,
                           qulonglong /*timestamp*/,
                           const QVariantMap& /*options*/) {
        if (!enabled_) {
            return;
        }
        if (!session_handle_.isEmpty() && session_handle.path() != session_handle_) {
            return;
        }
        if (shortcut_id == QLatin1String(kShortcutId)) {
            emit activated();
        }
    }

private:
    bool checkPortalAvailable() const {
        if (!bus_.isConnected()) {
            return false;
        }
        QDBusInterface iface(QString::fromLatin1(kPortalService),
                             QString::fromLatin1(kPortalPath),
                             QString::fromLatin1(kGlobalShortcutsIface),
                             bus_);
        return iface.isValid();
    }

    void disconnectRequestPath(QString& path) {
        if (path.isEmpty()) {
            return;
        }
        bus_.disconnect(QString::fromLatin1(kPortalService),
                        path,
                        QString::fromLatin1(kRequestIface),
                        QStringLiteral("Response"),
                        this,
                        nullptr);
        path.clear();
    }

    void closeSession() {
        disconnectRequestPath(create_req_path_);
        disconnectRequestPath(bind_req_path_);
        in_flight_ = false;
        if (!session_handle_.isEmpty()) {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                QString::fromLatin1(kPortalService),
                session_handle_,
                QString::fromLatin1(kSessionIface),
                QStringLiteral("Close"));
            bus_.asyncCall(msg);
            session_handle_.clear();
        }
        registered_ = false;
    }

    void startSessionAndBind() {
        if (in_flight_) {
            return;
        }
        in_flight_ = true;
        const QString handle_token = randomToken("ciel_gs_req");
        const QString session_token = randomToken("ciel_gs_sess");
        const QString sender = bus_.baseService().mid(1).replace(QLatin1Char('.'), QLatin1Char('_'));
        create_req_path_ = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2")
                               .arg(sender, handle_token);

        bus_.connect(QString::fromLatin1(kPortalService),
                     create_req_path_,
                     QString::fromLatin1(kRequestIface),
                     QStringLiteral("Response"),
                     this,
                     SLOT(onCreateSessionResponse(uint,QVariantMap)));

        QVariantMap options;
        options.insert(QStringLiteral("handle_token"), handle_token);
        options.insert(QStringLiteral("session_handle_token"), session_token);

        QDBusMessage call = QDBusMessage::createMethodCall(
            QString::fromLatin1(kPortalService),
            QString::fromLatin1(kPortalPath),
            QString::fromLatin1(kGlobalShortcutsIface),
            QStringLiteral("CreateSession"));
        call << options;

        auto* watcher = new QDBusPendingCallWatcher(bus_.asyncCall(call), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher]() {
            watcher->deleteLater();
            QDBusPendingReply<QDBusObjectPath> reply = *watcher;
            if (reply.isError()) {
                disconnectRequestPath(create_req_path_);
                in_flight_ = false;
                registered_ = false;
                status_ = QStringLiteral("Portal CreateSession failed: %1").arg(reply.error().message());
                emit registrationChanged(false, status_);
                return;
            }
            const QString actual = reply.value().path();
            if (!actual.isEmpty() && actual != create_req_path_) {
                disconnectRequestPath(create_req_path_);
                create_req_path_ = actual;
                bus_.connect(QString::fromLatin1(kPortalService),
                             create_req_path_,
                             QString::fromLatin1(kRequestIface),
                             QStringLiteral("Response"),
                             this,
                             SLOT(onCreateSessionResponse(uint,QVariantMap)));
            }
        });
    }

    void bindShortcuts() {
        in_flight_ = true;
        const QString handle_token = randomToken("ciel_gs_bind");
        const QString sender = bus_.baseService().mid(1).replace(QLatin1Char('.'), QLatin1Char('_'));
        bind_req_path_ = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2")
                             .arg(sender, handle_token);

        bus_.connect(QString::fromLatin1(kPortalService),
                     bind_req_path_,
                     QString::fromLatin1(kRequestIface),
                     QStringLiteral("Response"),
                     this,
                     SLOT(onBindShortcutsResponse(uint,QVariantMap)));

        PortalShortcutSpec spec;
        spec.id = QString::fromLatin1(kShortcutId);
        spec.options.insert(QStringLiteral("description"), QStringLiteral("Open Ciel Quick Ask popup"));
        spec.options.insert(QStringLiteral("preferred_trigger"), toPortalShortcutTrigger(shortcut_));

        QList<PortalShortcutSpec> shortcuts;
        shortcuts.push_back(spec);

        QVariantMap options;
        options.insert(QStringLiteral("handle_token"), handle_token);

        QDBusMessage call = QDBusMessage::createMethodCall(
            QString::fromLatin1(kPortalService),
            QString::fromLatin1(kPortalPath),
            QString::fromLatin1(kGlobalShortcutsIface),
            QStringLiteral("BindShortcuts"));
        call << QDBusObjectPath(session_handle_)
             << QVariant::fromValue(shortcuts)
             << QString() // parent_window
             << options;

        auto* watcher = new QDBusPendingCallWatcher(bus_.asyncCall(call), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher]() {
            watcher->deleteLater();
            QDBusPendingReply<QDBusObjectPath> reply = *watcher;
            if (reply.isError()) {
                disconnectRequestPath(bind_req_path_);
                in_flight_ = false;
                registered_ = false;
                status_ = QStringLiteral("Portal BindShortcuts failed: %1").arg(reply.error().message());
                emit registrationChanged(false, status_);
                return;
            }
            const QString actual = reply.value().path();
            if (!actual.isEmpty() && actual != bind_req_path_) {
                disconnectRequestPath(bind_req_path_);
                bind_req_path_ = actual;
                bus_.connect(QString::fromLatin1(kPortalService),
                             bind_req_path_,
                             QString::fromLatin1(kRequestIface),
                             QStringLiteral("Response"),
                             this,
                             SLOT(onBindShortcutsResponse(uint,QVariantMap)));
            }
        });
    }

    QDBusConnection bus_ = QDBusConnection::sessionBus();
    bool supported_ = false;
    bool enabled_ = false;
    bool registered_ = false;
    bool in_flight_ = false;
    QString shortcut_ = QStringLiteral("Meta+Shift+Space");
    QString status_;
    QString session_handle_;
    QString create_req_path_;
    QString bind_req_path_;
};

} // namespace

std::unique_ptr<IGlobalShortcutBackend> createGlobalShortcutBackend(QObject* parent) {
    return std::make_unique<LinuxGlobalShortcutBackend>(parent);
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

Q_DECLARE_METATYPE(ciel::studio::PortalShortcutSpec)

#include "global_shortcut_linux.moc"
