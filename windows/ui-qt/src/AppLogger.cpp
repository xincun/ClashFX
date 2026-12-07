#include "AppLogger.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>

#include <atomic>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace clashfx {

namespace {

constexpr qint64 kMaxLogBytes = 10LL * 1024LL * 1024LL; // 10 MiB
constexpr int kMaxLogBackups = 5;
constexpr int kMaxLineChars = 2048;

std::atomic<bool> gInQtHandler{false};

void qtLogMessageHandler(QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
    if (type == QtDebugMsg || type == QtInfoMsg) {
        return;
    }
    bool expected = false;
    if (!gInQtHandler.compare_exchange_strong(expected, true)) {
        return;
    }
    const QString level = (type == QtWarningMsg) ? QStringLiteral("WARN") : QStringLiteral("ERROR");
    QString line = msg;
    if (ctx.category && ctx.category[0] != '\0' && qstrcmp(ctx.category, "default") != 0) {
        line = QStringLiteral("[%1] %2").arg(QString::fromLatin1(ctx.category), msg);
    }
    AppLogger::instance().log(QStringLiteral("qt"), level, line);
    gInQtHandler.store(false);
}

bool renameWithRetry(const QString& src, const QString& dst) {
    for (int i = 0; i < 5; ++i) {
        QFile::remove(dst);
        if (QFile::rename(src, dst)) {
            return true;
        }
        if (i < 4) {
            QThread::msleep(35);
        }
    }
    return false;
}

} // namespace

AppLogger& AppLogger::instance() {
    static AppLogger inst;
    return inst;
}

AppLogger::~AppLogger() {
    QMutexLocker locker(&mu_);
    closeLocked();
}

QString AppLogger::defaultLogsDir(const QString& customDataDir) {
    const QString trimmed = customDataDir.trimmed();
    if (!trimmed.isEmpty()) {
        return QDir::cleanPath(QDir(trimmed).filePath(QStringLiteral("logs")));
    }
#ifdef Q_OS_WIN
    const QString appData = qEnvironmentVariable("APPDATA").trimmed();
    if (!appData.isEmpty()) {
        return QDir::cleanPath(QDir(appData).filePath(QStringLiteral("ClashFX/logs")));
    }
#endif
    QString cfgDir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    if (cfgDir.isEmpty()) {
        cfgDir = QDir::tempPath();
    }
    return QDir::cleanPath(QDir(cfgDir).filePath(QStringLiteral("ClashFX/logs")));
}

double AppLogger::processMemoryMB() {
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
#endif
    return -1.0;
}

void AppLogger::init(const QString& customDataDir) {
    reconfigureLogsDir(defaultLogsDir(customDataDir));
    QMutexLocker locker(&mu_);
    if (!qtHandlerInstalled_) {
        qtHandlerInstalled_ = true;
        qInstallMessageHandler(qtLogMessageHandler);
    }
}

void AppLogger::reconfigureLogsDir(const QString& logsDir) {
    const QString cleanedDir = QDir::cleanPath(logsDir.trimmed());
    if (cleanedDir.isEmpty()) {
        return;
    }
    const QString targetPath = QDir(cleanedDir).filePath(QStringLiteral("clashfx-app.log"));

    QMutexLocker locker(&mu_);
    if (targetPath == logPath_ && file_ && file_->isOpen()) {
        return;
    }
    QDir().mkpath(cleanedDir);
    closeLocked();
    logPath_ = targetPath;
    openLocked();
}

QString AppLogger::logFilePath() const {
    QMutexLocker locker(&mu_);
    return logPath_;
}

QString AppLogger::sanitize(const QString& raw) {
    static const QRegularExpression kSecretRe(
        QStringLiteral(R"(([?&#]secret=)[^&#\s"'<>]+)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kBearerRe(
        QStringLiteral(R"(\bbearer\s+\S+)"),
        QRegularExpression::CaseInsensitiveOption);

    QString out = raw;
    out.replace(QStringLiteral("\r\n"), QStringLiteral(" "));
    out.replace(QLatin1Char('\n'), QLatin1Char(' '));
    out.replace(QLatin1Char('\r'), QLatin1Char(' '));
    out.replace(kSecretRe, QStringLiteral(R"(\1[REDACTED])"));
    out.replace(kBearerRe, QStringLiteral("Bearer [REDACTED]"));
    return out;
}

void AppLogger::log(const QString& component, const QString& level, const QString& message) {
    QMutexLocker locker(&mu_);
    writeLineLocked(component, level, message);
}

void AppLogger::info(const QString& component, const QString& message) {
    log(component, QStringLiteral("INFO"), message);
}

void AppLogger::warn(const QString& component, const QString& message) {
    log(component, QStringLiteral("WARN"), message);
}

void AppLogger::error(const QString& component, const QString& message) {
    log(component, QStringLiteral("ERROR"), message);
}

void AppLogger::logThrottled(const QString& key,
                             qint64 intervalMs,
                             const QString& component,
                             const QString& level,
                             const QString& message) {
    QMutexLocker locker(&mu_);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    auto it = throttled_.find(key);
    if (it != throttled_.end() && (nowMs - it.value().lastLoggedMs) < intervalMs) {
        it.value().suppressed += 1;
        return;
    }
    const int suppressed = (it != throttled_.end()) ? it.value().suppressed : 0;
    throttled_.insert(key, ThrottleEntry{nowMs, 0});
    if (throttled_.size() > 256) {
        for (auto iter = throttled_.begin(); iter != throttled_.end();) {
            if ((nowMs - iter.value().lastLoggedMs) >= 300000) {
                iter = throttled_.erase(iter);
            } else {
                ++iter;
            }
        }
    }
    QString finalMsg = message;
    if (suppressed > 0) {
        finalMsg += QStringLiteral(" (suppressed %1 repeats)").arg(suppressed);
    }
    writeLineLocked(component, level, finalMsg);
}

void AppLogger::openLocked() {
    if (logPath_.isEmpty()) {
        return;
    }
    auto* f = new QFile(logPath_);
    if (!f->open(QIODevice::WriteOnly | QIODevice::Append)) {
        delete f;
        return;
    }
    file_ = f;
    currentSize_ = f->size();
}

void AppLogger::closeLocked() {
    if (file_) {
        file_->flush();
        file_->close();
        delete file_;
        file_ = nullptr;
    }
    currentSize_ = 0;
}

void AppLogger::rotateLocked() {
    closeLocked();
    if (logPath_.isEmpty()) {
        return;
    }
    if (kMaxLogBackups <= 0) {
        QFile::remove(logPath_);
        openLocked();
        return;
    }
    const QString oldest = QStringLiteral("%1.%2").arg(logPath_).arg(kMaxLogBackups);
    QFile::remove(oldest);
    for (int i = kMaxLogBackups - 1; i >= 1; --i) {
        const QString src = QStringLiteral("%1.%2").arg(logPath_).arg(i);
        const QString dst = QStringLiteral("%1.%2").arg(logPath_).arg(i + 1);
        if (QFileInfo::exists(src)) {
            renameWithRetry(src, dst);
        }
    }
    const QString firstBackup = logPath_ + QStringLiteral(".1");
    if (!renameWithRetry(logPath_, firstBackup)) {
        auto* f = new QFile(logPath_);
        if (f->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            file_ = f;
            currentSize_ = 0;
            return;
        }
        delete f;
    }
    openLocked();
}

void AppLogger::writeLineLocked(const QString& component, const QString& level, const QString& message) {
    if (logPath_.isEmpty()) {
        const QString dir = defaultLogsDir();
        QDir().mkpath(dir);
        logPath_ = QDir(dir).filePath(QStringLiteral("clashfx-app.log"));
    }
    if (!file_ || !file_->isOpen()) {
        openLocked();
    }
    if (!file_ || !file_->isOpen()) {
        return;
    }

    QString clean = sanitize(message);
    if (clean.size() > kMaxLineChars) {
        clean = clean.left(kMaxLineChars) + QStringLiteral("...[truncated]");
    }
    const QDateTime now = QDateTime::currentDateTime();
    const QString ts = now.toOffsetFromUtc(now.offsetFromUtc()).toString(Qt::ISODateWithMs);
    const QString comp = component.isEmpty() ? QStringLiteral("app") : component;
    const QString lvl = level.trimmed().toUpper();
    const QByteArray bytes = QStringLiteral("%1 [%2] [%3] %4\n").arg(ts, comp, lvl, clean).toUtf8();

    if (kMaxLogBytes > 0 && currentSize_ > 0 && currentSize_ + bytes.size() > kMaxLogBytes) {
        rotateLocked();
    }
    if (!file_ || !file_->isOpen()) {
        return;
    }
    const qint64 written = file_->write(bytes);
    if (written > 0) {
        currentSize_ += written;
    }
    file_->flush();
}

} // namespace clashfx
