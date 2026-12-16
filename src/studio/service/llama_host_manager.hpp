#pragma once

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace ciel::studio {

/// Manages the lifecycle of `ciel-llama-host` as a child process of Ciel Studio.
/// Uses `stdin` EOF (plus `"shutdown\n"` + Linux `PR_SET_PDEATHSIG` on the child)
/// so the host exits cleanly and releases all VRAM and mmap pages on Studio exit or crash.
class LlamaHostManager final : public QObject {
    Q_OBJECT

public:
    struct LaunchOptions {
        QString modelPath;
        QString mmprojPath;
        QString modelsDir; // Non-empty runs ciel-llama-host in llama.cpp router mode (--models-dir)
        QString envFilePath;      // Optional llama-server.env file
        QString modelsPresetPath; // Optional model_def.ini (--models-preset)
        QString slotSavePath;
        bool disableAutoFit = false;
        int requestedPort = 0; // 0 = auto free port (--ciel-auto-port)
        int contextLength = 0; // 0 = model/auto default
        int nGpuLayers = -1;   // -1 = auto
        QStringList extraArgs;
    };

    explicit LlamaHostManager(QObject* parent = nullptr);
    ~LlamaHostManager() override;

    LlamaHostManager(const LlamaHostManager&) = delete;
    LlamaHostManager& operator=(const LlamaHostManager&) = delete;

    [[nodiscard]] static QString resolveBinary(const QString& studio_dir = {});

    bool start(const LaunchOptions& opts);
    void stop(int graceful_timeout_ms = 3000);

    [[nodiscard]] bool isRunning() const;
    [[nodiscard]] bool isRouterMode() const { return !models_dir_.isEmpty(); }
    [[nodiscard]] QString modelsDir() const { return models_dir_; }
    [[nodiscard]] QString envFilePath() const { return env_file_path_; }
    [[nodiscard]] QString modelsPresetPath() const { return models_preset_path_; }
    [[nodiscard]] bool disableAutoFit() const { return disable_auto_fit_; }
    [[nodiscard]] int port() const noexcept { return port_; }
    [[nodiscard]] QUrl baseUrl() const;
    [[nodiscard]] QString sessionApiKey() const { return session_api_key_; }
    [[nodiscard]] QString lastError() const { return last_error_; }

signals:
    void started();
    void listening(const QUrl& baseUrl, const QString& apiKey);
    void fitPlanApplied(const QString& jsonPlan);
    void stopped(int exitCode, QProcess::ExitStatus exitStatus);
    void errorOccurred(const QString& message);
    void logLine(const QString& line);
    void modelStatusEvent(const QString& modelId, const QString& status, double loadProgress);
    void modelsReloaded();

private slots:
    void onReadyReadStdout();
    void onReadyReadStderr();
    void onFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onProcessError(QProcess::ProcessError error);
    void onSseReadyRead();
    void onSseFinished();

private:
    void startModelSse();
    void stopModelSse();

    QProcess* proc_ = nullptr;
    QNetworkAccessManager* sse_nam_ = nullptr;
    QNetworkReply* sse_reply_ = nullptr;
    QByteArray sse_buf_;
    int port_ = 0;
    bool stopping_ = false;
    bool announced_listening_ = false;
    QString stdout_buf_;
    QString stderr_buf_;
    QString session_api_key_;
    QString last_error_;
    QString models_dir_;
    QString env_file_path_;
    QString models_preset_path_;
    bool disable_auto_fit_ = false;
};

} // namespace ciel::studio
