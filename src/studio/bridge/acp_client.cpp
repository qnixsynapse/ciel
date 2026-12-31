#include "bridge/acp_client.hpp"

#include <QDir>
#include <QTimer>

namespace ciel::studio {

namespace {

// nlohmann::json -> Qt conversions (only the shapes ACP uses).
QJsonObject json_to_qobject(const nlohmann::json& j) {
    QJsonObject out;
    if (!j.is_object()) return out;
    for (auto it = j.begin(); it != j.end(); ++it) {
        const QString key = QString::fromStdString(it.key());
        const nlohmann::json& v = *it;
        if (v.is_string()) {
            out.insert(key, QString::fromStdString(v.get<std::string>()));
        } else if (v.is_boolean()) {
            out.insert(key, v.get<bool>());
        } else if (v.is_number_integer()) {
            out.insert(key, qlonglong(v.get<long long>()));
        } else if (v.is_number_unsigned()) {
            out.insert(key, qlonglong(v.get<unsigned long long>()));
        } else if (v.is_number_float()) {
            out.insert(key, v.get<double>());
        } else if (v.is_array()) {
            QJsonArray arr;
            for (const auto& elem : v) {
                if (elem.is_object()) {
                    arr.append(json_to_qobject(elem));
                } else if (elem.is_string()) {
                    arr.append(QString::fromStdString(elem.get<std::string>()));
                } else if (elem.is_boolean()) {
                    arr.append(elem.get<bool>());
                } else if (elem.is_number()) {
                    arr.append(elem.get<double>());
                } else if (elem.is_null()) {
                    arr.append(QJsonValue());
                }
            }
            out.insert(key, arr);
        } else if (v.is_object()) {
            out.insert(key, json_to_qobject(v));
        } else if (v.is_null()) {
            out.insert(key, QJsonValue());
        }
    }
    return out;
}

QJsonArray json_to_qarray(const nlohmann::json& j) {
    QJsonArray out;
    if (!j.is_array()) return out;
    for (const auto& v : j) {
        if (v.is_object()) {
            out.append(json_to_qobject(v));
        } else if (v.is_string()) {
            out.append(QString::fromStdString(v.get<std::string>()));
        } else if (v.is_boolean()) {
            out.append(v.get<bool>());
        } else if (v.is_number()) {
            out.append(v.get<double>());
        } else if (v.is_null()) {
            out.append(QJsonValue());
        }
    }
    return out;
}

QString json_get_str(const nlohmann::json& j, const char* key) {
    if (j.is_object() && j.contains(key) && j[key].is_string()) {
        return QString::fromStdString(j[key].get<std::string>());
    }
    return QString();
}

// Splits "data:<mime>;base64,<payload>" into (mime, payload). Returns false
// for anything else so callers can skip unsupported URIs.
bool split_data_uri(const QString& uri, QString* mime, QString* payload) {
    if (!uri.startsWith(QStringLiteral("data:"))) return false;
    const int comma = uri.indexOf(QLatin1Char(','));
    if (comma < 0) return false;
    const QString header = uri.mid(5, comma - 5); // after "data:"
    if (!header.endsWith(QStringLiteral(";base64"), Qt::CaseInsensitive)) return false;
    *mime = header.left(header.length() - QStringLiteral(";base64").length());
    if (mime->isEmpty()) *mime = QStringLiteral("application/octet-stream");
    *payload = uri.mid(comma + 1);
    return true;
}

} // namespace

AcpClient::AcpClient(QObject* parent) : QObject(parent) {
    process_.setProcessChannelMode(QProcess::SeparateChannels);
}

AcpClient::~AcpClient() {
    if (process_.state() != QProcess::NotRunning) {
        process_.kill();
        process_.waitForFinished(1000);
    }
}

void AcpClient::wireProcess() {
    if (wired_) return;
    wired_ = true;
    connect(&process_, &QProcess::readyReadStandardOutput, this, &AcpClient::handleStdout);
    connect(&process_, &QProcess::readyReadStandardError, this, &AcpClient::handleStderr);
    connect(&process_, &QProcess::finished, this, &AcpClient::handleFinished);
    connect(&process_, &QProcess::errorOccurred, this, &AcpClient::handleProcessError);
    connect(&process_, &QProcess::started, this, [this]() { sendInitialize(); });
}

void AcpClient::start(const ciel::AcpAgentProfile& profile) {
    if (profile.command.empty()) {
        emit errorOccurred(QStringLiteral("ACP agent profile has no command"));
        return;
    }
    if (process_.state() != QProcess::NotRunning) {
        // Hard-restart: kill whatever is running before spawning the new agent.
        process_.kill();
        process_.waitForFinished(1000);
    }
    agent_name_ = QString::fromStdString(profile.name);
    if (agent_name_.isEmpty()) agent_name_ = QString::fromStdString(profile.command);

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const auto& [key, value] : profile.env) {
        env.insert(QString::fromStdString(key), QString::fromStdString(value));
    }
    process_.setProcessEnvironment(env);
    process_.setWorkingDirectory(QDir::homePath());

    QStringList args;
    for (const auto& arg : profile.args) {
        args << QString::fromStdString(arg);
    }
    handshake_done_ = false;
    prompt_active_ = false;
    stopping_ = false;
    session_id_.clear();
    stdout_buffer_.clear();
    stderr_buffer_.clear();
    pending_requests_.clear();
    next_request_id_ = 1;

    wireProcess();
    process_.start(QString::fromStdString(profile.command), args);
    if (!process_.waitForStarted(3000)) {
        emit errorOccurred(QStringLiteral("Failed to start ACP agent: %1")
                               .arg(QString::fromStdString(profile.command)));
    }
}

void AcpClient::stop() {
    if (process_.state() == QProcess::NotRunning) return;
    stopping_ = true;
    process_.terminate();
    // Hard kill if the agent ignores SIGTERM.
    QTimer::singleShot(2000, this, [this]() {
        if (process_.state() != QProcess::NotRunning) {
            process_.kill();
        }
    });
}

bool AcpClient::isRunning() const {
    return process_.state() != QProcess::NotRunning;
}

bool AcpClient::isHandshakeDone() const {
    return handshake_done_;
}

void AcpClient::send(const nlohmann::json& message) {
    if (process_.state() == QProcess::NotRunning) return;
    process_.write(QByteArray::fromStdString(message.dump()) + '\n');
}

quint64 AcpClient::trackRequest(const QString& purpose) {
    const quint64 id = next_request_id_++;
    pending_requests_[id] = purpose;
    return id;
}

void AcpClient::sendInitialize() {
    const quint64 id = trackRequest(QStringLiteral("initialize"));
    send(make_request(static_cast<int>(id), "initialize",
                      nlohmann::json{{"protocolVersion", kAcpProtocolVersion},
                                     {"clientInfo", nlohmann::json{{"name", "ciel-studio"},
                                                                   {"title", "Ciel Studio"},
                                                                   {"version", "0.1.0"}}},
                                     {"clientCapabilities", nlohmann::json::object()}}));
}

void AcpClient::sendSessionNew() {
    const quint64 id = trackRequest(QStringLiteral("session/new"));
    send(make_request(static_cast<int>(id), "session/new", nlohmann::json::object()));
}

void AcpClient::sendPrompt(const QString& text, const QStringList& image_data_uris) {
    if (!handshake_done_ || session_id_.isEmpty()) {
        emit errorOccurred(QStringLiteral("ACP session not ready"));
        return;
    }
    nlohmann::json prompt = nlohmann::json::array();
    prompt.push_back(nlohmann::json{{"type", "text"}, {"text", text.toStdString()}});
    for (const auto& uri : image_data_uris) {
        QString mime;
        QString payload;
        if (split_data_uri(uri, &mime, &payload)) {
            prompt.push_back(nlohmann::json{{"type", "image"},
                                            {"data", payload.toStdString()},
                                            {"mimeType", mime.toStdString()}});
        }
    }
    const quint64 id = trackRequest(QStringLiteral("session/prompt"));
    prompt_active_ = true;
    send(make_request(static_cast<int>(id), "session/prompt",
                      nlohmann::json{{"sessionId", session_id_.toStdString()},
                                     {"prompt", prompt}}));
}

void AcpClient::cancelPrompt() {
    if (session_id_.isEmpty()) return;
    send(make_notification("session/cancel",
                           nlohmann::json{{"sessionId", session_id_.toStdString()}}));
}

void AcpClient::setModel(const QString& model) {
    if (!handshake_done_ || session_id_.isEmpty()) return;
    const quint64 id = trackRequest(QStringLiteral("session/set_model"));
    send(make_request(static_cast<int>(id), "session/set_model",
                      nlohmann::json{{"sessionId", session_id_.toStdString()},
                                     {"modelId", model.toStdString()}}));
}

void AcpClient::respondToPermission(const QString& request_id, const QString& option_id) {
    send(make_response(request_id.toStdString(),
                       nlohmann::json{{"outcome", option_id.toStdString()},
                                      {"optionId", option_id.toStdString()}}));
}

void AcpClient::handleStdout() {
    stdout_buffer_.append(process_.readAllStandardOutput());
    int idx;
    while ((idx = stdout_buffer_.indexOf('\n')) != -1) {
        const QByteArray line = stdout_buffer_.left(idx);
        stdout_buffer_.remove(0, idx + 1);
        consumeLine(line);
    }
}

void AcpClient::handleStderr() {
    stderr_buffer_.append(process_.readAllStandardError());
    int idx;
    while ((idx = stderr_buffer_.indexOf('\n')) != -1) {
        const QByteArray line = stderr_buffer_.left(idx);
        stderr_buffer_.remove(0, idx + 1);
        if (!line.trimmed().isEmpty()) {
            emit stderrOutput(QString::fromStdString(line.toStdString()));
        }
    }
}

void AcpClient::consumeLine(const QByteArray& line) {
    if (line.trimmed().isEmpty()) return;
    const auto parsed = parse_message(QString::fromStdString(line.toStdString()).toStdString());
    if (!parsed.ok) {
        emit errorOccurred(QStringLiteral("Malformed ACP message: %1").arg(QString::fromStdString(parsed.error_message)));
        return;
    }
    const nlohmann::json& msg = parsed.message;
    if (msg.contains("method")) {
        if (msg.contains("id")) {
            handleAgentRequest(msg);
        } else {
            handleAgentNotification(msg);
        }
    } else {
        handleAgentResponse(msg);
    }
}

void AcpClient::handleAgentResponse(const nlohmann::json& msg) {
    quint64 id = 0;
    if (msg.contains("id") && msg["id"].is_number_integer()) {
        id = static_cast<quint64>(msg["id"].get<long long>());
    }
    QString purpose;
    auto it = pending_requests_.find(id);
    if (it != pending_requests_.end()) {
        purpose = it->second;
        pending_requests_.erase(it);
    }

    if (msg.contains("error")) {
        const QString message = json_get_str(msg["error"], "message");
        if (purpose == QStringLiteral("initialize")) {
            handshake_done_ = false;
        }
        emit errorOccurred(QStringLiteral("ACP error (%1): %2")
                               .arg(purpose.isEmpty() ? QStringLiteral("request") : purpose, message));
        return;
    }

    const nlohmann::json& result = msg.contains("result") ? msg["result"] : nlohmann::json::object();

    if (purpose == QStringLiteral("initialize")) {
        handshake_done_ = true;
        agent_name_ = json_get_str(result.contains("agentInfo") ? result["agentInfo"] : result, "name");
        agent_version_ = json_get_str(result.contains("agentInfo") ? result["agentInfo"] : result, "version");
        emit connected(agent_name_, agent_version_, json_to_qobject(result.value("agentCapabilities", nlohmann::json::object())));
        sendSessionNew();
    } else if (purpose == QStringLiteral("session/new")) {
        session_id_ = json_get_str(result, "sessionId");
        if (!session_id_.isEmpty()) {
            emit sessionCreated(session_id_);
        } else {
            emit errorOccurred(QStringLiteral("session/new returned no sessionId"));
        }
    } else if (purpose == QStringLiteral("session/prompt")) {
        prompt_active_ = false;
        emit promptFinished(json_get_str(result, "stopReason"));
    }
    // session/set_model and unknown purposes need no follow-up.
}

void AcpClient::handleAgentRequest(const nlohmann::json& msg) {
    const QString method = json_get_str(msg, "method");
    const QString id = msg["id"].is_string()
                           ? QString::fromStdString(msg["id"].get<std::string>())
                           : QString::number(msg["id"].get<long long>());
    if (method == QLatin1String("session/request_permission")) {
        const nlohmann::json& params = msg.value("params", nlohmann::json::object());
        const QString title = json_get_str(params.value("toolCall", nlohmann::json::object()), "title");
        emit permissionRequested(id, title, json_to_qarray(params.value("options", nlohmann::json::array())));
    } else {
        // Unknown agent request: answer with MethodNotFound so it does not hang.
        send(make_error_response(msg["id"], acp_error::kMethodNotFound,
                                 "Unsupported request: " + method.toStdString()));
    }
}

void AcpClient::handleAgentNotification(const nlohmann::json& msg) {
    const QString method = json_get_str(msg, "method");
    if (method == QLatin1String("session/update")) {
        handleSessionUpdate(msg.value("params", nlohmann::json::object()).value("update", nlohmann::json::object()));
    }
    // Other notifications (e.g. telemetry) are ignored.
}

void AcpClient::handleSessionUpdate(const nlohmann::json& update) {
    const QString kind = json_get_str(update, "sessionUpdate");
    const nlohmann::json& content = update.value("content", nlohmann::json::object());
    if (kind == QLatin1String("agent_message_chunk")) {
        emit proseDelta(json_get_str(content, "text"));
    } else if (kind == QLatin1String("agent_thought_chunk")) {
        emit reasoningDelta(json_get_str(content, "text"));
    } else if (kind == QLatin1String("tool_call")) {
        emit toolCallStarted(json_get_str(update, "toolCallId"),
                             json_get_str(update, "title"),
                             json_get_str(update, "kind"),
                             json_to_qobject(update.value("rawInput", nlohmann::json::object())));
    } else if (kind == QLatin1String("tool_call_update")) {
        emit toolCallUpdated(json_get_str(update, "toolCallId"),
                             json_get_str(update, "status"),
                             json_to_qarray(update.value("content", nlohmann::json::array())),
                             json_to_qobject(update.value("rawOutput", nlohmann::json::object())));
    } else if (kind == QLatin1String("plan")) {
        emit planUpdated(json_to_qarray(update.value("entries", nlohmann::json::array())));
    }
}

void AcpClient::handleFinished(int exit_code, QProcess::ExitStatus) {
    const bool was_running = handshake_done_ || prompt_active_;
    handshake_done_ = false;
    prompt_active_ = false;
    stdout_buffer_.clear();
    if (stopping_) {
        emit disconnected(exit_code, QStringLiteral("stopped"));
    } else if (was_running) {
        emit disconnected(exit_code, QStringLiteral("agent exited unexpectedly"));
    } else {
        emit disconnected(exit_code, QStringLiteral("agent exited"));
    }
}

void AcpClient::handleProcessError(QProcess::ProcessError) {
    emit errorOccurred(QStringLiteral("ACP agent process error: %1").arg(process_.errorString()));
}

} // namespace ciel::studio