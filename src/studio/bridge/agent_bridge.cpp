#include "bridge/agent_bridge.hpp"
#include "tts.hpp"
#include "watch/notifier.hpp"
#include "watch/watch_config.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QMetaObject>
#include <QPointer>
#include <QStandardPaths>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace ciel::studio {

AgentBridge::AgentBridge(QObject* parent)
    : QObject(parent) {
    initBridge(true);
}

AgentBridge::AgentBridge(ciel::Config initial_config, QObject* parent)
    : QObject(parent),
      config_(std::move(initial_config)) {
    initBridge(false);
}

void AgentBridge::initBridge(bool load_from_settings) {
    qRegisterMetaType<ciel::Config>("ciel::Config");
    qRegisterMetaType<ThreadSummary>("ciel::studio::ThreadSummary");
    qRegisterMetaType<ToolDiffItem>("ciel::studio::ToolDiffItem");
    qRegisterMetaType<ReActEventItem>("ciel::studio::ReActEventItem");
    qRegisterMetaType<ChatMessageItem>("ciel::studio::ChatMessageItem");
    qRegisterMetaType<ModelItem>("ciel::studio::ModelItem");
    qRegisterMetaType<JobSummary>("ciel::studio::JobSummary");
    qRegisterMetaType<ToolsetItem>("ciel::studio::ToolsetItem");
    qRegisterMetaType<CliSessionSnapshot>("ciel::studio::CliSessionSnapshot");
    qRegisterMetaType<ciel::ModelInputModalities>("ciel::ModelInputModalities");
    qRegisterMetaType<QVector<ThreadSummary>>("QVector<ciel::studio::ThreadSummary>");
    qRegisterMetaType<QVector<ToolDiffItem>>("QVector<ciel::studio::ToolDiffItem>");
    qRegisterMetaType<QVector<ChatMessageItem>>("QVector<ciel::studio::ChatMessageItem>");
    qRegisterMetaType<QVector<ModelItem>>("QVector<ciel::studio::ModelItem>");
    qRegisterMetaType<QVector<JobSummary>>("QVector<ciel::studio::JobSummary>");
    qRegisterMetaType<QVector<ToolsetItem>>("QVector<ciel::studio::ToolsetItem>");

    if (load_from_settings) {
        ciel::load_settings(config_);
    }
    last_settings_mtime_ = ciel::settings_mtime(config_);

    const QString ws = defaultWorkspaceDir();
    std::error_code ec;
    std::filesystem::create_directories(ws.toStdString(), ec);
    std::filesystem::current_path(ws.toStdString(), ec);

    createAgent();
    outbox_polling_enabled_ = load_from_settings;
    if (agent_) {
        agent_->register_session("studio", false, outbox_polling_enabled_);
    }

    idle_compact_timer_ = new QTimer(this);
    idle_compact_timer_->setInterval(5000);
    connect(idle_compact_timer_, &QTimer::timeout, this, [this]() {
        if (busy_.load() || quick_ask_active_.load() || !agent_) return;
        enqueueTask([this]() {
            if (!busy_.load() && !quick_ask_active_.load() && agent_) {
                syncSettingsIfChanged();
            }
        });
        const auto now_tp = std::chrono::steady_clock::now();
        const auto elapsed_sec = std::chrono::duration_cast<std::chrono::seconds>(
            now_tp - last_activity_tp_).count();

        // Auto-dream after 5 minutes of inactivity across both CLI and Studio
        if (!auto_dream_queued_.load() && !cliSessionSnapshot().anyBusy && elapsed_sec >= 300 &&
            std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_dream_check_tp_).count() >= 30) {
            last_dream_check_tp_ = now_tp;
            auto_dream_queued_.store(true);
            enqueueTask([this]() {
                if (busy_.load() || quick_ask_active_.load() || cliSessionSnapshot().anyBusy ||
                    !agent_ || !agent_->should_auto_dream() || !agent_->is_selected_model_loaded()) {
                    auto_dream_queued_.store(false);
                    return;
                }
                busy_.store(true);
                ciel::DreamResult res;
                const std::string msg = agent_->trigger_dream(false, &res);
                busy_.store(false);
                auto_dream_queued_.store(false);
                if (res.status == "success" || res.status == "partial") {
                    auto_dream_ran_this_idle_.store(true);
                    QString qmsg = QStringLiteral("Scheduled dream: %1")
                        .arg(QString::fromStdString(msg.empty() ? res.message : msg));
                    QMetaObject::invokeMethod(this, [this, qmsg]() {
                        emit noticeMessage(qmsg);
                    }, Qt::QueuedConnection);
                }
                scheduleSystemEventPumpIfPending();
            });
            return;
        }

        if (compacted_this_idle_) return;
        int idle_sec_cfg = 120;
        {
            std::lock_guard<std::mutex> lock(config_mutex_);
            idle_sec_cfg = config_.idle_compact_sec;
        }
        if (idle_sec_cfg <= 0 || elapsed_sec < idle_sec_cfg) return;

        compacted_this_idle_ = true;
        enqueueTask([this]() {
            if (busy_.load() || !agent_) return;
            if (!agent_->is_selected_model_loaded()) {
                QMetaObject::invokeMethod(this, [this]() {
                    compacted_this_idle_ = false;
                }, Qt::QueuedConnection);
                return;
            }
            busy_.store(true);
            agent_->compact_if_needed(false, "idle efficiency (>50% context)");
            busy_.store(false);
            scheduleSystemEventPumpIfPending();
        });
    });
    idle_compact_timer_->start();

    if (load_from_settings) {
        ciel::watch::WatchConfig watch_cfg;
        (void)ciel::watch::load_watch_config(watch_cfg);
        watch_outbox_path_ = watch_cfg.outbox_events_path();
        watch_outbox_cursor_path_ = (std::filesystem::path(watch_cfg.state_dir()) / "studio_outbox_cursor.json").string();
        watch_handled_events_path_ = watch_cfg.handled_events_path();
        system_event_drain_idle_sec_ = watch_cfg.agent_drain_idle_sec;
        watch_outbox_timer_ = new QTimer(this);
        watch_outbox_timer_->setInterval(2500);
        connect(watch_outbox_timer_, &QTimer::timeout, this, [this]() {
            if (!watch_outbox_path_.empty()) {
                const auto recs = ciel::watch::SystemEventOutbox::poll_unseen(
                    watch_outbox_path_, watch_outbox_cursor_path_);
                const auto handled = ciel::watch::SystemEventOutbox::load_handled_ids(watch_handled_events_path_);
                const std::string cur_tid = agent_ ? agent_->current_thread_id() : std::string();
                for (const auto& rec : recs) {
                    if (!rec.id.empty() && handled.find(rec.id) != handled.end()) {
                        continue;
                    }
                    if (!rec.thread_id.empty() && !cur_tid.empty() && rec.thread_id != cur_tid) {
                        continue;
                    }
                    dispatchSystemEvent(rec.text);
                }
            }
            scheduleSystemEventPumpIfPending();
        });
        watch_outbox_timer_->start();
    }
}

AgentBridge::~AgentBridge() {
    cancelTtsSynthesis(0);
    cancelQuickAsk(0);
    cancelSttTranscription(0);
    if (agent_) {
        agent_->request_cancel();
    }
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        stopping_ = true;
    }
    denyAllPendingConfirms();
    queue_cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    if (agent_) {
        agent_->unregister_session("studio");
    }
}

void AgentBridge::createAgent() {
    ciel::AgentCallbacks cb;
    cb.on_prose_start = [this]() {
        current_prose_block_.clear();
        QMetaObject::invokeMethod(this, [this]() { emit proseStarted(); }, Qt::QueuedConnection);
    };
    cb.on_prose_delta = [this](const std::string& delta) {
        QString qd = QString::fromStdString(delta);
        current_prose_block_ += qd;
        QMetaObject::invokeMethod(this, [this, qd = std::move(qd)]() { emit proseDelta(qd); }, Qt::QueuedConnection);
    };
    cb.on_prose_end = [this]() {
        if (!current_prose_block_.trimmed().isEmpty()) {
            last_turn_prose_ = current_prose_block_;
        }
        current_prose_block_.clear();
        QMetaObject::invokeMethod(this, [this]() { emit proseEnded(); }, Qt::QueuedConnection);
    };
    cb.on_reasoning_delta = [this](const std::string& delta) {
        QString qd = QString::fromStdString(delta);
        QMetaObject::invokeMethod(this, [this, qd = std::move(qd)]() { emit reasoningDelta(qd); }, Qt::QueuedConnection);
    };
    cb.on_reasoning_clear = [this]() {
        QMetaObject::invokeMethod(this, [this]() { emit reasoningCleared(); }, Qt::QueuedConnection);
    };
    cb.on_tool_start = [this](size_t call_idx, const std::string& desc, const std::string& cmd) {
        QString qd = QString::fromStdString(desc);
        QString qc = QString::fromStdString(cmd);
        QMetaObject::invokeMethod(this, [this, idx = static_cast<qulonglong>(call_idx), qd = std::move(qd), qc = std::move(qc)]() {
            emit toolStarted(idx, qd, qc);
        }, Qt::QueuedConnection);
    };
    cb.on_tool_update = [this](size_t call_idx, const std::string& desc, const std::string& cmd) {
        QString qd = QString::fromStdString(desc);
        QString qc = QString::fromStdString(cmd);
        QMetaObject::invokeMethod(this, [this, idx = static_cast<qulonglong>(call_idx), qd = std::move(qd), qc = std::move(qc)]() {
            emit toolUpdated(idx, qd, qc);
        }, Qt::QueuedConnection);
    };
    cb.on_tool_output = [this](size_t call_idx, const std::string& chunk) {
        QString qc = QString::fromStdString(chunk);
        QMetaObject::invokeMethod(this, [this, idx = static_cast<qulonglong>(call_idx), qc = std::move(qc)]() {
            emit toolOutput(idx, qc);
        }, Qt::QueuedConnection);
    };
    cb.on_tool_diffs = [this](size_t call_idx, const std::vector<ciel::FileDiff>& diffs) {
        QVector<ToolDiffItem> qdiffs;
        qdiffs.reserve(static_cast<qsizetype>(diffs.size()));
        for (const auto& d : diffs) {
            qdiffs.push_back({
                QString::fromStdString(d.path),
                QString::fromStdString(d.diff),
                d.is_new,
                d.is_deleted,
                d.is_binary,
                d.is_outside_workspace,
                d.added_lines,
                d.removed_lines
            });
        }
        QMetaObject::invokeMethod(this, [this, idx = static_cast<qulonglong>(call_idx), qdiffs = std::move(qdiffs)]() {
            emit toolDiffs(idx, qdiffs);
            mergeSessionDiffs(qdiffs);
            emit sessionDiffsChanged(session_diffs_);
        }, Qt::QueuedConnection);
    };
    cb.on_tool_end = [this](size_t call_idx, bool ok) {
        QMetaObject::invokeMethod(this, [this, idx = static_cast<qulonglong>(call_idx), ok]() {
            emit toolEnded(idx, ok);
        }, Qt::QueuedConnection);
    };
    cb.on_confirm_outside_workspace = [this](const std::string& action,
                                             const std::string& path,
                                             const std::string& workspace) -> ciel::OutsideWorkspaceDecision {
        {
            std::lock_guard<std::mutex> q_lock(queue_mutex_);
            if (stopping_ || (agent_ && agent_->is_cancelled())) {
                return {};
            }
        }
        auto state = std::make_shared<PendingConfirmState>();
        quint64 request_id = 0;
        {
            std::lock_guard<std::mutex> lock(pending_confirms_mutex_);
            request_id = ++next_confirm_id_;
            pending_confirms_.emplace(request_id, state);
        }

        const QString qaction = QString::fromStdString(action);
        const QString qpath = QString::fromStdString(path);
        const QString qws = QString::fromStdString(workspace);
        const bool posted = QMetaObject::invokeMethod(
            this,
            [this, request_id, qaction, qpath, qws, state]() {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->resolved) return;
                }
                if (!isSignalConnected(QMetaMethod::fromSignal(&AgentBridge::outsideWorkspaceConfirmRequested))) {
                    resolveOutsideWorkspaceConfirm(request_id, false, ciel::OutsideWorkspaceScope::Call);
                    return;
                }
                emit outsideWorkspaceConfirmRequested(request_id, qaction, qpath, qws);
            },
            Qt::QueuedConnection
        );
        if (!posted) {
            resolveOutsideWorkspaceConfirm(request_id, false, ciel::OutsideWorkspaceScope::Call);
        }

        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&state]() { return state->resolved; });
        }

        {
            std::lock_guard<std::mutex> lock(pending_confirms_mutex_);
            pending_confirms_.erase(request_id);
        }
        return state->decision;
    };
    cb.on_prompt_progress = [this](int processed, int total, int cache) {
        QMetaObject::invokeMethod(this, [this, processed, total, cache]() {
            emit promptProgress(processed, total, cache);
        }, Qt::QueuedConnection);
    };
    cb.on_timings_ex = [this](const ciel::InferenceTimingsSnapshot& t) {
        QMetaObject::invokeMethod(this, [this, t]() {
            emit telemetryTimingsUpdated(
                t.cache_tokens, t.prompt_tokens, t.prompt_tps, t.predicted_tokens, t.predicted_tps);
        }, Qt::QueuedConnection);
    };
    cb.on_compact_start = [this](const std::string& reason) {
        QString qr = QString::fromStdString(reason);
        QMetaObject::invokeMethod(this, [this, qr = std::move(qr)]() {
            emit compactStarted(qr);
        }, Qt::QueuedConnection);
    };
    cb.on_compact_token = [this]() {
        QMetaObject::invokeMethod(this, [this]() {
            emit compactToken();
        }, Qt::QueuedConnection);
    };
    cb.on_compact_end = [this]() {
        QMetaObject::invokeMethod(this, [this]() {
            emit compactEnded();
        }, Qt::QueuedConnection);
    };
    cb.on_compacted = [this](const std::string& summary, const std::string& reason,
                             int covered_count, const std::string& compacted_at) {
        QString qs = QString::fromStdString(summary);
        QString qr = QString::fromStdString(reason);
        QString qt = QString::fromStdString(compacted_at);
        QMetaObject::invokeMethod(this, [this, qs = std::move(qs), qr = std::move(qr),
                                         covered_count, qt = std::move(qt)]() {
            emit compacted(qs, qr, covered_count, qt);
        }, Qt::QueuedConnection);
    };
    cb.on_steering_applied = [this](const std::string& text, const std::vector<std::string>& images) {
        QString qt = QString::fromStdString(text);
        QStringList qimgs;
        qimgs.reserve(static_cast<qsizetype>(images.size()));
        for (const auto& img : images) {
            qimgs.push_back(QString::fromStdString(img));
        }
        QMetaObject::invokeMethod(this, [this, qt = std::move(qt), qimgs = std::move(qimgs)]() {
            emit steeringApplied(qt, qimgs);
        }, Qt::QueuedConnection);
    };
    cb.on_system_event_applied = [this](const std::string& text) {
        QString body = QString::fromStdString(text).trimmed();
        QString ts;
        if (body.startsWith(QLatin1String("[SYSTEM EVENT]"))) {
            body = body.mid(14).trimmed();
        }
        if (body.startsWith(QLatin1String("[Event @ "))) {
            const qsizetype close = body.indexOf(QLatin1Char(']'));
            if (close > 9) {
                ts = body.mid(9, close - 9).trimmed();
                body = body.mid(close + 1).trimmed();
            }
        }
        if (body.isEmpty()) return;
        QMetaObject::invokeMethod(this, [this, body = std::move(body), ts = std::move(ts)]() {
            emit systemEventReceived(body, ts);
        }, Qt::QueuedConnection);
    };
    cb.on_dream_start = [this]() {
        dreaming_.store(true);
        dream_cancel_noted_.store(false);
        QMetaObject::invokeMethod(this, [this]() {
            emit dreamStarted();
        }, Qt::QueuedConnection);
    };
    cb.on_dream_status = [this](const std::string& status) {
        QString qs = QString::fromStdString(status);
        QMetaObject::invokeMethod(this, [this, qs = std::move(qs)]() {
            emit dreamStatus(qs);
        }, Qt::QueuedConnection);
    };
    cb.on_dream_token = [this]() {
        QMetaObject::invokeMethod(this, [this]() {
            emit dreamToken();
        }, Qt::QueuedConnection);
    };
    cb.on_dream_end = [this]() {
        dreaming_.store(false);
        QMetaObject::invokeMethod(this, [this]() {
            emit dreamEnded();
        }, Qt::QueuedConnection);
    };
    cb.on_status = [this](const std::string& status) {
        QString qs = QString::fromStdString(status);
        QMetaObject::invokeMethod(this, [this, qs = std::move(qs)]() { emit statusMessage(qs); }, Qt::QueuedConnection);
    };
    cb.on_notice = [this](const std::string& notice) {
        QString qn = QString::fromStdString(notice);
        QMetaObject::invokeMethod(this, [this, qn = std::move(qn)]() { emit noticeMessage(qn); }, Qt::QueuedConnection);
    };
    cb.on_error = [this](const std::string& err) {
        QString qe = QString::fromStdString(err);
        QMetaObject::invokeMethod(this, [this, qe = std::move(qe)]() { emit errorMessage(qe); }, Qt::QueuedConnection);
    };
    cb.on_stats_updated = [this]() {
        if (!agent_) return;
        const auto st = agent_->context_stats();
        QMetaObject::invokeMethod(this, [this, st]() {
            emit statsUpdated(st.used_tokens, st.max_tokens, st.cache_tokens, st.predicted_tps);
        }, Qt::QueuedConnection);
    };

    ciel::Config cfg_copy;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        cfg_copy = config_;
    }

    agent_ = std::make_unique<ciel::Agent>(cfg_copy, std::move(cb));
    agent_->set_system_event_drain_guard([this]() {
        return systemEventDrainAllowed();
    });
    agent_->set_bg_callbacks(
        [this](const ciel::BgJobSnapshot& job) {
            dispatchSystemEvent(ciel::format_bg_job_completion_event(job), /*explicit_wake=*/true);
            QString notice = QStringLiteral("Background job #%1 (%2) %3 in %4s.")
                .arg(job.id)
                .arg(QString::fromStdString(job.task_description.empty() ? "python" : job.task_description))
                .arg(QString::fromStdString(job.status))
                .arg(static_cast<int>(job.elapsed_seconds));
            if (!job.termination_reason.empty()) {
                notice += QStringLiteral(" (%1)").arg(QString::fromStdString(job.termination_reason));
            }
            auto jobs = snapshotJobs();
            QMetaObject::invokeMethod(this, [this, jobs = std::move(jobs), notice]() {
                emit jobsUpdated(jobs);
                emit noticeMessage(notice);
            }, Qt::QueuedConnection);
        },
        [this]() {
            auto jobs = snapshotJobs();
            QMetaObject::invokeMethod(this, [this, jobs = std::move(jobs)]() {
                emit jobsUpdated(jobs);
            }, Qt::QueuedConnection);
        },
        [this](const ciel::BgJobSnapshot& job, const std::string& message) {
            dispatchSystemEvent("Background job #" + std::to_string(job.id) + " notice: " + message,
                                /*explicit_wake=*/true);
            auto notice = QString::fromStdString("Background job #" + std::to_string(job.id) + ": " + message);
            QMetaObject::invokeMethod(this, [this, notice]() {
                emit noticeMessage(notice);
            }, Qt::QueuedConnection);
        }
    );
    agent_->set_helper_callbacks(
        [this](const ciel::HelperSnapshot& snap) {
            QString notice = QStringLiteral("Helper #%1 (%2) %3 in %4s.")
                .arg(snap.id)
                .arg(QString::fromStdString(snap.agent_name))
                .arg(QString::fromStdString(snap.status))
                .arg(static_cast<int>(snap.elapsed_seconds));
            auto helpers = snapshotHelpers();
            QMetaObject::invokeMethod(this, [this, helpers = std::move(helpers), notice]() {
                emit helpersUpdated(helpers);
                emit noticeMessage(notice);
            }, Qt::QueuedConnection);
            dispatchSystemEvent(ciel::format_helper_completion_event(snap), /*explicit_wake=*/true);
        },
        [this](const std::vector<ciel::HelperSnapshot>&) {
            auto helpers = snapshotHelpers();
            QMetaObject::invokeMethod(this, [this, helpers = std::move(helpers)]() {
                emit helpersUpdated(helpers);
            }, Qt::QueuedConnection);
        },
        [this](const ciel::HelperSnapshot& snap, const std::string& message) {
            const std::string label = snap.task.empty() ? snap.agent_name : snap.task;
            auto notice = QString::fromStdString("Helper #" + std::to_string(snap.id) + ": " + message);
            QMetaObject::invokeMethod(this, [this, notice]() {
                emit noticeMessage(notice);
            }, Qt::QueuedConnection);
            dispatchSystemEvent("Helper notice (#" + std::to_string(snap.id) + " " + label + "): " + message,
                                /*explicit_wake=*/true);
        }
    );
}

void AgentBridge::start() {
    if (!worker_.joinable()) {
        worker_ = std::thread(&AgentBridge::workerLoop, this);
    }

    enqueueTask([this]() {
        agent_->initialize();
        agent_->touch_activity("studio");
        // Auto-connect enabled remote MCP toolsets in the background so startup never blocks.
        std::thread([this]() {
            if (!agent_) return;
            agent_->toolsets().connect_enabled();
            agent_->invalidate_cached_tools();
            requestToolsetsRefresh();
        }).detach();
        const QString model = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        const QString effort = QString::fromStdString(agent_->reasoning_effort());
        const auto st = agent_->context_stats();
        auto threads = loadThreadSummaries();
        auto jobs = snapshotJobs();
        auto helpers = snapshotHelpers();
        const QString sessions_file = QString::fromStdString(agent_->active_sessions_file());
        const QString threads_dir = QString::fromStdString(agent_->threads_dir());

        QMetaObject::invokeMethod(this, [this, model, mods, effort, st, threads = std::move(threads), jobs = std::move(jobs), helpers = std::move(helpers), sessions_file, threads_dir]() {
            emit initialized(model, effort, st.used_tokens, st.max_tokens, st.predicted_tps);
            emit activeModalitiesChanged(mods, model);
            if (noteThreadsIfChanged(threads)) {
                emit threadsRefreshed(threads);
            }
            emit jobsUpdated(jobs);
            emit helpersUpdated(helpers);
            setupCliSessionWatchers(sessions_file, threads_dir);
            pollCliSessionsAndThreads(false);
        }, Qt::QueuedConnection);

        refreshModels();
    });
}

void AgentBridge::enqueueTask(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (stopping_) return;
        tasks_.push_back(std::move(fn));
    }
    queue_cv_.notify_one();
}

void AgentBridge::workerLoop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this]() { return stopping_ || !tasks_.empty(); });
            if (stopping_ && tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        if (task) {
            task();
        }
    }
}

ciel::Config AgentBridge::config() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
}

bool AgentBridge::isBusy() const {
    return busy_.load();
}

QString AgentBridge::activeModel() const {
    return agent_ ? QString::fromStdString(agent_->active_model()) : QString();
}

ciel::ModelInputModalities AgentBridge::activeModelModalities() const {
    return agent_ ? agent_->active_model_modalities() : ciel::ModelInputModalities{};
}

QString AgentBridge::reasoningEffort() const {
    return agent_ ? QString::fromStdString(agent_->reasoning_effort()) : QString();
}

QString AgentBridge::currentThreadId() const {
    return agent_ ? QString::fromStdString(agent_->current_thread_id()) : QString();
}

QString AgentBridge::defaultWorkspaceDir() const {
    const QByteArray xdg = qgetenv("XDG_DATA_HOME");
    const QString base = !xdg.isEmpty()
        ? QString::fromLocal8Bit(xdg)
        : (QDir::homePath() + QStringLiteral("/.local/share"));
    return base + QStringLiteral("/ciel/studio/workspace");
}

QString AgentBridge::threadWorkspaceDir(const std::string& thread_id) const {
    return defaultWorkspaceDir() + QLatin1Char('/') + QString::fromStdString(thread_id);
}

void AgentBridge::setWorkingDirectory(const QString& dir) {
    const QString trimmed = dir.trimmed();
    const QString target = trimmed.isEmpty() ? defaultWorkspaceDir() : trimmed;
    const bool is_custom = !trimmed.isEmpty();
    enqueueTask([this, target, is_custom]() {
        bool ok = false;
        if (agent_) {
            ok = agent_->set_working_directory(target.toStdString());
        } else {
            std::error_code ec;
            std::filesystem::create_directories(target.toStdString(), ec);
            std::filesystem::current_path(target.toStdString(), ec);
            ok = !ec;
        }
        if (!ok) {
            const QString qerr = QStringLiteral("Failed to change directory to %1").arg(target);
            QMetaObject::invokeMethod(this, [this, qerr]() { emit errorMessage(qerr); }, Qt::QueuedConnection);
        } else {
            has_custom_working_dir_ = is_custom;
            if (agent_) {
                agent_->set_workspace_dir(is_custom ? target.toStdString() : std::string());
                agent_->inject_system_notice(
                    QStringLiteral("Working directory %1: %2. All commands and file operations now execute in this directory.")
                        .arg(is_custom ? QStringLiteral("set to") : QStringLiteral("reset to"), target)
                        .toStdString());
            }
            const QString qmsg = QStringLiteral("Working directory: %1").arg(target);
            QMetaObject::invokeMethod(this, [this, qmsg]() { emit noticeMessage(qmsg); }, Qt::QueuedConnection);
        }
    });
}

QString AgentBridge::attachmentsDir() const {
    const QByteArray xdg = qgetenv("XDG_DATA_HOME");
    const QString base = !xdg.isEmpty()
        ? QString::fromLocal8Bit(xdg)
        : (QDir::homePath() + QStringLiteral("/.local/share"));
    return base + QStringLiteral("/ciel/studio/attachments");
}

void AgentBridge::saveTurnImages(const std::string& thread_id, size_t user_turn_idx, const QStringList& image_data_uris) const {
    if (thread_id.empty() || image_data_uris.isEmpty()) return;
    const QString dir_path = attachmentsDir();
    std::error_code ec;
    std::filesystem::create_directories(dir_path.toStdString(), ec);

    QStringList saved_paths;
    for (const QString& uri : image_data_uris) {
        if (!uri.startsWith(QLatin1String("data:image/"))) continue;
        const qsizetype comma = uri.indexOf(QLatin1String("base64,"));
        if (comma < 0) continue;
        const QByteArray raw = QByteArray::fromBase64(uri.mid(comma + 7).toLatin1());
        if (raw.isEmpty()) continue;

        const QByteArray hash = QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex().left(16);
        const QString img_path = QStringLiteral("%1/%2.img").arg(dir_path, QString::fromLatin1(hash));
        if (!QFile::exists(img_path)) {
            QFile out(img_path);
            if (out.open(QIODevice::WriteOnly)) {
                out.write(raw);
            }
        }
        saved_paths.push_back(img_path);
    }
    if (saved_paths.isEmpty()) return;

    const QString manifest_path = QStringLiteral("%1/%2.json").arg(dir_path, QString::fromStdString(thread_id));
    QJsonObject root;
    QFile mf_in(manifest_path);
    if (mf_in.open(QIODevice::ReadOnly)) {
        root = QJsonDocument::fromJson(mf_in.readAll()).object();
        mf_in.close();
    }
    QJsonArray arr;
    for (const QString& p : saved_paths) arr.append(p);
    root.insert(QString::number(static_cast<qulonglong>(user_turn_idx)), arr);

    QFile mf_out(manifest_path);
    if (mf_out.open(QIODevice::WriteOnly)) {
        mf_out.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    }
}

void AgentBridge::copyAttachmentsToThreadWorkspace(const std::string& thread_id, const QStringList& attached_files) {
    if (thread_id.empty() || attached_files.isEmpty()) return;

    const QString ws_dir = threadWorkspaceDir(thread_id);
    std::error_code ec;
    std::filesystem::create_directories(ws_dir.toStdString(), ec);
    if (ec) {
        const QString qerr = QStringLiteral("Failed to create thread workspace %1: %2")
            .arg(ws_dir, QString::fromStdString(ec.message()));
        QMetaObject::invokeMethod(this, [this, qerr]() { emit errorMessage(qerr); }, Qt::QueuedConnection);
        return;
    }

    if (!has_custom_working_dir_) {
        if (agent_) {
            agent_->set_working_directory(ws_dir.toStdString());
        } else {
            std::filesystem::current_path(ws_dir.toStdString(), ec);
        }
    }

    QStringList copied_notices;
    for (const QString& src_q : attached_files) {
        const std::filesystem::path src_path(src_q.toStdString());
        const QString attachment_name = QString::fromStdString(src_path.filename().string());
        if (attachment_name.isEmpty()) continue;

        const std::filesystem::path dst_path = std::filesystem::path(ws_dir.toStdString()) / src_path.filename();
        std::error_code copy_ec;
        std::filesystem::copy_file(src_path, dst_path, std::filesystem::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            const QString qerr = QStringLiteral("Failed to copy attachment '%1': %2")
                .arg(attachment_name, QString::fromStdString(copy_ec.message()));
            QMetaObject::invokeMethod(this, [this, qerr]() { emit errorMessage(qerr); }, Qt::QueuedConnection);
            continue;
        }
        copied_notices.push_back(QStringLiteral(
            "Attachment '%1' has been copied to workspace/%2/%1 (%3). You can operate on it directly.")
            .arg(attachment_name, QString::fromStdString(thread_id), QString::fromStdString(dst_path.string())));
    }

    if (!copied_notices.isEmpty() && agent_) {
        agent_->inject_system_notice(copied_notices.join(QLatin1Char('\n')).toStdString());
    }
}

void AgentBridge::sendUserTurn(const QString& text, const QStringList& image_data_uris, const QStringList& attached_files) {
    runUserTurnImpl(std::nullopt, text, image_data_uris, attached_files);
}

void AgentBridge::touchActivity() {
    last_activity_tp_ = std::chrono::steady_clock::now();
    compacted_this_idle_ = false;
    auto_dream_ran_this_idle_.store(false);
    if (agent_) {
        agent_->touch_activity("studio");
    }
}

void AgentBridge::noteUiActivity() {
    // Any in-window UI activity (mouse move/click, key, wheel) counts as user
    // presence: reset the cross-process idle timer and pause an active dream.
    // Throttled because mouse-move events arrive at pointer rate.
    const auto now_tp = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_ui_touch_tp_).count() < 5000) {
        return;
    }
    last_ui_touch_tp_ = now_tp;
    touchActivity();
    if (dreaming_.load() && !dream_cancel_noted_.exchange(true)) {
        if (agent_) {
            agent_->request_cancel();
        }
        QMetaObject::invokeMethod(this, [this]() {
            emit noticeMessage(QStringLiteral("Paused background dreaming (user activity detected)."));
        }, Qt::QueuedConnection);
    }
}

bool AgentBridge::isQuickAskActive() const noexcept {
    return quick_ask_active_.load();
}

bool AgentBridge::isDreaming() const noexcept {
    return dreaming_.load();
}

bool AgentBridge::isDreamConditionFulfilled() const {
    return agent_ && agent_->should_auto_dream();
}

bool AgentBridge::autoDreamRanThisIdle() const noexcept {
    return auto_dream_ran_this_idle_.load();
}

void AgentBridge::requestDreamViewCheck() {
    if (busy_.load() || quick_ask_active_.load() || !agent_) return;
    enqueueTask([this]() {
        if (busy_.load() || quick_ask_active_.load() || !agent_) return;
        if (!agent_->is_selected_model_loaded()) return;
        const bool due = agent_->should_auto_dream();
        if (due || auto_dream_ran_this_idle_.load() || dreaming_.load()) {
            QMetaObject::invokeMethod(this, [this, due]() {
                emit dreamViewReady(due);
            }, Qt::QueuedConnection);
        }
    });
}

bool AgentBridge::steerUserTurn(const QString& text, const QStringList& image_data_uris, const QStringList& attached_files) {
    touchActivity();
    if (!agent_) return false;
    if (!busy_.load()) {
        sendUserTurn(text, image_data_uris, attached_files);
        return false;
    }
    const std::string tid = agent_->current_thread_id();
    if (!attached_files.isEmpty()) {
        copyAttachmentsToThreadWorkspace(tid, attached_files);
    }
    std::vector<std::string> images;
    images.reserve(static_cast<size_t>(image_data_uris.size()));
    for (const QString& uri : image_data_uris) {
        images.push_back(uri.toStdString());
    }
    agent_->enqueue_steering(text.toStdString(), images);
    return true;
}

void AgentBridge::rewindAndSendUserTurn(size_t user_turn_idx, const QString& text, const QStringList& image_data_uris) {
    runUserTurnImpl(user_turn_idx, text, image_data_uris, {});
}

void AgentBridge::dispatchSystemEvent(const std::string& ev, bool explicit_wake) {
    if (!agent_ || ev.empty()) return;
    if (explicit_wake) {
        explicit_wake_pending_.fetch_add(1);
    }
    agent_->enqueue_system_event(ev);
    scheduleSystemEventPumpIfPending();
}

bool AgentBridge::systemEventDrainAllowed() const {
    if (system_event_drain_idle_sec_ <= 0) return true;
    // Explicit wakes (bg job completion/notices) bypass the settle window; only
    // outbox backlog waits for a quiet idle period.
    if (explicit_wake_pending_.load() > 0) return true;
    const auto now_tp = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_activity_tp_).count()
        >= system_event_drain_idle_sec_;
}

void AgentBridge::scheduleSystemEventPumpIfPending() {
    if (!agent_) return;
    if (!systemEventDrainAllowed()) return; // backlog waits until the idle window is met
    if (!busy_.load() && agent_->has_pending_system_events() &&
        !system_event_pump_scheduled_.exchange(true)) {
        enqueueTask([this]() {
            drainAndRunPendingSystemEvents();
        });
    }
}

void AgentBridge::drainTurnQueues() {
    while (agent_ && !agent_->is_cancelled() &&
           (agent_->has_pending_steering() || agent_->has_pending_system_events())) {
        if (agent_->has_pending_steering()) {
            std::vector<std::string> leftover_images;
            std::string leftover = agent_->drain_steering_combined(leftover_images);
            if (!leftover.empty() || !leftover_images.empty()) {
                QString qt = QString::fromStdString(leftover);
                QStringList qimgs;
                qimgs.reserve(static_cast<qsizetype>(leftover_images.size()));
                for (const auto& img : leftover_images) {
                    qimgs.push_back(QString::fromStdString(img));
                }
                QMetaObject::invokeMethod(this, [this, qt = std::move(qt), qimgs = std::move(qimgs)]() {
                    emit steeringApplied(qt, qimgs);
                }, Qt::QueuedConnection);
                agent_->run_user_turn(leftover, leftover_images);
                continue;
            }
        }
        if (agent_->has_pending_system_events()) {
            if (!systemEventDrainAllowed()) break; // hold backlog until idle window met
            std::string sys_ev = agent_->drain_system_events_combined();
            if (!sys_ev.empty()) {
                explicit_wake_pending_.store(0);
                QString body = QString::fromStdString(sys_ev).trimmed();
                QString ts;
                if (body.startsWith(QLatin1String("[SYSTEM EVENT]"))) {
                    body = body.mid(14).trimmed();
                }
                if (body.startsWith(QLatin1String("[Event @ "))) {
                    const qsizetype close = body.indexOf(QLatin1Char(']'));
                    if (close > 9) {
                        ts = body.mid(9, close - 9).trimmed();
                        body = body.mid(close + 1).trimmed();
                    }
                }
                if (!body.isEmpty()) {
                    QMetaObject::invokeMethod(this, [this, body = std::move(body), ts = std::move(ts)]() {
                        emit systemEventReceived(body, ts);
                    }, Qt::QueuedConnection);
                }
                agent_->run_system_event(sys_ev);
            }
        }
    }
}

void AgentBridge::noteTurnWorkingBegin() {
    const QString tid = currentThreadId();
    if (tid.isEmpty()) return;
    QMetaObject::invokeMethod(this, [this, tid]() { emit threadWorkingChanged(tid, true); },
                              Qt::QueuedConnection);
}

void AgentBridge::noteTurnWorkingEnd() {
    const QString tid = currentThreadId();
    if (tid.isEmpty()) return;
    QMetaObject::invokeMethod(this, [this, tid]() { emit threadWorkingChanged(tid, false); },
                              Qt::QueuedConnection);
}

void AgentBridge::drainAndRunPendingSystemEvents() {
    if (!agent_ || busy_.load() || !systemEventDrainAllowed()) {
        system_event_pump_scheduled_.store(false);
        return;
    }
    busy_.store(true);
    system_event_pump_scheduled_.store(false);

    std::string sys_ev = agent_->drain_system_events_combined();
    if (sys_ev.empty()) {
        busy_.store(false);
        scheduleSystemEventPumpIfPending();
        return;
    }
    explicit_wake_pending_.store(0);
    noteTurnWorkingBegin();

    current_prose_block_.clear();
    last_turn_prose_.clear();
    syncSettingsIfChanged();
    agent_->register_session("studio", true, outbox_polling_enabled_);
    {
        QString body = QString::fromStdString(sys_ev).trimmed();
        QString ts;
        if (body.startsWith(QLatin1String("[SYSTEM EVENT]"))) {
            body = body.mid(14).trimmed();
        }
        if (body.startsWith(QLatin1String("[Event @ "))) {
            const qsizetype close = body.indexOf(QLatin1Char(']'));
            if (close > 9) {
                ts = body.mid(9, close - 9).trimmed();
                body = body.mid(close + 1).trimmed();
            }
        }
        QMetaObject::invokeMethod(this, [this, body = std::move(body), ts = std::move(ts)]() {
            if (!body.isEmpty()) {
                emit systemEventReceived(body, ts);
            }
            emit turnStarted();
        }, Qt::QueuedConnection);
    }

    agent_->run_system_event(sys_ev);
    drainTurnQueues();

    const bool cancelled = agent_->is_cancelled();
    const QString notification_body = formatNotificationBody(last_turn_prose_);
    const double tps = agent_->context_stats().predicted_tps;

    busy_.store(false);
    noteTurnWorkingEnd();
    agent_->register_session("studio", false, outbox_polling_enabled_);
    // Refresh the thread list only after the turn is reported finished, so
    // list I/O never delays busy_=false / turnFinished.
    auto threads = loadThreadSummaries();
    QMetaObject::invokeMethod(this, [this, threads = std::move(threads), tps, cancelled, notification_body]() {
        emit turnFinished(tps);
        if (noteThreadsIfChanged(threads)) {
            emit threadsRefreshed(threads);
        }
        if (!cancelled) {
            emit turnNotificationRequested(notification_body);
        }
    }, Qt::QueuedConnection);

    if (!cancelled) {
        bool has_more = agent_->has_pending_system_events() || agent_->has_pending_steering();
        if (!has_more) {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            has_more = !tasks_.empty();
        }
        if (!has_more) {
            agent_->schedule_idle_slot_save();
        }
        scheduleSystemEventPumpIfPending();
    }
}

void AgentBridge::runUserTurnImpl(std::optional<size_t> rewind_user_turn_idx,
                                  const QString& text,
                                  const QStringList& image_data_uris,
                                  const QStringList& attached_files) {
    touchActivity();
    const std::string prompt = text.toStdString();
    std::vector<std::string> images;
    images.reserve(static_cast<size_t>(image_data_uris.size()));
    for (const QString& uri : image_data_uris) {
        images.push_back(uri.toStdString());
    }
    enqueueTask([this, rewind_user_turn_idx, prompt, images = std::move(images), image_data_uris, attached_files]() {
        busy_.store(true);
        current_prose_block_.clear();
        last_turn_prose_.clear();
        syncSettingsIfChanged();
        QMetaObject::invokeMethod(this, [this]() { emit turnStarted(); }, Qt::QueuedConnection);

        size_t user_idx = 0;
        if (rewind_user_turn_idx.has_value()) {
            agent_->rewind_to_user_turn(*rewind_user_turn_idx);
            user_idx = *rewind_user_turn_idx;
        } else {
            for (const auto& m : agent_->thread_messages()) {
                if (m.value("role", "") == "user") ++user_idx;
            }
        }
        const std::string tid = agent_->current_thread_id();
        if (!tid.empty() && isThreadOwnedByCli(QString::fromStdString(tid))) {
            busy_.store(false);
            QMetaObject::invokeMethod(this, [this]() {
                emit errorMessage(QStringLiteral("This thread is currently owned by a running CLI session and is read-only."));
                emit turnFinished(0.0);
            }, Qt::QueuedConnection);
            return;
        }
        std::string slot_err;
        if (!agent_->check_llama_slot_available(&slot_err)) {
            busy_.store(false);
            const QString qerr = QString::fromStdString(slot_err);
            QMetaObject::invokeMethod(this, [this, qerr]() {
                emit errorMessage(qerr);
                emit turnFinished(0.0);
            }, Qt::QueuedConnection);
            return;
        }
        if (!image_data_uris.isEmpty()) {
            saveTurnImages(tid, user_idx, image_data_uris);
        }
        if (!attached_files.isEmpty()) {
            copyAttachmentsToThreadWorkspace(tid, attached_files);
        }

        noteTurnWorkingBegin();
        // Publish the new thread row (or updated first-turn rewind) immediately
        // instead of waiting until generation finishes or is stopped.
        if (user_idx == 0 && !tid.empty()) {
            ThreadSummary preview;
            preview.id = QString::fromStdString(tid);
            preview.timestampLabel = formatTimestampMmDdHhMm({});
            QString first_msg = QString::fromStdString(prompt).simplified();
            if (first_msg.isEmpty() && !image_data_uris.isEmpty()) {
                first_msg = QStringLiteral("[image]");
            }
            if (first_msg.isEmpty()) {
                first_msg = preview.id;
            }
            preview.firstMessage = first_msg;
            preview.displayLabel = QStringLiteral("%1: %2").arg(preview.timestampLabel, first_msg);
            QMetaObject::invokeMethod(this, [this, preview = std::move(preview)]() {
                QVector<ThreadSummary> updated = last_emitted_threads_;
                updated.erase(std::remove_if(updated.begin(), updated.end(),
                                             [&preview](const ThreadSummary& t) {
                                                 return t.id == preview.id;
                                             }),
                              updated.end());
                updated.prepend(preview);
                if (noteThreadsIfChanged(updated)) {
                    emit threadsRefreshed(updated);
                }
            }, Qt::QueuedConnection);
        }
        agent_->register_session("studio", true, outbox_polling_enabled_);
        agent_->execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::User, prompt, images, {}});
        drainTurnQueues();
        const bool cancelled = agent_->is_cancelled();
        const QString notification_body = formatNotificationBody(last_turn_prose_);
        const double tps = agent_->context_stats().predicted_tps;

        busy_.store(false);
        noteTurnWorkingEnd();
        agent_->register_session("studio", false, outbox_polling_enabled_);
        // Refresh the thread list only after the turn is reported finished, so
        // list I/O never delays busy_=false / turnFinished.
        auto threads = loadThreadSummaries();
        QMetaObject::invokeMethod(this, [this, threads = std::move(threads), tps, cancelled, notification_body]() {
            touchActivity();
            emit turnFinished(tps);
            if (noteThreadsIfChanged(threads)) {
                emit threadsRefreshed(threads);
            }
            if (!cancelled) {
                emit turnNotificationRequested(notification_body);
            }
        }, Qt::QueuedConnection);

        if (!cancelled) {
            bool has_more = agent_->has_pending_system_events() || agent_->has_pending_steering();
            if (!has_more) {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                has_more = !tasks_.empty();
            }
            if (!has_more) {
                agent_->schedule_idle_slot_save();
            }
            scheduleSystemEventPumpIfPending();
        }
    });
}

void AgentBridge::cancelTurn() {
    if (agent_) {
        agent_->request_cancel();
    }
    denyAllPendingConfirms();
}

void AgentBridge::resolveOutsideWorkspaceConfirm(quint64 request_id, bool approved, ciel::OutsideWorkspaceScope scope) {
    std::shared_ptr<PendingConfirmState> state;
    {
        std::lock_guard<std::mutex> lock(pending_confirms_mutex_);
        auto it = pending_confirms_.find(request_id);
        if (it != pending_confirms_.end()) {
            state = it->second;
            pending_confirms_.erase(it);
        }
    }
    if (state) {
        state->resolve(ciel::OutsideWorkspaceDecision{approved, scope});
    }
}

void AgentBridge::denyAllPendingConfirms() {
    std::vector<std::shared_ptr<PendingConfirmState>> states;
    {
        std::lock_guard<std::mutex> lock(pending_confirms_mutex_);
        states.reserve(pending_confirms_.size());
        for (const auto& [id, st] : pending_confirms_) {
            if (st) states.push_back(st);
        }
        pending_confirms_.clear();
    }
    for (const auto& st : states) {
        st->resolve(ciel::OutsideWorkspaceDecision{false, ciel::OutsideWorkspaceScope::Call});
    }
}

void AgentBridge::cancelQueuedSteering() {
    if (agent_) {
        agent_->clear_steering();
    }
    emit statusMessage(QStringLiteral("Queued steering cancelled"));
}

void AgentBridge::resetConversation() {
    touchActivity();
    if (busy_.load() && agent_) {
        agent_->request_cancel();
    }
    denyAllPendingConfirms();
    enqueueTask([this]() {
        current_prose_block_.clear();
        last_turn_prose_.clear();
        agent_->reset_conversation();
        has_custom_working_dir_ = false;
        agent_->set_working_directory(defaultWorkspaceDir().toStdString());
        agent_->register_session("studio", false, outbox_polling_enabled_);
        const auto st = agent_->context_stats();
        QMetaObject::invokeMethod(this, [this, st]() {
            session_diffs_.clear();
            emit sessionDiffsChanged(session_diffs_);
            emit workingDirectoryUpdated(QString());
            emit statsUpdated(st.used_tokens, st.max_tokens, st.cache_tokens, st.predicted_tps);
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::resumeThread(const QString& thread_id) {
    touchActivity();
    const std::string tid = thread_id.toStdString();
    enqueueTask([this, tid]() {
        std::string err;
        if (!agent_->resume_thread(tid, &err)) {
            QString qerr = QString::fromStdString(err);
            QMetaObject::invokeMethod(this, [this, qerr]() { emit errorMessage(qerr); }, Qt::QueuedConnection);
            return;
        }

        const auto raw_msgs = agent_->thread_messages();
        QVector<ChatMessageItem> items;
        items.reserve(static_cast<qsizetype>(raw_msgs.size()));
        QString first_user;

        // Load studio image manifest if present
        QJsonObject image_manifest;
        {
            const QString mf_path = QStringLiteral("%1/%2.json")
                .arg(attachmentsDir(), QString::fromStdString(agent_->current_thread_id()));
            QFile mf(mf_path);
            if (mf.open(QIODevice::ReadOnly)) {
                image_manifest = QJsonDocument::fromJson(mf.readAll()).object();
            }
        }
        size_t user_msg_idx = 0;

        auto formatHhMmSs = [](const std::string& iso_ts) -> QString {
            if (iso_ts.empty()) return QString();
            QDateTime dt = QDateTime::fromString(QString::fromStdString(iso_ts), Qt::ISODate);
            if (!dt.isValid()) return QString();
            return dt.toLocalTime().toString(QStringLiteral("HH:mm:ss"));
        };

        // Pre-index tool outputs and diffs by tool_call_id
        QMap<QString, QString> tool_outputs;
        QMap<QString, QVector<ToolDiffItem>> tool_diffs_map;
        for (const auto& m : raw_msgs) {
            if (m.value("role", "") == "tool") {
                const QString tcid = QString::fromStdString(m.value("tool_call_id", ""));
                if (!tcid.isEmpty()) {
                    tool_outputs.insert(tcid, extractMessageText(m));
                    if (m.contains("file_diffs") && m["file_diffs"].is_array()) {
                        QVector<ToolDiffItem> qdiffs;
                        for (const auto& fd : m["file_diffs"]) {
                            if (!fd.is_object()) continue;
                            qdiffs.push_back({
                                QString::fromStdString(fd.value("path", "")),
                                QString::fromStdString(fd.value("diff", "")),
                                fd.value("is_new", false),
                                fd.value("is_deleted", false),
                                fd.value("is_binary", false),
                                fd.value("is_outside_workspace", false),
                                fd.value("added_lines", 0),
                                fd.value("removed_lines", 0)
                            });
                        }
                        if (!qdiffs.isEmpty()) {
                            tool_diffs_map.insert(tcid, std::move(qdiffs));
                        }
                    }
                }
            }
        }

        QVector<ReActEventItem> pending_react;
        bool had_thought = false;
        int64_t reasoning_ms_total = 0;
        int tool_count = 0;

        // Compaction markers land between messages: a mark with covered_count N
        // belongs after raw message N-1 (N == 0 -> before the first message).
        auto marks = agent_->thread_compaction_marks();
        std::stable_sort(marks.begin(), marks.end(), [](const auto& a, const auto& b) {
            return a.value("covered_count", 0) < b.value("covered_count", 0);
        });
        size_t next_mark = 0;
        auto flush_marks_upto = [&](int limit) {
            while (next_mark < marks.size() && marks[next_mark].value("covered_count", 0) <= limit) {
                const auto& mk = marks[next_mark];
                ChatMessageItem item;
                item.role = QStringLiteral("compaction");
                item.text = QString::fromStdString(mk.value("summary", std::string()));
                item.summaryEvent = QString::fromStdString(mk.value("reason", std::string()));
                item.coveredCount = mk.value("covered_count", 0);
                item.compactedAt = QString::fromStdString(mk.value("compacted_at", std::string()));
                items.push_back(std::move(item));
                ++next_mark;
            }
        };

        auto buildSummary = [&]() -> QString {
            QStringList parts;
            if (had_thought) {
                if (reasoning_ms_total > 300) {
                    parts << QStringLiteral("Thought for %1s").arg(std::max<qint64>(1, reasoning_ms_total / 1000));
                } else {
                    parts << QStringLiteral("Thought");
                }
            }
            if (tool_count > 0) {
                parts << QStringLiteral("%1 tool %2").arg(tool_count).arg(tool_count == 1 ? QStringLiteral("call") : QStringLiteral("calls"));
            }
            return parts.join(QStringLiteral(" · "));
        };

        int raw_idx = -1;
        for (const auto& m : raw_msgs) {
            ++raw_idx;
            flush_marks_upto(raw_idx);
            const std::string role = m.value("role", "");
            if (role == "system" && raw_idx > 0) {
                QString body = extractMessageText(m).trimmed();
                QString ts = formatHhMmSs(m.value("timestamp", ""));
                if (body.startsWith(QLatin1String("[SYSTEM EVENT]"))) {
                    body = body.mid(14).trimmed();
                }
                if (body.startsWith(QLatin1String("[Event @ "))) {
                    const qsizetype close = body.indexOf(QLatin1Char(']'));
                    if (close > 9) {
                        ts = body.mid(9, close - 9).trimmed();
                        body = body.mid(close + 1).trimmed();
                    }
                }
                if (body.isEmpty()) continue;
                pending_react.clear();
                had_thought = false;
                reasoning_ms_total = 0;
                tool_count = 0;
                ChatMessageItem item;
                item.role = QStringLiteral("system_event");
                item.text = body;
                item.summaryEvent = ts;
                items.push_back(std::move(item));
                continue;
            }
            if (role == "user") {
                QString content = extractMessageText(m).trimmed();
                if (content.startsWith(QLatin1String("[SYSTEM EVENT]")) ||
                    content.startsWith(QLatin1String("[System Event")) ||
                    content.startsWith(QLatin1String("[Event @ "))) {
                    QString body = content;
                    QString ts = formatHhMmSs(m.value("timestamp", ""));
                    if (body.startsWith(QLatin1String("[SYSTEM EVENT]"))) {
                        body = body.mid(14).trimmed();
                    }
                    if (body.startsWith(QLatin1String("[Event @ "))) {
                        const qsizetype close = body.indexOf(QLatin1Char(']'));
                        if (close > 9) {
                            ts = body.mid(9, close - 9).trimmed();
                            body = body.mid(close + 1).trimmed();
                        }
                    }
                    if (!body.isEmpty()) {
                        pending_react.clear();
                        had_thought = false;
                        tool_count = 0;
                        ChatMessageItem item;
                        item.role = QStringLiteral("system_event");
                        item.text = body;
                        item.summaryEvent = ts;
                        items.push_back(std::move(item));
                    }
                    continue;
                }
                QStringList imgs;
                const QJsonValue manifest_val = image_manifest.value(QString::number(static_cast<qulonglong>(user_msg_idx)));
                if (manifest_val.isArray()) {
                    for (const auto& v : manifest_val.toArray()) {
                        const QString p = v.toString();
                        if (!p.isEmpty() && QFile::exists(p)) {
                            imgs.push_back(p);
                        }
                    }
                }
                ++user_msg_idx;

                if (imgs.isEmpty()) {
                    imgs = extractMessageImages(m);
                }

                // Strip legacy "[image]" placeholder lines from saved text
                int legacy_img_count = 0;
                QStringList filtered_lines;
                for (const QString& line : content.split(QLatin1Char('\n'))) {
                    if (line.trimmed() == QStringLiteral("[image]")) {
                        ++legacy_img_count;
                    } else {
                        filtered_lines.push_back(line);
                    }
                }
                content = filtered_lines.join(QLatin1Char('\n')).trimmed();
                if (imgs.isEmpty() && legacy_img_count > 0) {
                    for (int k = 0; k < legacy_img_count; ++k) {
                        imgs.push_back(QStringLiteral("placeholder:image"));
                    }
                }

                if (content.isEmpty() && imgs.isEmpty()) continue;
                if (first_user.isEmpty() && !content.isEmpty()) first_user = content;
                pending_react.clear();
                had_thought = false;
                reasoning_ms_total = 0;
                tool_count = 0;

                ChatMessageItem item;
                item.role = QStringLiteral("user");
                item.text = content;
                item.images = std::move(imgs);
                items.push_back(std::move(item));
            } else if (role == "assistant") {
                const QString ts = formatHhMmSs(m.value("timestamp", ""));
                std::string reasoning = m.value("reasoning_content", "");
                if (reasoning.empty()) reasoning = m.value("reasoning", "");
                if (reasoning.empty()) reasoning = m.value("thinking", "");
                const QString q_reasoning = QString::fromStdString(reasoning).trimmed();
                if (!q_reasoning.isEmpty()) {
                    had_thought = true;
                    reasoning_ms_total += m.value("reasoning_ms", static_cast<int64_t>(0));
                    pending_react.push_back({false, ts, QStringLiteral("Thought"), {}, q_reasoning, true, {}});
                }

                if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
                    for (const auto& tc : m["tool_calls"]) {
                        ++tool_count;
                        const QString tcid = QString::fromStdString(tc.value("id", ""));
                        QString fn_name;
                        QString raw_args;
                        if (tc.contains("function") && tc["function"].is_object()) {
                            fn_name = QString::fromStdString(tc["function"].value("name", ""));
                            raw_args = QString::fromStdString(tc["function"].value("arguments", ""));
                        }
                        QString title = fn_name.isEmpty() ? QStringLiteral("Tool call") : fn_name;
                        QString cmd = raw_args;
                        try {
                            const auto parsed = nlohmann::json::parse(raw_args.toStdString());
                            if (parsed.is_object()) {
                                const std::string brief = parsed.value("brief", "");
                                const std::string code = parsed.value("code", "");
                                if (!brief.empty()) title = QString::fromStdString(brief);
                                if (!code.empty()) {
                                    cmd = QString::fromStdString(code);
                                } else {
                                    cmd = QString::fromStdString(parsed.dump(2));
                                }
                            }
                        } catch (...) {
                        }
                        const QString out = tool_outputs.value(tcid);
                        const bool ok = !out.startsWith(QStringLiteral("Error"));
                        pending_react.push_back({true, ts, title, cmd, out, ok, tool_diffs_map.value(tcid)});
                    }
                }

                const QString content = extractMessageText(m).trimmed();
                if (!content.isEmpty()) {
                    ChatMessageItem item;
                    item.role = QStringLiteral("assistant");
                    item.text = content;
                    item.summaryEvent = buildSummary();
                    item.reactEvents = std::move(pending_react);
                    item.tps = m.value("tps", 0.0);
                    pending_react.clear();
                    had_thought = false;
                    reasoning_ms_total = 0;
                    tool_count = 0;
                    items.push_back(std::move(item));
                }
            }
        }

        flush_marks_upto(static_cast<int>(raw_msgs.size()));

        // Flush trailing ReAct-only assistant turn if no final prose was emitted
        if (!pending_react.isEmpty()) {
            ChatMessageItem item;
            item.role = QStringLiteral("assistant");
            item.summaryEvent = buildSummary();
            item.reactEvents = std::move(pending_react);
            items.push_back(std::move(item));
        }

        const std::string resumed_tid = agent_->current_thread_id();
        agent_->register_session("studio", false, outbox_polling_enabled_);
        const QString pinned_ws = QString::fromStdString(agent_->workspace_dir());
        QString active_pinned_ws;
        {
            std::error_code ec;
            if (!pinned_ws.isEmpty() && std::filesystem::exists(pinned_ws.toStdString(), ec)) {
                has_custom_working_dir_ = true;
                agent_->set_working_directory(pinned_ws.toStdString());
                active_pinned_ws = pinned_ws;
            } else {
                has_custom_working_dir_ = false;
                const QString thread_ws = threadWorkspaceDir(resumed_tid);
                const QString target_ws = std::filesystem::exists(thread_ws.toStdString(), ec)
                    ? thread_ws
                    : defaultWorkspaceDir();
                agent_->set_working_directory(target_ws.toStdString());
            }
        }
        const QString qtid = QString::fromStdString(resumed_tid);
        const QString custom_title = QString::fromStdString(agent_->current_thread_title()).simplified();
        const QString title = !custom_title.isEmpty()
            ? custom_title
            : (first_user.isEmpty() ? qtid : first_user.left(64));
        const auto st = agent_->context_stats();
        QMetaObject::invokeMethod(this, [this, qtid, title, items = std::move(items), st, active_pinned_ws]() {
            session_diffs_.clear();
            for (const auto& msg : items) {
                for (const auto& ev : msg.reactEvents) {
                    if (!ev.diffs.isEmpty()) {
                        mergeSessionDiffs(ev.diffs);
                    }
                }
            }
            emit sessionDiffsChanged(session_diffs_);
            emit workingDirectoryUpdated(active_pinned_ws);
            emit threadLoaded(qtid, title, items);
            emit statsUpdated(st.used_tokens, st.max_tokens, st.cache_tokens, st.predicted_tps);
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::renameThread(const QString& thread_id, const QString& new_title) {
    const QString clean_title = new_title.simplified();
    if (thread_id.isEmpty() || clean_title.isEmpty()) return;

    const std::string tid = thread_id.toStdString();
    const std::string std_title = clean_title.toStdString();

    // Update the sidebar optimistically so renaming feels instant even while
    // a turn is running on the worker thread.
    QMetaObject::invokeMethod(this, [this, thread_id, clean_title]() {
        QVector<ThreadSummary> updated = last_emitted_threads_;
        for (auto& t : updated) {
            if (t.id == thread_id) {
                t.firstMessage = clean_title;
                t.displayLabel = QStringLiteral("%1: %2").arg(t.timestampLabel, clean_title);
                break;
            }
        }
        if (noteThreadsIfChanged(updated)) {
            emit threadsRefreshed(updated);
        }
        emit threadRenamed(thread_id, clean_title);
    }, Qt::QueuedConnection);

    enqueueTask([this, tid, std_title]() {
        std::string mem_dir;
        {
            std::lock_guard<std::mutex> lock(config_mutex_);
            mem_dir = config_.memory_dir.empty() ? ciel::default_memory_dir() : config_.memory_dir;
        }
        ciel::MemoryStore store(mem_dir);
        store.rename_thread(tid, std_title);
        if (agent_ && agent_->current_thread_id() == tid) {
            agent_->set_thread_title(std_title);
        }
        auto threads = loadThreadSummaries();
        QMetaObject::invokeMethod(this, [this, threads = std::move(threads)]() {
            if (noteThreadsIfChanged(threads)) {
                emit threadsRefreshed(threads);
            }
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::deleteThread(const QString& thread_id) {
    const std::string tid = thread_id.toStdString();
    // Optimistically remove inactive threads from the sidebar immediately so
    // deletion doesn't wait behind an active turn on the worker thread.
    if (!thread_id.isEmpty() && thread_id != currentThreadId()) {
        QMetaObject::invokeMethod(this, [this, thread_id]() {
            QVector<ThreadSummary> updated = last_emitted_threads_;
            updated.erase(std::remove_if(updated.begin(), updated.end(),
                                         [&thread_id](const ThreadSummary& t) {
                                             return t.id == thread_id;
                                         }),
                          updated.end());
            if (noteThreadsIfChanged(updated)) {
                emit threadsRefreshed(updated);
            }
        }, Qt::QueuedConnection);
    }
    enqueueTask([this, tid]() {
        std::string mem_dir;
        std::string slot_path;
        {
            std::lock_guard<std::mutex> lock(config_mutex_);
            mem_dir = config_.memory_dir.empty() ? ciel::default_memory_dir() : config_.memory_dir;
            slot_path = config_.slot_save_path;
        }
        ciel::MemoryStore store(mem_dir);
        std::string resolved_tid = tid;
        for (const auto& th : store.list_threads()) {
            if (th.id == tid || th.filename == tid) {
                resolved_tid = th.id;
                std::error_code ec;
                std::filesystem::remove(th.path, ec);
                break;
            }
        }
        ciel::SlotStateStore(mem_dir, slot_path).invalidate_thread(resolved_tid);
        {
            std::error_code ws_ec;
            const std::filesystem::path ws_dir(threadWorkspaceDir(resolved_tid).toStdString());
            std::filesystem::remove_all(ws_dir, ws_ec);
            if (!has_custom_working_dir_) {
                agent_->set_working_directory(defaultWorkspaceDir().toStdString());
            }
        }
        const bool was_active = (agent_->current_thread_id() == tid || agent_->current_thread_id() == resolved_tid);
        if (was_active) {
            agent_->reset_conversation();
        }
        auto threads = loadThreadSummaries();
        QMetaObject::invokeMethod(this, [this, threads = std::move(threads), was_active]() {
            if (noteThreadsIfChanged(threads)) {
                emit threadsRefreshed(threads);
            }
            if (was_active) {
                session_diffs_.clear();
                emit sessionDiffsChanged(session_diffs_);
                emit threadDeletedActive();
            }
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::refreshThreads() {
    enqueueTask([this]() {
        auto threads = loadThreadSummaries();
        QMetaObject::invokeMethod(this, [this, threads = std::move(threads)]() {
            if (noteThreadsIfChanged(threads)) {
                emit threadsRefreshed(threads);
            }
        }, Qt::QueuedConnection);
    });
}

static bool isAuxiliaryNonChatModel(const QString& rawId) {
    const QString base = QFileInfo(rawId).fileName().toLower();
    if (base.isEmpty()) return false;
    return base.startsWith(QStringLiteral("mtp-")) ||
           base.startsWith(QStringLiteral("mtp_")) ||
           base.startsWith(QStringLiteral("dspark-")) ||
           base.startsWith(QStringLiteral("dflash-")) ||
           base.startsWith(QStringLiteral("ngram_embeddings")) ||
           base.startsWith(QStringLiteral("embedding")) ||
           base.contains(QStringLiteral("-embedding")) ||
           base.contains(QStringLiteral("_embedding")) ||
           base.contains(QStringLiteral("mmproj")) ||
           base.startsWith(QStringLiteral("draft-")) ||
           base.contains(QStringLiteral("-draft."));
}

static QVector<ModelItem> toModelItems(
    const std::vector<ProviderModelInfo>& infos,
    bool can_manage,
    const QString& provider_group = QString()
) {
    QVector<ModelItem> models;
    models.reserve(static_cast<qsizetype>(infos.size()));
    for (const auto& m : infos) {
        if (m.is_embedding) continue;
        const QString qid = QString::fromStdString(m.id);
        const QString qdisplay = m.alias.empty() ? qid : QString::fromStdString(m.alias);
        if (!m.is_loaded && isAuxiliaryNonChatModel(qid)) continue;
        models.push_back({
            qid,
            m.context_length,
            m.is_loaded,
            m.has_status,
            m.has_status && can_manage,
            QString::fromStdString(m.status),
            m.is_embedding,
            m.input_modalities.known,
            m.input_modalities.image,
            m.input_modalities.audio,
            m.input_modalities.video,
            QString::fromStdString(m.input_modalities.unavailable_reason),
            provider_group,
            QString(),
            QString(),
            m.load_progress,
            qdisplay
        });
    }
    return models;
}

static QVector<ModelItem> fetchModelItems(
    Agent* agent,
    const std::string& provider_mode,
    QString* out_err,
    std::vector<ProviderModelInfo>* out_infos = nullptr
) {
    std::string err;
    const auto infos = agent->available_model_infos(&err);
    const bool can_manage = agent->provider().capabilities().supports_model_management;
    QString group;
    if (provider_mode == "llama-remote" || provider_mode == "llama") {
        group = QStringLiteral("Remote llama.cpp Server");
    } else if (provider_mode == "openai-responses" || provider_mode == "openai_responses" || provider_mode == "responses") {
        group = QStringLiteral("OpenAI Responses API");
    } else if (provider_mode == "anthropic" || provider_mode == "anthropic-messages" || provider_mode == "anthropic_messages" || provider_mode == "claude") {
        group = QStringLiteral("Anthropic Messages API");
    } else {
        group = QStringLiteral("Remote OpenAI-Compatible API");
    }
    if (out_err) *out_err = QString::fromStdString(err);
    auto items = toModelItems(infos, can_manage, group);
    if (out_infos) *out_infos = infos;
    return items;
}

void AgentBridge::updateTtsAvailability(const std::vector<ciel::ProviderModelInfo>& infos) {
    const std::string model_id = ciel::select_tts_model_id(infos);
    const bool supported = !model_id.empty();
    const QString q_model_id = QString::fromStdString(model_id);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(tts_mutex_);
        if (tts_supported_ != supported || tts_model_id_ != q_model_id) {
            tts_supported_ = supported;
            tts_model_id_ = q_model_id;
            changed = true;
        }
    }
    if (changed) {
        QPointer<AgentBridge> guard(this);
        QMetaObject::invokeMethod(this, [guard, supported, q_model_id]() {
            if (!guard) return;
            emit guard->ttsAvailabilityChanged(supported, q_model_id);
        }, Qt::QueuedConnection);
    }
}

bool AgentBridge::ttsSupported() const {
    std::lock_guard<std::mutex> lock(tts_mutex_);
    return tts_supported_;
}

QString AgentBridge::ttsModelId() const {
    std::lock_guard<std::mutex> lock(tts_mutex_);
    return tts_model_id_;
}

void AgentBridge::requestTtsSynthesis(quint64 request_id, const QString& markdown_text) {
    std::string prose = ciel::extract_tts_prose(markdown_text.toStdString());
    if (prose.empty()) {
        emit ttsSynthesisFailed(request_id, QStringLiteral("No spoken prose in this message."));
        return;
    }

    std::string url;
    std::string prov_name;
    std::string api_key;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        url = Agent::resolve_endpoint_url(config_);
        prov_name = config_.provider;
        api_key = Agent::resolve_endpoint_api_key(config_);
    }

    bool supported = false;
    std::string model_id;
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(tts_mutex_);
        supported = tts_supported_;
        model_id = tts_model_id_.toStdString();
        if (active_tts_cancel_) {
            active_tts_cancel_->store(true);
        }
        active_tts_request_id_ = request_id;
        active_tts_cancel_ = cancel_flag;
    }

    if (!supported || model_id.empty()) {
        emit ttsSynthesisFailed(request_id, QStringLiteral("TTS is not supported by the current server."));
        return;
    }

    QPointer<AgentBridge> guard(this);
    std::thread([guard,
                 request_id,
                 prose = std::move(prose),
                 url = std::move(url),
                 prov_name = std::move(prov_name),
                 api_key = std::move(api_key),
                 model_id = std::move(model_id),
                 cancel_flag = std::move(cancel_flag)]() {
        auto prov = Provider::create(url, prov_name);
        HttpClient local_http;
        if (!api_key.empty()) {
            local_http.set_bearer_token(api_key);
        }
        TtsRequest req;
        req.model = model_id;
        req.input = prose;
        req.response_format = "wav";
        if (ciel::contains_japanese(prose)) {
            req.lang = "ja";
        }
        TtsResult res = prov->synthesize_speech(
            local_http,
            req,
            120000,
            [cancel_flag]() { return cancel_flag->load(); });
        if (cancel_flag->load() || !guard) {
            return;
        }
        QByteArray wav;
        if (res.ok) {
            wav = QByteArray(res.audio_bytes.data(), static_cast<qsizetype>(res.audio_bytes.size()));
        }
        QString err = QString::fromStdString(res.error);
        QMetaObject::invokeMethod(guard, [guard, request_id, ok = res.ok, wav = std::move(wav), err = std::move(err)]() {
            if (!guard) return;
            if (ok) {
                emit guard->ttsSynthesisReady(request_id, wav);
            } else {
                emit guard->ttsSynthesisFailed(request_id, err);
            }
        }, Qt::QueuedConnection);
    }).detach();
}

void AgentBridge::cancelTtsSynthesis(quint64 request_id) {
    std::lock_guard<std::mutex> lock(tts_mutex_);
    if (active_tts_cancel_ && (request_id == 0 || active_tts_request_id_ == request_id)) {
        active_tts_cancel_->store(true);
    }
}

bool AgentBridge::mainTurnSupportsSlotPause() const {
    if (!agent_) {
        return false;
    }
    bool slot_save_enabled = false;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        slot_save_enabled = config_.slot_save_enabled;
    }
    return slot_save_enabled && agent_->provider().capabilities().supports_slots;
}

void AgentBridge::suppressQuickAskAutoResume() {
    paused_bg_for_quick_ask_.store(false);
}

void AgentBridge::resumeBackgroundAfterQuickAsk() {
    QPointer<AgentBridge> guard(this);
    enqueueTask([guard]() {
        if (!guard || !guard->agent_) return;
        guard->busy_.store(true);
        emit guard->turnStarted();
        guard->agent_->clear_cancel();
        guard->agent_->run_system_event(
            "Quick Ask completed. Your previous background turn was paused and its KV slot was saved. "
            "Resume where you left off.");
        const auto stats = guard->agent_->context_stats();
        guard->busy_.store(false);
        emit guard->turnFinished(stats.predicted_tps);
    });
}

void AgentBridge::requestQuickAsk(quint64 request_id,
                                  const QString& prompt,
                                  const QStringList& image_data_uris,
                                  const QStringList& attached_files) {
    touchActivity();
    ciel::Config cfg_snapshot;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        cfg_snapshot = config_;
    }

    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(quick_ask_mutex_);
        if (active_quick_ask_cancel_) {
            active_quick_ask_cancel_->store(true);
        }
        if (active_quick_ask_agent_) {
            active_quick_ask_agent_->request_cancel();
        }
        active_quick_ask_request_id_ = request_id;
        active_quick_ask_cancel_ = cancel_flag;
        quick_ask_active_.store(true);
    }

    const bool should_pause_bg = busy_.load() && mainTurnSupportsSlotPause();
    const std::string prompt_str = prompt.trimmed().toStdString();
    std::vector<std::string> images;
    images.reserve(static_cast<size_t>(image_data_uris.size()));
    for (const QString& uri : image_data_uris) {
        const QString trimmed = uri.trimmed();
        if (!trimmed.isEmpty()) {
            images.push_back(trimmed.toStdString());
        }
    }
    QStringList files_clean;
    files_clean.reserve(attached_files.size());
    for (const QString& path : attached_files) {
        const QString trimmed = path.trimmed();
        if (!trimmed.isEmpty()) {
            files_clean.push_back(trimmed);
        }
    }
    QPointer<AgentBridge> guard(this);

    std::thread([guard,
                 request_id,
                 should_pause_bg,
                 cfg_snapshot = std::move(cfg_snapshot),
                 prompt_str,
                 images = std::move(images),
                 files_clean = std::move(files_clean),
                 cancel_flag = std::move(cancel_flag)]() {
        struct ResumeGuard {
            QPointer<AgentBridge> guard;
            quint64 request_id = 0;
            bool active = false;
            ~ResumeGuard() {
                if (guard) {
                    std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
                    if (guard->active_quick_ask_request_id_ == request_id) {
                        guard->quick_ask_active_.store(false);
                    }
                }
                if (active && guard && guard->paused_bg_for_quick_ask_.exchange(false)) {
                    QPointer<AgentBridge> g = guard;
                    QMetaObject::invokeMethod(g, [g]() {
                        if (!g) return;
                        g->resumeBackgroundAfterQuickAsk();
                    }, Qt::QueuedConnection);
                }
            }
        } resume_guard{guard, request_id, false};

        if (should_pause_bg && guard && guard->agent_) {
            guard->paused_bg_for_quick_ask_.store(true);
            resume_guard.active = true;
            QMetaObject::invokeMethod(guard, [guard, request_id]() {
                if (!guard) return;
                emit guard->quickAskStatus(request_id, QStringLiteral("Pausing background work (saving slot)…"));
            }, Qt::QueuedConnection);

            guard->agent_->request_cancel();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (guard && guard->busy_.load() && !cancel_flag->load()
                   && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (cancel_flag->load() || !guard) {
                return;
            }
            if (!guard->busy_.load()) {
                guard->agent_->schedule_idle_slot_save();
                (void)guard->agent_->wait_for_idle_slot_save(4000);
            }
        }

        if (cancel_flag->load() || !guard) {
            return;
        }

        auto turn_state = std::shared_ptr<QuickAskTurnState>();
        std::shared_ptr<ciel::Agent> qa_agent;
        bool needs_init = false;

        {
            std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
            if (guard->active_quick_ask_request_id_ != request_id || cancel_flag->load()) {
                return;
            }
            if (!guard->quick_ask_turn_state_) {
                guard->quick_ask_turn_state_ = std::make_shared<QuickAskTurnState>();
            }
            turn_state = guard->quick_ask_turn_state_;
            qa_agent = guard->quick_ask_session_agent_;
            needs_init = !qa_agent || !guard->quick_ask_session_initialized_;
        }

        // Serialize turns that share the same Quick Ask session agent so a new
        // follow-up waits cleanly if the previous turn is still unwinding.
        std::unique_lock<std::mutex> exec_lock(turn_state->exec_mutex, std::defer_lock);
        while (!exec_lock.try_lock()) {
            if (cancel_flag->load() || !guard) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        if (cancel_flag->load() || !guard) {
            return;
        }

        auto format_action_status = [](const std::string& desc) -> QString {
            const QString label = QString::fromStdString(desc).trimmed();
            if (label.isEmpty() ||
                label.compare(QLatin1String("tool"), Qt::CaseInsensitive) == 0 ||
                label.compare(QLatin1String("python_shell"), Qt::CaseInsensitive) == 0) {
                return QStringLiteral("Taking action…");
            }
            return QStringLiteral("Taking action: %1").arg(label);
        };

        auto snapshot_turn = [turn_state](quint64& out_req_id, std::shared_ptr<std::atomic<bool>>& out_cancel) -> bool {
            std::lock_guard<std::mutex> lock(turn_state->mutex);
            if (!turn_state->cancel_flag || turn_state->cancel_flag->load()) {
                return false;
            }
            out_req_id = turn_state->request_id;
            out_cancel = turn_state->cancel_flag;
            return true;
        };

        {
            std::lock_guard<std::mutex> lock(turn_state->mutex);
            turn_state->request_id = request_id;
            turn_state->cancel_flag = cancel_flag;
            turn_state->last_error.clear();
            turn_state->reasoning_emitted.store(false);
        }

        if (!qa_agent) {
            AgentCallbacks cbs;
            cbs.on_prose_delta = [guard, turn_state, snapshot_turn](const std::string& delta) {
                if (!guard || delta.empty()) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                turn_state->reasoning_emitted.store(false);
                const QString qdelta = QString::fromStdString(delta);
                QMetaObject::invokeMethod(guard, [guard, req_id, qdelta]() {
                    if (!guard) return;
                    emit guard->quickAskDelta(req_id, qdelta);
                }, Qt::QueuedConnection);
            };
            cbs.on_reasoning_delta = [guard, turn_state, snapshot_turn](const std::string& delta) {
                if (!guard || delta.empty()) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                const bool first = !turn_state->reasoning_emitted.exchange(true);
                QMetaObject::invokeMethod(guard, [guard, req_id, first]() {
                    if (!guard) return;
                    if (first) {
                        emit guard->quickAskStatus(req_id, QStringLiteral("Reasoning…"));
                    }
                    emit guard->quickAskReasoningPulse(req_id);
                }, Qt::QueuedConnection);
            };
            cbs.on_tool_start = [guard, turn_state, snapshot_turn, format_action_status](
                                    size_t /*call_idx*/, const std::string& desc, const std::string& /*cmd*/) {
                if (!guard) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                turn_state->reasoning_emitted.store(false);
                const QString msg = format_action_status(desc);
                QMetaObject::invokeMethod(guard, [guard, req_id, msg]() {
                    if (!guard) return;
                    emit guard->quickAskStatus(req_id, msg);
                }, Qt::QueuedConnection);
            };
            cbs.on_tool_update = [guard, snapshot_turn, format_action_status](
                                     size_t /*call_idx*/, const std::string& desc, const std::string& /*cmd*/) {
                if (!guard || desc.empty()) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                const QString msg = format_action_status(desc);
                QMetaObject::invokeMethod(guard, [guard, req_id, msg]() {
                    if (!guard) return;
                    emit guard->quickAskStatus(req_id, msg);
                }, Qt::QueuedConnection);
            };
            cbs.on_tool_end = [guard, turn_state, snapshot_turn](size_t /*call_idx*/, bool ok) {
                if (!guard) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                turn_state->reasoning_emitted.store(false);
                const QString msg = ok ? QStringLiteral("Processing action output…")
                                       : QStringLiteral("Action failed, continuing…");
                QMetaObject::invokeMethod(guard, [guard, req_id, msg]() {
                    if (!guard) return;
                    emit guard->quickAskStatus(req_id, msg);
                }, Qt::QueuedConnection);
            };
            cbs.on_prompt_progress = [guard, snapshot_turn](int processed, int total, int cache) {
                if (!guard || total <= 0) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                QMetaObject::invokeMethod(guard, [guard, req_id, processed, total, cache]() {
                    if (!guard) return;
                    emit guard->quickAskStatus(req_id, QStringLiteral("Reading %1/%2…").arg(processed).arg(total));
                    emit guard->quickAskPrefillProgress(req_id, processed, total, cache);
                }, Qt::QueuedConnection);
            };
            cbs.on_timings_ex = [guard, snapshot_turn](const ciel::InferenceTimingsSnapshot& t) {
                if (!guard || t.predicted_tps <= 0.0) return;
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return;
                const double tps = t.predicted_tps;
                QMetaObject::invokeMethod(guard, [guard, req_id, tps]() {
                    if (!guard) return;
                    emit guard->quickAskTimings(req_id, tps);
                }, Qt::QueuedConnection);
            };
            cbs.on_error = [turn_state](const std::string& err) {
                std::lock_guard<std::mutex> lock(turn_state->mutex);
                turn_state->last_error = err;
            };
            cbs.on_confirm_outside_workspace = [guard, snapshot_turn](
                                                   const std::string& action,
                                                   const std::string& path,
                                                   const std::string& workspace) -> ciel::OutsideWorkspaceDecision {
                if (!guard) return {};
                quint64 req_id = 0;
                std::shared_ptr<std::atomic<bool>> cf;
                if (!snapshot_turn(req_id, cf)) return {};

                auto state = std::make_shared<PendingConfirmState>();
                quint64 confirm_id = 0;
                {
                    std::lock_guard<std::mutex> lock(guard->pending_confirms_mutex_);
                    confirm_id = ++guard->next_confirm_id_;
                    guard->pending_confirms_.emplace(confirm_id, state);
                }
                {
                    std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
                    if (guard->active_quick_ask_request_id_ != req_id ||
                        (cf && cf->load())) {
                        std::lock_guard<std::mutex> p_lock(guard->pending_confirms_mutex_);
                        guard->pending_confirms_.erase(confirm_id);
                        return {};
                    }
                    guard->active_quick_ask_confirm_ = state;
                }

                const QString qaction = QString::fromStdString(action);
                const QString qpath = QString::fromStdString(path);
                const QString qws = QString::fromStdString(workspace);
                const bool posted = QMetaObject::invokeMethod(
                    guard,
                    [guard, req_id, confirm_id, qaction, qpath, qws, state]() {
                        if (!guard) return;
                        {
                            std::lock_guard<std::mutex> lock(state->mutex);
                            if (state->resolved) return;
                        }
                        if (!guard->isSignalConnected(
                                QMetaMethod::fromSignal(&AgentBridge::quickAskOutsideWorkspaceConfirmRequested))) {
                            guard->resolveOutsideWorkspaceConfirm(confirm_id, false, ciel::OutsideWorkspaceScope::Call);
                            return;
                        }
                        emit guard->quickAskOutsideWorkspaceConfirmRequested(req_id, confirm_id, qaction, qpath, qws);
                    },
                    Qt::QueuedConnection
                );
                if (!posted) {
                    guard->resolveOutsideWorkspaceConfirm(confirm_id, false, ciel::OutsideWorkspaceScope::Call);
                }

                {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->cv.wait(lock, [&state]() { return state->resolved; });
                }

                {
                    std::lock_guard<std::mutex> lock(guard->pending_confirms_mutex_);
                    guard->pending_confirms_.erase(confirm_id);
                }
                {
                    std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
                    if (guard->active_quick_ask_confirm_ == state) {
                        guard->active_quick_ask_confirm_.reset();
                    }
                }
                return state->decision;
            };

            qa_agent = std::make_shared<ciel::Agent>(cfg_snapshot, std::move(cbs));
            qa_agent->set_temporary_mode(true);
            if (guard) {
                guard->attachQuickAskBgCallbacks(qa_agent);
            }
            needs_init = true;
        }

        if (guard) {
            std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
            if (guard->active_quick_ask_request_id_ != request_id || cancel_flag->load()) {
                return;
            }
            if (guard->quick_ask_turn_state_ == turn_state) {
                guard->quick_ask_session_agent_ = qa_agent;
            }
            guard->active_quick_ask_agent_ = qa_agent;
        }

        if (needs_init) {
            qa_agent->initialize();
            if (guard) {
                std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
                if (guard->quick_ask_session_agent_ == qa_agent) {
                    guard->quick_ask_session_initialized_ = true;
                }
            }
        } else {
            // Follow-up while popup remains open: promote from temporary mode
            // so the full conversation (including turn 1) is persisted as a thread.
            qa_agent->set_temporary_mode(false);
            qa_agent->apply_runtime_config(cfg_snapshot);
            qa_agent->clear_cancel();
        }

        if (cancel_flag->load() || !guard) {
            return;
        }

        std::vector<std::string> attached_files;
        attached_files.reserve(static_cast<size_t>(files_clean.size()));
        for (const QString& path : files_clean) {
            attached_files.push_back(path.toStdString());
        }

        std::string effective_prompt = prompt_str;
        if (effective_prompt.empty()) {
            if (!images.empty() && !attached_files.empty()) {
                effective_prompt = "Analyze the attached image(s) and file(s).";
            } else if (!attached_files.empty()) {
                effective_prompt = "Analyze the attached file(s).";
            } else {
                effective_prompt = "Describe what is on this screen.";
            }
        }

        qa_agent->execute_turn(ciel::TurnRequest{ciel::TurnRequest::Kind::User, effective_prompt, images, std::move(attached_files)});

        if (!needs_init && guard) {
            QMetaObject::invokeMethod(guard, [guard]() {
                if (guard) {
                    guard->refreshThreads();
                }
            }, Qt::QueuedConnection);
        }

        {
            std::lock_guard<std::mutex> lock(guard->quick_ask_mutex_);
            if (guard->active_quick_ask_agent_ == qa_agent) {
                guard->active_quick_ask_agent_.reset();
            }
        }

        if (cancel_flag->load() || qa_agent->is_cancelled() || !guard) {
            return;
        }

        std::string err_copy;
        {
            std::lock_guard<std::mutex> lock(turn_state->mutex);
            err_copy = turn_state->last_error;
        }
        if (!err_copy.empty()) {
            const QString qerr = QString::fromStdString(err_copy);
            QMetaObject::invokeMethod(guard, [guard, request_id, qerr]() {
                if (!guard) return;
                emit guard->quickAskFailed(request_id, qerr);
            }, Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(guard, [guard, request_id]() {
                if (!guard) return;
                emit guard->quickAskFinished(request_id);
            }, Qt::QueuedConnection);
        }
    }).detach();
}

void AgentBridge::cancelQuickAsk(quint64 request_id) {
    std::shared_ptr<PendingConfirmState> confirm_to_deny;
    {
        std::lock_guard<std::mutex> lock(quick_ask_mutex_);
        if (request_id == 0 || active_quick_ask_request_id_ == request_id) {
            if (active_quick_ask_cancel_) {
                active_quick_ask_cancel_->store(true);
            }
            if (active_quick_ask_agent_) {
                active_quick_ask_agent_->request_cancel();
            }
            confirm_to_deny = std::move(active_quick_ask_confirm_);
            active_quick_ask_confirm_.reset();
        }
    }
    if (confirm_to_deny) {
        confirm_to_deny->resolve(ciel::OutsideWorkspaceDecision{false, ciel::OutsideWorkspaceScope::Call});
    }
}

QString AgentBridge::promoteQuickAskSessionToThread() {
    std::shared_ptr<ciel::Agent> qa_agent;
    {
        std::lock_guard<std::mutex> lock(quick_ask_mutex_);
        qa_agent = quick_ask_session_agent_;
    }
    if (!qa_agent || qa_agent->thread_messages().empty()) {
        return QString();
    }
    qa_agent->set_temporary_mode(false);
    qa_agent->persist_thread();
    return QString::fromStdString(qa_agent->current_thread_id());
}

namespace {
[[nodiscard]] bool agentHasRunningJobs(const ciel::Agent& agent) {
    for (const auto& j : agent.list_jobs()) {
        if (j.status == "running") {
            return true;
        }
    }
    return false;
}
} // namespace

void AgentBridge::attachQuickAskBgCallbacks(const std::shared_ptr<ciel::Agent>& qa_agent) {
    if (!qa_agent) {
        return;
    }
    QPointer<AgentBridge> guard(this);
    std::weak_ptr<ciel::Agent> weak_qa = qa_agent;

    auto deliver_event_to_thread = [guard, weak_qa](const std::string& ev, const QString& notice) {
        if (!guard) return;
        auto qa = weak_qa.lock();
        if (!qa) return;

        const std::string tid = qa->current_thread_id();
        const bool is_active_main_thread =
            guard->agent_ && !tid.empty() && guard->agent_->current_thread_id() == tid;

        if (is_active_main_thread) {
            guard->dispatchSystemEvent(ev, /*explicit_wake=*/true);
        } else {
            qa->set_temporary_mode(false);
            qa->inject_system_notice(ev);
        }

        auto jobs = guard->snapshotJobs();
        QMetaObject::invokeMethod(guard, [guard, jobs = std::move(jobs), notice, is_active_main_thread]() {
            if (!guard) return;
            guard->pruneFinishedDetachedQaAgents();
            emit guard->jobsUpdated(jobs);
            emit guard->noticeMessage(notice);
            if (!is_active_main_thread) {
                guard->refreshThreads();
            }
        }, Qt::QueuedConnection);
    };

    qa_agent->set_bg_callbacks(
        [deliver_event_to_thread](const ciel::BgJobSnapshot& job) {
            const std::string ev = ciel::format_bg_job_completion_event(job);
            QString notice = QStringLiteral("Background job #%1 (%2) %3 in %4s.")
                .arg(job.id)
                .arg(QString::fromStdString(job.task_description.empty() ? "python" : job.task_description))
                .arg(QString::fromStdString(job.status))
                .arg(static_cast<int>(job.elapsed_seconds));
            if (!job.termination_reason.empty()) {
                notice += QStringLiteral(" (%1)").arg(QString::fromStdString(job.termination_reason));
            }
            deliver_event_to_thread(ev, notice);
        },
        [guard]() {
            if (!guard) return;
            auto jobs = guard->snapshotJobs();
            QMetaObject::invokeMethod(guard, [guard, jobs = std::move(jobs)]() {
                if (!guard) return;
                emit guard->jobsUpdated(jobs);
            }, Qt::QueuedConnection);
        },
        [deliver_event_to_thread](const ciel::BgJobSnapshot& job, const std::string& message) {
            const std::string ev = "Background job #" + std::to_string(job.id) + " notice: " + message;
            const QString notice = QString::fromStdString(
                "Background job #" + std::to_string(job.id) + ": " + message);
            deliver_event_to_thread(ev, notice);
        }
    );
}

void AgentBridge::pruneFinishedDetachedQaAgents() {
    std::vector<std::shared_ptr<ciel::Agent>> finished;
    {
        std::lock_guard<std::mutex> lock(quick_ask_mutex_);
        auto it = detached_qa_agents_.begin();
        while (it != detached_qa_agents_.end()) {
            if (!(*it) || !agentHasRunningJobs(*(*it))) {
                finished.push_back(std::move(*it));
                it = detached_qa_agents_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Destroy outside lock so PythonShell shutdown cannot deadlock against quick_ask_mutex_.
    finished.clear();
}

void AgentBridge::resetQuickAskSession() {
    std::shared_ptr<ciel::Agent> to_detach;
    {
        std::lock_guard<std::mutex> lock(quick_ask_mutex_);
        if (active_quick_ask_cancel_) {
            active_quick_ask_cancel_->store(true);
        }
        if (active_quick_ask_agent_) {
            active_quick_ask_agent_->request_cancel();
            active_quick_ask_agent_.reset();
        }
        if (quick_ask_session_agent_) {
            if (agentHasRunningJobs(*quick_ask_session_agent_)) {
                to_detach = std::move(quick_ask_session_agent_);
                detached_qa_agents_.push_back(to_detach);
            } else {
                quick_ask_session_agent_.reset();
            }
        }
        quick_ask_turn_state_.reset();
        quick_ask_session_initialized_ = false;
        active_quick_ask_request_id_ = 0;
        quick_ask_active_.store(false);
    }
    if (to_detach) {
        to_detach->set_temporary_mode(false);
        to_detach->persist_thread();
    }
}

void AgentBridge::updateSttAvailability(const std::vector<ciel::ProviderModelInfo>& infos) {
    std::string preferred;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        preferred = config_.model;
    }
    const std::string model_id = ciel::select_stt_model_id(infos, preferred);
    const bool supported = !model_id.empty();
    const QString q_model_id = QString::fromStdString(model_id);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(stt_mutex_);
        if (stt_supported_ != supported || stt_model_id_ != q_model_id) {
            stt_supported_ = supported;
            stt_model_id_ = q_model_id;
            changed = true;
        }
    }
    if (changed) {
        QPointer<AgentBridge> guard(this);
        QMetaObject::invokeMethod(this, [guard, supported, q_model_id]() {
            if (!guard) return;
            emit guard->sttAvailabilityChanged(supported, q_model_id);
        }, Qt::QueuedConnection);
    }
}

bool AgentBridge::sttSupported() const {
    std::lock_guard<std::mutex> lock(stt_mutex_);
    return stt_supported_;
}

QString AgentBridge::sttModelId() const {
    std::lock_guard<std::mutex> lock(stt_mutex_);
    return stt_model_id_;
}

void AgentBridge::requestSttTranscription(quint64 request_id, const QByteArray& wav_data) {
    if (wav_data.isEmpty()) {
        emit sttTranscriptionFailed(request_id, QStringLiteral("No audio recorded."));
        return;
    }

    std::string url;
    std::string prov_name;
    std::string api_key;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        url = Agent::resolve_endpoint_url(config_);
        prov_name = config_.provider;
        api_key = Agent::resolve_endpoint_api_key(config_);
    }

    bool supported = false;
    std::string model_id;
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(stt_mutex_);
        supported = stt_supported_;
        model_id = stt_model_id_.toStdString();
        if (active_stt_cancel_) {
            active_stt_cancel_->store(true);
        }
        active_stt_request_id_ = request_id;
        active_stt_cancel_ = cancel_flag;
    }

    if (!supported || model_id.empty()) {
        emit sttTranscriptionFailed(request_id, QStringLiteral("STT is not supported by the current server."));
        return;
    }

    std::string audio_bytes(wav_data.constData(), static_cast<size_t>(wav_data.size()));
    QPointer<AgentBridge> guard(this);
    std::thread([guard,
                 request_id,
                 audio_bytes = std::move(audio_bytes),
                 url = std::move(url),
                 prov_name = std::move(prov_name),
                 api_key = std::move(api_key),
                 model_id = std::move(model_id),
                 cancel_flag = std::move(cancel_flag)]() {
        auto prov = Provider::create(url, prov_name);
        HttpClient local_http;
        if (!api_key.empty()) {
            local_http.set_bearer_token(api_key);
        }
        SttRequest req;
        req.model = model_id;
        req.audio_bytes = audio_bytes;
        req.filename = "dictation.wav";
        req.mime_type = "audio/wav";
        SttResult res = prov->transcribe_audio(
            local_http,
            req,
            120000,
            [cancel_flag]() { return cancel_flag->load(); });
        if (cancel_flag->load() || !guard) {
            return;
        }
        QString text = QString::fromStdString(res.text).trimmed();
        QString err = QString::fromStdString(res.error);
        QMetaObject::invokeMethod(guard, [guard, request_id, ok = res.ok, text = std::move(text), err = std::move(err)]() {
            if (!guard) return;
            if (ok) {
                emit guard->sttTranscriptionReady(request_id, text);
            } else {
                emit guard->sttTranscriptionFailed(request_id, err);
            }
        }, Qt::QueuedConnection);
    }).detach();
}

void AgentBridge::cancelSttTranscription(quint64 request_id) {
    std::lock_guard<std::mutex> lock(stt_mutex_);
    if (active_stt_cancel_ && (request_id == 0 || active_stt_request_id_ == request_id)) {
        active_stt_cancel_->store(true);
    }
}

void AgentBridge::refreshModels() {
    if (busy_.load()) {
        // Worker thread is busy with generation/compaction/dreaming; query /v1/models
        // out-of-band with an isolated HttpClient so the composer selector refreshes immediately.
        std::string url;
        std::string prov_name;
        std::string api_key;
        {
            std::lock_guard<std::mutex> lock(config_mutex_);
            url = Agent::resolve_endpoint_url(config_);
            prov_name = config_.provider;
            api_key = Agent::resolve_endpoint_api_key(config_);
        }
        QPointer<AgentBridge> guard(this);
        std::thread([guard, url = std::move(url), prov_name = std::move(prov_name), api_key = std::move(api_key)]() {
            auto prov = Provider::create(url, prov_name);
            HttpClient local_http;
            prov->configure_auth(local_http, api_key);
            std::string err;
            const auto infos = prov->list_models(local_http, 3000, &err);
            const bool can_manage = prov->capabilities().supports_model_management;
            QVector<ModelItem> models = toModelItems(infos, can_manage);
            QString qerr = QString::fromStdString(err);
            if (!guard) return;
            guard->updateTtsAvailability(infos);
            guard->updateSttAvailability(infos);
            QMetaObject::invokeMethod(guard, [guard, models = std::move(models), qerr]() {
                if (!guard) return;
                emit guard->modelsRefreshed(models, qerr);
            }, Qt::QueuedConnection);
        }).detach();
        return;
    }
    enqueueTask([this]() {
        QString qerr;
        std::vector<ProviderModelInfo> infos;
        QVector<ModelItem> models = fetchModelItems(agent_.get(), config().provider, &qerr, &infos);
        updateTtsAvailability(infos);
        updateSttAvailability(infos);
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        QMetaObject::invokeMethod(this, [this, models = std::move(models), qerr, active, mods]() {
            emit modelsRefreshed(models, qerr);
            emit activeModalitiesChanged(mods, active);
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::loadModel(const QString& model) {
    active_transitions_[model] = true;
    const std::string m = model.toStdString();
    enqueueTask([this, model, m]() {
        std::string err;
        const bool ok = agent_->load_model(m, &err);
        QString list_err;
        QVector<ModelItem> models = fetchModelItems(agent_.get(), config().provider, &list_err);
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        bool needs_poll = false;
        if (ok) {
            for (const auto& item : models) {
                if ((item.id == model || item.displayName == model) && !item.isLoaded) {
                    needs_poll = true;
                    break;
                }
            }
        }
        const QString qerr = QString::fromStdString(err);
        QMetaObject::invokeMethod(this, [this, model, ok, qerr, models = std::move(models), list_err, needs_poll, active, mods]() {
            if (!active_transitions_.contains(model)) {
                return; // Already resolved via router SSE.
            }
            emit modelsRefreshed(models, list_err);
            emit activeModalitiesChanged(mods, active);
            if (needs_poll) {
                QTimer::singleShot(1000, this, [this, model]() {
                    pollModelTransition(model, true, 300);
                });
            } else {
                active_transitions_.remove(model);
                emit modelActionFinished(model, true, ok, qerr);
                if (!ok && !qerr.isEmpty()) {
                    emit errorMessage(qerr);
                }
            }
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::unloadModel(const QString& model) {
    active_transitions_[model] = false;
    const std::string m = model.toStdString();
    enqueueTask([this, model, m]() {
        std::string err;
        const bool ok = agent_->unload_model(m, &err);
        QString list_err;
        QVector<ModelItem> models = fetchModelItems(agent_.get(), config().provider, &list_err);
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        bool needs_poll = false;
        if (ok) {
            for (const auto& item : models) {
                if ((item.id == model || item.displayName == model) && item.isLoaded) {
                    needs_poll = true;
                    break;
                }
            }
        }
        const QString qerr = QString::fromStdString(err);
        QMetaObject::invokeMethod(this, [this, model, ok, qerr, models = std::move(models), list_err, needs_poll, active, mods]() {
            if (!active_transitions_.contains(model)) {
                return; // Already resolved via router SSE.
            }
            emit modelsRefreshed(models, list_err);
            emit activeModalitiesChanged(mods, active);
            if (needs_poll) {
                QTimer::singleShot(500, this, [this, model]() {
                    pollModelTransition(model, false, 60);
                });
            } else {
                active_transitions_.remove(model);
                emit modelActionFinished(model, false, ok, qerr);
                if (!ok && !qerr.isEmpty()) {
                    emit errorMessage(qerr);
                }
            }
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::onRouterModelStatusEvent(const QString& modelId, const QString& status, double /*loadProgress*/) {
    if (modelId.isEmpty() || status.isEmpty()) {
        return;
    }
    const QString incoming_base = QFileInfo(modelId).fileName();
    QString matched_key;
    bool expect_loaded = false;
    for (auto it = active_transitions_.cbegin(); it != active_transitions_.cend(); ++it) {
        const QString& k = it.key();
        if (k == modelId || (!incoming_base.isEmpty() && QFileInfo(k).fileName() == incoming_base)) {
            matched_key = k;
            expect_loaded = it.value();
            break;
        }
    }
    if (matched_key.isEmpty()) {
        return;
    }
    // A load/unload transition counts as activity so the queued-event drain idle
    // window restarts; a fresh model load must not instantly flush the backlog.
    last_activity_tp_ = std::chrono::steady_clock::now();

    if (expect_loaded && status == QStringLiteral("loaded")) {
        active_transitions_.remove(matched_key);
        emit modelActionFinished(matched_key, true, true, QString());
        refreshModels();
    } else if (expect_loaded && (status == QStringLiteral("failed") || status == QStringLiteral("unloaded"))) {
        active_transitions_.remove(matched_key);
        const QString err = QStringLiteral("Model '%1' failed to load.").arg(matched_key);
        emit modelActionFinished(matched_key, true, false, err);
        emit errorMessage(err);
        refreshModels();
    } else if (!expect_loaded && (status == QStringLiteral("unloaded") || status == QStringLiteral("failed"))) {
        active_transitions_.remove(matched_key);
        emit modelActionFinished(matched_key, false, true, QString());
        refreshModels();
    }
}

void AgentBridge::pollModelTransition(const QString& model, bool expect_loaded, int attempts_left) {
    if (!active_transitions_.contains(model)) {
        return;
    }
    enqueueTask([this, model, expect_loaded, attempts_left]() {
        QString list_err;
        QVector<ModelItem> models = fetchModelItems(agent_.get(), config().provider, &list_err);
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        bool done = true;
        bool succeeded = true;
        QString fail_reason;
        for (const auto& item : models) {
            if (item.id == model || item.displayName == model) {
                if (expect_loaded) {
                    const bool failed_status = (item.status == QStringLiteral("failed") ||
                                                item.status == QStringLiteral("unloaded"));
                    done = item.isLoaded || failed_status;
                    succeeded = item.isLoaded;
                    if (!succeeded && done) {
                        fail_reason = QStringLiteral("Model '%1' failed to load (%2).")
                            .arg(model, item.status.isEmpty() ? QStringLiteral("failed") : item.status);
                    }
                } else {
                    done = !item.isLoaded;
                    succeeded = !item.isLoaded;
                }
                break;
            }
        }
        QMetaObject::invokeMethod(this, [this, model, expect_loaded, attempts_left, done, succeeded, fail_reason, models = std::move(models), list_err, active, mods]() {
            if (!active_transitions_.contains(model)) {
                return;
            }
            if (done || attempts_left <= 1) {
                active_transitions_.remove(model);
                const bool final_ok = done && succeeded;
                QString final_err = fail_reason;
                if (!final_ok && final_err.isEmpty()) {
                    final_err = expect_loaded
                        ? QStringLiteral("Timed out waiting for model '%1' to load.").arg(model)
                        : QStringLiteral("Timed out waiting for model '%1' to unload.").arg(model);
                }
                emit modelsRefreshed(models, list_err);
                emit activeModalitiesChanged(mods, active);
                emit modelActionFinished(model, expect_loaded, final_ok, final_err);
                if (!final_ok && !final_err.isEmpty()) {
                    emit errorMessage(final_err);
                }
            } else {
                emit modelsRefreshed(models, list_err);
                const int delay_ms = expect_loaded ? 1000 : 500;
                QTimer::singleShot(delay_ms, this, [this, model, expect_loaded, attempts_left]() {
                    pollModelTransition(model, expect_loaded, attempts_left - 1);
                });
            }
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::setModel(const QString& model) {
    const std::string m = model.toStdString();
    enqueueTask([this, m]() {
        agent_->set_model(m);
        {
            std::lock_guard<std::mutex> lock(config_mutex_);
            config_.model = m;
            ++config_generation_;
            if (ciel::save_settings(config_)) {
                last_settings_mtime_ = ciel::settings_mtime(config_);
            }
        }
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        QMetaObject::invokeMethod(this, [this, active, mods]() {
            emit modelChanged(active);
            emit activeModalitiesChanged(mods, active);
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::setReasoningEffort(const QString& effort) {
    const std::string raw = effort.toLower().toStdString();
    const std::string mapped = (raw == "off") ? "none" : raw;
    enqueueTask([this, mapped]() {
        if (agent_->set_reasoning_effort(mapped)) {
            const std::string canonical = agent_->reasoning_effort();
            {
                std::lock_guard<std::mutex> lock(config_mutex_);
                config_.reasoning_effort = canonical;
                ++config_generation_;
                if (ciel::save_settings(config_)) {
                    last_settings_mtime_ = ciel::settings_mtime(config_);
                }
            }
            const QString eff = QString::fromStdString(canonical);
            QMetaObject::invokeMethod(this, [this, eff]() {
                emit effortChanged(eff);
            }, Qt::QueuedConnection);
        }
    });
}

void AgentBridge::applyConfig(const ciel::Config& cfg) {
    ciel::Config saved_cfg = cfg;
    std::string norm_effort;
    if (ciel::Agent::normalize_reasoning_effort(saved_cfg.reasoning_effort, norm_effort)) {
        saved_cfg.reasoning_effort = norm_effort;
    }
    bool saved = false;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        saved = ciel::save_settings(saved_cfg);
        if (saved) {
            config_ = saved_cfg;
            ++config_generation_;
            last_settings_mtime_ = ciel::settings_mtime(config_);
        }
    }
    if (!saved) {
        emit errorMessage(QStringLiteral("Failed to save settings; changes were not persisted."));
        return;
    }
    emit configApplied(saved_cfg);
    enqueueTask([this, saved_cfg]() {
        agent_->apply_runtime_config(saved_cfg);
        if (!saved_cfg.model.empty()) {
            agent_->set_model(saved_cfg.model);
        }
        agent_->set_reasoning_effort(saved_cfg.reasoning_effort);
        agent_->update_slot_save_config(
            saved_cfg.slot_save_enabled,
            saved_cfg.slot_save_path,
            saved_cfg.slot_save_min_tokens);
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        const QString eff = QString::fromStdString(agent_->reasoning_effort());
        QMetaObject::invokeMethod(this, [this, active, mods, eff]() {
            emit modelChanged(active);
            emit activeModalitiesChanged(mods, active);
            emit effortChanged(eff);
            emit noticeMessage(QStringLiteral("Settings saved."));
        }, Qt::QueuedConnection);
        refreshModels();
    });
}

void AgentBridge::setQuickAskPinned(bool pinned) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    if (config_.quick_ask_pinned == pinned) {
        return;
    }
    config_.quick_ask_pinned = pinned;
    ++config_generation_;
    if (ciel::save_settings(config_)) {
        last_settings_mtime_ = ciel::settings_mtime(config_);
    }
}

void AgentBridge::reloadUserProfile() {
    enqueueTask([this]() {
        if (agent_) {
            agent_->refresh_user_profile();
        }
    });
}

void AgentBridge::syncSettingsIfChanged() {
    if (!agent_) return;
    ciel::Config cfg_snapshot;
    std::optional<std::filesystem::file_time_type> prev_mtime;
    uint64_t snap_gen = 0;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        cfg_snapshot = config_;
        prev_mtime = last_settings_mtime_;
        snap_gen = config_generation_;
    }

    auto cur_mtime = ciel::settings_mtime(cfg_snapshot);
    if (!cur_mtime.has_value() || (prev_mtime.has_value() && *cur_mtime == *prev_mtime)) {
        return;
    }

    ciel::Config disk_cfg = cfg_snapshot;
    if (!ciel::load_settings(disk_cfg)) {
        return;
    }

    std::string norm_effort;
    if (!ciel::Agent::normalize_reasoning_effort(disk_cfg.reasoning_effort, norm_effort)) {
        norm_effort = agent_->reasoning_effort();
    }
    disk_cfg.reasoning_effort = norm_effort;

    const bool effort_changed = (norm_effort != agent_->reasoning_effort());
    const bool model_changed = (disk_cfg.model != cfg_snapshot.model && !disk_cfg.model.empty());
    const bool provider_changed = (disk_cfg.provider != cfg_snapshot.provider && !disk_cfg.provider.empty());
    const bool watch_daemon_changed = (disk_cfg.run_watch_daemon != cfg_snapshot.run_watch_daemon);

    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        if (config_generation_ != snap_gen || last_settings_mtime_ != prev_mtime) {
            return;
        }
        config_.provider = disk_cfg.provider;
        config_.model = disk_cfg.model;
        config_.reasoning_effort = disk_cfg.reasoning_effort;
        config_.auto_dream_enabled = disk_cfg.auto_dream_enabled;
        config_.dream_times = disk_cfg.dream_times;
        config_.hide_sidebar_by_default = disk_cfg.hide_sidebar_by_default;
        config_.run_watch_daemon = disk_cfg.run_watch_daemon;
        config_.bg_job_stall_min = disk_cfg.bg_job_stall_min;
        config_.bg_job_max_runtime_sec = disk_cfg.bg_job_max_runtime_sec;
        config_.bg_job_auto_kill = disk_cfg.bg_job_auto_kill;
        config_.slot_save_enabled = disk_cfg.slot_save_enabled;
        config_.slot_save_path = disk_cfg.slot_save_path;
        config_.slot_save_min_tokens = disk_cfg.slot_save_min_tokens;
        ++config_generation_;
        last_settings_mtime_ = cur_mtime;
    }

    if (agent_) {
        agent_->update_slot_save_config(
            disk_cfg.slot_save_enabled,
            disk_cfg.slot_save_path,
            disk_cfg.slot_save_min_tokens);
    }

    if (watch_daemon_changed) {
        const bool enabled = disk_cfg.run_watch_daemon;
        QMetaObject::invokeMethod(this, [this, enabled]() {
            emit watchDaemonSettingChanged(enabled);
        }, Qt::QueuedConnection);
    }

    if (provider_changed) {
        agent_->set_provider(disk_cfg.provider);
    }
    if (model_changed) {
        agent_->set_model(disk_cfg.model);
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        QMetaObject::invokeMethod(this, [this, active, mods]() {
            emit modelChanged(active);
            emit activeModalitiesChanged(mods, active);
        }, Qt::QueuedConnection);
    } else if (provider_changed) {
        const QString active = QString::fromStdString(agent_->active_model());
        const auto mods = agent_->active_model_modalities();
        QMetaObject::invokeMethod(this, [this, active, mods]() {
            emit activeModalitiesChanged(mods, active);
        }, Qt::QueuedConnection);
    }
    if (effort_changed && agent_->set_reasoning_effort(norm_effort)) {
        const QString eff = QString::fromStdString(agent_->reasoning_effort());
        QMetaObject::invokeMethod(this, [this, eff]() {
            emit effortChanged(eff);
        }, Qt::QueuedConnection);
    }
}

void AgentBridge::killJob(int job_id) {
    enqueueTask([this, job_id]() {
        agent_->kill_job(job_id);
        auto jobs = snapshotJobs();
        QMetaObject::invokeMethod(this, [this, jobs = std::move(jobs)]() {
            emit jobsUpdated(jobs);
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::refreshJobs() {
    auto jobs = snapshotJobs();
    emit jobsUpdated(jobs);
}

void AgentBridge::stopHelper(int helper_id) {
    enqueueTask([this, helper_id]() {
        agent_->stop_helper(helper_id);
        auto helpers = snapshotHelpers();
        QMetaObject::invokeMethod(this, [this, helpers = std::move(helpers)]() {
            emit helpersUpdated(helpers);
        }, Qt::QueuedConnection);
    });
}

void AgentBridge::refreshHelpers() {
    auto helpers = snapshotHelpers();
    emit helpersUpdated(helpers);
}

void AgentBridge::triggerDream() {
    if (busy_.load()) return;
    touchActivity();
    enqueueTask([this]() {
        if (!agent_ || busy_.load()) return;
        busy_.store(true);
        ciel::DreamResult res;
        const std::string msg = agent_->trigger_dream(true, &res);
        busy_.store(false);
        QString qmsg = QString::fromStdString(msg.empty() ? res.message : msg);
        QMetaObject::invokeMethod(this, [this, qmsg]() {
            emit noticeMessage(qmsg);
        }, Qt::QueuedConnection);
        scheduleSystemEventPumpIfPending();
    });
}

void AgentBridge::triggerCompact() {
    if (busy_.load()) return;
    touchActivity();
    enqueueTask([this]() {
        if (!agent_ || busy_.load()) return;
        if (!agent_->is_selected_model_loaded()) {
            QMetaObject::invokeMethod(this, [this]() {
                emit noticeMessage(QStringLiteral("Cannot compact: selected model is not loaded."));
            }, Qt::QueuedConnection);
            return;
        }
        busy_.store(true);
        agent_->compact_if_needed(true, "manual compact");
        busy_.store(false);
        scheduleSystemEventPumpIfPending();
    });
}

bool AgentBridge::waitForIdleSlotSave(int timeout_ms) {
    return agent_ ? agent_->wait_for_idle_slot_save(timeout_ms) : true;
}

QVector<JobSummary> AgentBridge::snapshotJobs() const {
    QVector<JobSummary> out;
    auto append_jobs = [&out](const ciel::Agent& ag) {
        for (const auto& j : ag.list_jobs()) {
            QString tail;
            if (!j.lines.empty()) {
                const size_t start = j.lines.size() > 8 ? (j.lines.size() - 8) : 0;
                QStringList tail_lines;
                tail_lines.reserve(static_cast<qsizetype>(j.lines.size() - start));
                for (size_t i = start; i < j.lines.size(); ++i) {
                    tail_lines.push_back(QString::fromStdString(j.lines[i]));
                }
                tail = tail_lines.join(QLatin1Char('\n'));
            }
            out.push_back({
                j.id,
                QString::fromStdString(j.task_description),
                QString::fromStdString(j.command),
                QString::fromStdString(j.status),
                j.ok,
                j.elapsed_seconds,
                static_cast<qulonglong>(j.total_lines),
                QString::fromStdString(j.log_path),
                tail
            });
        }
    };
    if (agent_) {
        append_jobs(*agent_);
    }
    std::vector<std::shared_ptr<ciel::Agent>> extra_agents;
    {
        auto* self = const_cast<AgentBridge*>(this);
        std::lock_guard<std::mutex> lock(self->quick_ask_mutex_);
        if (quick_ask_session_agent_) {
            extra_agents.push_back(quick_ask_session_agent_);
        }
        for (const auto& ag : detached_qa_agents_) {
            if (ag) {
                extra_agents.push_back(ag);
            }
        }
    }
    for (const auto& ag : extra_agents) {
        append_jobs(*ag);
    }
    return out;
}

QVector<HelperSummary> AgentBridge::snapshotHelpers() const {
    QVector<HelperSummary> out;
    if (!agent_) return out;
    for (const auto& h : agent_->list_helpers()) {
        out.push_back({
            h.id,
            QString::fromStdString(h.agent_name),
            QString::fromStdString(h.task),
            QString::fromStdString(h.status),
            QString::fromStdString(h.last_thought),
            QString::fromStdString(h.last_tool),
            QString::fromStdString(h.last_message),
            QString::fromStdString(h.error),
            QString::fromStdString(h.log_path),
            h.elapsed_seconds,
            static_cast<qulonglong>(h.total_events),
            h.ok,
            h.pending_steer
        });
    }
    return out;
}

QString AgentBridge::formatNotificationBody(const QString& prose) {
    constexpr qsizetype kMaxNotificationBodyChars = 400;
    QString formatted = prose.simplified();
    if (formatted.size() > kMaxNotificationBodyChars) {
        formatted = formatted.left(kMaxNotificationBodyChars - 1).trimmed() + QStringLiteral("…");
    }
    return formatted;
}

QString AgentBridge::formatTimestampMmDdHhMm(const std::string& iso_ts) {
    if (iso_ts.empty()) {
        return QDateTime::currentDateTime().toString(QStringLiteral("MM/dd:HH:mm"));
    }
    QDateTime dt = QDateTime::fromString(QString::fromStdString(iso_ts), Qt::ISODate);
    if (!dt.isValid()) {
        return QDateTime::currentDateTime().toString(QStringLiteral("MM/dd:HH:mm"));
    }
    return dt.toLocalTime().toString(QStringLiteral("MM/dd:HH:mm"));
}

QString AgentBridge::extractMessageText(const nlohmann::json& msg) {
    if (!msg.contains("content")) return {};
    const auto& c = msg["content"];
    if (c.is_string()) {
        return QString::fromStdString(c.get<std::string>());
    }
    if (c.is_array()) {
        QString combined;
        for (const auto& part : c) {
            if (part.is_object() && part.value("type", "") == "text") {
                if (!combined.isEmpty()) combined += QLatin1Char('\n');
                combined += QString::fromStdString(part.value("text", ""));
            }
        }
        return combined;
    }
    return {};
}

QStringList AgentBridge::extractMessageImages(const nlohmann::json& msg) {
    QStringList out;
    if (!msg.contains("content") || !msg["content"].is_array()) return out;
    for (const auto& part : msg["content"]) {
        if (!part.is_object()) continue;
        const std::string ptype = part.value("type", "");
        if (ptype == "image_url" && part.contains("image_url") && part["image_url"].is_object()) {
            const std::string url = part["image_url"].value("url", "");
            if (!url.empty()) {
                out.push_back(QString::fromStdString(url));
            }
        } else if (ptype == "input_audio") {
            out.push_back(QStringLiteral("placeholder:audio"));
        } else if (ptype == "input_video" || ptype == "video_url") {
            out.push_back(QStringLiteral("placeholder:video"));
        }
    }
    return out;
}

QVector<ThreadSummary> AgentBridge::loadThreadSummaries() {
    std::string mem_dir;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        mem_dir = config_.memory_dir.empty() ? ciel::default_memory_dir() : config_.memory_dir;
    }
    const std::filesystem::path threads_dir = std::filesystem::path(mem_dir) / "threads";
    std::error_code ec;
    if (!std::filesystem::is_directory(threads_dir, ec)) {
        return {};
    }

    struct Row {
        std::string updated_at;
        std::string filename;
        ThreadSummary summary;
    };
    std::vector<Row> rows;
    std::unordered_set<std::string> seen;

    {
        std::lock_guard<std::mutex> lock(thread_cache_mutex_);
        for (const auto& entry : std::filesystem::directory_iterator(threads_dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
            const std::string filename = entry.path().filename().string();
            std::int64_t mtime_ns = 0;
            std::int64_t size = 0;
            {
                std::error_code sec;
                const auto mtime = std::filesystem::last_write_time(entry, sec);
                if (!sec) {
                    mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    mtime.time_since_epoch()).count();
                }
                size = static_cast<std::int64_t>(entry.file_size(sec));
            }
            seen.insert(filename);

            const auto cached_it = thread_summary_cache_.find(filename);
            if (cached_it != thread_summary_cache_.end() &&
                cached_it->second.mtime_ns == mtime_ns && cached_it->second.size == size) {
                rows.push_back({cached_it->second.updated_at, filename, cached_it->second.summary});
                continue;
            }

            std::string stem = entry.path().stem().string();
            std::string id = stem.rfind("thread_", 0) == 0 ? stem.substr(7) : stem;
            std::string created_at;
            std::string updated_at;
            QString first_msg;
            std::ifstream in(entry.path());
            std::ostringstream buf;
            buf << in.rdbuf();
            try {
                const auto doc = nlohmann::json::parse(buf.str());
                if (doc.is_object()) {
                    if (doc.contains("id") && doc["id"].is_string()) {
                        id = doc["id"].get<std::string>();
                    }
                    created_at = doc.value("created_at", "");
                    updated_at = doc.value("updated_at", "");
                    if (doc.contains("title") && doc["title"].is_string()) {
                        first_msg = QString::fromStdString(doc["title"].get<std::string>()).simplified();
                    }
                    if (first_msg.isEmpty() && doc.contains("messages") && doc["messages"].is_array()) {
                        for (const auto& m : doc["messages"]) {
                            if (m.value("role", "") == "user") {
                                const QString txt = extractMessageText(m).simplified();
                                if (txt.startsWith(QStringLiteral("[System Event"))) {
                                    continue;
                                }
                                if (!txt.isEmpty()) {
                                    first_msg = txt;
                                    break;
                                }
                                if (!extractMessageImages(m).isEmpty()) {
                                    first_msg = QStringLiteral("[image]");
                                    break;
                                }
                            }
                        }
                    }
                }
            } catch (...) {
            }
            if (first_msg.isEmpty()) {
                first_msg = QString::fromStdString(id);
            }

            ThreadSummary item;
            item.id = QString::fromStdString(id);
            item.timestampLabel = formatTimestampMmDdHhMm(created_at.empty() ? updated_at : created_at);
            item.firstMessage = first_msg;
            item.displayLabel = QStringLiteral("%1: %2").arg(item.timestampLabel, first_msg);

            CachedThreadEntry cached;
            cached.mtime_ns = mtime_ns;
            cached.size = size;
            cached.updated_at = updated_at;
            cached.summary = item;
            thread_summary_cache_[filename] = std::move(cached);
            rows.push_back({updated_at, filename, std::move(item)});
        }
        for (auto it = thread_summary_cache_.begin(); it != thread_summary_cache_.end();) {
            if (seen.count(it->first) == 0) {
                it = thread_summary_cache_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
        return a.filename > b.filename;
    });
    QVector<ThreadSummary> out;
    out.reserve(static_cast<qsizetype>(rows.size()));
    for (auto& row : rows) {
        out.push_back(std::move(row.summary));
    }
    return out;
}

bool AgentBridge::noteThreadsIfChanged(const QVector<ThreadSummary>& threads) {
    if (threads.size() == last_emitted_threads_.size()) {
        bool equal = true;
        for (int i = 0; i < threads.size(); ++i) {
            const auto& a = threads.at(i);
            const auto& b = last_emitted_threads_.at(i);
            if (a.id != b.id || a.timestampLabel != b.timestampLabel ||
                a.firstMessage != b.firstMessage || a.displayLabel != b.displayLabel) {
                equal = false;
                break;
            }
        }
        if (equal) return false;
    }
    last_emitted_threads_ = threads;
    return true;
}

void AgentBridge::mergeSessionDiffs(const QVector<ToolDiffItem>& diffs) {
    for (const auto& d : diffs) {
        if (d.path.isEmpty()) continue;
        const QString clean_path = QDir::cleanPath(d.path);
        if (clean_path == QLatin1String("/tmp") || clean_path.startsWith(QLatin1String("/tmp/"))) {
            continue;
        }
        bool found = false;
        for (auto& existing : session_diffs_) {
            if (existing.path == d.path) {
                existing.addedLines += d.addedLines;
                existing.removedLines += d.removedLines;
                existing.isBinary = d.isBinary;
                existing.isOutsideWorkspace = existing.isOutsideWorkspace || d.isOutsideWorkspace;
                if (d.isDeleted) {
                    existing.isDeleted = true;
                    existing.isNew = false;
                } else if (existing.isDeleted && !d.isDeleted) {
                    existing.isDeleted = false;
                }
                if (!d.diff.isEmpty()
                    && existing.diff.size() < static_cast<qsizetype>(kMaxSessionDiffChars)) {
                    if (existing.diff.isEmpty()) {
                        existing.diff = d.diff;
                    } else if (existing.diff != d.diff) {
                        if (!existing.diff.endsWith(QLatin1Char('\n'))) {
                            existing.diff += QLatin1Char('\n');
                        }
                        existing.diff += d.diff;
                    }
                    // Keep accumulated per-file diff text bounded; counts above
                    // stay exact and a notice marks any omitted tail.
                    if (static_cast<size_t>(existing.diff.size()) > kMaxSessionDiffChars) {
                        const QString notice = QStringLiteral("\n[... diff truncated: too many changes for this file ...]\n");
                        existing.diff = existing.diff.left(static_cast<qsizetype>(kMaxSessionDiffChars)) + notice;
                    }
                }
                found = true;
                break;
            }
        }
        if (!found) {
            session_diffs_.push_back(d);
        }
    }
}

CliSessionSnapshot AgentBridge::cliSessionSnapshot() const {
    std::lock_guard<std::mutex> lock(cli_session_mutex_);
    return last_cli_snapshot_;
}

bool AgentBridge::isThreadOwnedByCli(const QString& thread_id) const {
    if (thread_id.isEmpty()) return false;
    std::lock_guard<std::mutex> lock(cli_session_mutex_);
    return last_cli_snapshot_.ownedThreadIds.contains(thread_id);
}

void AgentBridge::setupCliSessionWatchers(const QString& active_sessions_file, const QString& threads_dir) {
    watched_active_sessions_file_ = active_sessions_file;
    watched_threads_dir_ = threads_dir;

    if (!cli_watcher_) {
        cli_watcher_ = new QFileSystemWatcher(this);
        connect(cli_watcher_, &QFileSystemWatcher::fileChanged, this, [this](const QString&) {
            if (!watched_active_sessions_file_.isEmpty() &&
                QFile::exists(watched_active_sessions_file_) &&
                !cli_watcher_->files().contains(watched_active_sessions_file_)) {
                cli_watcher_->addPath(watched_active_sessions_file_);
            }
            pollCliSessionsAndThreads(true);
        });
        connect(cli_watcher_, &QFileSystemWatcher::directoryChanged, this, [this](const QString& path) {
            if (!watched_active_sessions_file_.isEmpty() &&
                QFile::exists(watched_active_sessions_file_) &&
                !cli_watcher_->files().contains(watched_active_sessions_file_)) {
                cli_watcher_->addPath(watched_active_sessions_file_);
            }
            const bool is_threads_dir = (!watched_threads_dir_.isEmpty() && path == watched_threads_dir_);
            pollCliSessionsAndThreads(is_threads_dir);
        });
    }

    auto add_if_exists = [this](const QString& p) {
        if (p.isEmpty() || !QFile::exists(p)) return;
        if (QFileInfo(p).isDir()) {
            if (!cli_watcher_->directories().contains(p)) cli_watcher_->addPath(p);
        } else {
            if (!cli_watcher_->files().contains(p)) cli_watcher_->addPath(p);
        }
    };

    if (!watched_active_sessions_file_.isEmpty()) {
        add_if_exists(watched_active_sessions_file_);
        const QString parent = QFileInfo(watched_active_sessions_file_).absolutePath();
        add_if_exists(parent);
    }
    if (!watched_threads_dir_.isEmpty()) {
        add_if_exists(watched_threads_dir_);
    }

    if (!cli_poll_timer_) {
        cli_poll_timer_ = new QTimer(this);
        cli_poll_timer_->setInterval(2500);
        connect(cli_poll_timer_, &QTimer::timeout, this, [this]() {
            pollCliSessionsAndThreads(true);
        });
        cli_poll_timer_->start();
    }
}

void AgentBridge::pollCliSessionsAndThreads(bool reload_active_cli_thread) {
    if (!agent_) return;

    const auto sessions = agent_->list_active_sessions(true);
    CliSessionSnapshot snap;
    for (const auto& s : sessions) {
        if (s.client != "cli") continue;
        if (!s.thread_id.empty()) {
            const QString qtid = QString::fromStdString(s.thread_id);
            if (!snap.ownedThreadIds.contains(qtid)) {
                snap.ownedThreadIds.push_back(qtid);
            }
        }
        if (s.busy) {
            if (!snap.anyBusy) {
                snap.anyBusy = true;
                snap.state = QString::fromStdString(s.state.empty() ? "prefill" : s.state);
                snap.detail = QString::fromStdString(s.detail);
            }
        }
    }
    snap.ownedThreadIds.sort();

    bool snap_changed = false;
    {
        std::lock_guard<std::mutex> lock(cli_session_mutex_);
        if (last_cli_snapshot_ != snap) {
            last_cli_snapshot_ = snap;
            snap_changed = true;
        }
    }

    if (snap_changed) {
        emit cliSessionsChanged(snap);
    }

    if (reload_active_cli_thread && !snap.ownedThreadIds.isEmpty()) {
        // Refresh sidebar list so new/updated CLI threads appear promptly.
        if (!busy_.load()) {
            enqueueTask([this, owned = snap.ownedThreadIds, snap_changed]() {
                if (busy_.load()) return;
                auto threads = loadThreadSummaries();
                const QString cur_tid = QString::fromStdString(agent_->current_thread_id());
                const bool viewing_cli_thread = !cur_tid.isEmpty() && owned.contains(cur_tid);
                bool file_updated = false;
                if (viewing_cli_thread && !watched_threads_dir_.isEmpty()) {
                    const std::string tdir = watched_threads_dir_.toStdString();
                    std::error_code ec;
                    const auto target = cur_tid.toStdString();
                    if (std::filesystem::exists(tdir, ec)) {
                        for (const auto& entry : std::filesystem::directory_iterator(tdir, ec)) {
                            if (!entry.is_regular_file()) continue;
                            const auto fname = entry.path().filename().string();
                            if (fname.find(target) == std::string::npos || fname.ends_with(".tmp")) continue;
                            const auto ft = entry.last_write_time(ec);
                            if (ec) continue;
                            const std::int64_t mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                ft.time_since_epoch()).count();
                            if (mtime_ns != last_cli_thread_mtime_ns_) {
                                last_cli_thread_mtime_ns_ = mtime_ns;
                                file_updated = true;
                            }
                            break;
                        }
                    }
                }
                QMetaObject::invokeMethod(this, [this, threads = std::move(threads), cur_tid, file_updated, snap_changed]() {
                    if (noteThreadsIfChanged(threads) || snap_changed) {
                        emit threadsRefreshed(threads);
                    }
                    if (file_updated && !cur_tid.isEmpty() && !busy_.load()) {
                        resumeThread(cur_tid);
                    }
                }, Qt::QueuedConnection);
            });
        }
    } else if (snap_changed && !busy_.load()) {
        refreshThreads();
    }
}

namespace {

QVector<ToolsetItem> snapshotToolsetItems(const ciel::Agent* agent) {
    QVector<ToolsetItem> out;
    if (!agent) return out;
    const auto statuses = agent->toolsets().statuses();
    out.reserve(static_cast<int>(statuses.size()));
    for (const auto& st : statuses) {
        ToolsetItem item;
        item.name = QString::fromStdString(st.config.name);
        item.url = QString::fromStdString(st.config.url);
        item.description = QString::fromStdString(st.config.description);
        item.enabled = st.config.enabled;
        item.authMode = QString::fromStdString(ciel::toolset_auth_mode_to_string(st.config.auth_mode));
        item.connected = st.connected;
        item.authenticated = st.authenticated;
        item.toolCount = static_cast<int>(st.tool_count);
        item.lastError = QString::fromStdString(st.last_error);
        out.push_back(std::move(item));
    }
    return out;
}

} // namespace

void AgentBridge::refreshToolsets() {
    QVector<ToolsetItem> items;
    if (agent_) {
        items = snapshotToolsetItems(agent_.get());
    }
    emit toolsetsUpdated(items);
}

void AgentBridge::requestToolsetsRefresh() {
    // Deferred so the emit never lands while MainWindow is still mid-
    // construction (toolsets_btn_ etc. not yet created).
    QMetaObject::invokeMethod(this, &AgentBridge::refreshToolsets, Qt::QueuedConnection);
}

void AgentBridge::upsertToolset(const ciel::ToolsetConfig& ts) {
    ciel::Config updated;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        bool replaced = false;
        for (auto& existing : config_.toolsets) {
            if (existing.name == ts.name) {
                existing = ts;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            config_.toolsets.push_back(ts);
        }
        updated = config_;
    }
    ciel::save_settings(updated);
    if (agent_) {
        agent_->toolsets().set_configs(updated.toolsets);
    }
    refreshToolsets();
    if (ts.enabled) {
        connectToolset(QString::fromStdString(ts.name));
    }
}

void AgentBridge::removeToolset(const QString& name) {
    const std::string target = name.toStdString();
    ciel::Config updated;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        auto& list = config_.toolsets;
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [&](const auto& t) { return t.name == target; }),
                   list.end());
        updated = config_;
    }
    ciel::save_settings(updated);
    if (agent_) {
        agent_->toolsets().set_configs(updated.toolsets);
    }
    refreshToolsets();
}

void AgentBridge::setToolsetEnabled(const QString& name, bool enabled) {
    const std::string target = name.toStdString();
    ciel::Config updated;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        for (auto& t : config_.toolsets) {
            if (t.name == target) {
                t.enabled = enabled;
                break;
            }
        }
        updated = config_;
    }
    ciel::save_settings(updated);
    if (agent_) {
        agent_->set_toolset_enabled(target, enabled);
    }
    refreshToolsets();
    if (enabled) {
        // Attempt connection right away so auth is only demanded if the server 401s.
        connectToolset(name);
    }
}

void AgentBridge::authenticateToolset(const QString& name) {
    if (!agent_) return;
    const std::string target = name.toStdString();
    std::thread([this, name, target]() {
        ciel::OAuthCallbacks cb;
        cb.on_status = [this, name](ciel::OAuthStatus, const std::string& detail) {
            const QString msg = QString::fromStdString(detail);
            QMetaObject::invokeMethod(this, [this, name, msg]() {
                emit toolsetOAuthStatus(name, msg, false, true);
            }, Qt::QueuedConnection);
        };
        cb.on_authorize_url = [this, name](const std::string& url) {
            const QString qurl = QString::fromStdString(url);
            QMetaObject::invokeMethod(this, [this, name, qurl]() {
                emit toolsetOAuthUrlRequested(name, qurl);
            }, Qt::QueuedConnection);
        };
        std::string err;
        const bool ok = agent_->toolsets().authenticate(target, cb, &err);
        const QString final_msg = ok ? QStringLiteral("Authenticated") : QString::fromStdString(err);
        QMetaObject::invokeMethod(this, [this, name, final_msg, ok]() {
            emit toolsetOAuthStatus(name, final_msg, true, ok);
            refreshToolsets();
        }, Qt::QueuedConnection);
    }).detach();
}

void AgentBridge::connectToolset(const QString& name) {
    if (!agent_) return;
    const std::string target = name.toStdString();
    std::thread([this, name, target]() {
        std::string err;
        const bool ok = agent_->toolsets().connect_toolset(target, ciel::OAuthCallbacks{}, &err);
        if (ok) {
            agent_->invalidate_cached_tools();
        }
        const QString msg = ok ? QStringLiteral("Connected") : QString::fromStdString(err);
        QMetaObject::invokeMethod(this, [this, name, msg, ok]() {
            emit toolsetOAuthStatus(name, msg, true, ok);
            refreshToolsets();
        }, Qt::QueuedConnection);
    }).detach();
}

} // namespace ciel::studio
