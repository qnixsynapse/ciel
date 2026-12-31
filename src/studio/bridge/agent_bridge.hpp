#pragma once

#include "agent.hpp"
#include "config.hpp"

#include <QFileSystemWatcher>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

namespace ciel::studio {

struct ThreadSummary {
    QString id;
    QString timestampLabel; // MM/DD:HH:MM
    QString firstMessage;
    QString displayLabel;   // MM/DD:HH:MM: <first message>
};

struct ToolDiffItem {
    QString path;
    QString diff;
    bool isNew = false;
    bool isDeleted = false;
    bool isBinary = false;
    bool isOutsideWorkspace = false;
    int addedLines = 0;
    int removedLines = 0;
};

struct ReActEventItem {
    bool isTool = false;
    QString timestamp;
    QString title;
    QString command;
    QString output;
    bool ok = true;
    QVector<ToolDiffItem> diffs;
};

struct ChatMessageItem {
    QString role;         // "user", "assistant", or "compaction" (divider marker)
    QString text;         // message text, or compaction summary for "compaction"
    QString summaryEvent; // e.g. "Thought · 1 tool call"; compaction reason for "compaction"
    QStringList images;   // data URIs, local file paths, or "placeholder:image"
    QVector<ReActEventItem> reactEvents;
    double tps = 0.0;
    int coveredCount = 0;      // "compaction" only: raw messages covered
    QString compactedAt;       // "compaction" only: ISO timestamp
};

struct ModelItem {
    QString id;
    int contextLength = 0;
    bool isLoaded = false;
    bool hasStatus = false;
    bool canManage = false;
    QString status;
    bool isEmbedding = false;
    bool modalitiesKnown = false;
    bool supportsImage = false;
    bool supportsAudio = false;
    bool supportsVideo = false;
    QString modalitiesUnavailableReason;
    QString providerGroup;
    QString localPath;
    QString mmprojPath;
    double loadProgress = -1.0;
    QString displayName;

    bool operator==(const ModelItem& other) const = default;
};

struct JobSummary {
    int id = 0;
    QString description;
    QString command;
    QString status;
    bool ok = false;
    double elapsedSeconds = 0.0;
    qulonglong totalLines = 0;
    QString logPath;
    QString outputTail;
};

struct HelperSummary {
    int id = 0;
    QString agentName;
    QString task;
    QString status;       // "starting", "running", "steering", "done", "failed", "cancelled"
    QString lastThought;  // truncated latest reasoning snippet
    QString lastTool;     // latest tool_call title/status
    QString lastMessage;  // tail of agent_message_chunk prose
    QString error;
    QString logPath;
    double elapsedSeconds = 0.0;
    qulonglong totalEvents = 0;
    bool ok = false;
    bool pendingSteer = false;
};

struct ToolsetItem {
    QString name;
    QString url;
    QString description;
    bool enabled = true;
    QString authMode; // "oauth", "bearer", or "none"
    bool connected = false;
    bool authenticated = false;
    int toolCount = 0;
    QString lastError;
};

struct CliSessionSnapshot {
    QStringList ownedThreadIds;
    bool anyBusy = false;
    QString state;  // "idle", "prefill", "reasoning", "tool", "streaming"
    QString detail; // short human-readable status detail
    bool operator==(const CliSessionSnapshot& other) const = default;
};

class AgentBridge final : public QObject {
    Q_OBJECT

public:
    explicit AgentBridge(QObject* parent = nullptr);
    explicit AgentBridge(ciel::Config initial_config, QObject* parent = nullptr);
    ~AgentBridge() override;

    [[nodiscard]] ciel::Config config() const;
    [[nodiscard]] bool isBusy() const;
    [[nodiscard]] bool isQuickAskActive() const noexcept;
    [[nodiscard]] bool isDreaming() const noexcept;
    [[nodiscard]] bool isDreamConditionFulfilled() const;
    [[nodiscard]] bool autoDreamRanThisIdle() const noexcept;
    [[nodiscard]] QString activeModel() const;
    [[nodiscard]] ciel::ModelInputModalities activeModelModalities() const;
    [[nodiscard]] bool ttsSupported() const;
    [[nodiscard]] QString ttsModelId() const;
    [[nodiscard]] bool sttSupported() const;
    [[nodiscard]] QString sttModelId() const;
    [[nodiscard]] QString reasoningEffort() const;
    [[nodiscard]] QString currentThreadId() const;
    [[nodiscard]] CliSessionSnapshot cliSessionSnapshot() const;
    [[nodiscard]] bool isThreadOwnedByCli(const QString& thread_id) const;

    void start();
    void sendUserTurn(const QString& text, const QStringList& image_data_uris = {}, const QStringList& attached_files = {});
    bool steerUserTurn(const QString& text, const QStringList& image_data_uris = {}, const QStringList& attached_files = {});
    void rewindAndSendUserTurn(size_t user_turn_idx, const QString& text, const QStringList& image_data_uris = {});
    void setWorkingDirectory(const QString& dir);
    [[nodiscard]] QString defaultWorkspaceDir() const;
    void cancelTurn();
    void cancelQueuedSteering();
    void resolveOutsideWorkspaceConfirm(quint64 request_id, bool approved, ciel::OutsideWorkspaceScope scope);
    void resetConversation();
    void resumeThread(const QString& thread_id);
    void renameThread(const QString& thread_id, const QString& new_title);
    void deleteThread(const QString& thread_id);
    void refreshThreads();
    void refreshModels();
    void loadModel(const QString& model);
    void unloadModel(const QString& model);
    void onRouterModelStatusEvent(const QString& modelId, const QString& status, double loadProgress);
    void setModel(const QString& model);
    void setReasoningEffort(const QString& effort);
    void applyConfig(const ciel::Config& cfg);
    void setQuickAskPinned(bool pinned);
    void reloadUserProfile();
    void killJob(int job_id);
    void refreshJobs();
    void stopHelper(int helper_id);
    void refreshHelpers();
    void refreshToolsets();
    void requestToolsetsRefresh();
    void upsertToolset(const ciel::ToolsetConfig& cfg);
    void removeToolset(const QString& name);
    void setToolsetEnabled(const QString& name, bool enabled);
    void authenticateToolset(const QString& name);
    void connectToolset(const QString& name);
    void triggerDream();
    void requestDreamViewCheck();
    void triggerCompact();
    void noteUiActivity();
    bool waitForIdleSlotSave(int timeout_ms = 5000);
    void requestTtsSynthesis(quint64 request_id, const QString& markdown_text);
    void cancelTtsSynthesis(quint64 request_id = 0);
    void requestSttTranscription(quint64 request_id, const QByteArray& wav_data);
    void cancelSttTranscription(quint64 request_id = 0);
    void requestQuickAsk(quint64 request_id,
                         const QString& prompt,
                         const QStringList& image_data_uris = {},
                         const QStringList& attached_files = {});
    void cancelQuickAsk(quint64 request_id = 0);
    QString promoteQuickAskSessionToThread();
    void resetQuickAskSession();
    void suppressQuickAskAutoResume();

signals:
    void initialized(const QString& active_model, const QString& effort, int used_tokens, int max_tokens, double tps);
    void turnStarted();
    void turnFinished(double tps);
    // Live working-thread indicator: emitted on the UI thread at turn
    // begin/end with the thread id the agent turn is running against.
    void threadWorkingChanged(const QString& thread_id, bool working);
    void turnNotificationRequested(const QString& body);

    void proseStarted();
    void proseDelta(const QString& delta);
    void proseEnded();

    void reasoningDelta(const QString& delta);
    void reasoningCleared();

    void toolStarted(qulonglong call_idx, const QString& description, const QString& command);
    void toolUpdated(qulonglong call_idx, const QString& description, const QString& command);
    void toolOutput(qulonglong call_idx, const QString& chunk);
    void toolDiffs(qulonglong call_idx, const QVector<ciel::studio::ToolDiffItem>& diffs);
    void sessionDiffsChanged(const QVector<ciel::studio::ToolDiffItem>& diffs);
    void toolEnded(qulonglong call_idx, bool ok);
    void outsideWorkspaceConfirmRequested(quint64 request_id, const QString& action, const QString& path, const QString& workspace);

    void promptProgress(int processed, int total, int cache);
    void telemetryTimingsUpdated(int cacheTokens, int promptTokens, double promptTps, int predictedTokens, double predictedTps);
    void compactStarted(const QString& reason);
    void compactToken();
    void compactEnded();
    void compacted(const QString& summary, const QString& reason, int covered_count, const QString& compacted_at);
    void steeringApplied(const QString& text, const QStringList& image_data_uris);
    void systemEventReceived(const QString& text, const QString& timestamp);
    void dreamStarted();
    void dreamStatus(const QString& status);
    void dreamToken();
    void dreamEnded();
    void dreamViewReady(bool trigger_if_due);
    void statusMessage(const QString& status);
    void noticeMessage(const QString& notice);
    void errorMessage(const QString& error);

    void statsUpdated(int used_tokens, int max_tokens, int cache_tokens, double predicted_tps);
    void threadsRefreshed(const QVector<ciel::studio::ThreadSummary>& threads);
    void cliSessionsChanged(const ciel::studio::CliSessionSnapshot& snapshot);
    void threadLoaded(const QString& thread_id, const QString& title, const QVector<ciel::studio::ChatMessageItem>& messages);
    void threadRenamed(const QString& thread_id, const QString& new_title);
    void threadDeletedActive();
    void modelsRefreshed(const QVector<ciel::studio::ModelItem>& models, const QString& error);
    void modelActionFinished(const QString& model, bool is_load, bool ok, const QString& error);
    void jobsUpdated(const QVector<ciel::studio::JobSummary>& jobs);
    void helpersUpdated(const QVector<ciel::studio::HelperSummary>& helpers);
    void toolsetsUpdated(const QVector<ciel::studio::ToolsetItem>& items);
    void toolsetOAuthUrlRequested(const QString& name, const QString& url);
    void toolsetOAuthStatus(const QString& name, const QString& status, bool done, bool ok);
    void modelChanged(const QString& model);
    void activeModalitiesChanged(const ciel::ModelInputModalities& modalities, const QString& model);
    void effortChanged(const QString& effort);
    void workingDirectoryUpdated(const QString& dir);
    void configApplied(const ciel::Config& cfg);
    void watchDaemonSettingChanged(bool enabled);
    void ttsAvailabilityChanged(bool supported, const QString& model_id);
    void ttsSynthesisReady(quint64 request_id, const QByteArray& wav_data);
    void ttsSynthesisFailed(quint64 request_id, const QString& error);
    void sttAvailabilityChanged(bool supported, const QString& model_id);
    void sttTranscriptionReady(quint64 request_id, const QString& text);
    void sttTranscriptionFailed(quint64 request_id, const QString& error);
    void quickAskDelta(quint64 request_id, const QString& delta);
    void quickAskStatus(quint64 request_id, const QString& status);
    void quickAskOutsideWorkspaceConfirmRequested(quint64 quick_ask_request_id,
                                                  quint64 confirm_id,
                                                  const QString& action,
                                                  const QString& path,
                                                  const QString& workspace);
    void quickAskReasoningPulse(quint64 request_id);
    void quickAskPrefillProgress(quint64 request_id, int processed, int total, int cache);
    void quickAskTimings(quint64 request_id, double predicted_tps);
    void quickAskFinished(quint64 request_id);
    void quickAskFailed(quint64 request_id, const QString& error);

private:
    void enqueueTask(std::function<void()> fn);
    void dispatchSystemEvent(const std::string& ev, bool explicit_wake = false);
    void scheduleSystemEventPumpIfPending();
    [[nodiscard]] bool systemEventDrainAllowed() const;
    void drainAndRunPendingSystemEvents();
    void drainTurnQueues();
    void runUserTurnImpl(std::optional<size_t> rewind_user_turn_idx,
                         const QString& text,
                         const QStringList& image_data_uris,
                         const QStringList& attached_files = {});
    void workerLoop();
    void initBridge(bool load_from_settings);
    void createAgent();
    void syncSettingsIfChanged();
    void mergeSessionDiffs(const QVector<ToolDiffItem>& diffs);
    void setupCliSessionWatchers(const QString& active_sessions_file, const QString& threads_dir);
    void pollCliSessionsAndThreads(bool reload_active_cli_thread = false);
    void pollModelTransition(const QString& model, bool expect_loaded, int attempts_left);
    [[nodiscard]] QVector<ThreadSummary> loadThreadSummaries();
    // Worker-thread call sites: capture the current thread id and emit
    // threadWorkingChanged on the UI thread (queued).
    void noteTurnWorkingBegin();
    void noteTurnWorkingEnd();
    // UI-thread only: returns true (and records) when the list differs from the last emitted one.
    bool noteThreadsIfChanged(const QVector<ThreadSummary>& threads);
    [[nodiscard]] QVector<JobSummary> snapshotJobs() const;
    [[nodiscard]] QVector<HelperSummary> snapshotHelpers() const;
    [[nodiscard]] QString attachmentsDir() const;
    [[nodiscard]] QString threadWorkspaceDir(const std::string& thread_id) const;
    void copyAttachmentsToThreadWorkspace(const std::string& thread_id, const QStringList& attached_files);
    void saveTurnImages(const std::string& thread_id, size_t user_turn_idx, const QStringList& image_data_uris) const;
    [[nodiscard]] static QString formatNotificationBody(const QString& prose);
    [[nodiscard]] static QString formatTimestampMmDdHhMm(const std::string& iso_utc);
    [[nodiscard]] static QString extractMessageText(const nlohmann::json& msg);
    [[nodiscard]] static QStringList extractMessageImages(const nlohmann::json& msg);

    struct PendingConfirmState {
        std::mutex mutex;
        std::condition_variable cv;
        bool resolved = false;
        ciel::OutsideWorkspaceDecision decision;

        void resolve(ciel::OutsideWorkspaceDecision d) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (resolved) return;
                decision = d;
                resolved = true;
            }
            cv.notify_all();
        }
    };
    void denyAllPendingConfirms();

    struct CachedThreadEntry {
        std::int64_t mtime_ns = 0;
        std::int64_t size = 0;
        std::string updated_at; // raw ISO timestamp, for sort order only
        ThreadSummary summary;
    };
    std::mutex thread_cache_mutex_;
    std::unordered_map<std::string, CachedThreadEntry> thread_summary_cache_;
    QVector<ThreadSummary> last_emitted_threads_; // touched on the UI thread only

    mutable std::mutex config_mutex_;
    ciel::Config config_;
    std::optional<std::filesystem::file_time_type> last_settings_mtime_;
    uint64_t config_generation_ = 0;
    std::unique_ptr<ciel::Agent> agent_;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<std::function<void()>> tasks_;
    bool stopping_ = false;
    std::thread worker_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> system_event_pump_scheduled_{false};
    bool has_custom_working_dir_ = false;
    QTimer* idle_compact_timer_ = nullptr;
    QTimer* watch_outbox_timer_ = nullptr;
    QFileSystemWatcher* cli_watcher_ = nullptr;
    QTimer* cli_poll_timer_ = nullptr;
    QString watched_active_sessions_file_;
    QString watched_threads_dir_;
    mutable std::mutex cli_session_mutex_;
    CliSessionSnapshot last_cli_snapshot_;
    std::int64_t last_cli_thread_mtime_ns_ = 0;
    std::string watch_outbox_path_;
    std::string watch_outbox_cursor_path_;
    std::string watch_handled_events_path_;
    bool outbox_polling_enabled_ = false;
    std::chrono::steady_clock::time_point last_activity_tp_{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point last_dream_check_tp_{std::chrono::steady_clock::now()};
    bool compacted_this_idle_ = false;
    std::atomic<bool> auto_dream_queued_{false};
    std::atomic<bool> dreaming_{false};
    std::atomic<bool> dream_cancel_noted_{false};
    std::chrono::steady_clock::time_point last_ui_touch_tp_{};
    std::atomic<bool> auto_dream_ran_this_idle_{false};
    int system_event_drain_idle_sec_ = 1200;
    // Explicit wakes (bg job completion/notice) queued but not yet drained; they
    // bypass the settle window that holds outbox backlog until the model is idle.
    std::atomic<int> explicit_wake_pending_{0};
    QVector<ToolDiffItem> session_diffs_;
    QString current_prose_block_;
    QString last_turn_prose_;
    std::mutex pending_confirms_mutex_;
    std::unordered_map<quint64, std::shared_ptr<PendingConfirmState>> pending_confirms_;
    quint64 next_confirm_id_ = 0;

    mutable std::mutex tts_mutex_;
    bool tts_supported_ = false;
    QString tts_model_id_;
    quint64 active_tts_request_id_ = 0;
    std::shared_ptr<std::atomic<bool>> active_tts_cancel_;
    void updateTtsAvailability(const std::vector<ciel::ProviderModelInfo>& infos);

    mutable std::mutex stt_mutex_;
    bool stt_supported_ = false;
    QString stt_model_id_;
    quint64 active_stt_request_id_ = 0;
    std::shared_ptr<std::atomic<bool>> active_stt_cancel_;
    void updateSttAvailability(const std::vector<ciel::ProviderModelInfo>& infos);

    struct QuickAskTurnState {
        std::mutex exec_mutex;
        std::mutex mutex;
        quint64 request_id = 0;
        std::shared_ptr<std::atomic<bool>> cancel_flag;
        std::string last_error;
        std::atomic<bool> reasoning_emitted{false};
    };

    std::mutex quick_ask_mutex_;
    quint64 active_quick_ask_request_id_ = 0;
    std::shared_ptr<std::atomic<bool>> active_quick_ask_cancel_;
    std::shared_ptr<PendingConfirmState> active_quick_ask_confirm_;
    std::shared_ptr<ciel::Agent> active_quick_ask_agent_;
    std::shared_ptr<ciel::Agent> quick_ask_session_agent_;
    std::vector<std::shared_ptr<ciel::Agent>> detached_qa_agents_;
    std::shared_ptr<QuickAskTurnState> quick_ask_turn_state_;
    bool quick_ask_session_initialized_ = false;
    std::atomic<bool> quick_ask_active_{false};
    std::atomic<bool> paused_bg_for_quick_ask_{false};
    [[nodiscard]] bool mainTurnSupportsSlotPause() const;
    void resumeBackgroundAfterQuickAsk();
    void attachQuickAskBgCallbacks(const std::shared_ptr<ciel::Agent>& qa_agent);
    void pruneFinishedDetachedQaAgents();

    QMap<QString, bool> active_transitions_; // model id -> expect_loaded
    void touchActivity();
};

} // namespace ciel::studio

Q_DECLARE_METATYPE(ciel::Config)
Q_DECLARE_METATYPE(ciel::studio::ThreadSummary)
Q_DECLARE_METATYPE(ciel::studio::ReActEventItem)
Q_DECLARE_METATYPE(ciel::studio::ChatMessageItem)
Q_DECLARE_METATYPE(ciel::studio::ModelItem)
Q_DECLARE_METATYPE(ciel::studio::JobSummary)
Q_DECLARE_METATYPE(ciel::studio::HelperSummary)
Q_DECLARE_METATYPE(ciel::studio::ToolsetItem)
Q_DECLARE_METATYPE(ciel::studio::CliSessionSnapshot)
Q_DECLARE_METATYPE(ciel::ModelInputModalities)
Q_DECLARE_METATYPE(QVector<ciel::studio::ThreadSummary>)
Q_DECLARE_METATYPE(QVector<ciel::studio::ChatMessageItem>)
Q_DECLARE_METATYPE(QVector<ciel::studio::ModelItem>)
Q_DECLARE_METATYPE(QVector<ciel::studio::JobSummary>)
Q_DECLARE_METATYPE(QVector<ciel::studio::HelperSummary>)
Q_DECLARE_METATYPE(QVector<ciel::studio::ToolsetItem>)
