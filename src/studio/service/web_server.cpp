#include "service/web_server.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QUrlQuery>

#include <algorithm>

namespace ciel::studio {

namespace {

// Base64 image attachments travel inline in the JSON body (desktop parity:
// 10 MB per image), so the cap must comfortably exceed a few megabytes.
constexpr qsizetype kMaxRequestBytes = 48 * 1024 * 1024;
constexpr int kMaxFailedAttempts = 5;
constexpr int kLockoutSeconds = 60;
constexpr int kSessionTtlDays = 30;
constexpr qint64 kSessionTtlSeconds = static_cast<qint64>(kSessionTtlDays) * 24 * 3600;
constexpr int kMaxSessions = 64;
constexpr int kMaxToolOutputChars = 8192;
constexpr int kHeartbeatIntervalMs = 15000;

QString defaultSessionStorePath() {
    const QString data_dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (data_dir.isEmpty()) {
        return {};
    }
    return QDir(data_dir).filePath(QStringLiteral("ciel/studio/web_sessions.json"));
}

QString percentDecode(const QString& input) {
    return QString::fromUtf8(QByteArray::fromPercentEncoding(input.toUtf8()));
}

QByteArray mimeTypeForPath(const QString& filePath) {
    const QString lower = filePath.toLower();
    if (lower.endsWith(QLatin1String(".css"))) return "text/css; charset=utf-8";
    if (lower.endsWith(QLatin1String(".js")) || lower.endsWith(QLatin1String(".mjs"))) {
        return "application/javascript; charset=utf-8";
    }
    if (lower.endsWith(QLatin1String(".woff2"))) return "font/woff2";
    if (lower.endsWith(QLatin1String(".woff"))) return "font/woff";
    if (lower.endsWith(QLatin1String(".ttf"))) return "font/ttf";
    if (lower.endsWith(QLatin1String(".svg"))) return "image/svg+xml";
    if (lower.endsWith(QLatin1String(".png"))) return "image/png";
    if (lower.endsWith(QLatin1String(".json"))) return "application/json; charset=utf-8";
    return "application/octet-stream";
}

} // namespace

WebServer::WebServer(QObject* parent)
    : QObject(parent)
    , server_(new QTcpServer(this))
    , heartbeat_timer_(new QTimer(this))
    , session_store_path_(defaultSessionStorePath()) {
    connect(server_, &QTcpServer::newConnection, this, &WebServer::onNewConnection);
    heartbeat_timer_->setInterval(kHeartbeatIntervalMs);
    connect(heartbeat_timer_, &QTimer::timeout, this, &WebServer::sendHeartbeat);
    loadDefaultIndexHtml();
}

WebServer::~WebServer() {
    stop();
}

void WebServer::loadDefaultIndexHtml() {
    QFile f(QStringLiteral(":/web/index.html"));
    if (f.open(QIODevice::ReadOnly)) {
        index_html_ = f.readAll();
    } else {
        index_html_ = QByteArrayLiteral(
            "<!doctype html><html><head><meta charset='utf-8'><title>Ciel</title></head>"
            "<body><h1>Ciel Remote</h1><p>Embedded web UI resource not found.</p></body></html>");
    }
}

void WebServer::setHandlers(WebServerHandlers handlers) {
    handlers_ = std::move(handlers);
}

void WebServer::setIndexHtml(const QByteArray& html) {
    index_html_ = html;
}

void WebServer::setKatexDir(const QString& dir) {
    if (dir.isEmpty()) {
        katex_dir_.clear();
        return;
    }
    const QFileInfo info(dir);
    if (info.exists() && info.isDir()) {
        katex_dir_ = info.canonicalFilePath();
    } else {
        katex_dir_.clear();
    }
}

void WebServer::setSessionStorePath(const QString& path) {
    session_store_path_ = path.trimmed();
}

QString WebServer::generatePin() {
    const quint32 value = QRandomGenerator::system()->bounded(100000, 1000000);
    return QString::number(value);
}

bool WebServer::start(int port, const QString& pin, QString* outError) {
    const QString trimmed_pin = pin.trimmed();
    if (trimmed_pin.isEmpty()) {
        if (outError) {
            *outError = QStringLiteral("A PIN is required before enabling the remote web server.");
        }
        return false;
    }
    if (port < 0 || port > 65535) {
        if (outError) {
            *outError = QStringLiteral("Invalid web server port: %1").arg(port);
        }
        return false;
    }

    const bool pin_changed = (!pin_.isEmpty() && pin_ != trimmed_pin);
    if (server_->isListening() && server_->serverPort() == static_cast<quint16>(port) && port != 0) {
        pin_ = trimmed_pin;
        if (pin_changed) {
            invalidateAllSessions();
            closeAllSseClients();
        }
        return true;
    }

    stop();

    if (!server_->listen(QHostAddress::Any, static_cast<quint16>(port))) {
        if (outError) {
            *outError = server_->errorString();
        }
        return false;
    }

    pin_ = trimmed_pin;
    if (pin_changed) {
        invalidateAllSessions();
    } else {
        loadSessionsFromDisk();
    }
    failed_auth_.clear();
    heartbeat_timer_->start();
    emit stateChanged(true, server_->serverPort());
    return true;
}

void WebServer::stop() {
    const bool was_running = server_->isListening();
    if (heartbeat_timer_) {
        heartbeat_timer_->stop();
    }
    closeAllSseClients();
    sessions_.clear();

    const auto open_sockets = clients_.keys();
    for (QTcpSocket* sock : open_sockets) {
        if (sock) {
            sock->disconnect(this);
            sock->abort();
            sock->deleteLater();
        }
    }
    clients_.clear();

    if (server_->isListening()) {
        server_->close();
    }
    if (was_running) {
        emit stateChanged(false, 0);
    }
}

bool WebServer::isRunning() const noexcept {
    return server_ && server_->isListening();
}

quint16 WebServer::boundPort() const noexcept {
    return server_ ? server_->serverPort() : 0;
}

QString WebServer::pin() const {
    return pin_;
}

int WebServer::activeSseClients() const noexcept {
    return static_cast<int>(sse_clients_.size());
}

bool WebServer::hasConnectedClient() const noexcept {
    for (const auto& client : sse_clients_) {
        if (client && client->state() == QAbstractSocket::ConnectedState) {
            return true;
        }
    }
    return false;
}

bool WebServer::hasBackgroundClient() const noexcept {
    for (const auto& client : sse_clients_) {
        if (!client || client->state() != QAbstractSocket::ConnectedState) {
            continue;
        }
        const auto it = clients_.constFind(client.data());
        if (it != clients_.constEnd() && !it->visible) {
            return true;
        }
    }
    return false;
}

QStringList WebServer::localNetworkUrls() const {
    QStringList urls;
    if (!isRunning()) {
        return urls;
    }
    const quint16 port = server_->serverPort();
    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& iface : interfaces) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) ||
            !flags.testFlag(QNetworkInterface::IsRunning) ||
            flags.testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            const QHostAddress addr = entry.ip();
            if (addr.protocol() == QAbstractSocket::IPv4Protocol && !addr.isLoopback()) {
                const QString url = QStringLiteral("http://%1:%2").arg(addr.toString()).arg(port);
                if (!urls.contains(url)) {
                    urls.append(url);
                }
            }
        }
    }
    if (urls.isEmpty()) {
        urls.append(QStringLiteral("http://127.0.0.1:%1").arg(port));
    }
    return urls;
}

void WebServer::onNewConnection() {
    while (server_->hasPendingConnections()) {
        QTcpSocket* socket = server_->nextPendingConnection();
        if (!socket) continue;
        clients_.insert(socket, ClientBuffer{});
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
            onSocketReadyRead(socket);
        });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
            onSocketDisconnected(socket);
        });
    }
}

void WebServer::onSocketDisconnected(QTcpSocket* socket) {
    clients_.remove(socket);
    sse_clients_.erase(
        std::remove_if(sse_clients_.begin(), sse_clients_.end(),
                       [socket](const QPointer<QTcpSocket>& p) { return !p || p.data() == socket; }),
        sse_clients_.end());
    socket->deleteLater();
}

void WebServer::onSocketReadyRead(QTcpSocket* socket) {
    auto it = clients_.find(socket);
    if (it == clients_.end() || it->isSse) {
        return;
    }

    it->data.append(socket->readAll());
    if (it->data.size() > kMaxRequestBytes) {
        sendJson(socket, 413, "Payload Too Large", QJsonObject{{QStringLiteral("error"), QStringLiteral("Request too large")}});
        socket->disconnectFromHost();
        return;
    }

    if (!it->headersParsed) {
        const qsizetype end_idx = it->data.indexOf("\r\n\r\n");
        if (end_idx < 0) {
            return;
        }
        it->headerEnd = end_idx;
        it->headersParsed = true;

        const QByteArray header_block = it->data.left(end_idx);
        const QList<QByteArray> lines = header_block.split('\n');
        for (qsizetype i = 1; i < lines.size(); ++i) {
            QByteArray line = lines[i].trimmed();
            const qsizetype colon = line.indexOf(':');
            if (colon <= 0) continue;
            const QByteArray key = line.left(colon).trimmed().toLower();
            if (key == "content-length") {
                bool ok = false;
                const qint64 len = line.mid(colon + 1).trimmed().toLongLong(&ok);
                if (!ok || len < 0 || len > kMaxRequestBytes) {
                    sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid Content-Length")}});
                    socket->disconnectFromHost();
                    return;
                }
                it->contentLength = len;
            }
        }
    }

    const qsizetype body_start = it->headerEnd + 4;
    if (it->data.size() - body_start < it->contentLength) {
        return;
    }

    const QByteArray header_block = it->data.left(it->headerEnd);
    const QByteArray body = it->data.mid(body_start, it->contentLength);
    it->data.remove(0, body_start + it->contentLength);
    it->headersParsed = false;
    it->headerEnd = -1;
    it->contentLength = 0;

    const QList<QByteArray> lines = header_block.split('\n');
    if (lines.isEmpty()) {
        sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Malformed request")}});
        socket->disconnectFromHost();
        return;
    }

    const QList<QByteArray> req_parts = lines[0].trimmed().split(' ');
    if (req_parts.size() < 2) {
        sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Malformed request line")}});
        socket->disconnectFromHost();
        return;
    }

    const QString method = QString::fromLatin1(req_parts[0]).toUpper();
    const QString target = QString::fromUtf8(req_parts[1]);

    QHash<QString, QString> headers;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines[i].trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon <= 0) continue;
        headers.insert(
            QString::fromLatin1(line.left(colon).trimmed().toLower()),
            QString::fromUtf8(line.mid(colon + 1).trimmed()));
    }

    handleRequest(socket, method, target, headers, body);
}

void WebServer::handleRequest(QTcpSocket* socket,
                              const QString& method,
                              const QString& rawTarget,
                              const QHash<QString, QString>& headers,
                              const QByteArray& body) {
    QString path = rawTarget;
    QString query;
    const qsizetype q_idx = rawTarget.indexOf('?');
    if (q_idx >= 0) {
        path = rawTarget.left(q_idx);
        query = rawTarget.mid(q_idx + 1);
    }

    // Public routes: Web UI shell and health probe
    if (method == QLatin1String("GET") && (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
        sendResponse(socket, 200, "OK", "text/html; charset=utf-8", index_html_);
        socket->disconnectFromHost();
        return;
    }
    if (method == QLatin1String("GET") && path == QLatin1String("/favicon.ico")) {
        sendResponse(socket, 204, "No Content", "image/x-icon", {});
        socket->disconnectFromHost();
        return;
    }
    if (method == QLatin1String("GET") && path.startsWith(QLatin1String("/katex/"))) {
        if (katex_dir_.isEmpty()) {
            sendJson(socket, 404, "Not Found", QJsonObject{{QStringLiteral("error"), QStringLiteral("KaTeX assets unavailable.")}});
            socket->disconnectFromHost();
            return;
        }
        const QString rel = percentDecode(path.mid(7));
        if (rel.isEmpty() || rel.contains(QLatin1String("..")) || rel.contains(QLatin1Char('\\')) || rel.startsWith(QLatin1Char('/'))) {
            sendJson(socket, 403, "Forbidden", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid asset path.")}});
            socket->disconnectFromHost();
            return;
        }
        const QFileInfo fi(QDir(katex_dir_).filePath(rel));
        const QString canonical = fi.canonicalFilePath();
        const QString root_prefix = katex_dir_.endsWith(QLatin1Char('/')) ? katex_dir_ : (katex_dir_ + QLatin1Char('/'));
        if (!fi.exists() || !fi.isFile() || !canonical.startsWith(root_prefix)) {
            sendJson(socket, 404, "Not Found", QJsonObject{{QStringLiteral("error"), QStringLiteral("Asset not found.")}});
            socket->disconnectFromHost();
            return;
        }
        QFile f(canonical);
        if (!f.open(QIODevice::ReadOnly)) {
            sendJson(socket, 404, "Not Found", QJsonObject{{QStringLiteral("error"), QStringLiteral("Unable to read asset.")}});
            socket->disconnectFromHost();
            return;
        }
        sendResponse(socket, 200, "OK", mimeTypeForPath(canonical), f.readAll(),
                     {{"Cache-Control", "public, max-age=86400"}});
        socket->disconnectFromHost();
        return;
    }
    if (method == QLatin1String("GET") && path == QLatin1String("/api/health")) {
        sendJson(socket, 200, "OK", QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("auth_required"), true},
            {QStringLiteral("authenticated"), isAuthorized(headers, query)}
        });
        socket->disconnectFromHost();
        return;
    }

    // PIN authentication endpoint with brute-force lockout
    if (method == QLatin1String("POST") && path == QLatin1String("/api/auth")) {
        const QString ip = normalizeClientIp(socket);
        const QDateTime now = QDateTime::currentDateTimeUtc();
        auto& fail = failed_auth_[ip];
        if (fail.lockedUntil.isValid() && fail.lockedUntil > now) {
            const qint64 retry_sec = std::max<qint64>(1, now.secsTo(fail.lockedUntil));
            sendJson(socket, 429, "Too Many Requests", QJsonObject{
                {QStringLiteral("error"), QStringLiteral("Too many failed attempts. Try again in %1s.").arg(retry_sec)},
                {QStringLiteral("retry_after"), retry_sec}
            }, {{"Retry-After", QByteArray::number(retry_sec)}});
            socket->disconnectFromHost();
            return;
        }

        if (pin_.isEmpty()) {
            sendJson(socket, 403, "Forbidden", QJsonObject{{QStringLiteral("error"), QStringLiteral("No PIN configured.")}});
            socket->disconnectFromHost();
            return;
        }

        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        const QString supplied = (err.error == QJsonParseError::NoError && doc.isObject())
            ? doc.object().value(QStringLiteral("pin")).toString().trimmed()
            : QString();

        if (supplied.isEmpty() || !constantTimeEqual(supplied.toUtf8(), pin_.toUtf8())) {
            fail.count += 1;
            if (fail.count >= kMaxFailedAttempts) {
                fail.lockedUntil = now.addSecs(kLockoutSeconds);
                fail.count = 0;
                sendJson(socket, 429, "Too Many Requests", QJsonObject{
                    {QStringLiteral("error"), QStringLiteral("Too many failed attempts. Locked for %1s.").arg(kLockoutSeconds)},
                    {QStringLiteral("retry_after"), kLockoutSeconds}
                }, {{"Retry-After", QByteArray::number(kLockoutSeconds)}});
            } else {
                const int remaining = kMaxFailedAttempts - fail.count;
                sendJson(socket, 401, "Unauthorized", QJsonObject{
                    {QStringLiteral("error"), QStringLiteral("Invalid PIN (%1 attempts remaining).").arg(remaining)}
                });
            }
            socket->disconnectFromHost();
            return;
        }

        failed_auth_.remove(ip);
        const QString token = createSession();
        const QByteArray cookie = QByteArray("ciel_session=") + token.toLatin1() +
            "; HttpOnly; SameSite=Strict; Path=/; Max-Age=" + QByteArray::number(kSessionTtlSeconds);
        sendJson(socket, 200, "OK", QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("token"), token}
        }, {{"Set-Cookie", cookie}});
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/logout")) {
        QString tokenHash;
        if (isAuthorized(headers, query, &tokenHash)) {
            sessions_.remove(tokenHash);
            saveSessionsToDisk();
        }
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}},
                 {{"Set-Cookie", "ciel_session=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0"}});
        socket->disconnectFromHost();
        return;
    }

    // All remaining /api/* routes require a valid authenticated session
    if (path.startsWith(QLatin1String("/api/"))) {
        if (!isAuthorized(headers, query)) {
            sendJson(socket, 401, "Unauthorized", QJsonObject{{QStringLiteral("error"), QStringLiteral("Authentication required.")}});
            socket->disconnectFromHost();
            return;
        }
    }

    // SSE live event stream
    if (method == QLatin1String("GET") && path == QLatin1String("/api/events")) {
        const QString client_id = extractQueryParam(query, QStringLiteral("clientId")).trimmed();
        const QString vis_param = extractQueryParam(query, QStringLiteral("visible")).trimmed().toLower();
        if (auto it = clients_.find(socket); it != clients_.end()) {
            it->isSse = true;
            it->clientId = client_id;
            it->visible = (vis_param != QLatin1String("0") && vis_param != QLatin1String("false"));
        }
        QByteArray resp;
        resp.append("HTTP/1.1 200 OK\r\n");
        resp.append("Content-Type: text/event-stream\r\n");
        resp.append("Cache-Control: no-cache, no-store\r\n");
        resp.append("Connection: keep-alive\r\n");
        resp.append("X-Accel-Buffering: no\r\n");
        resp.append("X-Content-Type-Options: nosniff\r\n");
        resp.append("\r\n");
        socket->write(resp);
        socket->flush();

        sse_clients_.append(QPointer<QTcpSocket>(socket));
        writeSseEvent(socket, "state", stateSnapshot());
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/client-state")) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid JSON body.")}});
            socket->disconnectFromHost();
            return;
        }
        const QJsonObject obj = doc.object();
        const QString client_id = obj.value(QStringLiteral("clientId")).toString().trimmed();
        const bool visible = obj.value(QStringLiteral("visible")).toBool(true);
        for (const auto& client : sse_clients_) {
            if (!client || client->state() != QAbstractSocket::ConnectedState) {
                continue;
            }
            auto it = clients_.find(client.data());
            if (it == clients_.end()) continue;
            if (client_id.isEmpty() || it->clientId == client_id) {
                it->visible = visible;
            }
        }
        sendJson(socket, 200, "OK", QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("backgroundClients"), hasBackgroundClient()}
        });
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("GET") && path == QLatin1String("/api/state")) {
        sendJson(socket, 200, "OK", stateSnapshot());
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("GET") && path == QLatin1String("/api/threads")) {
        if (handlers_.refreshThreads) handlers_.refreshThreads();
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("threads"), threads_}});
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/threads/new")) {
        if (handlers_.newChat) handlers_.newChat();
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        socket->disconnectFromHost();
        return;
    }

    if (path.startsWith(QLatin1String("/api/threads/"))) {
        const QString rest = path.mid(13); // after "/api/threads/"
        if (method == QLatin1String("POST") && rest.endsWith(QLatin1String("/select"))) {
            const QString id = percentDecode(rest.left(rest.size() - 7));
            if (id.isEmpty()) {
                sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Missing thread id.")}});
            } else {
                if (handlers_.selectThread) handlers_.selectThread(id);
                sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
            }
            socket->disconnectFromHost();
            return;
        }
        if (method == QLatin1String("DELETE")) {
            const QString id = percentDecode(rest);
            if (id.isEmpty()) {
                sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Missing thread id.")}});
            } else {
                if (handlers_.deleteThread) handlers_.deleteThread(id);
                sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
            }
            socket->disconnectFromHost();
            return;
        }
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/send")) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid JSON body.")}});
            socket->disconnectFromHost();
            return;
        }
        const QString text = doc.object().value(QStringLiteral("text")).toString().trimmed();
        const bool steer = doc.object().value(QStringLiteral("steer")).toBool(false);
        QStringList images;
        const QJsonArray img_val = doc.object().value(QStringLiteral("images")).toArray();
        bool bad_image = false;
        for (const QJsonValue& v : img_val) {
            const QString uri = v.toString().trimmed();
            // Only inline image data URIs are accepted; never local paths.
            if (!uri.startsWith(QLatin1String("data:image/"))) {
                bad_image = true;
                break;
            }
            images.append(uri);
        }
        if (bad_image || img_val.size() > 8) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid image attachments.")}});
            socket->disconnectFromHost();
            return;
        }
        if (text.isEmpty() && images.isEmpty()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Message text is empty.")}});
            socket->disconnectFromHost();
            return;
        }
        if (handlers_.sendMessage) handlers_.sendMessage(text, steer, images);
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/edit_user_turn")) {
        // Edit-and-resend / retry parity with the Qt GUI: rewind to a user turn
        // and re-run it with the given text/images.
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid JSON body.")}});
            socket->disconnectFromHost();
            return;
        }
        const QJsonObject obj = doc.object();
        const int turn_idx = obj.value(QStringLiteral("turn_idx")).toInt(-1);
        const QString text = obj.value(QStringLiteral("text")).toString().trimmed();
        QStringList images;
        const QJsonArray img_val = obj.value(QStringLiteral("images")).toArray();
        bool bad_image = false;
        for (const QJsonValue& v : img_val) {
            const QString uri = v.toString().trimmed();
            // Only inline image data URIs are accepted; never local paths.
            if (!uri.startsWith(QLatin1String("data:image/"))) {
                bad_image = true;
                break;
            }
            images.append(uri);
        }
        if (turn_idx < 0 || bad_image || img_val.size() > 8) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid turn or image attachments.")}});
            socket->disconnectFromHost();
            return;
        }
        if (text.isEmpty() && images.isEmpty()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Message text is empty.")}});
            socket->disconnectFromHost();
            return;
        }
        if (busy_) {
            sendJson(socket, 409, "Conflict", QJsonObject{{QStringLiteral("error"), QStringLiteral("Cannot edit while a turn is running.")}});
            socket->disconnectFromHost();
            return;
        }
        if (!handlers_.editUserTurn) {
            sendJson(socket, 501, "Not Implemented", QJsonObject{{QStringLiteral("error"), QStringLiteral("Edit not available.")}});
            socket->disconnectFromHost();
            return;
        }
        handlers_.editUserTurn(turn_idx, text, images);
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/cancel")) {
        if (handlers_.cancelTurn) handlers_.cancelTurn();
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/model")) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        const QString model = (err.error == QJsonParseError::NoError && doc.isObject())
            ? doc.object().value(QStringLiteral("model")).toString().trimmed()
            : QString();
        if (model.isEmpty()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Missing model id.")}});
        } else {
            if (handlers_.setModel) handlers_.setModel(model);
            sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        }
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/effort")) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid JSON body.")}});
        } else {
            const QString effort = doc.object().value(QStringLiteral("effort")).toString().trimmed();
            if (handlers_.setEffort) handlers_.setEffort(effort);
            sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        }
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("GET") && path == QLatin1String("/api/jobs")) {
        if (handlers_.refreshJobs) handlers_.refreshJobs();
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("jobs"), jobs_}});
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path.startsWith(QLatin1String("/api/jobs/")) && path.endsWith(QLatin1String("/kill"))) {
        const QString id_str = path.mid(10, path.size() - 10 - 5);
        bool ok = false;
        const int job_id = id_str.toInt(&ok);
        if (!ok || job_id <= 0) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid job id.")}});
        } else {
            if (handlers_.killJob) handlers_.killJob(job_id);
            sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        }
        socket->disconnectFromHost();
        return;
    }

    if (method == QLatin1String("POST") && path == QLatin1String("/api/confirm")) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Invalid JSON body.")}});
            socket->disconnectFromHost();
            return;
        }
        const QJsonObject obj = doc.object();
        const quint64 req_id = static_cast<quint64>(obj.value(QStringLiteral("request_id")).toDouble(0));
        const bool approved = obj.value(QStringLiteral("approved")).toBool(false);
        const QString scope = obj.value(QStringLiteral("scope")).toString(QStringLiteral("once"));

        if (req_id == 0) {
            sendJson(socket, 400, "Bad Request", QJsonObject{{QStringLiteral("error"), QStringLiteral("Missing request_id.")}});
            socket->disconnectFromHost();
            return;
        }

        noteConfirmResolved(req_id, approved, scope);
        if (handlers_.resolveConfirm) {
            handlers_.resolveConfirm(req_id, approved, scope);
        }
        sendJson(socket, 200, "OK", QJsonObject{{QStringLiteral("ok"), true}});
        socket->disconnectFromHost();
        return;
    }

    sendJson(socket, 404, "Not Found", QJsonObject{{QStringLiteral("error"), QStringLiteral("Not found.")}});
    socket->disconnectFromHost();
}

void WebServer::sendResponse(QTcpSocket* socket,
                             int statusCode,
                             const QByteArray& reason,
                             const QByteArray& contentType,
                             const QByteArray& body,
                             const QVector<QPair<QByteArray, QByteArray>>& extraHeaders) {
    if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    QByteArray resp;
    resp.reserve(body.size() + 320);
    resp.append("HTTP/1.1 ");
    resp.append(QByteArray::number(statusCode));
    resp.append(' ');
    resp.append(reason);
    resp.append("\r\n");
    resp.append("Content-Type: ");
    resp.append(contentType);
    resp.append("\r\n");
    resp.append("Content-Length: ");
    resp.append(QByteArray::number(body.size()));
    resp.append("\r\n");
    resp.append("X-Content-Type-Options: nosniff\r\n");
    resp.append("X-Frame-Options: DENY\r\n");
    resp.append("Referrer-Policy: no-referrer\r\n");
    if (contentType.startsWith("application/json")) {
        resp.append("Cache-Control: no-store\r\n");
    }
    for (const auto& [k, v] : extraHeaders) {
        resp.append(k);
        resp.append(": ");
        resp.append(v);
        resp.append("\r\n");
    }
    resp.append("Connection: close\r\n\r\n");
    resp.append(body);
    socket->write(resp);
    socket->flush();
}

void WebServer::sendJson(QTcpSocket* socket,
                         int statusCode,
                         const QByteArray& reason,
                         const QJsonObject& obj,
                         const QVector<QPair<QByteArray, QByteArray>>& extraHeaders) {
    sendResponse(socket, statusCode, reason, "application/json; charset=utf-8",
                 QJsonDocument(obj).toJson(QJsonDocument::Compact), extraHeaders);
}

void WebServer::writeSseEvent(QTcpSocket* socket, const QByteArray& eventName, const QJsonObject& data) {
    if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    QByteArray frame;
    frame.append("event: ");
    frame.append(eventName);
    frame.append("\ndata: ");
    frame.append(QJsonDocument(data).toJson(QJsonDocument::Compact));
    frame.append("\n\n");
    socket->write(frame);
    socket->flush();
}

void WebServer::broadcastSse(const QByteArray& eventName, const QJsonObject& data) {
    if (sse_clients_.isEmpty()) {
        return;
    }
    sse_clients_.erase(
        std::remove_if(sse_clients_.begin(), sse_clients_.end(),
                       [](const QPointer<QTcpSocket>& p) {
                           return !p || p->state() != QAbstractSocket::ConnectedState;
                       }),
        sse_clients_.end());
    for (const auto& client : sse_clients_) {
        if (client) {
            writeSseEvent(client.data(), eventName, data);
        }
    }
}

void WebServer::sendHeartbeat() {
    if (sse_clients_.isEmpty()) {
        return;
    }
    for (const auto& client : sse_clients_) {
        if (client && client->state() == QAbstractSocket::ConnectedState) {
            client->write(": ping\n\n");
            client->flush();
        }
    }
}

void WebServer::invalidateAllSessions() {
    sessions_.clear();
    if (!session_store_path_.isEmpty()) {
        QFile::remove(session_store_path_);
    }
}

QString WebServer::hashToken(const QString& rawToken) const {
    return QString::fromLatin1(
        QCryptographicHash::hash(rawToken.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QString WebServer::hashPin(const QString& rawPin) const {
    return QString::fromLatin1(
        QCryptographicHash::hash(QByteArray("ciel-pin-v1:") + rawPin.toUtf8(), QCryptographicHash::Sha256).toHex());
}

void WebServer::pruneExpiredSessions() const {
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (!it->expiresAt.isValid() || it->expiresAt <= now) {
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
}

void WebServer::loadSessionsFromDisk() {
    sessions_.clear();
    if (session_store_path_.isEmpty() || pin_.isEmpty()) {
        return;
    }
    QFile f(session_store_path_);
    if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    const QJsonObject root = doc.object();
    const QString stored_pin_hash = root.value(QStringLiteral("pinHash")).toString();
    if (stored_pin_hash.isEmpty() || !constantTimeEqual(stored_pin_hash.toUtf8(), hashPin(pin_).toUtf8())) {
        // PIN changed while stopped; wipe stale sessions.
        QFile::remove(session_store_path_);
        return;
    }
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const QJsonObject map = root.value(QStringLiteral("sessions")).toObject();
    for (auto it = map.constBegin(); it != map.constEnd(); ++it) {
        const QDateTime exp = QDateTime::fromString(it.value().toString(), Qt::ISODateWithMs).toUTC();
        if (it.key().size() == 64 && exp.isValid() && exp > now) {
            sessions_.insert(it.key(), SessionEntry{exp});
        }
    }
}

void WebServer::saveSessionsToDisk() const {
    if (session_store_path_.isEmpty() || pin_.isEmpty()) {
        return;
    }
    pruneExpiredSessions();
    const QFileInfo fi(session_store_path_);
    QDir().mkpath(fi.absolutePath());
    QJsonObject map;
    for (auto it = sessions_.constBegin(); it != sessions_.constEnd(); ++it) {
        map.insert(it.key(), it->expiresAt.toUTC().toString(Qt::ISODateWithMs));
    }
    const QJsonObject root{
        {QStringLiteral("pinHash"), hashPin(pin_)},
        {QStringLiteral("sessions"), map}
    };
    QFile f(session_store_path_);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    f.close();
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

void WebServer::closeAllSseClients() {
    for (const auto& client : sse_clients_) {
        if (client) {
            client->disconnectFromHost();
        }
    }
    sse_clients_.clear();
}

bool WebServer::isAuthorized(const QHash<QString, QString>& headers, const QString& queryString, QString* outToken) const {
    QString token;
    const QString auth = headers.value(QStringLiteral("authorization"));
    if (auth.startsWith(QLatin1String("Bearer "), Qt::CaseInsensitive)) {
        token = auth.mid(7).trimmed();
    }
    if (token.isEmpty()) {
        token = extractCookie(headers.value(QStringLiteral("cookie")), QStringLiteral("ciel_session"));
    }
    if (token.isEmpty()) {
        token = extractQueryParam(queryString, QStringLiteral("token"));
    }
    if (token.isEmpty()) {
        return false;
    }

    const QString key = hashToken(token);
    const auto it = sessions_.constFind(key);
    if (it == sessions_.constEnd()) {
        return false;
    }
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (it->expiresAt <= now) {
        sessions_.remove(key);
        saveSessionsToDisk();
        return false;
    }
    if (outToken) {
        *outToken = key;
    }
    return true;
}

QString WebServer::createSession() {
    pruneExpiredSessions();
    if (sessions_.size() >= kMaxSessions) {
        sessions_.erase(sessions_.begin());
    }

    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32*>(raw.data()), raw.size() / 4);
    const QString token = QString::fromLatin1(raw.toHex());
    sessions_.insert(hashToken(token), SessionEntry{QDateTime::currentDateTimeUtc().addSecs(kSessionTtlSeconds)});
    saveSessionsToDisk();
    return token;
}

QString WebServer::extractCookie(const QString& cookieHeader, const QString& name) {
    const QStringList parts = cookieHeader.split(';', Qt::SkipEmptyParts);
    const QString prefix = name + QLatin1Char('=');
    for (const QString& part : parts) {
        const QString trimmed = part.trimmed();
        if (trimmed.startsWith(prefix)) {
            return trimmed.mid(prefix.size()).trimmed();
        }
    }
    return {};
}

QString WebServer::extractQueryParam(const QString& queryString, const QString& key) {
    if (queryString.isEmpty()) return {};
    QUrlQuery q(queryString);
    return q.queryItemValue(key);
}

QString WebServer::normalizeClientIp(const QTcpSocket* socket) {
    if (!socket) return QStringLiteral("unknown");
    QHostAddress addr = socket->peerAddress();
    bool ok = false;
    const quint32 ipv4 = addr.toIPv4Address(&ok);
    if (ok) {
        return QHostAddress(ipv4).toString();
    }
    return addr.toString();
}

bool WebServer::constantTimeEqual(const QByteArray& a, const QByteArray& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (qsizetype i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

// --- Live State Mirror ---

QJsonObject WebServer::stateSnapshot() const {
    return QJsonObject{
        {QStringLiteral("busy"), busy_},
        {QStringLiteral("currentThreadId"), current_thread_id_},
        {QStringLiteral("currentThreadTitle"), current_thread_title_},
        {QStringLiteral("activeModel"), active_model_},
        {QStringLiteral("reasoningEffort"), reasoning_effort_},
        {QStringLiteral("usedTokens"), used_tokens_},
        {QStringLiteral("maxTokens"), max_tokens_},
        {QStringLiteral("cacheTokens"), cache_tokens_},
        {QStringLiteral("tps"), tps_},
        {QStringLiteral("status"), status_text_},
        {QStringLiteral("messages"), messages_},
        {QStringLiteral("threads"), threads_},
        {QStringLiteral("models"), models_},
        {QStringLiteral("modelsError"), models_error_},
        {QStringLiteral("jobs"), jobs_},
        {QStringLiteral("pendingConfirms"), pending_confirms_},
        {QStringLiteral("dreaming"), dreaming_},
        {QStringLiteral("dreamStatus"), dream_status_},
        {QStringLiteral("dreamStartedAt"), dream_started_at_},
        {QStringLiteral("dreamStartedMs"), dream_started_utc_.isValid() ? dream_started_utc_.toMSecsSinceEpoch() : 0}
    };
}

void WebServer::ensureAssistantMessageExists() {
    if (active_assistant_index_ >= 0 && active_assistant_index_ < messages_.size()) {
        return;
    }
    QJsonObject msg{
        {QStringLiteral("role"), QStringLiteral("assistant")},
        {QStringLiteral("text"), QString()},
        {QStringLiteral("summaryEvent"), QString()},
        {QStringLiteral("events"), QJsonArray{}},
        {QStringLiteral("tps"), 0.0}
    };
    active_assistant_index_ = static_cast<int>(messages_.size());
    messages_.append(msg);
}

void WebServer::closeActiveReasoning() {
    if (in_reasoning_ && reasoning_started_at_.isValid()) {
        segment_reasoning_ms_ += reasoning_started_at_.msecsTo(QDateTime::currentDateTimeUtc());
    }
    in_reasoning_ = false;
    active_reasoning_event_index_ = -1;
    active_reasoning_.clear();
}

QString WebServer::buildSegmentSummary() const {
    QStringList parts;
    const bool has_events = (active_assistant_index_ >= 0 && active_assistant_index_ < messages_.size() &&
                             !messages_[active_assistant_index_].toObject().value(QStringLiteral("events")).toArray().isEmpty());
    if (segment_reasoning_ms_ > 300) {
        parts << QStringLiteral("Thought for %1s").arg(std::max<qint64>(1, segment_reasoning_ms_ / 1000));
    } else if (segment_reasoning_ms_ > 0 || (has_events && segment_tool_count_ == 0)) {
        parts << QStringLiteral("Thought");
    }
    if (segment_tool_count_ > 0) {
        parts << QStringLiteral("%1 tool %2")
                     .arg(segment_tool_count_)
                     .arg(segment_tool_count_ == 1 ? QStringLiteral("call") : QStringLiteral("calls"));
    }
    return parts.join(QStringLiteral(" · "));
}

void WebServer::finalizeCurrentSegmentSummary() {
    if (active_assistant_index_ < 0 || active_assistant_index_ >= messages_.size()) {
        return;
    }
    closeActiveReasoning();
    const QString summary = buildSegmentSummary();
    if (!summary.isEmpty()) {
        QJsonObject msg = messages_[active_assistant_index_].toObject();
        msg.insert(QStringLiteral("summaryEvent"), summary);
        messages_[active_assistant_index_] = msg;
    }
}

void WebServer::startNewSegmentIfNeeded() {
    if (active_assistant_index_ >= 0 && segment_has_prose_) {
        finalizeCurrentSegmentSummary();
        active_assistant_index_ = -1;
        segment_has_prose_ = false;
        segment_tool_count_ = 0;
        segment_reasoning_ms_ = 0;
        active_reasoning_event_index_ = -1;
        active_tool_event_index_.clear();
    }
}

void WebServer::setInitialized(const QString& activeModel, const QString& effort, int usedTokens, int maxTokens, double tps) {
    active_model_ = activeModel;
    reasoning_effort_ = effort;
    used_tokens_ = usedTokens;
    max_tokens_ = maxTokens;
    tps_ = tps;
    broadcastSse("state", stateSnapshot());
}

void WebServer::setBusy(bool busy) {
    busy_ = busy;
    broadcastSse("busy", QJsonObject{{QStringLiteral("busy"), busy}});
}

void WebServer::noteUserMessage(const QString& text, const QStringList& images) {
    QJsonArray img_arr;
    for (const QString& img : images) {
        if (img.startsWith(QLatin1String("data:image/"))) {
            img_arr.append(img);
        }
    }
    QJsonObject msg{
        {QStringLiteral("role"), QStringLiteral("user")},
        {QStringLiteral("text"), text},
        {QStringLiteral("images"), img_arr},
        {QStringLiteral("turnIdx"), next_user_turn_idx_}
    };
    ++next_user_turn_idx_;
    messages_.append(msg);
    active_assistant_index_ = -1;
    segment_has_prose_ = false;
    segment_tool_count_ = 0;
    segment_reasoning_ms_ = 0;
    closeActiveReasoning();
    active_tool_event_index_.clear();
    broadcastSse("user_message", msg);
}

void WebServer::truncateFromUserTurn(int turnIdx) {
    int seen_user = 0;
    qsizetype cut = -1;
    for (qsizetype i = 0; i < messages_.size(); ++i) {
        const QJsonObject msg = messages_[static_cast<size_t>(i)].toObject();
        if (msg.value(QStringLiteral("role")).toString() != QLatin1String("user")) continue;
        if (seen_user == turnIdx) {
            cut = i;
            break;
        }
        ++seen_user;
    }
    if (cut < 0) return;
    for (qsizetype i = cut; i < messages_.size(); ++i) {
        const QJsonObject msg = messages_[static_cast<size_t>(i)].toObject();
        if (msg.value(QStringLiteral("role")).toString() == QLatin1String("user")) --next_user_turn_idx_;
    }
    while (messages_.size() > static_cast<qsizetype>(cut)) {
        messages_.removeLast();
    }
    active_assistant_index_ = -1;
    broadcastSse("state", stateSnapshot());
}

void WebServer::noteSteeringApplied(const QString& text, const QStringList& images) {
    QJsonArray img_arr;
    for (const QString& img : images) {
        if (img.startsWith(QLatin1String("data:image/"))) {
            img_arr.append(img);
        }
    }
    broadcastSse("steer_applied", QJsonObject{
        {QStringLiteral("text"), text},
        {QStringLiteral("images"), img_arr}
    });
}

void WebServer::noteTurnStarted() {
    busy_ = true;
    active_assistant_index_ = -1;
    segment_has_prose_ = false;
    segment_tool_count_ = 0;
    segment_reasoning_ms_ = 0;
    closeActiveReasoning();
    active_tool_event_index_.clear();
    status_text_ = QStringLiteral("Prefilling...");
    broadcastSse("turn_started", QJsonObject{{QStringLiteral("busy"), true}});
}

void WebServer::noteTurnFinished(double tps) {
    busy_ = false;
    tps_ = tps;
    QString summary;
    if (active_assistant_index_ >= 0 && active_assistant_index_ < messages_.size()) {
        finalizeCurrentSegmentSummary();
        QJsonObject msg = messages_[active_assistant_index_].toObject();
        msg.insert(QStringLiteral("tps"), tps);
        summary = msg.value(QStringLiteral("summaryEvent")).toString();
        messages_[active_assistant_index_] = msg;
    }
    active_assistant_index_ = -1;
    segment_has_prose_ = false;
    segment_tool_count_ = 0;
    segment_reasoning_ms_ = 0;
    closeActiveReasoning();
    active_tool_event_index_.clear();
    status_text_.clear();
    broadcastSse("turn_finished", QJsonObject{
        {QStringLiteral("tps"), tps},
        {QStringLiteral("summaryEvent"), summary}
    });
}

void WebServer::noteProseStarted() {
    ensureAssistantMessageExists();
    closeActiveReasoning();
    const QString summary = buildSegmentSummary();
    QJsonObject msg = messages_[active_assistant_index_].toObject();
    if (!summary.isEmpty()) {
        msg.insert(QStringLiteral("summaryEvent"), summary);
        messages_[active_assistant_index_] = msg;
    }
    status_text_ = QStringLiteral("Streaming...");
    broadcastSse("prose_started", QJsonObject{
        {QStringLiteral("summaryEvent"), summary}
    });
}

void WebServer::noteProseDelta(const QString& delta) {
    ensureAssistantMessageExists();
    if (!delta.isEmpty()) {
        segment_has_prose_ = true;
    }
    QJsonObject msg = messages_[active_assistant_index_].toObject();
    msg.insert(QStringLiteral("text"), msg.value(QStringLiteral("text")).toString() + delta);
    messages_[active_assistant_index_] = msg;
    broadcastSse("prose_delta", QJsonObject{{QStringLiteral("delta"), delta}});
}

void WebServer::noteProseEnded() {
    broadcastSse("prose_ended", QJsonObject{});
}

void WebServer::noteReasoningDelta(const QString& delta) {
    startNewSegmentIfNeeded();
    ensureAssistantMessageExists();
    const bool new_entry = !in_reasoning_ || active_reasoning_event_index_ < 0;
    if (!in_reasoning_) {
        in_reasoning_ = true;
        reasoning_started_at_ = QDateTime::currentDateTimeUtc();
    }
    active_reasoning_ += delta;
    status_text_ = QStringLiteral("Reasoning...");

    QJsonObject msg = messages_[active_assistant_index_].toObject();
    QJsonArray events = msg.value(QStringLiteral("events")).toArray();
    if (new_entry || active_reasoning_event_index_ >= events.size()) {
        active_reasoning_event_index_ = static_cast<int>(events.size());
        events.append(QJsonObject{
            {QStringLiteral("isTool"), false},
            {QStringLiteral("timestamp"), QTime::currentTime().toString(QStringLiteral("HH:mm:ss"))},
            {QStringLiteral("title"), QStringLiteral("Thought")},
            {QStringLiteral("command"), QString()},
            {QStringLiteral("output"), delta},
            {QStringLiteral("ok"), true},
            {QStringLiteral("running"), true}
        });
    } else {
        QJsonObject ev = events[active_reasoning_event_index_].toObject();
        ev.insert(QStringLiteral("output"), ev.value(QStringLiteral("output")).toString() + delta);
        events[active_reasoning_event_index_] = ev;
    }
    msg.insert(QStringLiteral("events"), events);
    messages_[active_assistant_index_] = msg;

    broadcastSse("reasoning_delta", QJsonObject{
        {QStringLiteral("delta"), delta},
        {QStringLiteral("newSegment"), new_entry}
    });
}

void WebServer::noteReasoningCleared() {
    closeActiveReasoning();
    broadcastSse("reasoning_cleared", QJsonObject{});
}

void WebServer::noteToolStarted(qulonglong callIdx, const QString& description, const QString& command) {
    if (dreaming_) {
        return;
    }
    startNewSegmentIfNeeded();
    closeActiveReasoning();
    ensureAssistantMessageExists();
    ++segment_tool_count_;

    const QString ts = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    status_text_ = !description.trimmed().isEmpty() ? description.trimmed() : command.simplified().left(48);
    QJsonObject ev{
        {QStringLiteral("isTool"), true},
        {QStringLiteral("timestamp"), ts},
        {QStringLiteral("title"), description},
        {QStringLiteral("command"), command},
        {QStringLiteral("output"), QString()},
        {QStringLiteral("ok"), true},
        {QStringLiteral("running"), true}
    };
    QJsonObject msg = messages_[active_assistant_index_].toObject();
    QJsonArray events = msg.value(QStringLiteral("events")).toArray();
    const int idx = static_cast<int>(events.size());
    events.append(ev);
    msg.insert(QStringLiteral("events"), events);
    messages_[active_assistant_index_] = msg;
    active_tool_event_index_.insert(callIdx, idx);

    broadcastSse("tool_started", QJsonObject{
        {QStringLiteral("callIdx"), static_cast<qint64>(callIdx)},
        {QStringLiteral("timestamp"), ts},
        {QStringLiteral("title"), description},
        {QStringLiteral("command"), command},
        {QStringLiteral("label"), status_text_}
    });
}

void WebServer::noteToolUpdated(qulonglong callIdx, const QString& description, const QString& command) {
    if (dreaming_ && !active_tool_event_index_.contains(callIdx)) {
        return;
    }
    if (active_assistant_index_ >= 0 && active_assistant_index_ < messages_.size() &&
        active_tool_event_index_.contains(callIdx)) {
        const int idx = active_tool_event_index_.value(callIdx);
        QJsonObject msg = messages_[active_assistant_index_].toObject();
        QJsonArray events = msg.value(QStringLiteral("events")).toArray();
        if (idx >= 0 && idx < events.size()) {
            QJsonObject ev = events[idx].toObject();
            ev.insert(QStringLiteral("title"), description);
            ev.insert(QStringLiteral("command"), command);
            events[idx] = ev;
            msg.insert(QStringLiteral("events"), events);
            messages_[active_assistant_index_] = msg;
        }
    }
    broadcastSse("tool_updated", QJsonObject{
        {QStringLiteral("callIdx"), static_cast<qint64>(callIdx)},
        {QStringLiteral("title"), description},
        {QStringLiteral("command"), command}
    });
}

void WebServer::noteToolOutput(qulonglong callIdx, const QString& chunk) {
    if (dreaming_ && !active_tool_event_index_.contains(callIdx)) {
        return;
    }
    if (active_assistant_index_ >= 0 && active_assistant_index_ < messages_.size() &&
        active_tool_event_index_.contains(callIdx)) {
        const int idx = active_tool_event_index_.value(callIdx);
        QJsonObject msg = messages_[active_assistant_index_].toObject();
        QJsonArray events = msg.value(QStringLiteral("events")).toArray();
        if (idx >= 0 && idx < events.size()) {
            QJsonObject ev = events[idx].toObject();
            QString out = ev.value(QStringLiteral("output")).toString() + chunk;
            if (out.size() > kMaxToolOutputChars) {
                out = out.right(kMaxToolOutputChars);
            }
            ev.insert(QStringLiteral("output"), out);
            events[idx] = ev;
            msg.insert(QStringLiteral("events"), events);
            messages_[active_assistant_index_] = msg;
        }
    }
    broadcastSse("tool_output", QJsonObject{
        {QStringLiteral("callIdx"), static_cast<qint64>(callIdx)},
        {QStringLiteral("chunk"), chunk}
    });
}

void WebServer::noteToolEnded(qulonglong callIdx, bool ok) {
    if (dreaming_ && !active_tool_event_index_.contains(callIdx)) {
        return;
    }
    if (active_assistant_index_ >= 0 && active_assistant_index_ < messages_.size() &&
        active_tool_event_index_.contains(callIdx)) {
        const int idx = active_tool_event_index_.value(callIdx);
        QJsonObject msg = messages_[active_assistant_index_].toObject();
        QJsonArray events = msg.value(QStringLiteral("events")).toArray();
        if (idx >= 0 && idx < events.size()) {
            QJsonObject ev = events[idx].toObject();
            ev.insert(QStringLiteral("ok"), ok);
            ev.insert(QStringLiteral("running"), false);
            events[idx] = ev;
            msg.insert(QStringLiteral("events"), events);
            messages_[active_assistant_index_] = msg;
        }
    }
    broadcastSse("tool_ended", QJsonObject{
        {QStringLiteral("callIdx"), static_cast<qint64>(callIdx)},
        {QStringLiteral("ok"), ok}
    });
}

void WebServer::notePromptProgress(int processed, int total, int cache) {
    broadcastSse("prompt_progress", QJsonObject{
        {QStringLiteral("processed"), processed},
        {QStringLiteral("total"), total},
        {QStringLiteral("cache"), cache}
    });
}

void WebServer::noteStatsUpdated(int usedTokens, int maxTokens, int cacheTokens, double tps) {
    used_tokens_ = usedTokens;
    max_tokens_ = maxTokens;
    cache_tokens_ = cacheTokens;
    tps_ = tps;
    broadcastSse("stats", QJsonObject{
        {QStringLiteral("usedTokens"), usedTokens},
        {QStringLiteral("maxTokens"), maxTokens},
        {QStringLiteral("cacheTokens"), cacheTokens},
        {QStringLiteral("tps"), tps}
    });
}

void WebServer::setThreads(const QJsonArray& threads) {
    threads_ = threads;
    broadcastSse("threads", QJsonObject{{QStringLiteral("threads"), threads}});
}

void WebServer::setThreadLoaded(const QString& threadId, const QString& title, const QJsonArray& messages) {
    current_thread_id_ = threadId;
    current_thread_title_ = title;
    // Tag each user message with its turn index so remote clients can address
    // it for edit/retry (matches Agent::rewind_to_user_turn counting: role ==
    // "user" entries only; system events arrive with their own role).
    QJsonArray tagged;
    int turn_idx = 0;
    for (const QJsonValue& v : messages) {
        QJsonObject msg = v.toObject();
        if (msg.value(QStringLiteral("role")).toString() == QLatin1String("user")) {
            msg.insert(QStringLiteral("turnIdx"), turn_idx);
            ++turn_idx;
        }
        tagged.append(msg);
    }
    next_user_turn_idx_ = turn_idx;
    messages_ = tagged;
    active_assistant_index_ = -1;
    active_reasoning_.clear();
    active_tool_event_index_.clear();
    active_dream_index_ = -1;
    broadcastSse("thread_loaded", QJsonObject{
        {QStringLiteral("threadId"), threadId},
        {QStringLiteral("title"), title},
        {QStringLiteral("messages"), messages}
    });
}

void WebServer::noteThreadDeletedActive() {
    current_thread_id_.clear();
    current_thread_title_.clear();
    messages_ = QJsonArray{};
    next_user_turn_idx_ = 0;
    active_assistant_index_ = -1;
    active_dream_index_ = -1;
    broadcastSse("thread_deleted_active", QJsonObject{});
}

void WebServer::setModels(const QJsonArray& models, const QString& error) {
    models_ = models;
    models_error_ = error;
    broadcastSse("models", QJsonObject{
        {QStringLiteral("models"), models},
        {QStringLiteral("error"), error}
    });
}

void WebServer::setActiveModel(const QString& model) {
    active_model_ = model;
    broadcastSse("model_changed", QJsonObject{{QStringLiteral("model"), model}});
}

void WebServer::setReasoningEffort(const QString& effort) {
    reasoning_effort_ = effort;
    broadcastSse("effort_changed", QJsonObject{{QStringLiteral("effort"), effort}});
}

void WebServer::setJobs(const QJsonArray& jobs) {
    jobs_ = jobs;
    broadcastSse("jobs", QJsonObject{{QStringLiteral("jobs"), jobs}});
}

void WebServer::noteConfirmRequested(quint64 requestId, const QString& action, const QString& path, const QString& workspace) {
    for (const auto& existing : pending_confirms_) {
        if (static_cast<quint64>(existing.toObject().value(QStringLiteral("request_id")).toDouble(0)) == requestId) {
            return;
        }
    }
    QJsonObject item{
        {QStringLiteral("request_id"), static_cast<qint64>(requestId)},
        {QStringLiteral("action"), action},
        {QStringLiteral("path"), path},
        {QStringLiteral("workspace"), workspace}
    };
    pending_confirms_.append(item);
    broadcastSse("confirm_requested", item);
}

void WebServer::noteConfirmResolved(quint64 requestId, bool approved, const QString& scope) {
    QJsonArray remaining;
    bool removed = false;
    for (const auto& item : pending_confirms_) {
        if (static_cast<quint64>(item.toObject().value(QStringLiteral("request_id")).toDouble(0)) == requestId) {
            removed = true;
            continue;
        }
        remaining.append(item);
    }
    pending_confirms_ = remaining;
    if (removed) {
        broadcastSse("confirm_resolved", QJsonObject{
            {QStringLiteral("request_id"), static_cast<qint64>(requestId)},
            {QStringLiteral("approved"), approved},
            {QStringLiteral("scope"), scope}});
    }
}

void WebServer::sendPushNotification(const QString& title,
                                     const QString& body,
                                     const QString& kind,
                                     const QString& threadId) {
    broadcastSse("push_notification", QJsonObject{
        {QStringLiteral("title"), title},
        {QStringLiteral("body"), body},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("threadId"), threadId},
        {QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc().toMSecsSinceEpoch()}
    });
}

void WebServer::noteStatusMessage(const QString& status) {
    status_text_ = status;
    broadcastSse("status", QJsonObject{{QStringLiteral("text"), status}});
}

void WebServer::noteNoticeMessage(const QString& notice) {
    broadcastSse("notice", QJsonObject{{QStringLiteral("text"), notice}});
}

void WebServer::noteErrorMessage(const QString& error) {
    broadcastSse("error", QJsonObject{{QStringLiteral("text"), error}});
}

void WebServer::noteDreamStarted() {
    dreaming_ = true;
    dream_started_utc_ = QDateTime::currentDateTimeUtc();
    dream_started_at_ = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    dream_status_ = QStringLiteral("Dreaming...");
    const qint64 started_ms = dream_started_utc_.toMSecsSinceEpoch();

    QJsonObject msg{
        {QStringLiteral("role"), QStringLiteral("dream")},
        {QStringLiteral("text"), dream_status_},
        {QStringLiteral("status"), dream_status_},
        {QStringLiteral("timestamp"), dream_started_at_},
        {QStringLiteral("startedAt"), started_ms},
        {QStringLiteral("active"), true},
        {QStringLiteral("elapsedSec"), 0}
    };

    // Collapse consecutive back-to-back dream rows into a single notice.
    if (!messages_.isEmpty() &&
        messages_.last().toObject().value(QStringLiteral("role")).toString() == QLatin1String("dream")) {
        active_dream_index_ = static_cast<int>(messages_.size() - 1);
        messages_[active_dream_index_] = msg;
    } else {
        active_dream_index_ = static_cast<int>(messages_.size());
        messages_.append(msg);
    }

    broadcastSse("dream_started", QJsonObject{
        {QStringLiteral("timestamp"), dream_started_at_},
        {QStringLiteral("startedAt"), started_ms},
        {QStringLiteral("text"), dream_status_}
    });
}

void WebServer::noteDreamStatus(const QString& status) {
    const QString trimmed = status.trimmed();
    if (!dreaming_ || trimmed.isEmpty()) {
        return;
    }
    dream_status_ = trimmed;
    if (active_dream_index_ >= 0 && active_dream_index_ < messages_.size()) {
        QJsonObject msg = messages_[active_dream_index_].toObject();
        if (msg.value(QStringLiteral("role")).toString() == QLatin1String("dream")) {
            msg.insert(QStringLiteral("text"), dream_status_);
            msg.insert(QStringLiteral("status"), dream_status_);
            messages_[active_dream_index_] = msg;
        }
    }
    broadcastSse("dream_status", QJsonObject{
        {QStringLiteral("text"), dream_status_}
    });
}

void WebServer::noteDreamEnded() {
    if (!dreaming_) {
        return;
    }
    const qint64 elapsed_sec = dream_started_utc_.isValid()
        ? std::max<qint64>(1, dream_started_utc_.msecsTo(QDateTime::currentDateTimeUtc()) / 1000)
        : 1;
    const QString summary = QStringLiteral("Dreamed · %1s").arg(elapsed_sec);

    dreaming_ = false;
    dream_status_.clear();
    dream_started_at_.clear();
    dream_started_utc_ = QDateTime{};

    if (active_dream_index_ >= 0 && active_dream_index_ < messages_.size()) {
        QJsonObject msg = messages_[active_dream_index_].toObject();
        if (msg.value(QStringLiteral("role")).toString() == QLatin1String("dream")) {
            msg.insert(QStringLiteral("active"), false);
            msg.insert(QStringLiteral("elapsedSec"), static_cast<qint64>(elapsed_sec));
            msg.insert(QStringLiteral("text"), summary);
            msg.insert(QStringLiteral("status"), summary);
            messages_[active_dream_index_] = msg;
        }
    }

    broadcastSse("dream_ended", QJsonObject{
        {QStringLiteral("elapsedSec"), static_cast<qint64>(elapsed_sec)},
        {QStringLiteral("text"), summary}
    });
}

} // namespace ciel::studio
