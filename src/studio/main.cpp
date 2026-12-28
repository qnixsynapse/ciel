#include "config.hpp"
#include "main_window.hpp"
#include "ui/theme_manager.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QIcon>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLoggingCategory>
#include <QStyleFactory>
#include <QTimer>

namespace {

QString extractInitialThreadId(const QStringList& args) {
    for (int i = 1; i < args.size(); ++i) {
        const QString& arg = args[i];
        if ((arg == QLatin1String("--open-thread") || arg == QLatin1String("--resume")) && i + 1 < args.size()) {
            const std::string raw = args[i + 1].toStdString();
            const std::string parsed = ciel::parse_ciel_thread_uri(raw);
            return QString::fromStdString(parsed.empty() ? raw : parsed);
        }
        if (arg == QLatin1String("open-thread") && i + 1 < args.size()) {
            const std::string raw = args[i + 1].toStdString();
            const std::string parsed = ciel::parse_ciel_thread_uri(raw);
            return QString::fromStdString(parsed.empty() ? raw : parsed);
        }
        if (arg.startsWith(QLatin1String("ciel://"))) {
            const std::string parsed = ciel::parse_ciel_thread_uri(arg.toStdString());
            if (!parsed.empty()) {
                return QString::fromStdString(parsed);
            }
        }
    }
    return {};
}

} // namespace

int main(int argc, char* argv[]) {
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QLoggingCategory::setFilterRules(QStringLiteral("kf.kio.widgets.kdirmodel.warning=false"));
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("Ciel Studio"));
    app.setOrganizationName(QStringLiteral("Ciel"));
    app.setDesktopFileName(QStringLiteral("ciel-studio"));
    app.setQuitOnLastWindowClosed(false);

    const QString initial_thread = extractInitialThreadId(app.arguments());
    const bool start_quick_ask = app.arguments().contains(QStringLiteral("--quick-ask"));
    const QString ipc_name = QStringLiteral("ciel-studio-ipc");

    // If an instance is already running, forward activation / thread-open / quick-ask request and exit.
    {
        QLocalSocket sock;
        sock.connectToServer(ipc_name);
        if (sock.waitForConnected(250)) {
            QByteArray payload;
            if (start_quick_ask) {
                payload = QByteArray("QUICK_ASK\n");
            } else if (initial_thread.isEmpty()) {
                payload = QByteArray("RAISE\n");
            } else {
                payload = QByteArray("OPEN_THREAD:") + initial_thread.toUtf8() + '\n';
            }
            sock.write(payload);
            sock.flush();
            sock.waitForBytesWritten(250);
            return 0;
        }
    }

    QIcon app_icon;
    for (const int sz : {16, 32, 48, 64, 128, 256}) {
        app_icon.addFile(QStringLiteral(":/icons/ciel-studio-%1.png").arg(sz));
    }
    app.setWindowIcon(app_icon);

    // Preserve native system palette before applying Fusion for consistent flat widgets
    const QPalette native_pal = app.palette();
    if (QStyle* fusion = QStyleFactory::create(QStringLiteral("Fusion"))) {
        app.setStyle(fusion);
        app.setPalette(native_pal);
    }

    ciel::studio::ThemeManager theme;
    theme.applyToApplication(&app);

    ciel::studio::MainWindow window(&theme);
    QObject::connect(&app, &QCoreApplication::aboutToQuit,
                     &window, &ciel::studio::MainWindow::shutdownBeforeQuit);
    if (!start_quick_ask) {
        window.show();
    }

    QLocalServer::removeServer(ipc_name);
    QLocalServer ipc_server;
    if (ipc_server.listen(ipc_name)) {
        QObject::connect(&ipc_server, &QLocalServer::newConnection, &window, [&ipc_server, &window]() {
            while (QLocalSocket* client = ipc_server.nextPendingConnection()) {
                QObject::connect(client, &QLocalSocket::readyRead, &window, [client, &window]() {
                    const QString msg = QString::fromUtf8(client->readAll()).trimmed();
                    if (msg == QLatin1String("QUICK_ASK")) {
                        window.toggleQuickAsk();
                    } else if (msg.startsWith(QLatin1String("OPEN_THREAD:"))) {
                        window.openThreadById(msg.mid(12).trimmed());
                    } else {
                        window.raiseAndActivate();
                    }
                    client->disconnectFromServer();
                });
                QObject::connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
            }
        });
    }

    if (!initial_thread.isEmpty()) {
        QTimer::singleShot(150, &window, [&window, initial_thread]() {
            window.openThreadById(initial_thread);
        });
    } else if (start_quick_ask) {
        QTimer::singleShot(100, &window, [&window]() {
            window.toggleQuickAsk();
        });
    }

    const QString shot_path = QString::fromLocal8Bit(qgetenv("CIEL_SHOT"));
    if (!shot_path.isEmpty()) {
        const QString shot_view = QString::fromLocal8Bit(qgetenv("CIEL_SHOT_VIEW"));
        qInfo() << "shot hook armed, view:" << shot_view;
        if (!shot_view.isEmpty()) {
            QTimer::singleShot(400, [&window, shot_view]() {
                qInfo() << "shot hook 400ms fired, view:" << shot_view;
                if (shot_view == QLatin1String("settings")) {
                    const bool ok = QMetaObject::invokeMethod(&window, "handleOpenSettings", Qt::DirectConnection);
                    qInfo() << "shot hook settings invoke ok:" << ok;
                } else if (shot_view == QLatin1String("toolsets")) {
                    QMetaObject::invokeMethod(&window, "handleOpenSettings");
                    if (auto* sp = window.findChild<ciel::studio::SettingsPage*>()) {
                        sp->setActiveSection(ciel::studio::SettingsPage::Section::Toolsets);
                    }
                }
            });
        }
        QTimer::singleShot(1500, [&window, &app, shot_path]() {
            window.grab().save(shot_path);
            app.quit();
        });
    }

    return app.exec();
}
