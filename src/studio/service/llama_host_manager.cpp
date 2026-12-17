#include "service/llama_host_manager.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkRequest>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QStandardPaths>

namespace ciel::studio {

LlamaHostManager::LlamaHostManager(QObject* parent)
    : QObject(parent)
    , proc_(new QProcess(this))
    , sse_nam_(new QNetworkAccessManager(this)) {
    connect(proc_, &QProcess::readyReadStandardOutput,
            this, &LlamaHostManager::onReadyReadStdout);
    connect(proc_, &QProcess::readyReadStandardError,
            this, &LlamaHostManager::onReadyReadStderr);
    connect(proc_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this, &LlamaHostManager::onFinished);
    connect(proc_, &QProcess::errorOccurred,
            this, &LlamaHostManager::onProcessError);
}

LlamaHostManager::~LlamaHostManager() {
    stop(2000);
}

QString LlamaHostManager::resolveBinary(const QString& studio_dir) {
    const QString binName = QStringLiteral("ciel-llama-host");
    QString baseDir = studio_dir;
    if (baseDir.isEmpty() && QCoreApplication::instance()) {
        baseDir = QCoreApplication::applicationDirPath();
    }
    if (!baseDir.isEmpty()) {
        // Check sibling of ciel-studio (build/src/studio -> build/src/llama_host or install bin/)
        const QStringList candidates = {
            QDir(baseDir).filePath(binName),
            QDir(baseDir).filePath(QStringLiteral("../llama_host/") + binName),
        };
        for (const QString& candidate : candidates) {
            const QFileInfo fi(candidate);
            if (fi.exists() && fi.isExecutable()) {
                return fi.absoluteFilePath();
            }
        }
    }
    return QStandardPaths::findExecutable(binName);
}

bool LlamaHostManager::start(const LaunchOptions& opts) {
    if (isRunning()) {
        stop();
    }

    const QString bin = resolveBinary();
    if (bin.isEmpty()) {
        last_error_ = QStringLiteral("Could not locate ciel-llama-host binary");
        emit errorOccurred(last_error_);
        return false;
    }

    port_ = 0;
    stopping_ = false;
    announced_listening_ = false;
    models_dir_ = opts.modelsDir;
    env_file_path_ = opts.envFilePath;
    models_preset_path_ = opts.modelsPresetPath;
    disable_auto_fit_ = opts.disableAutoFit;
    stdout_buf_.clear();
    stderr_buf_.clear();
    last_error_.clear();

    // Generate a 256-bit per-session API key passed via environment (never CLI argv).
    QString key;
    key.reserve(64);
    auto* rng = QRandomGenerator::system();
    for (int i = 0; i < 8; ++i) {
        key.append(QString::number(rng->generate(), 16).rightJustified(8, QLatin1Char('0')));
    }
    session_api_key_ = key;

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    if (!opts.envFilePath.isEmpty()) {
        QFile envFile(opts.envFilePath);
        if (envFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
            while (!envFile.atEnd()) {
                const QString line = QString::fromUtf8(envFile.readLine()).trimmed();
                if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
                    continue;
                }
                const qsizetype eq = line.indexOf(QLatin1Char('='));
                if (eq <= 0) continue;
                const QString k = line.left(eq).trimmed();
                QString v = line.mid(eq + 1).trimmed();
                if (v.size() >= 2 &&
                    ((v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"'))) ||
                     (v.startsWith(QLatin1Char('\'')) && v.endsWith(QLatin1Char('\''))))) {
                    v = v.mid(1, v.size() - 2);
                }
                if (k == QLatin1String("LLAMA_ARG_PORT") ||
                    k == QLatin1String("LLAMA_ARG_HOST") ||
                    k == QLatin1String("LLAMA_API_KEY")) {
                    continue;
                }
                env.insert(k, v);
            }
        }
    }
    if (opts.disableAutoFit) {
        env.insert(QStringLiteral("CIEL_DISABLE_AUTO_FIT"), QStringLiteral("1"));
    }
    env.insert(QStringLiteral("LLAMA_API_KEY"), session_api_key_);
    proc_->setProcessEnvironment(env);

    QStringList args;
    args << QStringLiteral("--ciel-parent-pid")
         << QString::number(QCoreApplication::applicationPid());
    if (opts.requestedPort <= 0) {
        args << QStringLiteral("--ciel-auto-port");
    } else {
        args << QStringLiteral("--port") << QString::number(opts.requestedPort);
    }
    args << QStringLiteral("--host") << QStringLiteral("127.0.0.1");
    if (opts.disableAutoFit) {
        args << QStringLiteral("--ciel-no-upstream-fit");
    }
    if (!opts.modelsPresetPath.isEmpty()) {
        args << QStringLiteral("--models-preset") << opts.modelsPresetPath;
    }

    if (!opts.modelsDir.isEmpty()) {
        args << QStringLiteral("--models-dir") << opts.modelsDir;
    } else if (!opts.modelPath.isEmpty()) {
        args << QStringLiteral("-m") << opts.modelPath;
        if (!opts.mmprojPath.isEmpty()) {
            args << QStringLiteral("--mmproj") << opts.mmprojPath;
        }
    }
    if (!opts.slotSavePath.isEmpty()) {
        args << QStringLiteral("--slot-save-path") << opts.slotSavePath;
    }
    if (opts.contextLength > 0) {
        args << QStringLiteral("-c") << QString::number(opts.contextLength);
    }
    if (opts.nGpuLayers >= 0) {
        args << QStringLiteral("-ngl") << QString::number(opts.nGpuLayers);
    }
    args.append(opts.extraArgs);

    proc_->start(bin, args, QIODevice::ReadWrite);
    if (!proc_->waitForStarted(3000)) {
        last_error_ = proc_->errorString();
        emit errorOccurred(last_error_);
        return false;
    }

    emit started();
    return true;
}

void LlamaHostManager::stop(int graceful_timeout_ms) {
    stopModelSse();
    if (!proc_ || proc_->state() == QProcess::NotRunning) {
        return;
    }
    stopping_ = true;

    // Primary clean shutdown signal: send explicit shutdown + close stdin (EOF).
    if (proc_->isWritable()) {
        proc_->write("shutdown\n");
        proc_->waitForBytesWritten(250);
        proc_->closeWriteChannel();
    }

    if (!proc_->waitForFinished(graceful_timeout_ms)) {
        proc_->terminate();
        if (!proc_->waitForFinished(1000)) {
            proc_->kill();
            proc_->waitForFinished(1000);
        }
    }
}

bool LlamaHostManager::isRunning() const {
    return proc_ && proc_->state() != QProcess::NotRunning;
}

QUrl LlamaHostManager::baseUrl() const {
    if (port_ <= 0) {
        return {};
    }
    return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(port_));
}

void LlamaHostManager::onReadyReadStdout() {
    stdout_buf_.append(QString::fromUtf8(proc_->readAllStandardOutput()));
    qsizetype nl = -1;
    while ((nl = stdout_buf_.indexOf(QLatin1Char('\n'))) >= 0) {
        const QString line = stdout_buf_.left(nl).trimmed();
        stdout_buf_.remove(0, nl + 1);
        if (line.isEmpty()) {
            continue;
        }
        if (line.startsWith(QStringLiteral("CIEL_FIT_PLAN="))) {
            emit fitPlanApplied(line.mid(14));
            continue;
        }
        if (line.startsWith(QStringLiteral("CIEL_LLAMA_PORT="))) {
            bool ok = false;
            const int parsed = line.mid(16).toInt(&ok);
            if (ok && parsed > 0) {
                port_ = parsed;
                if (!announced_listening_) {
                    announced_listening_ = true;
                    startModelSse();
                    emit listening(baseUrl(), session_api_key_);
                }
                continue;
            }
        }
        emit logLine(line);
    }
}

void LlamaHostManager::onReadyReadStderr() {
    stderr_buf_.append(QString::fromUtf8(proc_->readAllStandardError()));
    qsizetype nl = -1;
    while ((nl = stderr_buf_.indexOf(QLatin1Char('\n'))) >= 0) {
        const QString line = stderr_buf_.left(nl).trimmed();
        stderr_buf_.remove(0, nl + 1);
        if (!line.isEmpty()) {
            emit logLine(line);
        }
    }
}

void LlamaHostManager::onFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    stopModelSse();
    port_ = 0;
    announced_listening_ = false;
    emit stopped(exitCode, exitStatus);
}

void LlamaHostManager::onProcessError(QProcess::ProcessError /*error*/) {
    if (stopping_) {
        return;
    }
    last_error_ = proc_->errorString();
    emit errorOccurred(last_error_);
}

void LlamaHostManager::startModelSse() {
    stopModelSse();
    if (port_ <= 0 || !sse_nam_) {
        return;
    }
    QUrl url = baseUrl();
    url.setPath(QStringLiteral("/models/sse"));
    QNetworkRequest req(url);
    req.setRawHeader("Accept", "text/event-stream");
    if (!session_api_key_.isEmpty()) {
        req.setRawHeader("Authorization", QByteArray("Bearer ") + session_api_key_.toUtf8());
    }
    sse_buf_.clear();
    sse_reply_ = sse_nam_->get(req);
    connect(sse_reply_, &QNetworkReply::readyRead, this, &LlamaHostManager::onSseReadyRead);
    connect(sse_reply_, &QNetworkReply::finished, this, &LlamaHostManager::onSseFinished);
}

void LlamaHostManager::stopModelSse() {
    if (sse_reply_) {
        sse_reply_->disconnect(this);
        sse_reply_->abort();
        sse_reply_->deleteLater();
        sse_reply_ = nullptr;
    }
    sse_buf_.clear();
}

void LlamaHostManager::onSseReadyRead() {
    if (!sse_reply_) return;
    sse_buf_.append(sse_reply_->readAll());
    qsizetype nl = -1;
    while ((nl = sse_buf_.indexOf('\n')) >= 0) {
        const QByteArray raw = sse_buf_.left(nl).trimmed();
        sse_buf_.remove(0, nl + 1);
        if (!raw.startsWith("data:")) {
            continue;
        }
        const QByteArray jsonBytes = raw.mid(5).trimmed();
        if (jsonBytes.isEmpty() || jsonBytes == "[DONE]") {
            continue;
        }
        const auto doc = QJsonDocument::fromJson(jsonBytes);
        if (!doc.isObject()) {
            continue;
        }
        const QJsonObject obj = doc.object();
        const QString ev = obj.value(QStringLiteral("event")).toString();
        const QString modelId = obj.value(QStringLiteral("model")).toString();
        const QJsonObject data = obj.value(QStringLiteral("data")).toObject();

        if (ev == QStringLiteral("status_change") || ev == QStringLiteral("model_status")) {
            QString status = data.value(QStringLiteral("status")).toString();
            if (status == QStringLiteral("unloaded") &&
                data.value(QStringLiteral("exit_code")).toInt(0) != 0) {
                status = QStringLiteral("failed");
            }
            double progress = -1.0;
            if (data.contains(QStringLiteral("progress"))) {
                const QJsonValue pv = data.value(QStringLiteral("progress"));
                if (pv.isDouble()) {
                    progress = std::clamp(pv.toDouble(), 0.0, 1.0);
                } else if (pv.isObject()) {
                    const QJsonValue inner = pv.toObject().value(QStringLiteral("value"));
                    if (inner.isDouble()) {
                        progress = std::clamp(inner.toDouble(), 0.0, 1.0);
                    }
                }
            }
            if (!modelId.isEmpty() && !status.isEmpty()) {
                emit modelStatusEvent(modelId, status, progress);
            }
        } else if (ev == QStringLiteral("models_reload") || ev == QStringLiteral("model_remove")) {
            emit modelsReloaded();
        }
    }
}

void LlamaHostManager::onSseFinished() {
    if (sse_reply_) {
        sse_reply_->deleteLater();
        sse_reply_ = nullptr;
    }
}

} // namespace ciel::studio
