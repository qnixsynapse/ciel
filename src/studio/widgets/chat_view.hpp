#pragma once

#include "bridge/agent_bridge.hpp"
#include "ui/theme_manager.hpp"
#include "widgets/composer_bar.hpp"
#include "widgets/transformer_orb_widget.hpp"

#include <QElapsedTimer>
#include <QFrame>
#include <QLabel>
#include <QMap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>
#include <QWebEngineView>
#include <QWidget>
#include <memory>

class QAudioSink;
class QBuffer;

namespace ciel::studio {

class AutoHeightProseBrowser final : public QWebEngineView {
    Q_OBJECT

public:
    explicit AutoHeightProseBrowser(QWidget* parent = nullptr);
    void setMarkdownContent(const QString& markdown, const ThemePalette& pal, bool streaming = false);
    void setThemePalette(const ThemePalette& pal);
    void pulseStreamingOrb(double tpsHint = 0.0);
    [[nodiscard]] QPointF lastCursorPos() const noexcept { return last_cursor_pos_; }
    [[nodiscard]] bool hasCursorPos() const noexcept { return has_cursor_pos_; }
    [[nodiscard]] bool needsHeightSync() const noexcept { return page_ready_ && width() > 32 && last_synced_width_ != width(); }
    void syncHeight();
    void setSuspended(bool suspended);

signals:
    void contentLayoutUpdated();

protected:
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void applyPendingContent();

    bool page_ready_ = false;
    bool shell_loaded_ = false;
    bool has_pending_ = false;
    bool suspended_ = false;
    bool render_in_flight_ = false;
    bool render_queued_after_flight_ = false;
    bool forwarding_wheel_ = false;
    int last_synced_width_ = -1;
    int sync_retry_count_ = 0;
    QString pending_markdown_;
    ThemePalette pending_pal_;
    bool pending_streaming_ = false;
    QPointF last_cursor_pos_;
    bool has_cursor_pos_ = false;
    QElapsedTimer orb_pulse_timer_;
    QTimer resize_sync_timer_;
};

class ToolCallCard final : public QFrame {
    Q_OBJECT

public:
    ToolCallCard(ThemeManager* theme, const QString& description, const QString& command, const QString& timestamp, QWidget* parent = nullptr);

    void updateMeta(const QString& description, const QString& command);
    void appendOutput(const QString& chunk);
    void setDiffs(const QVector<ToolDiffItem>& diffs);
    void setFinished(bool ok);

protected:
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void toggleExpanded();
    void applyTheme();

private:
    ThemeManager* theme_ = nullptr;
    QPushButton* header_btn_ = nullptr;
    QWidget* dot_widget_ = nullptr;
    QLabel* icon_label_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* diff_summary_label_ = nullptr;
    QLabel* time_label_ = nullptr;
    QLabel* chevron_label_ = nullptr;
    QWidget* body_widget_ = nullptr;
    QVBoxLayout* body_layout_ = nullptr;
    QPlainTextEdit* detail_edit_ = nullptr;
    QVBoxLayout* diff_layout_ = nullptr;

    QString base_title_;
    QString command_text_;
    QString output_text_;
    QVector<ToolDiffItem> diffs_;
    bool expanded_ = false;
    bool finished_ = false;
    bool ok_ = true;
    bool detail_dirty_ = false;
    bool diffs_dirty_ = false;
    void refreshDetailText();
    void syncDetailHeight();
    void updateDiffSummary();
    void rebuildDiffWidgets();
};

class OutsideWorkspaceConfirmCard final : public QFrame {
    Q_OBJECT

public:
    enum class State {
        Pending,
        AllowedCall,
        AllowedThread,
        Denied
    };

    OutsideWorkspaceConfirmCard(ThemeManager* theme,
                                quint64 request_id,
                                const QString& action,
                                const QString& path,
                                const QString& workspace,
                                QWidget* parent = nullptr);
    ~OutsideWorkspaceConfirmCard() override;

    [[nodiscard]] quint64 requestId() const noexcept { return request_id_; }
    [[nodiscard]] State state() const noexcept { return state_; }
    void resolve(State state, bool emit_signal = true);
    // Once decided, the card collapses into the CoT timeline drawer as a step row.
    void setCoTDrawerTarget(QFrame* drawer, QVBoxLayout* timeline_layout) {
        cot_drawer_ = drawer;
        cot_timeline_ = timeline_layout;
    }

signals:
    void decisionMade(quint64 request_id, bool approved, bool allow_in_thread);

private slots:
    void toggleExpanded();
    void applyTheme();

private:
    void collapseIntoCoT();

    ThemeManager* theme_ = nullptr;
    quint64 request_id_ = 0;
    QString action_;
    QString path_;
    QString workspace_;
    State state_ = State::Pending;
    bool expanded_ = true;

    QPushButton* header_btn_ = nullptr;
    QWidget* dot_widget_ = nullptr;
    QLabel* title_label_ = nullptr;
    QLabel* status_badge_ = nullptr;
    QLabel* chevron_label_ = nullptr;
    QWidget* body_widget_ = nullptr;
    QLabel* action_val_label_ = nullptr;
    QLabel* path_val_label_ = nullptr;
    QLabel* workspace_val_label_ = nullptr;
    QVector<QLabel*> field_key_labels_;
    QWidget* actions_row_ = nullptr;
    QPushButton* deny_btn_ = nullptr;
    QPushButton* allow_btn_ = nullptr;
    QPushButton* allow_thread_btn_ = nullptr;
    QPointer<QFrame> cot_drawer_;
    QVBoxLayout* cot_timeline_ = nullptr;
};

class ChatView final : public QWidget {
    Q_OBJECT

public:
    explicit ChatView(ThemeManager* theme, QWidget* parent = nullptr);
    ~ChatView() override;

    [[nodiscard]] ComposerBar* composer() const noexcept { return composer_; }
    [[nodiscard]] TransformerOrbWidget* orb() const noexcept { return orb_; }

    void showEmptyState();
    void loadMessages(const QVector<ChatMessageItem>& messages);
    void prepareForShutdown();

    void beginUserAndAssistantTurn(const QString& user_text,
                                   const QStringList& image_data_uris = {},
                                   const QStringList& attached_files = {});
    void beginSystemEventTurn();
    void queueSteeringMessage(const QString& user_text,
                              const QStringList& image_data_uris = {},
                              const QStringList& attached_files = {});
    void onSteeringApplied(const QString& user_text,
                           const QStringList& image_data_uris = {});
    void onPromptProgress(int processed, int total, int cache = 0);
    void onTimingsUpdated(int cacheTokens, int promptTokens, double promptTps, int predictedTokens, double predictedTps);
    void onReasoningDelta(const QString& delta);
    void onReasoningCleared();
    void onToolStart(qulonglong call_idx, const QString& description, const QString& command);
    void onToolUpdate(qulonglong call_idx, const QString& description, const QString& command);
    void onToolOutput(qulonglong call_idx, const QString& chunk);
    void onToolDiffs(qulonglong call_idx, const QVector<ToolDiffItem>& diffs);
    void onToolEnd(qulonglong call_idx, bool ok);
    void onOutsideWorkspaceConfirmRequested(quint64 request_id, const QString& action, const QString& path, const QString& workspace);
    void resolveOutsideWorkspaceConfirmFromRemote(quint64 request_id, bool approved, bool allow_in_thread);
    void onProseStart();
    void onProseDelta(const QString& delta);
    void onProseEnd();
    void onTurnFinished(double tps = 0.0);
    void onCompactStart(const QString& reason);
    void onCompactToken();
    void onCompactEnd();
    void onCompacted(const QString& summary, const QString& reason, int covered_count, const QString& compacted_at);
    void onDreamStart();
    void onDreamStatus(const QString& status);
    void onDreamToken();
    void onDreamEnd();
    void onErrorNotice(const QString& text);
    void onSystemEvent(const QString& text, const QString& timestamp = QString());
    void relayoutAfterWindowChange();
    void setTtsSupported(bool supported);
    void onTtsAudioReady(quint64 request_id, const QByteArray& wav_data);
    void onTtsFailed(quint64 request_id, const QString& error);

signals:
    void editUserTurnRequested(size_t user_turn_idx, const QString& new_text, const QStringList& image_data_uris);
    void retryAssistantTurnRequested(size_t user_turn_idx, const QString& user_text, const QStringList& image_data_uris);
    void cancelQueuedSteeringRequested();
    void outsideWorkspaceConfirmResolved(quint64 request_id, bool approved, bool allow_in_thread);
    void ttsRequested(quint64 request_id, const QString& markdown_text);
    void cancelTtsRequested(quint64 request_id);

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void applyTheme();
    void syncOrbPosition();
    void flushMarkdownRender();

private:
    struct AssistantTurnWidgets {
        QPointer<QWidget> container;
        QVBoxLayout* segments_layout = nullptr;
        QPointer<QWidget> event_row;
        QPointer<QWidget> event_orb_anchor;
        QPointer<QPushButton> event_strip;
        QPointer<QLabel> event_chevron;
        QPointer<QFrame> react_drawer;
        QVBoxLayout* timeline_layout = nullptr;
        QPointer<QLabel> active_reasoning_label;
        QString active_reasoning_text;
        bool reasoning_dirty = false;
        QVBoxLayout* confirm_layout = nullptr;
        QVBoxLayout* content_layout = nullptr;
        QPointer<AutoHeightProseBrowser> prose;
        QPointer<QWidget> action_bar;
        QPointer<QPushButton> copy_btn;
        QPointer<QPushButton> retry_btn;
        QPointer<QPushButton> tts_btn;
        QPointer<QLabel> speed_label;
        QString raw_text;
        size_t user_turn_idx = 0;
        QString user_text;
        QStringList user_images;
        bool react_expanded = false;
    };

    void clearThread();
    void denyPendingConfirmCards();
    void truncateThreadFromWidget(QWidget* from_widget);
    void appendUserBubble(const QString& text,
                          const QStringList& image_data_uris,
                          size_t user_turn_idx,
                          const QStringList& attached_files = {});
    AssistantTurnWidgets appendAssistantBlock(const QString& summary_event, size_t user_turn_idx, const QString& user_text, const QStringList& user_images);
    void appendAssistantSegment(AssistantTurnWidgets& turn, const QString& summary_event);
    QWidget* appendCompactionDivider(const QString& summary, const QString& reason, int covered_count, const QString& compacted_at);
    QWidget* appendSystemEventRow(const QString& text, const QString& timestamp = QString());
    void finalizeActiveSegmentProse();
    void finalizeActiveTurnVisuals(double tps, bool show_action_bar);
    void startNewSegmentIfNeeded();
    void beginAssistantTurnOnly(size_t user_turn_idx, const QString& user_text, const QStringList& user_images);
    QLabel* appendThoughtTimelineNode(QWidget* drawer, QVBoxLayout* timeline_layout, const QString& title, const QString& text);
    // Long-trace display policy for reasoning nodes: short traces stay fully
    // visible; long ones collapse to a truncated first-paragraph preview with
    // a [..] toggle that expands/collapses the full text.
    void applyReasoningTracePolicy(QLabel* body, bool drawer_open);
    // Viewport-driven WebEngine lifecycle: browsers near the scroll viewport
    // (1-viewport margin) run active; everything else is Frozen.
    void updateVisibleProseState();
    void buildReactDrawerContents(QWidget* drawer, QVBoxLayout* timeline_layout,
                                  const QVector<ReActEventItem>& events);
    void renderReasoningBody(QLabel* body, const QString& full, bool expanded);
    void populateMarkdownSegments(QVBoxLayout* target_layout, QWidget* parent, const QString& markdown, AutoHeightProseBrowser* existing_prose = nullptr);
    void scheduleOrbSync(bool snap = false);
    void setLayoutEmptyMode(bool empty);
    void scrollToBottom(bool smooth = true);
    void tickSmoothScroll();

    ThemeManager* theme_ = nullptr;
    QWidget* empty_stage_ = nullptr;
    QWidget* hero_orb_anchor_ = nullptr;
    QLabel* greeting_label_ = nullptr;
    QVBoxLayout* empty_composer_slot_ = nullptr;

    QScrollArea* scroll_area_ = nullptr;
    QWidget* thread_container_ = nullptr;
    QVBoxLayout* thread_layout_ = nullptr;
    QVBoxLayout* bottom_composer_slot_ = nullptr;
    QWidget* bottom_dock_ = nullptr;
    QFrame* queued_steering_banner_ = nullptr;
    QLabel* queued_steering_label_ = nullptr;
    QPushButton* queued_steering_cancel_btn_ = nullptr;
    QStringList queued_steering_previews_;
    QStringList queued_steering_files_;

    ComposerBar* composer_ = nullptr;
    TransformerOrbWidget* orb_ = nullptr;
    QWebEngineView* web_warmup_ = nullptr;

    bool is_empty_mode_ = true;
    AssistantTurnWidgets active_turn_;
    QMap<qulonglong, QPointer<ToolCallCard>> active_tools_;
    QMap<quint64, QPointer<OutsideWorkspaceConfirmCard>> pending_confirm_cards_;
    QString active_prose_raw_;
    QString full_turn_prose_raw_;
    bool has_emitted_prose_ = false;
    bool prose_streaming_active_ = false;
    bool snap_orb_on_layout_ = false;
    bool reasoning_segment_ended_ = false;
    double live_server_tps_ = 0.0;
    QTimer render_throttle_;
    bool render_dirty_ = false;
    QTimer reasoning_render_throttle_;
    QTimer orb_sync_timer_;
    bool orb_sync_snap_ = false;
    QTimer relayout_timer_;
    QTimer smooth_scroll_timer_;
    double scroll_pos_ = 0.0;
    bool auto_scroll_enabled_ = true;
    bool programmatic_scroll_ = false;

    QElapsedTimer turn_timer_;
    qint64 reasoning_ms_ = 0;
    QElapsedTimer reasoning_timer_;
    bool in_reasoning_ = false;
    int tool_call_count_ = 0;
    size_t next_user_turn_idx_ = 0;
    bool is_generating_ = false;

    QPointer<QWidget> compact_row_;
    QPointer<QWidget> compact_orb_anchor_;
    QPointer<QWidget> compact_dot_;
    QPointer<QPushButton> compact_strip_;
    QPointer<QLabel> compact_time_;
    QElapsedTimer compact_timer_;

    QPointer<QWidget> dream_row_;
    QPointer<QWidget> dream_orb_anchor_;
    QPointer<QWidget> dream_dot_;
    QPointer<QPushButton> dream_strip_;
    QPointer<QLabel> dream_time_;
    QElapsedTimer dream_timer_;
    bool is_dreaming_ = false;

    enum class TtsPlaybackState { Idle, Loading, Playing };
    void stopActiveTts(bool cancel_remote = true);
    void updateTtsButtonVisual(QPushButton* btn, TtsPlaybackState state);

    bool tts_supported_ = false;
    QVector<QPointer<QPushButton>> tts_buttons_;
    quint64 next_tts_request_id_ = 0;
    quint64 active_tts_request_id_ = 0;
    QPointer<QPushButton> active_tts_btn_;
    TtsPlaybackState tts_state_ = TtsPlaybackState::Idle;
    std::unique_ptr<QAudioSink> tts_audio_sink_;
    std::unique_ptr<QBuffer> tts_audio_buffer_;
};

} // namespace ciel::studio
