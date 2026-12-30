#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QVector>

#include <functional>

namespace ciel::studio {

struct WebServerHandlers {
    std::function<void(const QString& text, bool steer, const QStringList& images)> sendMessage;
    std::function<void(int turnIdx, const QString& text, const QStringList& images)> editUserTurn;
    std::function<void()> cancelTurn;
    std::function<void()> newChat;
    std::function<void(const QString& threadId)> selectThread;
    std::function<void(const QString& threadId)> deleteThread;
    std::function<void(const QString& modelId)> setModel;
    std::function<void(const QString& effort)> setEffort;
    std::function<void(int jobId)> killJob;
    std::function<void(quint64 requestId, bool approved, const QString& scope)> resolveConfirm;
    std::function<void()> refreshThreads;
    std::function<void()> refreshJobs;
};

class WebServer final : public QObject {
    Q_OBJECT

public:
    explicit WebServer(QObject* parent = nullptr);
    ~WebServer() override;

    void setHandlers(WebServerHandlers handlers);

    /// Starts or reconfigures the LAN HTTP server.
    /// Returns false (and sets outError) if PIN is empty or binding fails.
    /// Pass port = 0 to bind an ephemeral port (useful for unit tests).
    bool start(int port, const QString& pin, QString* outError = nullptr);
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] quint16 boundPort() const noexcept;
    [[nodiscard]] QString pin() const;
    [[nodiscard]] int activeSseClients() const noexcept;
    [[nodiscard]] bool hasConnectedClient() const noexcept;
    [[nodiscard]] bool hasBackgroundClient() const noexcept;
    [[nodiscard]] QStringList localNetworkUrls() const;

    /// Generates a cryptographically random 6-digit PIN string.
    [[nodiscard]] static QString generatePin();

    /// Sets custom HTML payload (defaults to embedded :/web/index.html resource).
    void setIndexHtml(const QByteArray& html);

    /// Sets local directory containing KaTeX assets served under /katex/.
    void setKatexDir(const QString& dir);

    /// Sets the file path used to persist hashed session cookies across restarts.
    /// Defaults to ~/.local/share/ciel/studio/web_sessions.json. Pass empty path to disable persistence.
    void setSessionStorePath(const QString& path);

    /// State mirror slots fed by AgentBridge (UI thread).
    void setInitialized(const QString& activeModel, const QString& effort, int usedTokens, int maxTokens, double tps);
    void setBusy(bool busy);
    void noteUserMessage(const QString& text, const QStringList& images = {});
    void noteSteeringApplied(const QString& text, const QStringList& images = {});
    /// Drops mirrored messages from the given user turn onward (edit/retry parity).
    void truncateFromUserTurn(int turnIdx);
    void noteTurnStarted();
    void noteTurnFinished(double tps);
    void noteProseStarted();
    void noteProseDelta(const QString& delta);
    void noteProseEnded();
    void noteReasoningDelta(const QString& delta);
    void noteReasoningCleared();
    void noteToolStarted(qulonglong callIdx, const QString& description, const QString& command);
    void noteToolUpdated(qulonglong callIdx, const QString& description, const QString& command);
    void noteToolOutput(qulonglong callIdx, const QString& chunk);
    void noteToolEnded(qulonglong callIdx, bool ok);
    void notePromptProgress(int processed, int total, int cache);
    void noteStatsUpdated(int usedTokens, int maxTokens, int cacheTokens, double tps);
    void setThreads(const QJsonArray& threads);
    void setThreadLoaded(const QString& threadId, const QString& title, const QJsonArray& messages);
    void noteThreadDeletedActive();
    void setModels(const QJsonArray& models, const QString& error = QString());
    void setActiveModel(const QString& model);
    void setReasoningEffort(const QString& effort);
    void setJobs(const QJsonArray& jobs);
    void noteConfirmRequested(quint64 requestId, const QString& action, const QString& path, const QString& workspace);
    void noteConfirmResolved(quint64 requestId, bool approved = false, const QString& scope = QStringLiteral("once"));
    void sendPushNotification(const QString& title,
                              const QString& body,
                              const QString& kind = QStringLiteral("turn"),
                              const QString& threadId = QString());
    void noteStatusMessage(const QString& status);
    void noteNoticeMessage(const QString& notice);
    void noteErrorMessage(const QString& error);
    void noteDreamStarted();
    void noteDreamStatus(const QString& status);
    void noteDreamEnded();

    [[nodiscard]] QJsonObject stateSnapshot() const;

signals:
    void stateChanged(bool running, quint16 port);

private slots:
    void onNewConnection();
    void onSocketReadyRead(QTcpSocket* socket);
    void onSocketDisconnected(QTcpSocket* socket);
    void sendHeartbeat();

private:
    struct ClientBuffer {
        QByteArray data;
        bool headersParsed = false;
        qint64 contentLength = 0;
        qsizetype headerEnd = -1;
        bool isSse = false;
        QString clientId;
        bool visible = true;
    };

    struct SessionEntry {
        QDateTime expiresAt;
    };

    struct FailedAuthEntry {
        int count = 0;
        QDateTime lockedUntil;
    };

    void handleRequest(QTcpSocket* socket,
                       const QString& method,
                       const QString& rawTarget,
                       const QHash<QString, QString>& headers,
                       const QByteArray& body);
    void sendResponse(QTcpSocket* socket,
                      int statusCode,
                      const QByteArray& reason,
                      const QByteArray& contentType,
                      const QByteArray& body,
                      const QVector<QPair<QByteArray, QByteArray>>& extraHeaders = {});
    void sendJson(QTcpSocket* socket,
                  int statusCode,
                  const QByteArray& reason,
                  const QJsonObject& obj,
                  const QVector<QPair<QByteArray, QByteArray>>& extraHeaders = {});
    void broadcastSse(const QByteArray& eventName, const QJsonObject& data);
    void writeSseEvent(QTcpSocket* socket, const QByteArray& eventName, const QJsonObject& data);
    void invalidateAllSessions();
    void closeAllSseClients();
    void loadDefaultIndexHtml();
    void loadSessionsFromDisk();
    void saveSessionsToDisk() const;
    [[nodiscard]] QString hashToken(const QString& rawToken) const;
    [[nodiscard]] QString hashPin(const QString& rawPin) const;
    void pruneExpiredSessions() const;

    [[nodiscard]] bool isAuthorized(const QHash<QString, QString>& headers, const QString& queryString, QString* outToken = nullptr) const;
    [[nodiscard]] QString createSession();
    [[nodiscard]] static QString extractCookie(const QString& cookieHeader, const QString& name);
    [[nodiscard]] static QString extractQueryParam(const QString& queryString, const QString& key);
    [[nodiscard]] static QString normalizeClientIp(const QTcpSocket* socket);
    [[nodiscard]] static bool constantTimeEqual(const QByteArray& a, const QByteArray& b);
    void ensureAssistantMessageExists();
    void startNewSegmentIfNeeded();
    void closeActiveReasoning();
    [[nodiscard]] QString buildSegmentSummary() const;
    void finalizeCurrentSegmentSummary();

    QTcpServer* server_ = nullptr;
    QTimer* heartbeat_timer_ = nullptr;
    WebServerHandlers handlers_;
    QString pin_;
    QString session_store_path_;
    QByteArray index_html_;
    QString katex_dir_;

    QHash<QTcpSocket*, ClientBuffer> clients_;
    QVector<QPointer<QTcpSocket>> sse_clients_;
    mutable QHash<QString, SessionEntry> sessions_;
    QHash<QString, FailedAuthEntry> failed_auth_;

    // Mirrored live agent state
    bool busy_ = false;
    QString current_thread_id_;
    QString current_thread_title_;
    QString active_model_;
    QString reasoning_effort_;
    int used_tokens_ = 0;
    int max_tokens_ = 0;
    int cache_tokens_ = 0;
    double tps_ = 0.0;
    QString status_text_;
    QJsonArray messages_;
    int next_user_turn_idx_ = 0; // mirrors Agent::rewind_to_user_turn counting
    QJsonArray threads_;
    QJsonArray models_;
    QString models_error_;
    QJsonArray jobs_;
    QJsonArray pending_confirms_;
    int active_assistant_index_ = -1;
    QString active_reasoning_;
    bool segment_has_prose_ = false;
    int segment_tool_count_ = 0;
    qint64 segment_reasoning_ms_ = 0;
    bool in_reasoning_ = false;
    QDateTime reasoning_started_at_;
    int active_reasoning_event_index_ = -1;
    QHash<qulonglong, int> active_tool_event_index_;
    bool dreaming_ = false;
    QString dream_status_;
    QString dream_started_at_;
    QDateTime dream_started_utc_;
    int active_dream_index_ = -1;
};

} // namespace ciel::studio
