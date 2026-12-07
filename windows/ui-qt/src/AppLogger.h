#pragma once

#include <QHash>
#include <QMutex>
#include <QString>

class QFile;

namespace clashfx {

class AppLogger final {
public:
    static AppLogger& instance();

    void init(const QString& customDataDir = QString());
    void reconfigureLogsDir(const QString& logsDir);
    QString logFilePath() const;

    void log(const QString& component, const QString& level, const QString& message);
    void info(const QString& component, const QString& message);
    void warn(const QString& component, const QString& message);
    void error(const QString& component, const QString& message);

    void logThrottled(const QString& key,
                      qint64 intervalMs,
                      const QString& component,
                      const QString& level,
                      const QString& message);

    static QString defaultLogsDir(const QString& customDataDir = QString());
    static QString sanitize(const QString& raw);
    static double processMemoryMB();

private:
    struct ThrottleEntry {
        qint64 lastLoggedMs = 0;
        int suppressed = 0;
    };

    AppLogger() = default;
    ~AppLogger();
    AppLogger(const AppLogger&) = delete;
    AppLogger& operator=(const AppLogger&) = delete;

    void openLocked();
    void closeLocked();
    void rotateLocked();
    void writeLineLocked(const QString& component, const QString& level, const QString& message);

    mutable QMutex mu_;
    QString logPath_;
    QFile* file_ = nullptr;
    qint64 currentSize_ = 0;
    bool qtHandlerInstalled_ = false;
    QHash<QString, ThrottleEntry> throttled_;
};

} // namespace clashfx
