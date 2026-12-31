#pragma once

// ACP client for ciel-studio: spawns an external ACP-capable CLI agent
// (e.g. `ciel --acp`) as a QProcess and exchanges JSON-RPC 2.0 messages over
// newline-delimited stdio. All I/O runs through QProcess signals, so the UI
// thread never blocks.

#include "acp_protocol.hpp"

#include <QJsonObject>
#include <QJsonArray>
#include <QProcess>
#include <QObject>
#include <QString>
#include <QStringList>

#include <map>

namespace ciel::studio {

class AcpClient final : public QObject {
    Q_OBJECT

public:
    explicit AcpClient(QObject* parent = nullptr);
    ~AcpClient() override;

    // Starts the agent process and performs the initialize handshake. On
    // success emits connected() and automatically opens a new session
    // (sessionCreated() when the agent replies).
    void start(const ciel::AcpAgentProfile& profile);
    void stop();

    [[nodiscard]] bool isRunning() const;
    [[nodiscard]] bool isHandshakeDone() const;
    [[nodiscard]] bool isPromptActive() const { return prompt_active_; }
    [[nodiscard]] QString sessionId() const { return session_id_; }
    [[nodiscard]] QString agentName() const { return agent_name_; }

    // Sends session/prompt with the text plus optional image data URIs
    // ("data:<mime>;base64,<payload>"). No-op unless the handshake finished.
    void sendPrompt(const QString& text, const QStringList& image_data_uris = {});
    void cancelPrompt();
    void setModel(const QString& model);

    // Answers a session/request_permission from the agent. option_id must be
    // one of the optionId values from permissionRequested().
    void respondToPermission(const QString& request_id, const QString& option_id);

signals:
    void connected(QString agent_name, QString agent_version, QJsonObject capabilities);
    void disconnected(int exit_code, QString reason);
    void sessionCreated(QString session_id);
    void proseDelta(QString delta);
    void reasoningDelta(QString delta);
    void toolCallStarted(QString tool_call_id, QString title, QString kind, QJsonObject raw_input);
    void toolCallUpdated(QString tool_call_id, QString status, QJsonArray content, QJsonObject raw_output);
    void planUpdated(QJsonArray entries);
    void permissionRequested(QString request_id, QString title, QJsonArray options);
    void promptFinished(QString stop_reason);
    void errorOccurred(QString message);
    void stderrOutput(QString text);

private:
    void wireProcess();
    void handleStdout();
    void handleStderr();
    void handleFinished(int exit_code, QProcess::ExitStatus status);
    void handleProcessError(QProcess::ProcessError error);
    void consumeLine(const QByteArray& line);
    void handleAgentResponse(const nlohmann::json& msg);
    void handleAgentRequest(const nlohmann::json& msg);
    void handleAgentNotification(const nlohmann::json& msg);
    void handleSessionUpdate(const nlohmann::json& update);
    void sendInitialize();
    void sendSessionNew();
    void send(const nlohmann::json& message);
    quint64 trackRequest(const QString& purpose);

    QProcess process_;
    QString session_id_;
    QString agent_name_;
    QString agent_version_;
    QByteArray stdout_buffer_;
    QByteArray stderr_buffer_;
    bool handshake_done_ = false;
    bool prompt_active_ = false;
    bool stopping_ = false;
    bool wired_ = false;
    quint64 next_request_id_ = 1;
    std::map<quint64, QString> pending_requests_; // our request id -> purpose
};

} // namespace ciel::studio