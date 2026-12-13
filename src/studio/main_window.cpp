#include "main_window.hpp"

#include "widgets/onboarding_dialog.hpp"

#include <QAction>
#include <QCloseEvent>
#include <QKeyEvent>
#include <QApplication>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QMenu>
#include <QProcess>
#include <QResizeEvent>
#include <QShortcut>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QVBoxLayout>

namespace ciel::studio {

namespace {

class QtTrayFallbackBackend final : public ITrayFallbackBackend {
public:
    explicit QtTrayFallbackBackend(QObject* parent = nullptr)
        : ITrayFallbackBackend(parent) {}

    ~QtTrayFallbackBackend() override {
        teardown(false);
    }

    [[nodiscard]] bool isAvailable() const override {
        return QSystemTrayIcon::isSystemTrayAvailable();
    }

    void setVisible(bool visible) override {
        if (visible) {
            if (!tray_) {
                QIcon icon = QApplication::windowIcon();
                if (icon.isNull()) {
                    icon.addFile(QStringLiteral(":/icons/ciel-studio-64.png"));
                }
                tray_ = new QSystemTrayIcon(icon, this);
                tray_->setToolTip(QStringLiteral("Ciel Studio"));

                menu_ = new QMenu();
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
            }
            tray_->show();
            return;
        }
        teardown(true);
    }

    [[nodiscard]] bool isVisible() const override {
        return tray_ && tray_->isVisible();
    }

private:
    void teardown(bool deferred) {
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
        if (menu_) {
            if (deferred) {
                menu_->deleteLater();
            } else {
                delete menu_;
            }
            menu_ = nullptr;
        }
    }

    QSystemTrayIcon* tray_ = nullptr;
    QMenu* menu_ = nullptr;
};

} // namespace

MainWindow::MainWindow(ThemeManager* theme, QWidget* parent)
    : QMainWindow(parent)
    , theme_(theme)
    , bridge_(new AgentBridge(this))
    , watch_daemon_mgr_(new WatchDaemonManager(this))
    , tray_fallback_ctrl_(new TrayFallbackController(std::make_unique<QtTrayFallbackBackend>(), this)) {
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

    // Minimal Top Bar
    top_bar_ = new QWidget(right_col);
    top_bar_->setFixedHeight(42);
    auto* top_h = new QHBoxLayout(top_bar_);
    top_h->setContentsMargins(12, 4, 16, 4);
    top_h->setSpacing(10);

    sidebar_toggle_btn_ = new QPushButton(QStringLiteral("☰"), top_bar_);
    sidebar_toggle_btn_->setCursor(Qt::PointingHandCursor);
    sidebar_toggle_btn_->setFixedSize(28, 28);
    sidebar_toggle_btn_->setToolTip(QStringLiteral("Toggle Sidebar"));
    connect(sidebar_toggle_btn_, &QPushButton::clicked, this, &MainWindow::handleToggleSidebar);

    title_label_ = new QLabel(QStringLiteral("New session"), top_bar_);
    title_label_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    top_h->addWidget(sidebar_toggle_btn_);
    top_h->addWidget(title_label_, 1);
    right_v->addWidget(top_bar_);

    // Stacked Pages: ChatView & SettingsPage
    stack_ = new QStackedWidget(right_col);
    stack_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    chat_view_ = new ChatView(theme_, stack_);
    settings_page_ = new SettingsPage(theme_, stack_);
    stack_->addWidget(chat_view_);
    stack_->addWidget(settings_page_);

    right_v->addWidget(stack_, 1);
    root_h->addWidget(right_col, 1);

    diff_sidebar_ = new SessionDiffSidebarWidget(theme_, main_shell_);
    diff_sidebar_->hide();
    root_h->addWidget(diff_sidebar_);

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
        if (in_dream_view_ || bridge_->isBusy()) return;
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
    connect(sidebar_, &SidebarWidget::settingsRequested, this, &MainWindow::handleOpenSettings);
    connect(sidebar_, &SidebarWidget::threadSelected, this, [this](const QString& tid) {
        stack_->setCurrentWidget(chat_view_);
        bridge_->resumeThread(tid);
    });
    connect(sidebar_, &SidebarWidget::threadDeleteRequested, bridge_, &AgentBridge::deleteThread);
    connect(bridge_, &AgentBridge::threadDeletedActive, this, &MainWindow::handleNewChat);
    connect(sidebar_, &SidebarWidget::themeToggleRequested, theme_, &ThemeManager::toggleMode);
    connect(sidebar_, &SidebarWidget::quitRequested, this, &MainWindow::handleQuitRequested);

    // Watch daemon manager & fallback tray
    connect(watch_daemon_mgr_, &WatchDaemonManager::errorOccurred, this, [this](const QString& err) {
        showToast(err, 4500);
    });
    connect(bridge_, &AgentBridge::watchDaemonSettingChanged,
            this, &MainWindow::applyWatchDaemonSetting);
    connect(tray_fallback_ctrl_, &TrayFallbackController::raiseRequested,
            this, &MainWindow::raiseAndActivate);
    connect(tray_fallback_ctrl_, &TrayFallbackController::quitRequested,
            this, &MainWindow::handleQuitRequested);

    // Settings actions
    connect(settings_page_, &SettingsPage::backRequested, this, &MainWindow::handleBackFromSettings);
    connect(settings_page_, &SettingsPage::configSaved, bridge_, &AgentBridge::applyConfig);
    connect(bridge_, &AgentBridge::configApplied, this, &MainWindow::handleConfigApplied);
    connect(settings_page_, &SettingsPage::noticeRequested, this, [this](const QString& msg) {
        showToast(msg, 4500);
    });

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
        bridge_->sendUserTurn(text, image_uris, file_paths);
    });
    connect(composer, &ComposerBar::steerMessage, this,
            [this](const QString& text, const QStringList& image_uris, const QStringList& file_paths) {
        chat_view_->queueSteeringMessage(text, image_uris, file_paths);
        bridge_->steerUserTurn(text, image_uris, file_paths);
    });
    connect(composer, &ComposerBar::workingDirectoryChanged, bridge_, &AgentBridge::setWorkingDirectory);
    connect(composer, &ComposerBar::cancelRequested, bridge_, &AgentBridge::cancelTurn);
    connect(chat_view_, &ChatView::cancelQueuedSteeringRequested, bridge_, &AgentBridge::cancelQueuedSteering);
    connect(composer, &ComposerBar::modelSelected, bridge_, &AgentBridge::setModel);
    connect(composer, &ComposerBar::refreshModelsRequested, bridge_, &AgentBridge::refreshModels);
    connect(composer, &ComposerBar::loadModelRequested, bridge_, &AgentBridge::loadModel);
    connect(composer, &ComposerBar::unloadModelRequested, bridge_, &AgentBridge::unloadModel);
    connect(composer, &ComposerBar::attachmentRejected, this, [this](const QString& reason) {
        showToast(reason, 4200);
    });
    connect(bridge_, &AgentBridge::modelActionFinished, composer, &ComposerBar::onModelActionFinished);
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
        chat_view_->composer()->setActiveModel(model);
        chat_view_->composer()->setReasoningEffort(effort);
        chat_view_->composer()->setContextStats(used, max_tok);
        sidebar_->setModel(model);
        sidebar_->setContextStats(used, max_tok);
    });

    connect(bridge_, &AgentBridge::threadsRefreshed, this, [this](const QVector<ThreadSummary>& threads) {
        sidebar_->setThreads(threads, bridge_->currentThreadId());
    });

    connect(bridge_, &AgentBridge::threadLoaded, this,
            [this](const QString& tid, const QString& title, const QVector<ChatMessageItem>& messages) {
        title_label_->setText(title.isEmpty() ? tid : title);
        sidebar_->setActiveThreadId(tid);
        chat_view_->loadMessages(messages);
    });

    connect(bridge_, &AgentBridge::modelsRefreshed, this,
            [this](const QVector<ModelItem>& models, const QString& /*err*/) {
        chat_view_->composer()->setModels(models);
    });

    connect(bridge_, &AgentBridge::jobsUpdated, this, [this](const QVector<JobSummary>& jobs) {
        sidebar_->setJobs(jobs);
        if (diff_sidebar_) {
            diff_sidebar_->setJobs(jobs);
            if (diff_sidebar_->diffs().isEmpty() && !diff_sidebar_->hasRunningJobs()) {
                diff_sidebar_->hide();
            }
        }
    });
    connect(bridge_, &AgentBridge::sessionDiffsChanged, this, [this](const QVector<ToolDiffItem>& diffs) {
        chat_view_->composer()->setSessionDiffs(diffs);
        if (diff_sidebar_) {
            diff_sidebar_->setDiffs(diffs);
            if (diffs.isEmpty() && !diff_sidebar_->hasRunningJobs()) {
                diff_sidebar_->hide();
            }
        }
    });
    connect(bridge_, &AgentBridge::modelChanged, chat_view_->composer(), &ComposerBar::setActiveModel);
    connect(bridge_, &AgentBridge::modelChanged, sidebar_, &SidebarWidget::setModel);
    connect(bridge_, &AgentBridge::activeModalitiesChanged,
            chat_view_->composer(), &ComposerBar::setInputModalities);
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
        bridge_->resolveOutsideWorkspaceConfirm(
            request_id,
            approved,
            allow_in_thread ? ciel::OutsideWorkspaceScope::Thread : ciel::OutsideWorkspaceScope::Call);
    });

    connect(bridge_, &AgentBridge::promptProgress, this, [this](int processed, int total, int cache) {
        chat_view_->onPromptProgress(processed, total, cache);
    });
    connect(bridge_, &AgentBridge::compactStarted, chat_view_, &ChatView::onCompactStart);
    connect(bridge_, &AgentBridge::compactToken, chat_view_, &ChatView::onCompactToken);
    connect(bridge_, &AgentBridge::compactEnded, chat_view_, &ChatView::onCompactEnd);
    connect(bridge_, &AgentBridge::steeringApplied, chat_view_, &ChatView::onSteeringApplied);
    connect(bridge_, &AgentBridge::dreamStarted, this, [this]() {
        chat_view_->onDreamStart();
        if (dream_view_) {
            dream_view_->setDreamingActive(true);
            dream_view_->setStatusText(QStringLiteral("Consolidating episodic memories..."));
        }
    });
    connect(bridge_, &AgentBridge::dreamStatus, this, [this](const QString& status) {
        chat_view_->onDreamStatus(status);
        if (dream_view_) {
            dream_view_->setStatusText(status);
        }
    });
    connect(bridge_, &AgentBridge::dreamToken, this, [this]() {
        chat_view_->onDreamToken();
        if (dream_view_) {
            dream_view_->pulseDreamToken();
        }
    });
    connect(bridge_, &AgentBridge::dreamEnded, this, [this]() {
        chat_view_->onDreamEnd();
        if (dream_view_) {
            dream_view_->setDreamingActive(false);
        }
    });
    connect(bridge_, &AgentBridge::dreamViewReady, this, &MainWindow::enterDreamView);
    connect(bridge_, &AgentBridge::reasoningDelta, chat_view_, &ChatView::onReasoningDelta);
    connect(bridge_, &AgentBridge::reasoningCleared, chat_view_, &ChatView::onReasoningCleared);
    connect(bridge_, &AgentBridge::toolStarted, chat_view_, &ChatView::onToolStart);
    connect(bridge_, &AgentBridge::toolUpdated, chat_view_, &ChatView::onToolUpdate);
    connect(bridge_, &AgentBridge::toolOutput, chat_view_, &ChatView::onToolOutput);
    connect(bridge_, &AgentBridge::toolDiffs, chat_view_, &ChatView::onToolDiffs);
    connect(bridge_, &AgentBridge::toolEnded, chat_view_, &ChatView::onToolEnd);
    connect(bridge_, &AgentBridge::proseStarted, chat_view_, &ChatView::onProseStart);
    connect(bridge_, &AgentBridge::proseDelta, chat_view_, &ChatView::onProseDelta);
    connect(bridge_, &AgentBridge::proseEnded, chat_view_, &ChatView::onProseEnd);

    connect(bridge_, &AgentBridge::turnStarted, this, [this]() {
        chat_view_->beginSystemEventTurn();
        chat_view_->composer()->setGenerating(true);
    });
    connect(bridge_, &AgentBridge::turnFinished, this, [this](double tps) {
        chat_view_->onTurnFinished(tps);
        chat_view_->composer()->setGenerating(false);
    });
    connect(bridge_, &AgentBridge::turnNotificationRequested, this, [this](const QString& body) {
        QApplication::beep();
        if (!isActiveWindow()) {
            QApplication::alert(this, 0);
            const QString notify_bin = QStandardPaths::findExecutable(QStringLiteral("notify-send"));
            if (!notify_bin.isEmpty()) {
                const QString fallback = title_label_->text().isEmpty()
                    ? QStringLiteral("Response ready")
                    : title_label_->text();
                const QString summary = !body.isEmpty() ? body : fallback;
                QProcess::startDetached(notify_bin, {
                    QStringLiteral("-a"), QStringLiteral("Ciel Studio"),
                    QStringLiteral("Ciel Studio"),
                    summary
                });
            }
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
    });
}

void MainWindow::handleNewChat() {
    stack_->setCurrentWidget(chat_view_);
    title_label_->setText(QStringLiteral("New session"));
    bridge_->resetConversation();
    chat_view_->composer()->setGenerating(false);
    chat_view_->showEmptyState();
}

void MainWindow::openThreadById(const QString& thread_id) {
    raiseAndActivate();
    const QString tid = thread_id.trimmed();
    if (tid.isEmpty()) return;
    if (in_dream_view_) {
        exitDreamView();
    }
    stack_->setCurrentWidget(chat_view_);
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
}

void MainWindow::handleBackFromSettings() {
    stack_->setCurrentWidget(chat_view_);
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
    applyWatchDaemonSetting(cfg.run_watch_daemon);
}

void MainWindow::applyWatchDaemonSetting(bool enabled) {
    if (watch_daemon_mgr_) {
        watch_daemon_mgr_->setEnabled(enabled);
    }
    if (tray_fallback_ctrl_) {
        tray_fallback_ctrl_->setWatchDaemonEnabled(enabled);
    }
}

MainWindow::~MainWindow() {
    shutdownBeforeQuit();
}

void MainWindow::shutdownBeforeQuit() {
    if (tray_fallback_ctrl_) {
        tray_fallback_ctrl_->setShuttingDown(true);
    }
    if (watch_daemon_mgr_) {
        watch_daemon_mgr_->stop();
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
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    const int w = event->size().width();
    if (w < 760) {
        if (sidebar_->isVisible()) {
            auto_collapsed_ = true;
            sidebar_->setVisible(false);
        }
    } else if (auto_collapsed_ && !user_collapsed_sidebar_) {
        auto_collapsed_ = false;
        sidebar_->setVisible(true);
    }
    repositionToast();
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

    top_bar_->setStyleSheet(QStringLiteral("background-color: %1;").arg(pal.windowBg.name()));
    title_label_->setStyleSheet(QStringLiteral("font-size: 13px; font-weight: 500; color: %1;").arg(pal.textSecondary.name()));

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
