#include "service/llama_host_manager.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QStandardPaths>

namespace ciel::studio {

LlamaHostManager::LlamaHostManager(QObject* parent)
    : QObject(parent)
    , proc_(new QProcess(this)) {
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

} // namespace ciel::studio
