#include "main_window.hpp"
#include "ui/markdown_renderer.hpp"
#include "widgets/onboarding_dialog.hpp"

#include <QAction>
#include <QCloseEvent>
#include <QKeyEvent>
#include <QApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QResizeEvent>
#include <QShortcut>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QVBoxLayout>
#include <algorithm>
#ifdef __linux__
#include <malloc.h>
#endif

namespace ciel::studio {

class QtTrayFallbackBackend final : public ITrayFallbackBackend {
public:
    explicit QtTrayFallbackBackend(ThemeManager* theme, QObject* parent = nullptr)
        : ITrayFallbackBackend(parent)
        , theme_(theme)
        , orb_(new TransformerOrbWidget(theme, nullptr))
        , anim_timer_(new QTimer(this)) {
        orb_->setHeadlessMode(true);
        orb_->setCustomRadius(27.5);
        orb_->setState(OrbState::Resting);
        orb_->stepFrame(0.05);

        anim_timer_->setInterval(140);
        connect(anim_timer_, &QTimer::timeout, this, [this]() {
            if (!tray_ || !tray_->isVisible()) {
                anim_timer_->stop();
                return;
            }
            orb_->stepFrame(0.14);
            refreshIcon();
            if (current_state_ == OrbState::Resting) {
                ++resting_settle_ticks_;
                if (resting_settle_ticks_ >= 8) {
                    anim_timer_->stop();
                }
            }
        });

        if (theme_) {
            connect(theme_, &ThemeManager::themeChanged, this, [this]() {
                refreshIcon();
            });
        }
    }

    ~QtTrayFallbackBackend() override {
        teardown(false);
        delete orb_;
        orb_ = nullptr;
    }

    [[nodiscard]] bool isAvailable() const override {
        return QSystemTrayIcon::isSystemTrayAvailable();
    }

    void setVisible(bool visible) override {
        if (visible) {
            if (!tray_) {
                tray_ = new QSystemTrayIcon(currentOrbIcon(), this);

                menu_ = new QMenu();
                status_action_ = menu_->addAction(formatStatusText());
                status_action_->setEnabled(false);
                menu_->addSeparator();
                QAction* quick_ask_action = menu_->addAction(QStringLiteral("Quick Ask"));
                connect(quick_ask_action, &QAction::triggered, this, &ITrayFallbackBackend::popupRequested);
                QAction* show_action = menu_->addAction(QStringLiteral("Show Ciel Studio"));
                connect(show_action, &QAction::triggered, this, &ITrayFallbackBackend::raiseRequested);
                menu_->addSeparator();
                QAction* quit_action = menu_->addAction(QStringLiteral("Quit"));
                connect(quit_action, &QAction::triggered, this, &ITrayFallbackBackend::quitRequested);

                tray_->setContextMenu(menu_);
                connect(tray_, &QSystemTrayIcon::activated,
                        this, [this](QSystemTrayIcon::ActivationReason reason) {
                    if (reason == QSystemTrayIcon::Trigger ||
                        reason == QSystemTrayIcon::DoubleClick) {
                        emit raiseRequested();
                    }
                });
                updateTooltipAndMenu();
            }
            tray_->show();
            refreshIcon();
            if (current_state_ != OrbState::Resting && !anim_timer_->isActive()) {
                anim_timer_->start();
            }
            return;
        }
        teardown(true);
    }

    [[nodiscard]] bool isVisible() const override {
        return tray_ && tray_->isVisible();
    }

    void setActivity(OrbState state, const QString& label, const QString& detail = QString()) {
        const bool state_changed = (current_state_ != state);
        current_state_ = state;
        activity_label_ = label.trimmed().isEmpty() ? QStringLiteral("Idle") : label.trimmed();
        activity_detail_ = detail.trimmed();

        if (state_changed) {
            orb_->setState(state == OrbState::Vanished ? OrbState::Resting : state);
            orb_->stepFrame(0.05);
            resting_settle_ticks_ = 0;
        }
        updateTooltipAndMenu();
        refreshIcon();

        if (tray_ && tray_->isVisible()) {
            if (state != OrbState::Resting && state != OrbState::Vanished) {
                if (!anim_timer_->isActive()) {
                    anim_timer_->start();
                }
            } else if (state_changed) {
                if (!anim_timer_->isActive()) {
                    anim_timer_->start();
                }
            }
        }
    }

    void onTokenChunk() {
        if (orb_) {
            orb_->onTokenChunk();
        }
    }

    void onPrefillProgress(int processed, int total, int cache) {
        if (orb_) {
            orb_->onPrefillProgress(processed, total, cache);
        }
    }

private:
    [[nodiscard]] QIcon currentOrbIcon() const {
        if (orb_) {
            QIcon icon;
            for (const int sz : {32, 64}) {
                const QPixmap pm = orb_->renderPixmap(sz);
                if (!pm.isNull()) {
                    icon.addPixmap(pm);
                }
            }
            if (!icon.isNull()) {
                return icon;
            }
        }
        QIcon icon = QApplication::windowIcon();
        if (icon.isNull()) {
            icon.addFile(QStringLiteral(":/icons/ciel-studio-64.png"));
        }
        return icon;
    }

    [[nodiscard]] QString formatStatusText() const {
        if (activity_detail_.isEmpty()) {
            return QStringLiteral("Status: %1").arg(activity_label_);
        }
        return QStringLiteral("Status: %1 (%2)").arg(activity_label_, activity_detail_);
    }

    [[nodiscard]] QString formatTooltipText() const {
        if (activity_detail_.isEmpty()) {
            return QStringLiteral("Ciel Studio — %1").arg(activity_label_);
        }
        return QStringLiteral("Ciel Studio — %1: %2").arg(activity_label_, activity_detail_);
    }

    void updateTooltipAndMenu() {
        if (tray_) {
            tray_->setToolTip(formatTooltipText());
        }
        if (status_action_) {
            status_action_->setText(formatStatusText());
        }
    }

    void refreshIcon() {
        if (tray_ && tray_->isVisible()) {
            tray_->setIcon(currentOrbIcon());
        }
    }

    void teardown(bool deferred) {
        if (anim_timer_) {
            anim_timer_->stop();
        }
        if (tray_) {
            tray_->hide();
            tray_->setContextMenu(nullptr);
            if (deferred) {
                tray_->deleteLater();
            } else {
                delete tray_;
            }
            tray_ = nullptr;
        }
        status_action_ = nullptr;
        if (menu_) {
            if (deferred) {
                menu_->deleteLater();
            } else {
                delete menu_;
            }
            menu_ = nullptr;
        }
    }

    ThemeManager* theme_ = nullptr;
    TransformerOrbWidget* orb_ = nullptr;
    QTimer* anim_timer_ = nullptr;
    QSystemTrayIcon* tray_ = nullptr;
    QMenu* menu_ = nullptr;
    QAction* status_action_ = nullptr;
    OrbState current_state_ = OrbState::Resting;
    QString activity_label_ = QStringLiteral("Idle");
    QString activity_detail_;
    int resting_settle_ticks_ = 0;
};

MainWindow::MainWindow(ThemeManager* theme, QWidget* parent)
    : QMainWindow(parent)
    , theme_(theme)
    , bridge_(new AgentBridge(this))
    , watch_service_(new WatchService(this))
    , web_server_(new WebServer(this)) {
    auto backend = std::make_unique<QtTrayFallbackBackend>(theme_);
    tray_backend_ = backend.get();
    tray_fallback_ctrl_ = new TrayFallbackController(std::move(backend), this);
    tray_fallback_ctrl_->setWatchDaemonEnabled(false);
    tray_fallback_ctrl_->setModelLoaded(false);
    setWindowTitle(QStringLiteral("Ciel Studio"));
    resize(1120, 760);
    setMinimumSize(520, 480);

    window_stack_ = new QStackedWidget(this);
    main_shell_ = new QWidget(window_stack_);
    auto* root_h = new QHBoxLayout(main_shell_);
    root_h->setContentsMargins(0, 0, 0, 0);
    root_h->setSpacing(0);

    sidebar_ = new SidebarWidget(theme_, main_shell_);
    root_h->addWidget(sidebar_);

    auto* right_col = new QWidget(main_shell_);
    right_col->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    auto* right_v = new QVBoxLayout(right_col);
    right_v->setContentsMargins(0, 0, 0, 0);
    right_v->setSpacing(0);

    // Minimal Top Bar (matches .fig header + live ctx readout)
    top_bar_ = new QWidget(right_col);
    top_bar_->setObjectName(QStringLiteral("mainTopBar"));
    top_bar_->setFixedHeight(48);
    auto* top_h = new QHBoxLayout(top_bar_);
    top_h->setContentsMargins(12, 4, 20, 4);
    top_h->setSpacing(10);

    sidebar_toggle_btn_ = new QPushButton(QStringLiteral("☰"), top_bar_);
    sidebar_toggle_btn_->setCursor(Qt::PointingHandCursor);
    sidebar_toggle_btn_->setFixedSize(28, 28);
    sidebar_toggle_btn_->setToolTip(QStringLiteral("Toggle Sidebar"));
    connect(sidebar_toggle_btn_, &QPushButton::clicked, this, &MainWindow::handleToggleSidebar);

    title_label_ = new QLabel(QStringLiteral("New session"), top_bar_);
    title_label_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    ctx_readout_ = new QWidget(top_bar_);
    auto* ctx_h = new QHBoxLayout(ctx_readout_);
    ctx_h->setContentsMargins(0, 0, 0, 0);
    ctx_h->setSpacing(8);
    ctx_prefix_label_ = new QLabel(QStringLiteral("ctx"), ctx_readout_);
    ctx_bar_ = new QProgressBar(ctx_readout_);
    ctx_bar_->setRange(0, 100);
    ctx_bar_->setValue(0);
    ctx_bar_->setTextVisible(false);
    ctx_bar_->setFixedSize(56, 6);
    ctx_pct_label_ = new QLabel(QStringLiteral("0%"), ctx_readout_);
    ctx_h->addWidget(ctx_prefix_label_);
    ctx_h->addWidget(ctx_bar_);
    ctx_h->addWidget(ctx_pct_label_);
    ctx_readout_->hide();

    top_h->addWidget(sidebar_toggle_btn_);
    top_h->addWidget(title_label_, 1);
    top_h->addWidget(ctx_readout_);
    right_v->addWidget(top_bar_);

    // Stacked Pages: ChatView & SettingsPage
    stack_ = new QStackedWidget(right_col);
    stack_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    chat_view_ = new ChatView(theme_, stack_);
    settings_page_ = new SettingsPage(theme_, stack_);
    toolsets_page_ = new ToolsetsPage(theme_, settings_page_);
    settings_page_->embedToolsetsPage(toolsets_page_);
    stack_->addWidget(chat_view_);
    stack_->addWidget(settings_page_);

    right_v->addWidget(stack_, 1);
    root_h->addWidget(right_col, 1);

    diff_sidebar_ = new SessionDiffSidebarWidget(theme_, main_shell_);
    diff_sidebar_->hide();
    root_h->addWidget(diff_sidebar_);

    telemetry_panel_ = new TelemetryDashboard(theme_, main_shell_);
    telemetry_panel_->hide();
    root_h->addWidget(telemetry_panel_, 1);

    dream_view_ = new DreamView(theme_, window_stack_);
    connect(dream_view_, &DreamView::wakeRequested, this, &MainWindow::exitDreamView);

    window_stack_->addWidget(main_shell_);
    window_stack_->addWidget(dream_view_);
    window_stack_->setCurrentWidget(main_shell_);
    setCentralWidget(window_stack_);

    auto* new_chat_shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+N")), this);
    connect(new_chat_shortcut, &QShortcut::activated, this, &MainWindow::handleNewChat);

    auto* quit_shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Q")), this);
    connect(quit_shortcut, &QShortcut::activated, this, &MainWindow::handleQuitRequested);

    auto* telemetry_shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+T")), this);
    connect(telemetry_shortcut, &QShortcut::activated, this, [this]() {
        if (sidebar_ && telemetry_panel_) {
            sidebar_->setTelemetryChecked(!telemetry_panel_->isVisible());
        }
    });

    auto* dream_preview_shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+D")), this);
    connect(dream_preview_shortcut, &QShortcut::activated, this, [this]() {
        if (in_dream_view_) {
            exitDreamView();
        } else {
            enterDreamView(false);
        }
    });

    qApp->installEventFilter(this);

    dream_idle_timer_ = new QTimer(this);
    dream_idle_timer_->setInterval(10000);
    connect(dream_idle_timer_, &QTimer::timeout, this, [this]() {
        if (in_dream_view_ || bridge_->isBusy() || bridge_->isQuickAskActive() || quick_ask_active_) return;
        const auto now_tp = std::chrono::steady_clock::now();
        const auto idle_sec = std::chrono::duration_cast<std::chrono::seconds>(
            now_tp - last_ui_activity_tp_).count();
        constexpr qint64 kFullScreenDreamIdleSec = 600; // 10 minutes
        if (idle_sec >= kFullScreenDreamIdleSec) {
            bridge_->requestDreamViewCheck();
        }
    });
    dream_idle_timer_->start();

    // Notification layer: top-right stack of toast cards.
    // WA_NativeWindow + WA_TranslucentBackground ensures the overlay composites
    // above QWebEngineView's native child window instead of bleeding through behind it.
    toast_layer_ = new QWidget(this);
    toast_layer_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    toast_layer_->setAttribute(Qt::WA_TranslucentBackground, true);
    toast_layer_->setAttribute(Qt::WA_NoSystemBackground, true);
    toast_layer_->setAttribute(Qt::WA_NativeWindow, true);
    toast_layout_ = new QVBoxLayout(toast_layer_);
    toast_layout_->setContentsMargins(0, 0, 0, 0);
    toast_layout_->setSpacing(6);
    toast_layer_->hide();

    wireSignals();
    connect(theme_, &ThemeManager::themeChanged, this, &MainWindow::applyTheme);
    applyTheme();

    if (bridge_->config().hide_sidebar_by_default) {
        user_collapsed_sidebar_ = true;
        sidebar_->setVisible(false);
    }

    bridge_->start();
    applyWatchDaemonSetting(bridge_->config().run_watch_daemon);

    global_shortcut_ = createGlobalShortcutBackend(this);
    screen_capture_ = createScreenCaptureBackend(this);
    quick_ask_popup_ = new QuickAskPopup(theme_, nullptr);
    quick_ask_popup_->setScreenCaptureSupported(screen_capture_->isSupported());
    quick_ask_popup_->setInputModalities(bridge_->activeModelModalities(), bridge_->activeModel());

    connect(global_shortcut_.get(), &IGlobalShortcutBackend::activated,
            this, &MainWindow::toggleQuickAsk);
    connect(global_shortcut_.get(), &IGlobalShortcutBackend::registrationChanged,
            this, [this](bool registered, const QString& status) {
        if (!registered && !status.isEmpty() && bridge_->config().quick_ask_enabled) {
            showToast(status, 4500);
        }
    });
    connect(screen_capture_.get(), &IScreenCaptureBackend::captureSucceeded,
            quick_ask_popup_, &QuickAskPopup::setAttachedScreenshot);
    connect(screen_capture_.get(), &IScreenCaptureBackend::captureFailed,
            quick_ask_popup_, &QuickAskPopup::setErrorText);
    connect(quick_ask_popup_, &QuickAskPopup::captureScreenRequested,
            screen_capture_.get(), &IScreenCaptureBackend::captureFullScreen);
    connect(quick_ask_popup_, &QuickAskPopup::submitRequested,
            this, [this](quint64 request_id,
                         const QString& prompt,
                         const QStringList& image_data_uris,
                         const QStringList& attached_files) {
        quick_ask_active_ = true;
        quick_ask_request_id_ = request_id;
        last_ui_activity_tp_ = std::chrono::steady_clock::now();
        updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"), QStringLiteral("Quick Ask"));
        bridge_->requestQuickAsk(request_id, prompt, image_data_uris, attached_files);
    });
    connect(quick_ask_popup_, &QuickAskPopup::cancelRequested,
            this, [this](quint64 request_id) {
        bridge_->cancelQuickAsk(request_id);
        if (request_id == 0 || request_id == quick_ask_request_id_) {
            restoreTrayAfterQuickAsk();
        }
    });
    connect(quick_ask_popup_, &QuickAskPopup::outsideWorkspaceConfirmResolved,
            this, [this](quint64 confirm_id, bool approved, ciel::OutsideWorkspaceScope scope) {
        if (web_server_) {
            web_server_->noteConfirmResolved(
                confirm_id, approved,
                scope == ciel::OutsideWorkspaceScope::Thread ? QStringLiteral("thread") : QStringLiteral("call"));
        }
        bridge_->resolveOutsideWorkspaceConfirm(confirm_id, approved, scope);
        if (quick_ask_active_) {
            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Tool calling"), QStringLiteral("Quick Ask"));
        }
    });
    connect(bridge_, &AgentBridge::quickAskOutsideWorkspaceConfirmRequested,
            this, [this](quint64 request_id,
                         quint64 confirm_id,
                         const QString& action,
                         const QString& path,
                         const QString& workspace) {
        quick_ask_popup_->onOutsideWorkspaceConfirmRequested(request_id, confirm_id, action, path, workspace);
        if (quick_ask_active_ && request_id == quick_ask_request_id_) {
            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Needs approval"), action);
        }
        if (!quick_ask_popup_->isVisible()) {
            QString body = path.isEmpty() ? action : QStringLiteral("%1: %2").arg(action, path);
            body = body.simplified();
            if (body.size() > 140) {
                body = body.left(137) + QStringLiteral("…");
            }
            sendDesktopNotification(
                QStringLiteral("Ciel — Approval required"),
                body,
                QStringLiteral("critical"),
                {
                    {QStringLiteral("review"), QStringLiteral("Review")},
                    {QStringLiteral("allow"), QStringLiteral("Allow")},
                    {QStringLiteral("deny"), QStringLiteral("Deny")},
                },
                [this, confirm_id](const QString& action_id) {
                    if (!quick_ask_popup_ || quick_ask_popup_->pendingConfirmId() != confirm_id) {
                        return;
                    }
                    if (action_id == QLatin1String("review")) {
                        quick_ask_popup_->present(false);
                    } else if (action_id == QLatin1String("allow")) {
                        quick_ask_popup_->clearPendingConfirm();
                        bridge_->resolveOutsideWorkspaceConfirm(confirm_id, true, ciel::OutsideWorkspaceScope::Call);
                        if (quick_ask_active_) {
                            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Tool calling"), QStringLiteral("Quick Ask"));
                        }
                    } else if (action_id == QLatin1String("deny")) {
                        quick_ask_popup_->clearPendingConfirm();
                        bridge_->resolveOutsideWorkspaceConfirm(confirm_id, false, ciel::OutsideWorkspaceScope::Call);
                        if (quick_ask_active_) {
                            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Tool calling"), QStringLiteral("Quick Ask"));
                        }
                    }
                });
        }
    });
    connect(quick_ask_popup_, &QuickAskPopup::openInThreadRequested,
            this, &MainWindow::openQuickAskInThread);
    connect(quick_ask_popup_, &QuickAskPopup::openHostThreadRequested,
            this, &MainWindow::raiseAndActivate);
    connect(quick_ask_popup_, &QuickAskPopup::sessionResetRequested,
            bridge_, &AgentBridge::resetQuickAskSession);
    connect(quick_ask_popup_, &QuickAskPopup::pinnedChanged,
            bridge_, &AgentBridge::setQuickAskPinned);
    connect(bridge_, &AgentBridge::quickAskDelta,
            this, [this](quint64 request_id, const QString& delta) {
        quick_ask_popup_->onQuickAskDelta(request_id, delta);
        if (quick_ask_active_ && request_id == quick_ask_request_id_) {
            if (tray_backend_) {
                tray_backend_->onTokenChunk();
            }
            if (tray_state_ != OrbState::Streaming) {
                updateTrayActivity(OrbState::Streaming, QStringLiteral("Generating"), QStringLiteral("Quick Ask"));
            }
        }
    });
    connect(bridge_, &AgentBridge::quickAskStatus,
            this, [this](quint64 request_id, const QString& status) {
        quick_ask_popup_->onQuickAskStatus(request_id, status);
        if (!quick_ask_active_ || request_id != quick_ask_request_id_) {
            return;
        }
        if (status.startsWith(QLatin1String("Taking action")) ||
            status.startsWith(QLatin1String("Taking an action")) ||
            status.startsWith(QLatin1String("Running:"))) {
            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Tool calling"), status);
        } else if (status.startsWith(QLatin1String("Reasoning")) ||
                   status.startsWith(QLatin1String("Thinking")) ||
                   status.startsWith(QLatin1String("Processing"))) {
            updateTrayActivity(OrbState::Reasoning, QStringLiteral("Thinking"), status);
        } else if (status.startsWith(QLatin1String("Reading")) ||
                   status.startsWith(QLatin1String("Prefilling")) ||
                   status.startsWith(QLatin1String("Pausing"))) {
            updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"), status);
        } else if (tray_state_ != OrbState::Resting && tray_state_ != OrbState::Dreaming) {
            updateTrayActivity(tray_state_, QStringLiteral("Quick Ask"), status);
        }
    });
    connect(bridge_, &AgentBridge::quickAskReasoningPulse,
            this, [this](quint64 request_id) {
        quick_ask_popup_->onQuickAskReasoningPulse(request_id);
        if (quick_ask_active_ && request_id == quick_ask_request_id_) {
            if (tray_backend_) {
                tray_backend_->onTokenChunk();
            }
            if (tray_state_ != OrbState::Reasoning) {
                updateTrayActivity(OrbState::Reasoning, QStringLiteral("Thinking"), QStringLiteral("Quick Ask"));
            }
        }
    });
    connect(bridge_, &AgentBridge::quickAskPrefillProgress,
            this, [this](quint64 request_id, int processed, int total, int cache) {
        quick_ask_popup_->onQuickAskPrefillProgress(request_id, processed, total, cache);
        if (quick_ask_active_ && request_id == quick_ask_request_id_) {
            if (tray_backend_) {
                tray_backend_->onPrefillProgress(processed, total, cache);
            }
            if (tray_state_ != OrbState::Prefill) {
                updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"), QStringLiteral("Quick Ask"));
            }
        }
    });
    connect(bridge_, &AgentBridge::quickAskTimings,
            quick_ask_popup_, &QuickAskPopup::onQuickAskTimings);
    connect(bridge_, &AgentBridge::quickAskFinished,
            this, [this](quint64 request_id) {
        const bool was_hidden = quick_ask_popup_ && !quick_ask_popup_->isVisible();
        quick_ask_popup_->onQuickAskFinished(request_id);
        if (request_id == quick_ask_request_id_) {
            restoreTrayAfterQuickAsk();
            if (was_hidden) {
                QTimer::singleShot(0, this, []() { QApplication::beep(); });
                QString snippet = quick_ask_popup_->latestProse().simplified();
                if (snippet.size() > 140) {
                    snippet = snippet.left(137) + QStringLiteral("…");
                }
                const QString body = snippet.isEmpty() ? QStringLiteral("Response ready") : snippet;
                sendDesktopNotification(
                    QStringLiteral("Ciel — Quick Ask ready"),
                    body,
                    QStringLiteral("normal"),
                    {
                        {QStringLiteral("open"), QStringLiteral("Open in Thread")},
                        {QStringLiteral("show"), QStringLiteral("Show Answer")},
                        {QStringLiteral("dismiss"), QStringLiteral("Dismiss")},
                    },
                    [this](const QString& action_id) {
                        if (action_id == QLatin1String("open")) {
                            openQuickAskInThread(QString(), {}, {}, QString());
                            if (quick_ask_popup_) {
                                quick_ask_popup_->clearIfIdle();
                            }
                        } else if (action_id == QLatin1String("show") && quick_ask_popup_) {
                            quick_ask_popup_->present(false);
                        }
                    });
            }
        }
    });
    connect(bridge_, &AgentBridge::quickAskFailed,
            this, [this](quint64 request_id, const QString& error) {
        const bool was_hidden = quick_ask_popup_ && !quick_ask_popup_->isVisible();
        quick_ask_popup_->onQuickAskFailed(request_id, error);
        if (request_id == quick_ask_request_id_) {
            restoreTrayAfterQuickAsk();
            if (was_hidden) {
                QString body = error.simplified();
                if (body.size() > 140) {
                    body = body.left(137) + QStringLiteral("…");
                }
                if (body.isEmpty()) {
                    body = QStringLiteral("Quick Ask failed");
                }
                sendDesktopNotification(
                    QStringLiteral("Ciel — Quick Ask failed"),
                    body,
                    QStringLiteral("normal"),
                    {
                        {QStringLiteral("show"), QStringLiteral("Show Details")},
                        {QStringLiteral("dismiss"), QStringLiteral("Dismiss")},
                    },
                    [this](const QString& action_id) {
                        if (action_id == QLatin1String("show") && quick_ask_popup_) {
                            quick_ask_popup_->present(false);
                        }
                    });
            }
        }
    });
    connect(bridge_, &AgentBridge::activeModalitiesChanged,
            quick_ask_popup_, &QuickAskPopup::setInputModalities);

    applyQuickAskSettings(bridge_->config());
    wireWebServer();
    applyWebServerSettings(bridge_->config());
    QTimer::singleShot(0, this, [this]() {
        runFirstLaunchOnboardingIfNeeded();
        if (stack_->currentWidget() == chat_view_) {
            chat_view_->composer()->focusInput();
        }
    });
}

void MainWindow::runFirstLaunchOnboardingIfNeeded() {
    if (ciel::check_and_migrate_onboarding() != ciel::OnboardingState::NeedsOnboarding) {
        return;
    }
    OnboardingDialog dlg(theme_, this);
    const int rc = dlg.exec();
    (void)ciel::mark_onboarding_complete();
    if (rc == QDialog::Accepted) {
        const ciel::UserProfile prof = dlg.profile();
        if (ciel::save_user_profile(prof)) {
            bridge_->reloadUserProfile();
        }
    }
}

void MainWindow::wireSignals() {
    auto* composer = chat_view_->composer();

    // Sidebar actions
    connect(sidebar_, &SidebarWidget::newChatRequested, this, &MainWindow::handleNewChat);
    connect(sidebar_, &SidebarWidget::telemetryToggled, this, [this](bool checked) {
        if (telemetry_panel_) {
            telemetry_panel_->setVisible(checked);
        }
    });
    connect(sidebar_, &SidebarWidget::settingsRequested, this, &MainWindow::handleOpenSettings);
    auto open_toolsets_section = [this]() {
        settings_page_->loadConfig(bridge_->config());
        settings_page_->setActiveSection(SettingsPage::Section::Toolsets);
        bridge_->refreshToolsets();
        stack_->setCurrentWidget(settings_page_);
        if (top_bar_) top_bar_->hide();
        if (ctx_readout_) ctx_readout_->hide();
    };
    connect(sidebar_, &SidebarWidget::toolsetsRequested, this, open_toolsets_section);
    // .fig composer footer: toolsets chip jumps straight to Toolsets & MCP
    connect(composer, &ComposerBar::toolsetsClicked, this, open_toolsets_section);
    // .fig composer footer: helpers chip reveals the sidebar helpers section
    connect(composer, &ComposerBar::helpersClicked, this, [this]() {
        if (in_dream_view_) {
            exitDreamView();
        }
        stack_->setCurrentWidget(chat_view_);
        if (sidebar_ && !sidebar_->isVisible()) {
            user_collapsed_sidebar_ = false;
            sidebar_->setVisible(true);
        }
    });
    connect(composer, &ComposerBar::acpClicked, this, &MainWindow::handleAcpButton);
    acp_profiles_ = bridge_->config().acp_agents;
    updateAcpChip();
    connect(sidebar_, &SidebarWidget::threadSelected, this, [this](const QString& tid) {
        if (in_dream_view_) {
            exitDreamView();
        }
        stack_->setCurrentWidget(chat_view_);
        if (bridge_ && bridge_->currentThreadId() == tid) {
            chat_view_->composer()->focusInput();
            return;
        }
        bridge_->resumeThread(tid);
    });
    connect(sidebar_, &SidebarWidget::threadRenameRequested, bridge_, &AgentBridge::renameThread);
    connect(bridge_, &AgentBridge::threadRenamed, this, [this](const QString& tid, const QString& new_title) {
        if (bridge_ && bridge_->currentThreadId() == tid && title_label_) {
            title_label_->setText(new_title);
        }
    });
    connect(sidebar_, &SidebarWidget::threadDeleteRequested, bridge_, &AgentBridge::deleteThread);
    connect(bridge_, &AgentBridge::threadDeletedActive, this, &MainWindow::handleNewChat);
    connect(sidebar_, &SidebarWidget::quitRequested, this, &MainWindow::handleQuitRequested);

    // In-app watch service & unified tray
    connect(watch_service_, &WatchService::errorOccurred, this, [this](const QString& err) {
        showToast(err, 4500);
    });
    connect(watch_service_, &WatchService::stateChanged, this,
            [this](ciel::watch::TrayState st, const QString& detail) {
        if (tray_turn_active_ || quick_ask_active_ || bridge_->isDreaming() || tray_state_ == OrbState::Compacting) {
            return;
        }
        switch (st) {
            case ciel::watch::TrayState::Idle:
                updateTrayActivity(OrbState::Resting, QStringLiteral("Watching · Idle"), detail);
                break;
            case ciel::watch::TrayState::Listening:
                updateTrayActivity(OrbState::Prefill, QStringLiteral("Watching · Listening"), detail);
                break;
            case ciel::watch::TrayState::Thinking:
                updateTrayActivity(OrbState::Reasoning, QStringLiteral("Watching · Thinking"), detail);
                break;
            case ciel::watch::TrayState::Alert:
                updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Watching · Alert"), detail);
                break;
        }
    });
    connect(bridge_, &AgentBridge::watchDaemonSettingChanged,
            this, &MainWindow::applyWatchDaemonSetting);
    connect(tray_fallback_ctrl_, &TrayFallbackController::popupRequested,
            this, [this]() {
        if (!quick_ask_popup_) {
            raiseAndActivate();
            return;
        }
        if (quick_ask_popup_->isVisible()) {
            quick_ask_popup_->dismiss();
        } else {
            quick_ask_popup_->present(false);
        }
    });
    connect(tray_fallback_ctrl_, &TrayFallbackController::raiseRequested,
            this, [this]() {
        raiseAndActivate();
    });
    connect(tray_fallback_ctrl_, &TrayFallbackController::quitRequested,
            this, &MainWindow::handleQuitRequested);

    model_poll_timer_ = new QTimer(this);
    model_poll_timer_->setInterval(20000);
    connect(model_poll_timer_, &QTimer::timeout, this, [this]() {
        if (bridge_ && !bridge_->isBusy()) {
            bridge_->refreshModels();
        }
    });
    model_poll_timer_->start();

    // Settings actions
    connect(settings_page_, &SettingsPage::backRequested, this, &MainWindow::handleBackFromSettings);
    connect(settings_page_, &SettingsPage::toolsetsTabSelected, bridge_, &AgentBridge::refreshToolsets);
    connect(toolsets_page_, &ToolsetsPage::backRequested, this, &MainWindow::handleBackFromSettings);
    connect(toolsets_page_, &ToolsetsPage::refreshRequested, bridge_, &AgentBridge::refreshToolsets);
    connect(toolsets_page_, &ToolsetsPage::addRequested, bridge_, &AgentBridge::upsertToolset);
    connect(toolsets_page_, &ToolsetsPage::removeRequested, bridge_, &AgentBridge::removeToolset);
    connect(toolsets_page_, &ToolsetsPage::toggleEnabledRequested, bridge_, &AgentBridge::setToolsetEnabled);
    connect(toolsets_page_, &ToolsetsPage::authenticateRequested, bridge_, &AgentBridge::authenticateToolset);
    connect(toolsets_page_, &ToolsetsPage::connectRequested, bridge_, &AgentBridge::connectToolset);
    connect(bridge_, &AgentBridge::toolsetsUpdated, toolsets_page_, &ToolsetsPage::setToolsets);
    connect(bridge_, &AgentBridge::toolsetsUpdated, this, [this](const QVector<ToolsetItem>& sets) {
        int enabled = 0;
        for (const auto& s : sets) {
            if (s.enabled) ++enabled;
        }
        chat_view_->composer()->setToolsetsCount(enabled);
    });
    connect(bridge_, &AgentBridge::toolsetOAuthStatus, this, [this](const QString& name, const QString& status, bool done, bool ok) {
        if (done) {
            showToast(QStringLiteral("%1: %2").arg(name, status), ok ? 3200 : 5000);
        } else {
            showToast(QStringLiteral("%1: %2").arg(name, status), 3000);
        }
    });
    connect(bridge_, &AgentBridge::toolsetOAuthUrlRequested, this, [this](const QString& name, const QString& url) {
        QDesktopServices::openUrl(QUrl(url));
        showToast(QStringLiteral("%1: Opened browser for authorization").arg(name), 4500);
    });
    connect(settings_page_, &SettingsPage::configSaved, bridge_, &AgentBridge::applyConfig);
    connect(bridge_, &AgentBridge::configApplied, this, &MainWindow::handleConfigApplied);
    connect(settings_page_, &SettingsPage::noticeRequested, this, [this](const QString& msg) {
        showToast(msg, 4500);
    });
    connect(bridge_, &AgentBridge::turnStarted,
            telemetry_panel_, &TelemetryDashboard::onTurnStarted);
    connect(bridge_, &AgentBridge::promptProgress,
            telemetry_panel_, &TelemetryDashboard::onPrefillProgress);
    connect(bridge_, &AgentBridge::reasoningDelta,
            telemetry_panel_, [this](const QString&) {
        if (telemetry_panel_) telemetry_panel_->onReasoningActivity();
    });
    connect(bridge_, &AgentBridge::toolStarted,
            telemetry_panel_, [this](qulonglong, const QString&, const QString&) {
        if (telemetry_panel_) telemetry_panel_->onToolActivity();
    });
    connect(bridge_, &AgentBridge::proseDelta,
            telemetry_panel_, [this](const QString&) {
        if (telemetry_panel_) telemetry_panel_->onTokenDeltaActivity();
    });
    connect(bridge_, &AgentBridge::turnFinished,
            telemetry_panel_, &TelemetryDashboard::onTurnFinished);
    connect(bridge_, &AgentBridge::telemetryTimingsUpdated,
            telemetry_panel_, &TelemetryDashboard::onTimingsUpdated);
    connect(bridge_, &AgentBridge::telemetryTimingsUpdated,
            chat_view_, &ChatView::onTimingsUpdated);
    connect(chat_view_->composer(), &ComposerBar::submitMessage,
            telemetry_panel_, &TelemetryDashboard::resetTurn);
    if (bridge_) {
        telemetry_panel_->onConfigUpdated(bridge_->config());
    }

    // Composer actions
    connect(composer, &ComposerBar::submitMessage, this,
            [this](const QString& text, const QStringList& image_uris, const QStringList& file_paths) {
        if (title_label_->text() == QStringLiteral("New session")) {
            QString title = text.simplified().left(56);
            if (title.isEmpty() && !file_paths.isEmpty()) {
                title = QFileInfo(file_paths.front()).fileName();
            }
            if (!title.isEmpty()) {
                title_label_->setText(title);
            }
        }
        chat_view_->beginUserAndAssistantTurn(text, image_uris, file_paths);
        chat_view_->composer()->setGenerating(true);
        if (acpActive()) {
            acp_client_->sendPrompt(text, image_uris);
        } else {
            bridge_->sendUserTurn(text, image_uris, file_paths);
        }
        if (web_server_) {
            web_server_->noteUserMessage(text, image_uris);
        }
    });
    connect(composer, &ComposerBar::steerMessage, this,
            [this](const QString& text, const QStringList& image_uris, const QStringList& file_paths) {
        if (acpActive()) {
            if (acp_client_->isPromptActive()) return; // one turn at a time over ACP
            chat_view_->beginUserAndAssistantTurn(text, image_uris, file_paths);
            chat_view_->composer()->setGenerating(true);
            acp_client_->sendPrompt(text, image_uris);
            return;
        }
        if (bridge_->steerUserTurn(text, image_uris, file_paths)) {
            chat_view_->queueSteeringMessage(text, image_uris, file_paths);
        } else {
            chat_view_->beginUserAndAssistantTurn(text, image_uris, file_paths);
            chat_view_->composer()->setGenerating(true);
        }
    });
    connect(composer, &ComposerBar::workingDirectoryChanged, bridge_, &AgentBridge::setWorkingDirectory);
    connect(composer, &ComposerBar::cancelRequested, this, [this]() {
        if (acpActive()) {
            acp_client_->cancelPrompt();
        } else {
            bridge_->cancelTurn();
        }
    });
    connect(chat_view_, &ChatView::cancelQueuedSteeringRequested, bridge_, &AgentBridge::cancelQueuedSteering);
    connect(composer, &ComposerBar::modelSelected, bridge_, &AgentBridge::setModel);
    connect(composer, &ComposerBar::refreshModelsRequested, bridge_, &AgentBridge::refreshModels);
    connect(composer, &ComposerBar::loadModelRequested, bridge_, &AgentBridge::loadModel);
    connect(composer, &ComposerBar::unloadModelRequested, bridge_, &AgentBridge::unloadModel);
    connect(composer, &ComposerBar::attachmentRejected, this, [this](const QString& reason) {
        showToast(reason, 4200);
    });
    connect(bridge_, &AgentBridge::modelActionFinished, composer, &ComposerBar::onModelActionFinished);
    connect(bridge_, &AgentBridge::modelActionFinished, this,
            [this](const QString& /*model*/, bool /*is_load*/, bool /*ok*/, const QString& /*error*/) {
        if (sidebar_) sidebar_->setModelLoadingState(QString(), false);
        if (telemetry_panel_) telemetry_panel_->setModelLoadingState(QString(), false);
        recomputeSelectedModelLoaded();
    });
    connect(composer, &ComposerBar::effortSelected, bridge_, &AgentBridge::setReasoningEffort);
    connect(composer, &ComposerBar::dreamRequested, bridge_, &AgentBridge::triggerDream);
    connect(composer, &ComposerBar::compactRequested, bridge_, &AgentBridge::triggerCompact);
    auto toggleRightPanel = [this]() {
        if (!diff_sidebar_) return;
        diff_sidebar_->setVisible(!diff_sidebar_->isVisible());
    };
    connect(composer, &ComposerBar::sessionDiffsClicked, this, toggleRightPanel);
    connect(sidebar_, &SidebarWidget::jobsPanelRequested, this, toggleRightPanel);
    connect(diff_sidebar_, &SessionDiffSidebarWidget::closeRequested, diff_sidebar_, &QWidget::hide);
    connect(diff_sidebar_, &SessionDiffSidebarWidget::killJobRequested, bridge_, &AgentBridge::killJob);
    connect(diff_sidebar_, &SessionDiffSidebarWidget::refreshJobsRequested, bridge_, &AgentBridge::refreshJobs);

    // Message actions (Edit / Retry)
    connect(chat_view_, &ChatView::editUserTurnRequested, this,
            [this](size_t user_turn_idx, const QString& new_text, const QStringList& image_uris) {
        if (user_turn_idx == 0 && !new_text.isEmpty()) {
            title_label_->setText(new_text.simplified().left(56));
        }
        chat_view_->composer()->setGenerating(true);
        bridge_->rewindAndSendUserTurn(user_turn_idx, new_text, image_uris);
    });
    connect(chat_view_, &ChatView::retryAssistantTurnRequested, this,
            [this](size_t user_turn_idx, const QString& user_text, const QStringList& image_uris) {
        chat_view_->composer()->setGenerating(true);
        bridge_->rewindAndSendUserTurn(user_turn_idx, user_text, image_uris);
    });

    // Bridge -> UI
    connect(bridge_, &AgentBridge::initialized, this,
            [this](const QString& model, const QString& effort, int used, int max_tok, double /*tps*/) {
        active_model_ = model;
        chat_view_->composer()->setActiveModel(model);
        chat_view_->composer()->setReasoningEffort(effort);
        chat_view_->composer()->setContextStats(used, max_tok);
        sidebar_->setModel(model);
        sidebar_->setContextStats(used, max_tok);
        updateTopBarContext(used, max_tok);
        recomputeSelectedModelLoaded();
    });

    connect(bridge_, &AgentBridge::threadsRefreshed, this, [this](const QVector<ThreadSummary>& threads) {
        sidebar_->setThreads(threads, bridge_->currentThreadId());
    });

    connect(bridge_, &AgentBridge::threadWorkingChanged, this,
            [this](const QString& thread_id, bool working) {
        if (sidebar_) sidebar_->setWorkingThreadId(working ? thread_id : QString());
    });

    connect(bridge_, &AgentBridge::cliSessionsChanged, this, [this](const CliSessionSnapshot& snap) {
        sidebar_->setCliOwnedThreads(snap.ownedThreadIds);
        updateCliOwnershipReadOnly();
        syncTrayWithCliIfIdle();
    });

    connect(bridge_, &AgentBridge::threadLoaded, this,
            [this](const QString& tid, const QString& title, const QVector<ChatMessageItem>& messages) {
        title_label_->setText(title.isEmpty() ? tid : title);
        sidebar_->setActiveThreadId(tid);
        chat_view_->loadMessages(messages);
        updateCliOwnershipReadOnly();
    });

    connect(bridge_, &AgentBridge::modelsRefreshed, this,
            [this](const QVector<ModelItem>& models, const QString& err) {
        last_models_ = models;
        if (active_model_.isEmpty() && bridge_) {
            active_model_ = bridge_->activeModel();
        }
        chat_view_->composer()->setModels(models, err);
        if (sidebar_ || telemetry_panel_) {
            bool any_loading = false;
            for (const auto& m : models) {
                if (m.status == QStringLiteral("loading")) {
                    const QString disp = m.displayName.isEmpty() ? m.id : m.displayName;
                    if (sidebar_) sidebar_->setModelLoadingState(disp, true, m.loadProgress);
                    if (telemetry_panel_) telemetry_panel_->setModelLoadingState(disp, true, m.loadProgress);
                    any_loading = true;
                    break;
                }
            }
            if (!any_loading) {
                if (sidebar_) sidebar_->setModelLoadingState(QString(), false);
                if (telemetry_panel_) telemetry_panel_->setModelLoadingState(QString(), false);
            }
        }
        recomputeSelectedModelLoaded();
    });

    connect(bridge_, &AgentBridge::jobsUpdated, this, [this](const QVector<JobSummary>& jobs) {
        sidebar_->setJobs(jobs);
        {
            int running = 0;
            for (const auto& j : jobs) {
                if (j.status == QLatin1String("running")) ++running;
            }
            if (chat_view_ && chat_view_->composer()) chat_view_->composer()->setJobsCount(running);
        }
        if (diff_sidebar_) {
            diff_sidebar_->setJobs(jobs);
            if (diff_sidebar_->diffs().isEmpty() && !diff_sidebar_->hasRunningJobs()) {
                diff_sidebar_->hide();
            }
        }
    });
    connect(bridge_, &AgentBridge::helpersUpdated, this, [this](const QVector<HelperSummary>& helpers) {
        if (sidebar_) sidebar_->setHelpers(helpers);
        if (chat_view_ && chat_view_->composer()) {
            int running = 0;
            for (const auto& h : helpers) {
                if (h.status == QLatin1String("starting") || h.status == QLatin1String("running") ||
                    h.status == QLatin1String("steering")) ++running;
            }
            chat_view_->composer()->setHelpersCount(running);
        }
    });
    connect(sidebar_, &SidebarWidget::helperStopRequested, bridge_, &AgentBridge::stopHelper);
    connect(sidebar_, &SidebarWidget::helpersRefreshRequested, bridge_, &AgentBridge::refreshHelpers);
    connect(bridge_, &AgentBridge::sessionDiffsChanged, this, [this](const QVector<ToolDiffItem>& diffs) {
        chat_view_->composer()->setSessionDiffs(diffs);
        if (diff_sidebar_) {
            diff_sidebar_->setDiffs(diffs);
            if (diffs.isEmpty() && !diff_sidebar_->hasRunningJobs()) {
                diff_sidebar_->hide();
            }
        }
    });
    connect(bridge_, &AgentBridge::modelChanged, this, [this](const QString& model) {
        active_model_ = model;
        chat_view_->composer()->setActiveModel(model);
        sidebar_->setModel(model);
        recomputeSelectedModelLoaded();
    });
    connect(bridge_, &AgentBridge::activeModalitiesChanged,
            chat_view_->composer(), &ComposerBar::setInputModalities);
    connect(bridge_, &AgentBridge::ttsAvailabilityChanged, this,
            [this](bool supported, const QString&) {
        chat_view_->setTtsSupported(supported);
    });
    connect(chat_view_, &ChatView::ttsRequested, bridge_, &AgentBridge::requestTtsSynthesis);
    connect(chat_view_, &ChatView::cancelTtsRequested, bridge_, &AgentBridge::cancelTtsSynthesis);
    connect(bridge_, &AgentBridge::ttsSynthesisReady, chat_view_, &ChatView::onTtsAudioReady);
    connect(bridge_, &AgentBridge::ttsSynthesisFailed, chat_view_, &ChatView::onTtsFailed);
    chat_view_->setTtsSupported(bridge_->ttsSupported());

    connect(bridge_, &AgentBridge::sttAvailabilityChanged, this,
            [this](bool supported, const QString&) {
        chat_view_->composer()->setSttSupported(supported);
    });
    connect(chat_view_->composer(), &ComposerBar::sttRequested, bridge_, &AgentBridge::requestSttTranscription);
    connect(chat_view_->composer(), &ComposerBar::cancelSttRequested, bridge_, &AgentBridge::cancelSttTranscription);
    connect(bridge_, &AgentBridge::sttTranscriptionReady, chat_view_->composer(), &ComposerBar::onSttTranscriptionReady);
    connect(bridge_, &AgentBridge::sttTranscriptionFailed, chat_view_->composer(), &ComposerBar::onSttTranscriptionFailed);
    chat_view_->composer()->setSttSupported(bridge_->sttSupported());
    connect(bridge_, &AgentBridge::effortChanged, chat_view_->composer(), &ComposerBar::setReasoningEffort);
    connect(bridge_, &AgentBridge::workingDirectoryUpdated, chat_view_->composer(), &ComposerBar::setWorkingDirectory);

    connect(bridge_, &AgentBridge::outsideWorkspaceConfirmRequested, this,
            [this](quint64 request_id, const QString& action, const QString& path, const QString& workspace) {
        if (in_dream_view_) {
            exitDreamView();
        }
        if (stack_ && stack_->currentWidget() != chat_view_) {
            stack_->setCurrentWidget(chat_view_);
        }
        chat_view_->onOutsideWorkspaceConfirmRequested(request_id, action, path, workspace);
    });
    connect(chat_view_, &ChatView::outsideWorkspaceConfirmResolved, this,
            [this](quint64 request_id, bool approved, bool allow_in_thread) {
        if (web_server_) {
            web_server_->noteConfirmResolved(
                request_id, approved,
                allow_in_thread ? QStringLiteral("thread") : QStringLiteral("call"));
        }
        bridge_->resolveOutsideWorkspaceConfirm(
            request_id,
            approved,
            allow_in_thread ? ciel::OutsideWorkspaceScope::Thread : ciel::OutsideWorkspaceScope::Call);
    });

    connect(bridge_, &AgentBridge::promptProgress, this, [this](int processed, int total, int cache) {
        chat_view_->onPromptProgress(processed, total, cache);
        if (tray_backend_) {
            tray_backend_->onPrefillProgress(processed, total, cache);
        }
        updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"));
    });
    connect(bridge_, &AgentBridge::compactStarted, this, [this](const QString& reason) {
        chat_view_->onCompactStart(reason);
        updateTrayActivity(OrbState::Compacting, QStringLiteral("Compacting"), reason);
    });
    connect(bridge_, &AgentBridge::compactToken, this, [this]() {
        chat_view_->onCompactToken();
        if (tray_backend_) {
            tray_backend_->onTokenChunk();
        }
    });
    connect(bridge_, &AgentBridge::compactEnded, this, [this]() {
        chat_view_->onCompactEnd();
        if (tray_turn_active_) {
            updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"));
        } else {
            syncTrayWithCliIfIdle();
        }
    });
    connect(bridge_, &AgentBridge::compacted, this,
            [this](const QString& summary, const QString& reason, int covered_count, const QString& compacted_at) {
        chat_view_->onCompacted(summary, reason, covered_count, compacted_at);
    });
    connect(bridge_, &AgentBridge::steeringApplied, chat_view_, &ChatView::onSteeringApplied);
    connect(bridge_, &AgentBridge::steeringApplied, this,
            [this](const QString& text, const QStringList& image_uris) {
        if (web_server_) {
            web_server_->noteSteeringApplied(text, image_uris);
        }
    });
    connect(bridge_, &AgentBridge::systemEventReceived, chat_view_, &ChatView::onSystemEvent);
    connect(bridge_, &AgentBridge::dreamStarted, this, [this]() {
        chat_view_->onDreamStart();
        if (dream_view_) {
            dream_view_->setDreamingActive(true);
            dream_view_->setStatusText(QStringLiteral("Consolidating episodic memories..."));
        }
        if (!quick_ask_active_) {
            updateTrayActivity(OrbState::Dreaming, QStringLiteral("Dreaming"));
        }
    });
    connect(bridge_, &AgentBridge::dreamStatus, this, [this](const QString& status) {
        chat_view_->onDreamStatus(status);
        if (dream_view_) {
            dream_view_->setStatusText(status);
        }
        if (!quick_ask_active_ && tray_state_ == OrbState::Dreaming) {
            updateTrayActivity(OrbState::Dreaming, QStringLiteral("Dreaming"), status);
        }
    });
    connect(bridge_, &AgentBridge::dreamToken, this, [this]() {
        chat_view_->onDreamToken();
        if (dream_view_) {
            dream_view_->pulseDreamToken();
        }
        if (!quick_ask_active_ && tray_backend_) {
            tray_backend_->onTokenChunk();
        }
    });
    connect(bridge_, &AgentBridge::dreamEnded, this, [this]() {
        chat_view_->onDreamEnd();
        if (dream_view_) {
            dream_view_->setDreamingActive(false);
        }
        if (quick_ask_active_) {
            return;
        }
        if (tray_turn_active_) {
            updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"));
        } else {
            syncTrayWithCliIfIdle();
        }
    });
    connect(bridge_, &AgentBridge::dreamViewReady, this, &MainWindow::enterDreamView);
    connect(bridge_, &AgentBridge::reasoningDelta, this, [this](const QString& delta) {
        chat_view_->onReasoningDelta(delta);
        if (tray_backend_) {
            tray_backend_->onTokenChunk();
        }
        updateTrayActivity(OrbState::Reasoning, QStringLiteral("Thinking"));
    });
    connect(bridge_, &AgentBridge::reasoningCleared, chat_view_, &ChatView::onReasoningCleared);
    connect(bridge_, &AgentBridge::toolStarted, this,
            [this](qulonglong call_idx, const QString& description, const QString& command) {
        chat_view_->onToolStart(call_idx, description, command);
        if (tray_backend_) {
            tray_backend_->onTokenChunk();
        }
        if (bridge_->isDreaming() || (!tray_turn_active_ && tray_state_ == OrbState::Dreaming)) {
            updateTrayActivity(OrbState::Dreaming, QStringLiteral("Dreaming"), description);
        } else {
            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Tool calling"), description);
        }
    });
    connect(bridge_, &AgentBridge::toolUpdated, this,
            [this](qulonglong call_idx, const QString& description, const QString& command) {
        chat_view_->onToolUpdate(call_idx, description, command);
        if (tray_backend_) {
            tray_backend_->onTokenChunk();
        }
        if (bridge_->isDreaming() && tray_state_ == OrbState::Dreaming) {
            updateTrayActivity(OrbState::Dreaming, QStringLiteral("Dreaming"), description);
        } else if (tray_state_ == OrbState::ToolCalling) {
            updateTrayActivity(OrbState::ToolCalling, QStringLiteral("Tool calling"), description);
        }
    });
    connect(bridge_, &AgentBridge::toolOutput, this,
            [this](qulonglong call_idx, const QString& chunk) {
        chat_view_->onToolOutput(call_idx, chunk);
        if (tray_backend_) {
            tray_backend_->onTokenChunk();
        }
    });
    connect(bridge_, &AgentBridge::toolDiffs, chat_view_, &ChatView::onToolDiffs);
    connect(bridge_, &AgentBridge::toolEnded, chat_view_, &ChatView::onToolEnd);
    connect(bridge_, &AgentBridge::proseStarted, this, [this]() {
        chat_view_->onProseStart();
        updateTrayActivity(OrbState::Streaming, QStringLiteral("Generating"));
    });
    connect(bridge_, &AgentBridge::proseDelta, this, [this](const QString& delta) {
        chat_view_->onProseDelta(delta);
        if (tray_backend_) {
            tray_backend_->onTokenChunk();
        }
        if (tray_state_ != OrbState::Streaming) {
            updateTrayActivity(OrbState::Streaming, QStringLiteral("Generating"));
        }
    });
    connect(bridge_, &AgentBridge::proseEnded, chat_view_, &ChatView::onProseEnd);

    connect(bridge_, &AgentBridge::turnStarted, this, [this]() {
        tray_turn_active_ = true;
        chat_view_->beginSystemEventTurn();
        chat_view_->composer()->setGenerating(true);
        updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"));
    });
    connect(bridge_, &AgentBridge::turnFinished, this, [this](double tps) {
        tray_turn_active_ = false;
        chat_view_->onTurnFinished(tps);
        chat_view_->composer()->setGenerating(false);
        syncTrayWithCliIfIdle();
    });
    connect(bridge_, &AgentBridge::turnNotificationRequested, this, [this](const QString& body) {
        const QString fallback = title_label_->text().isEmpty()
            ? QStringLiteral("Response ready")
            : title_label_->text();
        const QString summary = !body.isEmpty() ? body : fallback;
        const QString tid = bridge_ ? bridge_->currentThreadId() : QString();

        // If a remote WebUI client is connected and currently in the background,
        // push the notification to that client and pause the desktop notification.
        if (web_server_ && web_server_->hasBackgroundClient()) {
            web_server_->sendPushNotification(
                QStringLiteral("Ciel Studio"),
                summary,
                QStringLiteral("turn"),
                tid);
            return;
        }

        // Defer system bell so platform audio wake-up never stalls the final render frame.
        QTimer::singleShot(0, this, []() { QApplication::beep(); });
        if (!isActiveWindow()) {
            QApplication::alert(this, 0);
            sendDesktopNotification(
                QStringLiteral("Ciel Studio"),
                summary,
                QStringLiteral("normal"),
                {
                    {QStringLiteral("open"), QStringLiteral("Open in Ciel")},
                    {QStringLiteral("dismiss"), QStringLiteral("Dismiss")},
                },
                [this, tid](const QString& chosen) {
                    if (chosen == QLatin1String("open")) {
                        if (!tid.isEmpty()) {
                            openThreadById(tid);
                        } else {
                            raiseAndActivate();
                        }
                    }
                });
        }
    });

    connect(bridge_, &AgentBridge::statusMessage, this, [this](const QString& status) {
        showToast(status, 2600);
    });
    connect(bridge_, &AgentBridge::noticeMessage, this, [this](const QString& notice) {
        showToast(notice, 3800);
    });
    connect(bridge_, &AgentBridge::errorMessage, this, [this](const QString& err) {
        chat_view_->onErrorNotice(err);
        showToast(err, 5000);
    });

    connect(bridge_, &AgentBridge::statsUpdated, this,
            [this](int used, int max_tok, int /*cache*/, double /*tps*/) {
        chat_view_->composer()->setContextStats(used, max_tok);
        sidebar_->setContextStats(used, max_tok);
        updateTopBarContext(used, max_tok);
    });
}

void MainWindow::updateTopBarContext(int used_tokens, int max_tokens) {
    ctx_used_ = used_tokens;
    ctx_max_ = max_tokens;
    if (!ctx_readout_ || !ctx_bar_ || !ctx_pct_label_) return;
    if (max_tokens <= 0 || (stack_ && stack_->currentWidget() != chat_view_)) {
        ctx_readout_->hide();
        return;
    }
    const int pct = std::clamp(
        static_cast<int>(std::lround((static_cast<double>(used_tokens) * 100.0) / static_cast<double>(max_tokens))),
        0, 100);
    ctx_bar_->setValue(pct);
    ctx_pct_label_->setText(QStringLiteral("%1%").arg(pct));
    ctx_readout_->setToolTip(QStringLiteral("Context: %1 / %2 tokens (%3%)")
                                 .arg(used_tokens).arg(max_tokens).arg(pct));
    const auto& pal = theme_->palette();
    const QColor fill_col = (pct >= 80) ? pal.reasoningColor : pal.accent;
    ctx_bar_->setStyleSheet(QStringLiteral(
        "QProgressBar { background: %1; border: none; border-radius: 3px; }"
        "QProgressBar::chunk { background: %2; border-radius: 3px; }")
        .arg(pal.border.name(), fill_col.name()));
    ctx_readout_->show();
}

void MainWindow::updateTrayActivity(OrbState state, const QString& label, const QString& detail) {
    tray_state_ = state;
    if (tray_backend_) {
        tray_backend_->setActivity(state, label, detail);
    }
    if (quick_ask_popup_ && !quick_ask_active_) {
        quick_ask_popup_->setHostActivity(state, label, detail);
    }
}

void MainWindow::syncTrayWithCliIfIdle() {
    if (tray_turn_active_ || quick_ask_active_ || (bridge_ && bridge_->isDreaming())) {
        return;
    }
    if (!bridge_) {
        updateTrayActivity(OrbState::Resting, QStringLiteral("Idle"));
        return;
    }
    const auto snap = bridge_->cliSessionSnapshot();
    if (!snap.anyBusy) {
        updateTrayActivity(OrbState::Resting, QStringLiteral("Idle"));
        return;
    }
    const QString st = snap.state.toLower();
    if (st == QStringLiteral("streaming")) {
        updateTrayActivity(OrbState::Streaming, QStringLiteral("CLI responding"), snap.detail);
    } else if (st == QStringLiteral("reasoning")) {
        updateTrayActivity(OrbState::Reasoning, QStringLiteral("CLI reasoning"), snap.detail);
    } else if (st == QStringLiteral("tool")) {
        updateTrayActivity(OrbState::ToolCalling, QStringLiteral("CLI tool"), snap.detail);
    } else {
        updateTrayActivity(OrbState::Prefill, QStringLiteral("CLI working"), snap.detail);
    }
}

void MainWindow::updateCliOwnershipReadOnly() {
    if (!chat_view_ || !chat_view_->composer()) return;
    if (!bridge_) {
        chat_view_->composer()->setReadOnlyReason(QString());
        return;
    }
    const QString tid = bridge_->currentThreadId();
    if (!tid.isEmpty() && bridge_->isThreadOwnedByCli(tid)) {
        chat_view_->composer()->setReadOnlyReason(QStringLiteral("Owned by CLI — read-only"));
    } else {
        chat_view_->composer()->setReadOnlyReason(QString());
    }
}

void MainWindow::restoreTrayAfterQuickAsk() {
    quick_ask_active_ = false;
    quick_ask_request_id_ = 0;
    if (tray_turn_active_) {
        updateTrayActivity(OrbState::Prefill, QStringLiteral("Prefilling"));
    } else if (bridge_ && bridge_->isDreaming()) {
        updateTrayActivity(OrbState::Dreaming, QStringLiteral("Dreaming"));
    } else {
        syncTrayWithCliIfIdle();
    }
}

void MainWindow::handleNewChat() {
    stack_->setCurrentWidget(chat_view_);
    title_label_->setText(QStringLiteral("New session"));
    bridge_->resetConversation();
    chat_view_->composer()->setReadOnlyReason(QString());
    chat_view_->composer()->setGenerating(false);
    chat_view_->showEmptyState();
    if (web_server_) {
        web_server_->setThreadLoaded(QString(), QString(), QJsonArray{});
    }
}

void MainWindow::openThreadById(const QString& thread_id) {
    raiseAndActivate();
    const QString tid = thread_id.trimmed();
    if (tid.isEmpty()) return;
    if (in_dream_view_) {
        exitDreamView();
    }
    stack_->setCurrentWidget(chat_view_);
    if (bridge_ && bridge_->currentThreadId() == tid) {
        chat_view_->composer()->focusInput();
        return;
    }
    bridge_->resumeThread(tid);
}

void MainWindow::raiseAndActivate() {
    if (in_dream_view_) {
        exitDreamView();
    }
    if (isMinimized()) {
        showNormal();
    } else if (!isVisible()) {
        show();
    }
    raise();
    activateWindow();
}

void MainWindow::handleOpenSettings() {
    settings_page_->loadConfig(bridge_->config());
    stack_->setCurrentWidget(settings_page_);
    if (top_bar_) top_bar_->hide();
    if (ctx_readout_) ctx_readout_->hide();
}

bool MainWindow::acpActive() const {
    return acp_client_ && acp_client_->isRunning() && acp_client_->isHandshakeDone();
}

void MainWindow::updateAcpChip() {
    if (!chat_view_ || !chat_view_->composer()) return;
    ComposerBar* composer = chat_view_->composer();

    int enabled_count = 0;
    for (const auto& profile : acp_profiles_) {
        if (profile.enabled && !profile.command.empty()) {
            ++enabled_count;
        }
    }

    if (acp_client_ && acp_client_->isRunning()) {
        if (acp_client_->isHandshakeDone()) {
            const QString name = acp_client_->agentName().isEmpty()
                ? QStringLiteral("agent")
                : acp_client_->agentName();
            composer->setAcpState(
                true,
                QStringLiteral("acp: %1 \u25cf").arg(name),
                QStringLiteral("Connected to %1 — click to stop").arg(name));
        } else {
            composer->setAcpState(
                true,
                QStringLiteral("acp: connecting…"),
                QStringLiteral("Connecting to ACP agent — click to cancel"));
        }
        return;
    }

    if (enabled_count > 0) {
        composer->setAcpState(
            true,
            QStringLiteral("acp: %1").arg(enabled_count),
            QStringLiteral("Launch an external ACP agent"));
    } else {
        composer->setAcpState(false, QStringLiteral("acp"), QStringLiteral("External ACP agents"));
    }
}

void MainWindow::handleAcpButton() {
    if (acp_client_ && acp_client_->isRunning()) {
        stopAcpAgent();
        return;
    }
    QMenu menu(this);
    bool any_enabled = false;
    for (const auto& profile : acp_profiles_) {
        if (!profile.enabled || profile.command.empty()) continue;
        any_enabled = true;
        const QString label = QString::fromStdString(profile.name);
        QAction* action = menu.addAction(label);
        connect(action, &QAction::triggered, this, [this, profile]() {
            startAcpAgent(profile);
        });
    }
    if (!any_enabled) {
        updateAcpChip();
        return;
    }
    menu.addSeparator();
    QAction* manage = menu.addAction(QStringLiteral("Manage agents..."));
    connect(manage, &QAction::triggered, this, [this]() {
        handleOpenSettings();
        settings_page_->setActiveSection(SettingsPage::Section::AcpAgents);
    });
    if (chat_view_ && chat_view_->composer() && chat_view_->composer()->acpButton()) {
        QPushButton* anchor = chat_view_->composer()->acpButton();
        const QSize hint = menu.sizeHint();
        const QPoint top_left = anchor->mapToGlobal(QPoint(0, -hint.height() - 4));
        menu.exec(top_left);
    } else {
        menu.exec(QCursor::pos());
    }
}

void MainWindow::startAcpAgent(const ciel::AcpAgentProfile& profile) {
    if (acp_client_) {
        acp_client_->stop();
        acp_client_->deleteLater();
        acp_client_ = nullptr;
    }
    acp_tool_index_.clear();
    acp_tool_counter_ = 0;
    acp_client_ = new AcpClient(this);
    wireAcpClient(acp_client_);
    acp_client_->start(profile);
    updateAcpChip();
}

void MainWindow::stopAcpAgent() {
    if (acp_client_) {
        acp_client_->stop();
    }
    updateAcpChip();
}

void MainWindow::wireAcpClient(AcpClient* client) {
    connect(client, &AcpClient::connected, this,
            [this](const QString& agent_name, const QString& agent_version, const QJsonObject&) {
        Q_UNUSED(agent_version);
        updateAcpChip();
        showToast(QStringLiteral("Connected to %1").arg(agent_name));
    });
    connect(client, &AcpClient::disconnected, this, [this](int, const QString& reason) {
        updateAcpChip();
        if (chat_view_ && chat_view_->composer()) {
            chat_view_->composer()->setGenerating(false);
        }
        showToast(QStringLiteral("ACP agent disconnected: %1").arg(reason));
    });
    connect(client, &AcpClient::proseDelta, chat_view_, &ChatView::onProseDelta);
    connect(client, &AcpClient::reasoningDelta, chat_view_, &ChatView::onReasoningDelta);
    connect(client, &AcpClient::toolCallStarted, this,
            [this](const QString& tool_call_id, const QString& title, const QString& kind, const QJsonObject&) {
        if (!acp_tool_index_.contains(tool_call_id)) {
            acp_tool_index_.insert(tool_call_id, acp_tool_counter_++);
        }
        chat_view_->onToolStart(acp_tool_index_.value(tool_call_id), title, kind);
    });
    connect(client, &AcpClient::toolCallUpdated, this,
            [this](const QString& tool_call_id, const QString& status, const QJsonArray& content, const QJsonObject&) {
        if (!acp_tool_index_.contains(tool_call_id)) return;
        const qulonglong idx = acp_tool_index_.value(tool_call_id);
        QString output;
        for (const auto& item : content) {
            if (item.isObject() && item.toObject().contains("text")) {
                if (!output.isEmpty()) output += QLatin1Char('\n');
                output += item.toObject().value("text").toString();
            }
        }
        if (!output.isEmpty()) {
            chat_view_->onToolOutput(idx, output);
        }
        if (status == QLatin1String("completed") || status == QLatin1String("failed")) {
            chat_view_->onToolEnd(idx, status == QLatin1String("completed"));
        }
    });
    connect(client, &AcpClient::permissionRequested, this,
            [this, client](const QString& request_id, const QString& title, const QJsonArray& options) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(QStringLiteral("Permission request"));
        box.setText(QStringLiteral("Agent %1 wants to run:").arg(client->agentName()));
        box.setInformativeText(title.isEmpty() ? request_id : title);
        QHash<QString, QString> name_to_option;
        for (const auto& option : options) {
            if (!option.isObject()) continue;
            const QJsonObject obj = option.toObject();
            const QString name = obj.value("name").toString();
            const QString option_id = obj.value("optionId").toString();
            if (name.isEmpty() || option_id.isEmpty()) continue;
            name_to_option.insert(name, option_id);
            box.addButton(name, option_id == QLatin1String("reject_once")
                                     ? QMessageBox::RejectRole
                                     : QMessageBox::AcceptRole);
        }
        box.setEscapeButton(box.buttons().isEmpty() ? nullptr : box.buttons().first());
        box.exec();
        QAbstractButton* clicked = box.clickedButton();
        QString chosen;
        if (clicked) {
            chosen = name_to_option.value(clicked->text());
        }
        if (chosen.isEmpty()) {
            // Dialog dismissed: deny if possible, otherwise pick the first reject option.
            for (auto it = name_to_option.cbegin(); it != name_to_option.cend(); ++it) {
                if (it.value() == QLatin1String("reject_once")) {
                    chosen = it.value();
                    break;
                }
            }
        }
        if (!chosen.isEmpty()) {
            client->respondToPermission(request_id, chosen);
        }
    });
    connect(client, &AcpClient::promptFinished, this,
            [this](const QString& stop_reason) {
        if (chat_view_ && chat_view_->composer()) {
            chat_view_->composer()->setGenerating(false);
        }
        chat_view_->onTurnFinished(0.0);
        if (stop_reason == QLatin1String("cancelled")) {
            showToast(QStringLiteral("Turn cancelled"));
        }
    });
    connect(client, &AcpClient::errorOccurred, this, [this](const QString& message) {
        if (chat_view_) {
            chat_view_->onErrorNotice(message);
        }
        showToast(message);
    });
}

void MainWindow::handleBackFromSettings() {
    stack_->setCurrentWidget(chat_view_);
    if (top_bar_) top_bar_->show();
    updateTopBarContext(ctx_used_, ctx_max_);
    chat_view_->composer()->focusInput();
}

void MainWindow::handleToggleSidebar() {
    const bool next_visible = !sidebar_->isVisible();
    user_collapsed_sidebar_ = !next_visible;
    sidebar_->setVisible(next_visible);
    if (stack_->currentWidget() == chat_view_) {
        chat_view_->composer()->focusInput();
    }
}

void MainWindow::handleConfigApplied(const ciel::Config& cfg) {
    const bool hide = cfg.hide_sidebar_by_default;
    user_collapsed_sidebar_ = hide;
    auto_collapsed_ = false;
    sidebar_->setVisible(!hide);
    acp_profiles_ = cfg.acp_agents; // std::vector copy
    updateAcpChip();
    applyWatchDaemonSetting(cfg.run_watch_daemon);
    applyQuickAskSettings(cfg);
    applyWebServerSettings(cfg);

    const bool show_telemetry = (cfg.provider != "openai");
    if (sidebar_) {
        sidebar_->setTelemetryVisible(show_telemetry);
    }
    if (telemetry_panel_) {
        telemetry_panel_->onConfigUpdated(cfg);
        if (!show_telemetry) {
            telemetry_panel_->hide();
        }
    }
}

void MainWindow::applyWebServerSettings(const ciel::Config& cfg) {
    if (!web_server_) {
        return;
    }
    if (!cfg.web_server_enabled) {
        web_server_->stop();
        if (settings_page_) {
            settings_page_->setWebServerUrls({}, false);
        }
        return;
    }
    QString err;
    const bool ok = web_server_->start(
        cfg.web_server_port > 0 ? cfg.web_server_port : 8920,
        QString::fromStdString(cfg.web_server_pin),
        &err);
    if (!ok) {
        showToast(QStringLiteral("Remote Web Server failed: %1").arg(err), 5000);
        if (settings_page_) {
            settings_page_->setWebServerUrls({}, false);
        }
        return;
    }
    const QStringList urls = web_server_->localNetworkUrls();
    if (settings_page_) {
        settings_page_->setWebServerUrls(urls, true);
    }
}

void MainWindow::wireWebServer() {
    if (!web_server_ || !bridge_) {
        return;
    }

    const QUrl katex_url = MarkdownRenderer::katexBaseUrl();
    if (katex_url.isLocalFile()) {
        web_server_->setKatexDir(katex_url.toLocalFile());
    }

    WebServerHandlers handlers;
    handlers.sendMessage = [this](const QString& text, bool steer, const QStringList& images) {
        if (!bridge_) return;
        if (steer && bridge_->isBusy()) {
            bridge_->steerUserTurn(text, images);
        } else {
            if (chat_view_) {
                chat_view_->beginUserAndAssistantTurn(text, images);
            }
            if (web_server_) {
                web_server_->noteUserMessage(text, images);
            }
            bridge_->sendUserTurn(text, images);
        }
    };
    handlers.editUserTurn = [this](int turnIdx, const QString& text, const QStringList& images) {
        if (!bridge_ || bridge_->isBusy()) return;
        if (turnIdx == 0 && !text.isEmpty() && title_label_) {
            title_label_->setText(text.simplified().left(56));
        }
        // Drop the edited turn and everything after it from the remote mirror,
        // then rewind the agent and re-run the turn (Qt GUI edit/retry parity).
        if (web_server_) web_server_->truncateFromUserTurn(turnIdx);
        bridge_->rewindAndSendUserTurn(static_cast<size_t>(turnIdx), text, images);
        if (web_server_) web_server_->noteUserMessage(text, images);
    };
    handlers.cancelTurn = [this]() {
        if (bridge_) bridge_->cancelTurn();
    };
    handlers.newChat = [this]() {
        handleNewChat();
    };
    handlers.selectThread = [this](const QString& threadId) {
        if (bridge_) bridge_->resumeThread(threadId);
    };
    handlers.deleteThread = [this](const QString& threadId) {
        if (bridge_) bridge_->deleteThread(threadId);
    };
    handlers.setModel = [this](const QString& modelId) {
        if (bridge_) bridge_->setModel(modelId);
    };
    handlers.setEffort = [this](const QString& effort) {
        if (bridge_) bridge_->setReasoningEffort(effort);
    };
    handlers.killJob = [this](int jobId) {
        if (bridge_) bridge_->killJob(jobId);
    };
    handlers.resolveConfirm = [this](quint64 requestId, bool approved, const QString& scopeStr) {
        if (!bridge_) return;
        const bool allow_in_thread =
            (scopeStr == QLatin1String("session") || scopeStr == QLatin1String("thread"));
        if (chat_view_) {
            chat_view_->resolveOutsideWorkspaceConfirmFromRemote(requestId, approved, allow_in_thread);
        }
        const ciel::OutsideWorkspaceScope scope = allow_in_thread
            ? ciel::OutsideWorkspaceScope::Thread
            : ciel::OutsideWorkspaceScope::Call;
        bridge_->resolveOutsideWorkspaceConfirm(requestId, approved, scope);
    };
    handlers.refreshThreads = [this]() {
        if (bridge_) bridge_->refreshThreads();
    };
    handlers.refreshJobs = [this]() {
        if (bridge_) bridge_->refreshJobs();
    };
    web_server_->setHandlers(std::move(handlers));

    connect(web_server_, &WebServer::stateChanged, this, [this](bool running, quint16) {
        if (settings_page_) {
            settings_page_->setWebServerUrls(running ? web_server_->localNetworkUrls() : QStringList{}, running);
        }
    });

    connect(bridge_, &AgentBridge::initialized, this,
            [this](const QString& model, const QString& effort, int used, int max_tok, double tps) {
        web_server_->setInitialized(model, effort, used, max_tok, tps);
    });
    connect(bridge_, &AgentBridge::turnStarted, this, [this]() {
        web_server_->noteTurnStarted();
    });
    connect(bridge_, &AgentBridge::turnFinished, this, [this](double tps) {
        web_server_->noteTurnFinished(tps);
    });
    connect(bridge_, &AgentBridge::proseStarted, this, [this]() {
        web_server_->noteProseStarted();
    });
    connect(bridge_, &AgentBridge::proseDelta, this, [this](const QString& delta) {
        web_server_->noteProseDelta(delta);
    });
    connect(bridge_, &AgentBridge::proseEnded, this, [this]() {
        web_server_->noteProseEnded();
    });
    connect(bridge_, &AgentBridge::reasoningDelta, this, [this](const QString& delta) {
        web_server_->noteReasoningDelta(delta);
    });
    connect(bridge_, &AgentBridge::reasoningCleared, this, [this]() {
        web_server_->noteReasoningCleared();
    });
    connect(bridge_, &AgentBridge::toolStarted, this,
            [this](qulonglong idx, const QString& desc, const QString& cmd) {
        web_server_->noteToolStarted(idx, desc, cmd);
    });
    connect(bridge_, &AgentBridge::toolUpdated, this,
            [this](qulonglong idx, const QString& desc, const QString& cmd) {
        web_server_->noteToolUpdated(idx, desc, cmd);
    });
    connect(bridge_, &AgentBridge::toolOutput, this, [this](qulonglong idx, const QString& chunk) {
        web_server_->noteToolOutput(idx, chunk);
    });
    connect(bridge_, &AgentBridge::toolEnded, this, [this](qulonglong idx, bool ok) {
        web_server_->noteToolEnded(idx, ok);
    });
    connect(bridge_, &AgentBridge::promptProgress, this, [this](int p, int t, int c) {
        web_server_->notePromptProgress(p, t, c);
    });
    connect(bridge_, &AgentBridge::statsUpdated, this, [this](int used, int max_tok, int cache, double tps) {
        web_server_->noteStatsUpdated(used, max_tok, cache, tps);
    });
    connect(bridge_, &AgentBridge::threadsRefreshed, this, [this](const QVector<ThreadSummary>& threads) {
        QJsonArray arr;
        for (const auto& t : threads) {
            arr.append(QJsonObject{
                {QStringLiteral("id"), t.id},
                {QStringLiteral("timestampLabel"), t.timestampLabel},
                {QStringLiteral("firstMessage"), t.firstMessage},
                {QStringLiteral("displayLabel"), t.displayLabel}
            });
        }
        web_server_->setThreads(arr);
    });
    connect(bridge_, &AgentBridge::threadLoaded, this,
            [this](const QString& id, const QString& title, const QVector<ChatMessageItem>& msgs) {
        QJsonArray arr;
        for (const auto& m : msgs) {
            QJsonArray evs;
            for (const auto& ev : m.reactEvents) {
                evs.append(QJsonObject{
                    {QStringLiteral("isTool"), ev.isTool},
                    {QStringLiteral("timestamp"), ev.timestamp},
                    {QStringLiteral("title"), ev.title},
                    {QStringLiteral("command"), ev.command},
                    {QStringLiteral("output"), ev.output},
                    {QStringLiteral("ok"), ev.ok}
                });
            }
            QJsonArray imgs;
            for (const QString& img : m.images) {
                if (img.startsWith(QLatin1String("data:image/"))) {
                    imgs.append(img);
                    continue;
                }
                // Resumed threads reference stored attachments by local path;
                // re-encode them inline so remote clients can render them.
                QFile img_file(img);
                if (!img_file.open(QIODevice::ReadOnly)) continue;
                const QByteArray raw = img_file.readAll();
                QByteArray mime;
                if (raw.startsWith("\x89PNG\r\n\x1a\n")) {
                    mime = "image/png";
                } else if (raw.size() > 3 && static_cast<unsigned char>(raw[0]) == 0xFF
                           && static_cast<unsigned char>(raw[1]) == 0xD8) {
                    mime = "image/jpeg";
                } else if (raw.startsWith("GIF8")) {
                    mime = "image/gif";
                } else if (raw.size() > 12 && raw.mid(8, 4) == "WEBP") {
                    mime = "image/webp";
                }
                if (mime.isEmpty()) continue; // unknown format: skip rather than guess
                imgs.append(QStringLiteral("data:%1;base64,%2")
                                .arg(QString::fromLatin1(mime), QString::fromLatin1(raw.toBase64())));
            }
            arr.append(QJsonObject{
                {QStringLiteral("role"), m.role},
                {QStringLiteral("text"), m.text},
                {QStringLiteral("summaryEvent"), m.summaryEvent},
                {QStringLiteral("events"), evs},
                {QStringLiteral("images"), imgs},
                {QStringLiteral("tps"), m.tps}
            });
        }
        web_server_->setThreadLoaded(id, title, arr);
    });
    connect(bridge_, &AgentBridge::threadDeletedActive, this, [this]() {
        web_server_->noteThreadDeletedActive();
    });
    connect(bridge_, &AgentBridge::modelsRefreshed, this,
            [this](const QVector<ModelItem>& models, const QString& error) {
        QJsonArray arr;
        for (const auto& m : models) {
            arr.append(QJsonObject{
                {QStringLiteral("id"), m.id},
                {QStringLiteral("displayName"), m.displayName.isEmpty() ? m.id : m.displayName},
                {QStringLiteral("isLoaded"), m.isLoaded},
                {QStringLiteral("contextLength"), m.contextLength}
            });
        }
        web_server_->setModels(arr, error);
    });
    connect(bridge_, &AgentBridge::modelChanged, this, [this](const QString& model) {
        web_server_->setActiveModel(model);
    });
    connect(bridge_, &AgentBridge::effortChanged, this, [this](const QString& effort) {
        web_server_->setReasoningEffort(effort);
    });
    connect(bridge_, &AgentBridge::jobsUpdated, this, [this](const QVector<JobSummary>& jobs) {
        QJsonArray arr;
        for (const auto& j : jobs) {
            arr.append(QJsonObject{
                {QStringLiteral("id"), j.id},
                {QStringLiteral("description"), j.description},
                {QStringLiteral("command"), j.command},
                {QStringLiteral("status"), j.status},
                {QStringLiteral("ok"), j.ok},
                {QStringLiteral("elapsedSeconds"), j.elapsedSeconds}
            });
        }
        web_server_->setJobs(arr);
    });
    connect(bridge_, &AgentBridge::outsideWorkspaceConfirmRequested, this,
            [this](quint64 req_id, const QString& action, const QString& path, const QString& workspace) {
        web_server_->noteConfirmRequested(req_id, action, path, workspace);
        if (web_server_->hasBackgroundClient()) {
            const QString target = QFileInfo(path).fileName().isEmpty() ? path : QFileInfo(path).fileName();
            web_server_->sendPushNotification(
                QStringLiteral("Permission required"),
                QStringLiteral("Allow outside-workspace %1 on %2?").arg(action, target),
                QStringLiteral("confirm"),
                bridge_ ? bridge_->currentThreadId() : QString());
        }
    });
    connect(bridge_, &AgentBridge::statusMessage, this, [this](const QString& s) {
        web_server_->noteStatusMessage(s);
    });
    connect(bridge_, &AgentBridge::noticeMessage, this, [this](const QString& n) {
        web_server_->noteNoticeMessage(n);
    });
    connect(bridge_, &AgentBridge::errorMessage, this, [this](const QString& e) {
        web_server_->noteErrorMessage(e);
    });
    connect(bridge_, &AgentBridge::dreamStarted, this, [this]() {
        web_server_->noteDreamStarted();
    });
    connect(bridge_, &AgentBridge::dreamStatus, this, [this](const QString& status) {
        web_server_->noteDreamStatus(status);
    });
    connect(bridge_, &AgentBridge::dreamEnded, this, [this]() {
        web_server_->noteDreamEnded();
    });
    // AgentBridge::dreamToken only drives desktop shimmer timing; omit from SSE to avoid LAN noise.
}

void MainWindow::applyQuickAskSettings(const ciel::Config& cfg) {
    if (quick_ask_popup_) {
        quick_ask_popup_->setPosition(QString::fromStdString(cfg.quick_ask_position));
        quick_ask_popup_->setPinned(cfg.quick_ask_pinned);
    }
    if (!global_shortcut_) {
        return;
    }
    global_shortcut_->setShortcut(QString::fromStdString(cfg.quick_ask_shortcut));
    global_shortcut_->setEnabled(cfg.quick_ask_enabled);
}

void MainWindow::toggleQuickAsk() {
    if (!quick_ask_popup_) {
        return;
    }
    if (quick_ask_popup_->isVisible()) {
        quick_ask_popup_->dismiss();
    } else {
        last_ui_activity_tp_ = std::chrono::steady_clock::now();
        const bool auto_attach = bridge_ ? bridge_->config().quick_ask_auto_attach_screen : false;
        quick_ask_popup_->present(auto_attach);
    }
}

void MainWindow::openQuickAskInThread(const QString& prompt,
                                      const QStringList& image_data_uris,
                                      const QStringList& attached_files,
                                      const QString& /*response_text*/) {
    QString promoted_tid;
    if (bridge_) {
        bridge_->suppressQuickAskAutoResume();
        promoted_tid = bridge_->promoteQuickAskSessionToThread();
    }
    if (!promoted_tid.isEmpty()) {
        if (bridge_) {
            bridge_->refreshThreads();
        }
        openThreadById(promoted_tid);
        return;
    }
    raiseAndActivate();
    handleNewChat();
    if (!prompt.trimmed().isEmpty() || !image_data_uris.isEmpty() || !attached_files.isEmpty()) {
        bridge_->sendUserTurn(prompt.trimmed(), image_data_uris, attached_files);
    }
}

void MainWindow::recomputeSelectedModelLoaded() {
    if (last_models_.isEmpty()) {
        updateModelLoadedState(false);
        return;
    }
    const bool has_status = std::any_of(last_models_.begin(), last_models_.end(),
        [](const ModelItem& m) { return m.hasStatus; });
    if (!has_status) {
        updateModelLoadedState(!active_model_.isEmpty() || !last_models_.isEmpty());
        return;
    }
    const QString selected = !active_model_.isEmpty()
        ? active_model_
        : (bridge_ ? bridge_->activeModel() : QString());
    if (selected.isEmpty()) {
        updateModelLoadedState(false);
        return;
    }
    bool selected_loaded = false;
    for (const auto& m : last_models_) {
        if (m.id == selected) {
            selected_loaded = m.isLoaded;
            break;
        }
    }
    updateModelLoadedState(selected_loaded);
}

void MainWindow::updateModelLoadedState(bool loaded) {
    model_loaded_ = loaded;
    if (tray_fallback_ctrl_) {
        tray_fallback_ctrl_->setModelLoaded(loaded);
    }
    if (watch_service_) {
        watch_service_->setEnabled(watch_daemon_enabled_ && model_loaded_);
    }
}

void MainWindow::applyWatchDaemonSetting(bool enabled) {
    watch_daemon_enabled_ = enabled;
    if (watch_service_) {
        watch_service_->setEnabled(watch_daemon_enabled_ && model_loaded_);
    }
    if (tray_fallback_ctrl_) {
        // WatchDaemon now runs in-process inside Ciel Studio, so Studio's unified
        // Disney-orb tray icon handles both agent and watcher status.
        tray_fallback_ctrl_->setWatchDaemonEnabled(false);
        tray_fallback_ctrl_->setModelLoaded(model_loaded_);
    }
}

MainWindow::~MainWindow() {
    shutdownBeforeQuit();
    delete quick_ask_popup_;
    quick_ask_popup_ = nullptr;
}

void MainWindow::shutdownBeforeQuit() {
    if (quick_ask_popup_) {
        quick_ask_popup_->hide();
    }
    if (acp_client_) {
        acp_client_->stop();
    }
    if (global_shortcut_) {
        global_shortcut_->setEnabled(false);
    }
    if (model_poll_timer_) {
        model_poll_timer_->stop();
    }
    if (tray_fallback_ctrl_) {
        tray_fallback_ctrl_->setShuttingDown(true);
    }
    if (watch_service_) {
        watch_service_->stop();
    }
    if (web_server_) {
        web_server_->stop();
    }
    if (bridge_) {
        bridge_->waitForIdleSlotSave(1500);
    }
}

void MainWindow::handleQuitRequested() {
    force_quit_ = true;
    shutdownBeforeQuit();
    if (chat_view_) {
        chat_view_->prepareForShutdown();
    }
    close();
    QCoreApplication::quit();
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    if (event) {
        switch (event->type()) {
        case QEvent::MouseMove:
        case QEvent::MouseButtonPress:
        case QEvent::KeyPress:
        case QEvent::Wheel:
            last_ui_activity_tp_ = std::chrono::steady_clock::now();
            if (bridge_) {
                bridge_->noteUiActivity();
            }
            break;
        default:
            break;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::enterDreamView(bool trigger_if_due) {
    if (in_dream_view_ || !dream_view_ || !window_stack_) return;
    in_dream_view_ = true;

    if (toast_layer_) {
        toast_layer_->hide();
    }

    window_stack_->setCurrentWidget(dream_view_);
    dream_view_->start(bridge_->isDreaming());

    if (trigger_if_due && !bridge_->isDreaming()) {
        bridge_->triggerDream();
    }
}

void MainWindow::exitDreamView() {
    if (!in_dream_view_ || !dream_view_ || !window_stack_) return;
    in_dream_view_ = false;
    last_ui_activity_tp_ = std::chrono::steady_clock::now();

    dream_view_->stop();
    window_stack_->setCurrentWidget(main_shell_);

    if (!toast_cards_.isEmpty() && toast_layer_) {
        repositionToast();
        toast_layer_->show();
        toast_layer_->raise();
    }
    if (stack_->currentWidget() == chat_view_) {
        chat_view_->composer()->focusInput();
    }
}

void MainWindow::keyPressEvent(QKeyEvent* event) {
    if (event && !event->text().isEmpty() &&
        !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) &&
        stack_->currentWidget() == chat_view_) {
        chat_view_->composer()->forwardKeyPress(event);
        event->accept();
        return;
    }
    QMainWindow::keyPressEvent(event);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    if (force_quit_) {
        shutdownBeforeQuit();
        if (chat_view_) {
            chat_view_->prepareForShutdown();
        }
        QMainWindow::closeEvent(event);
        return;
    }
    event->ignore();
    hide();
#ifdef __linux__
    ::malloc_trim(0);
#endif
}

void MainWindow::syncWindowLayoutForSize(int w) {
    if (w < 760) {
        if (sidebar_ && sidebar_->isVisible()) {
            auto_collapsed_ = true;
            sidebar_->setVisible(false);
        }
    } else if (auto_collapsed_ && !user_collapsed_sidebar_) {
        auto_collapsed_ = false;
        if (sidebar_) {
            sidebar_->setVisible(true);
        }
    }
    repositionToast();
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    syncWindowLayoutForSize(event->size().width());
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    syncWindowLayoutForSize(width());
    QTimer::singleShot(0, this, [this]() {
        syncWindowLayoutForSize(width());
        if (chat_view_) {
            chat_view_->relayoutAfterWindowChange();
        }
    });
}

void MainWindow::changeEvent(QEvent* event) {
    QMainWindow::changeEvent(event);
    if (event && event->type() == QEvent::WindowStateChange) {
        QTimer::singleShot(0, this, [this]() {
            syncWindowLayoutForSize(width());
            if (chat_view_) {
                chat_view_->relayoutAfterWindowChange();
            }
        });
    }
}

void MainWindow::sendDesktopNotification(const QString& title,
                                         const QString& body,
                                         const QString& urgency,
                                         const QVector<QPair<QString, QString>>& actions,
                                         std::function<void(const QString& action_id)> on_action) {
    const QString notify_bin = QStandardPaths::findExecutable(QStringLiteral("notify-send"));
    if (notify_bin.isEmpty()) {
        return;
    }

    QStringList args{
        QStringLiteral("-a"), QStringLiteral("Ciel Studio"),
        QStringLiteral("-i"), QStringLiteral("ciel-studio"),
        QStringLiteral("-h"), QStringLiteral("string:desktop-entry:ciel-studio"),
    };
    if (!urgency.isEmpty()) {
        args << QStringLiteral("-u") << urgency;
    }
    for (const auto& [id, label] : actions) {
        args << QStringLiteral("-A") << QStringLiteral("%1=%2").arg(id, label);
    }
    args << title << body;

    auto* proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [proc, cb = std::move(on_action)](int, QProcess::ExitStatus) {
        const QString chosen = QString::fromUtf8(proc->readAllStandardOutput()).trimmed();
        if (cb && !chosen.isEmpty()) {
            cb(chosen);
        }
        proc->deleteLater();
    });
    proc->start(notify_bin, args);
}

void MainWindow::showToast(const QString& text, int duration_ms) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return;

    auto* card = new QFrame(toast_layer_);
    card->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    auto* card_h = new QHBoxLayout(card);
    card_h->setContentsMargins(12, 8, 14, 8);
    card_h->setSpacing(8);

    auto* dot = new QLabel(card);
    dot->setObjectName(QStringLiteral("toastDot"));
    dot->setFixedWidth(8);
    dot->setText(QStringLiteral("\u25CF"));
    dot->setAlignment(Qt::AlignCenter);

    auto* lbl = new QLabel(trimmed, card);
    lbl->setWordWrap(true);
    lbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);

    card_h->addWidget(dot);
    card_h->addWidget(lbl, 1);

    const auto& pal = theme_->palette();
    card->setStyleSheet(QStringLiteral(R"(
        QFrame {
            background-color: %1;
            border: 1px solid %2;
            border-left: 3px solid %3;
            border-radius: 9px;
        }
        QLabel { background: transparent; border: none; font-size: 12.5px; color: %4; }
    )").arg(pal.elevatedBg.name(), pal.border.name(), pal.accent.name(), pal.textPrimary.name()));
    dot->setStyleSheet(QStringLiteral("color: %1; font-size: 8px;").arg(pal.accentFg.name()));

    const int card_w = std::min(420, std::max(240, width() - 48));
    card->setFixedWidth(card_w);
    toast_layout_->insertWidget(0, card); // newest on top

    // Compute wrapped height explicitly (adjustSize ignores word-wrap sizeHint).
    card->style()->unpolish(card);
    card->style()->polish(card);
    const QFontMetrics fm(lbl->fontMetrics());
    const int text_w = card_w - 12 /*left margin*/ - 14 /*right margin*/ - 8 /*dot*/ - 8 /*spacing*/;
    const QRect text_rect = fm.boundingRect(0, 0, text_w, 10000, Qt::TextWordWrap, trimmed);
    card->setFixedHeight(text_rect.height() + 18);

    // Cap the stack at 4 cards; drop the oldest immediately.
    while (toast_cards_.size() + 1 > 4) {
        QFrame* oldest = toast_cards_.takeFirst();
        toast_layout_->removeWidget(oldest);
        oldest->deleteLater();
    }
    toast_cards_.prepend(card);

    repositionToast();
    toast_layer_->show();
    toast_layer_->raise();

    QTimer::singleShot(duration_ms, this, [this, card]() {
        if (card && toast_cards_.contains(card)) dismissToast(card);
    });
}

void MainWindow::dismissToast(QFrame* card) {
    const int idx = toast_cards_.indexOf(card);
    if (idx < 0) return;
    toast_cards_.removeAt(idx);
    card->deleteLater();
    if (toast_cards_.isEmpty()) {
        toast_layer_->hide();
    } else {
        repositionToast();
    }
}

void MainWindow::repositionToast() {
    if (!toast_layer_) return;
    const int card_w = std::min(420, std::max(240, width() - 48));
    // Size the layer explicitly: the layout's cached sizeHint does not
    // reliably track fixed-height cards added at runtime.
    int total_h = 0;
    for (QFrame* c : toast_cards_) total_h += c->height();
    total_h += toast_layout_->spacing() * std::max(0, int(toast_cards_.size()) - 1);
    const auto m = toast_layout_->contentsMargins();
    total_h += m.top() + m.bottom();
    toast_layer_->setFixedWidth(card_w);
    toast_layer_->setFixedHeight(total_h);
    const int margin = 14;
    const int x = width() - card_w - margin;
    const int top_y = (top_bar_ ? top_bar_->height() : 42) + 10;
    toast_layer_->move(x, top_y);
    if (toast_layer_->isVisible()) {
        toast_layer_->raise();
    }
}

void MainWindow::applyTheme() {
    const auto& pal = theme_->palette();
    theme_->applyToApplication(qApp);

    top_bar_->setStyleSheet(QStringLiteral(
        "QWidget#mainTopBar { background-color: %1; border-bottom: 1px solid %2; }")
        .arg(pal.windowBg.name(), pal.border.name()));
    title_label_->setStyleSheet(QStringLiteral(
        "font-size: 13px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
    if (ctx_prefix_label_) {
        ctx_prefix_label_->setStyleSheet(QStringLiteral(
            "font-size: 12px; color: %1; background: transparent;").arg(pal.textMuted.name()));
    }
    if (ctx_pct_label_) {
        ctx_pct_label_->setStyleSheet(QStringLiteral(
            "font-size: 12px; color: %1; background: transparent;").arg(pal.textSecondary.name()));
    }
    updateTopBarContext(ctx_used_, ctx_max_);

    sidebar_toggle_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background: transparent;
            color: %1;
            border: none;
            border-radius: 7px;
            font-size: 15px;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));

    for (QFrame* card : std::as_const(toast_cards_)) {
        card->setStyleSheet(QStringLiteral(R"(
            QFrame {
                background-color: %1;
                border: 1px solid %2;
                border-left: 3px solid %3;
                border-radius: 9px;
            }
            QLabel { background: transparent; border: none; font-size: 12.5px; color: %4; }
        )").arg(pal.elevatedBg.name(), pal.border.name(), pal.accent.name(), pal.textPrimary.name()));
        for (auto* lbl : card->findChildren<QLabel*>()) {
            if (lbl->objectName() == QLatin1String("toastDot")) {
                lbl->setStyleSheet(QStringLiteral("color: %1; font-size: 8px;").arg(pal.accentFg.name()));
            }
        }
    }
}

} // namespace ciel::studio
