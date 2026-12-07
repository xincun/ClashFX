#include "TrayController.h"
#include "ConsoleWindow.h"
#include "DaemonClient.h"
#include "HotkeyManager.h"
#include "I18n.h"
#include "TrayIconGenerator.h"
#include "AppLogger.h"

#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <array>
#include <cmath>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace clashfx {

namespace {

int proxyGroupSortTier(const QString& type) {
    if (type.compare(QStringLiteral("Selector"), Qt::CaseInsensitive) == 0 ||
        type.compare(QStringLiteral("Select"), Qt::CaseInsensitive) == 0) {
        return 0;
    }
    if (type.compare(QStringLiteral("URLTest"), Qt::CaseInsensitive) == 0 ||
        type.compare(QStringLiteral("Fallback"), Qt::CaseInsensitive) == 0) {
        return 1;
    }
    return 2;
}

QString formatTrafficBytes(qint64 bytes) {
    if (bytes <= 0) {
        return QStringLiteral("0 B");
    }
    const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 1.0) {
        return QString::number(gb, 'f', 2) + QStringLiteral(" GB");
    }
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    return QString::number(mb, 'f', 1) + QStringLiteral(" MB");
}

QString formatSpeedRate(qint64 bytesPerSec) {
    static const std::array<const char*, 5> units = {"B/s", "KB/s", "MB/s", "GB/s", "TB/s"};
    static const std::array<double, 5> scales = {
        1.0,
        1024.0,
        1024.0 * 1024.0,
        1024.0 * 1024.0 * 1024.0,
        1024.0 * 1024.0 * 1024.0 * 1024.0,
    };
    const qint64 valueBytes = qMax<qint64>(0, bytesPerSec);
    if (valueBytes < 1000) {
        return QString::number(valueBytes) + QLatin1String(units[0]);
    }
    size_t idx = 0;
    while (idx + 1 < units.size() && static_cast<double>(valueBytes) / scales[idx] >= 1000.0) {
        ++idx;
    }
    double scaled = static_cast<double>(valueBytes) / scales[idx];
    if (std::round(scaled) >= 1000.0 && idx + 1 < units.size()) {
        ++idx;
        scaled = static_cast<double>(valueBytes) / scales[idx];
    }
    if (scaled < 9.95) {
        return QString::number(scaled, 'f', 1) + QLatin1String(units[idx]);
    }
    return QString::number(std::round(scaled), 'f', 0) + QLatin1String(units[idx]);
}

QString buildTopSubscriptionStatusText(const QString& profileName, const QJsonObject& subInfo) {
    if (subInfo.isEmpty()) {
        return QString();
    }
    QString quotaPart;
    const bool hasUp = subInfo.contains(QStringLiteral("upload"));
    const bool hasDown = subInfo.contains(QStringLiteral("download"));
    const bool hasTotal = subInfo.contains(QStringLiteral("total"));
    if (hasUp || hasDown || hasTotal) {
        const qint64 up = static_cast<qint64>(subInfo.value(QStringLiteral("upload")).toDouble(0));
        const qint64 down = static_cast<qint64>(subInfo.value(QStringLiteral("download")).toDouble(0));
        const qint64 total = static_cast<qint64>(subInfo.value(QStringLiteral("total")).toDouble(0));
        const qint64 used = qMax<qint64>(0, up + down);
        if (total > 0) {
            quotaPart = formatTrafficBytes(used) + QStringLiteral(" / ") + formatTrafficBytes(total);
        } else if (used > 0) {
            quotaPart = formatTrafficBytes(used);
        }
    }

    QString expirePart;
    const qint64 expTs = static_cast<qint64>(subInfo.value(QStringLiteral("expire")).toDouble(0));
    const QString expText = subInfo.value(QStringLiteral("expire_text")).toString().trimmed();
    if (expTs > 0) {
        expirePart = L("到期 ", "Exp ") + QDateTime::fromSecsSinceEpoch(expTs).toString(QStringLiteral("yyyy-MM-dd"));
    } else if (!expText.isEmpty()) {
        expirePart = L("到期 ", "Exp ") + expText;
    }

    if (quotaPart.isEmpty() && expirePart.isEmpty()) {
        return QString();
    }
    QStringList parts;
    if (!profileName.isEmpty()) {
        parts << profileName;
    }
    if (!quotaPart.isEmpty()) {
        parts << quotaPart;
    }
    if (!expirePart.isEmpty()) {
        parts << expirePart;
    }
    return parts.join(QStringLiteral(" · "));
}

QString resolveOpenMainWindowChord(const QJsonObject& settings) {
    const QJsonObject hk = settings.value(QStringLiteral("hotkeys")).toObject();
    if (hk.contains(QStringLiteral("open_main_window"))) {
        return hk.value(QStringLiteral("open_main_window")).toString().trimmed();
    }
    return QStringLiteral("Ctrl+Shift+F12");
}

} // namespace

TrayController::TrayController(DaemonClient* client,
                               const QString& uiServerName,
                               bool showConsoleInitially,
                               bool smokeMode,
                               QObject* parent)
    : QObject(parent)
    , client_(client)
    , uiServerName_(uiServerName)
    , smokeMode_(smokeMode) {
    hotkeys_ = new HotkeyManager(this);
    consoleWindow_ = new ConsoleWindow(client_, smokeMode_);
    netMgr_ = new QNetworkAccessManager(this);
    launchedEpochMs_ = QDateTime::currentMSecsSinceEpoch();
    trafficReconnectTimer_ = new QTimer(this);
    trafficReconnectTimer_->setSingleShot(true);
    connect(trafficReconnectTimer_, &QTimer::timeout, this, &TrayController::syncTrafficStream);
    if (!smokeMode_) {
        heartbeatTimer_ = new QTimer(this);
        heartbeatTimer_->setInterval(30 * 60 * 1000);
        connect(heartbeatTimer_, &QTimer::timeout, this, &TrayController::logAppHeartbeat);
        heartbeatTimer_->start();
    }
    trayMenu_ = new QMenu();
    connect(trayMenu_, &QMenu::triggered, this, [](QAction* act) {
        if (!act) return;
        const QString title = act->text().trimmed();
        if (!title.isEmpty()) {
            AppLogger::instance().info(QStringLiteral("tray-menu"), QStringLiteral("clicked \"%1\"").arg(title));
        }
    });
    trayIcon_ = new QSystemTrayIcon(TrayIconGenerator::generate(QStringLiteral("default"),
                                                                TrayVisualState::Disconnected,
                                                                false),
                                    this);
    trayIcon_->setContextMenu(trayMenu_);
    trayIcon_->setToolTip(TrayIconGenerator::buildTooltip(false, QJsonObject()));
    trayIcon_->show();

    connect(trayIcon_, &QSystemTrayIcon::activated, this, &TrayController::onTrayActivated);
    connect(trayMenu_, &QMenu::aboutToShow, this, [this]() {
        if (menuDirty_) {
            rebuildMenuContents();
        }
    });
    connect(trayMenu_, &QMenu::aboutToHide, this, [this]() {
        if (menuDirty_) {
            QTimer::singleShot(80, this, [this]() {
                if (menuDirty_ && !isMenuTreeVisible()) {
                    rebuildMenuContents();
                }
            });
        }
    });
    connect(hotkeys_, &HotkeyManager::openMainWindowTriggered, this, &TrayController::onOpenMainWindowHotkey);
    connect(hotkeys_, &HotkeyManager::toggleSystemProxyTriggered, this, &TrayController::onToggleSystemProxyHotkey);
    connect(hotkeys_, &HotkeyManager::switchOutboundModeTriggered, this, &TrayController::onSwitchModeHotkey);
    connect(consoleWindow_, &ConsoleWindow::hotkeyRecordingChanged, hotkeys_, &HotkeyManager::setSuspended);

    connect(&I18n::instance(), &I18n::languageChanged, this, [this]() { rebuildTrayVisualsAndMenu(true); });

    if (client_) {
        connect(client_, &DaemonClient::connectionChanged, this, &TrayController::onConnectionChanged);
        connect(client_, &DaemonClient::stateChanged, this, &TrayController::onStateChanged);
    }

    connect(qApp, &QCoreApplication::aboutToQuit, this, [this]() {
        if (consoleWindow_) {
            consoleWindow_->setAllowClose(true);
        }
        if (!daemonQuitSent_ && client_) {
            daemonQuitSent_ = true;
            client_->sendQuitDaemonSync(forceRestoreOnQuit_, 500, killAiClientsOnQuit_, killAiIfLockedOnQuit_);
        }
    });

    rebuildTrayVisualsAndMenu(true);

    if (showConsoleInitially) {
        QTimer::singleShot(150, this, &TrayController::openConsole);
    }
}

TrayController::~TrayController() {
    stopTrafficStream(false);
    if (consoleWindow_) {
        consoleWindow_->setAllowClose(true);
        delete consoleWindow_;
        consoleWindow_ = nullptr;
    }
    delete trayMenu_;
    trayMenu_ = nullptr;
}

QWidget* TrayController::modalDialogParent() const {
    return (consoleWindow_ && consoleWindow_->isVisible()) ? consoleWindow_ : nullptr;
}

bool TrayController::startSingleInstanceServer() {
    uiServer_ = new QLocalServer(this);
    QLocalServer::removeServer(uiServerName_);
    if (!uiServer_->listen(uiServerName_)) {
        return false;
    }
    connect(uiServer_, &QLocalServer::newConnection, this, [this]() {
        while (QLocalSocket* sock = uiServer_->nextPendingConnection()) {
            connect(sock, &QLocalSocket::readyRead, this, [this, sock]() {
                const QString msg = QString::fromUtf8(sock->readAll()).trimmed();
                if (!msg.isEmpty()) {
                    handleExternalCommand(msg);
                }
                sock->disconnectFromServer();
            });
            connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
        }
    });
    return true;
}

void TrayController::handleExternalCommand(const QString& message) {
    const QString safeMsg = (message.startsWith(QStringLiteral("URI:"), Qt::CaseInsensitive) ||
                             message.startsWith(QStringLiteral("clash://"), Qt::CaseInsensitive) ||
                             message.startsWith(QStringLiteral("clashfx://"), Qt::CaseInsensitive))
                                ? QStringLiteral("URI:[REDACTED]")
                                : message;
    AppLogger::instance().info(QStringLiteral("tray"), QStringLiteral("handleExternalCommand: %1").arg(safeMsg));
    if (message.startsWith(QStringLiteral("URI:"), Qt::CaseInsensitive)) {
        importSchemeUri(message.mid(4).trimmed());
        return;
    }
    if (message == QStringLiteral("ACTIVATE") || message == QStringLiteral("CMD:--open-console")) {
        openConsole();
    } else if (message == QStringLiteral("CMD:--open-ai-lock")) {
        openAiLockDialog();
    } else if (message == QStringLiteral("CMD:--open-multi-node")) {
        openMultiNodeDialog();
    } else if (message == QStringLiteral("CMD:--open-rules")) {
        openRuleEditorDialog();
    } else if (message == QStringLiteral("CMD:--open-active-rules")) {
        openActiveRulesDialog();
    } else if (message == QStringLiteral("CMD:--open-subscriptions")) {
        openSubscriptionsDialog();
    } else if (message == QStringLiteral("CMD:--open-diagnostics")) {
        openDiagnosticsDialog();
    } else if (message == QStringLiteral("CMD:--open-settings")) {
        openSettingsDialog();
    } else if (message == QStringLiteral("CMD:--quit")) {
        quitAll(false, false, true);
    } else if (message == QStringLiteral("CMD:--quit-uninstall")) {
        quitAll(true, false, true);
    } else if (message.startsWith(QStringLiteral("clash://"), Qt::CaseInsensitive) ||
               message.startsWith(QStringLiteral("clashfx://"), Qt::CaseInsensitive)) {
        importSchemeUri(message);
    }
}

void TrayController::onConnectionChanged(bool connected) {
    connected_ = connected;
    if (!connected && snapshot_.isEmpty() && !smokeMode_) {
        hotkeys_->applyHotkeys(QStringLiteral("Ctrl+Shift+F12"), QString(), QString());
    }
    consoleWindow_->applySnapshot(connected_, snapshot_);
    rebuildTrayVisualsAndMenu();
}

void TrayController::onStateChanged(const QJsonObject& snapshot) {
    connected_ = true;
    snapshot_ = snapshot;

    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    const QString lang = settings.value(QStringLiteral("language")).toString(QStringLiteral("zh_CN"));
    I18n::instance().setLanguage(lang);

    const QJsonObject hk = settings.value(QStringLiteral("hotkeys")).toObject();
    if (!smokeMode_) {
        const QStringList failedChords = hotkeys_->applyHotkeys(
            resolveOpenMainWindowChord(settings),
            hk.value(QStringLiteral("toggle_system_proxy")).toString(),
            hk.value(QStringLiteral("switch_outbound_mode")).toString());
        if (!failedChords.isEmpty() && trayIcon_) {
            AppLogger::instance().warn(
                QStringLiteral("hotkey"),
                QStringLiteral("failed to register hotkeys: %1").arg(failedChords.join(QStringLiteral(", "))));
            trayIcon_->showMessage(
                QStringLiteral("ClashFX"),
                L("全局快捷键已被其他程序占用或格式无效: ", "Global hotkey unavailable or already in use: ") +
                    failedChords.join(QStringLiteral(", ")),
                QSystemTrayIcon::Warning);
        }
    }

    consoleWindow_->applySnapshot(connected_, snapshot_);
    rebuildTrayVisualsAndMenu();

    // High-visibility OS notification on core outage / crash loop / AI leak-guard blocking.
    if (!smokeMode_ && trayIcon_) {
        const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
        const QString health = snapshot_.value(QStringLiteral("core_health")).toString();
        const QJsonObject aiGuard = snapshot_.value(QStringLiteral("ai_guard")).toObject();
        const QString guardMode = aiGuard.value(QStringLiteral("mode")).toString();
        const bool aiLocked = settings.value(QStringLiteral("claudeProxyLockEnabled")).toBool(false);
        const bool isCritical = (health == QStringLiteral("crash_loop")) ||
                                (!coreRunning && aiLocked && guardMode == QStringLiteral("blocking_leaks") && health != QStringLiteral("restarting"));
        if (isCritical) {
            const QString sig = health + QLatin1Char('|') + guardMode + QLatin1Char('|') +
                                snapshot_.value(QStringLiteral("last_crash_at")).toString();
            if (sig != lastAlertSig_) {
                lastAlertSig_ = sig;
                wasInCoreAlert_ = true;
                AppLogger::instance().error(
                    QStringLiteral("tray"),
                    QStringLiteral("core outage alert posted (health=%1, guardMode=%2, aiLocked=%3)")
                        .arg(health, guardMode)
                        .arg(aiLocked ? 1 : 0));
                const QString msg = aiLocked
                    ? L("代理内核异常中断，AI 防漏网护栏已自动阻断 AI 工具直连（防止暴露真实 IP）。请右键托盘点击「立即重启代理内核」或查看日志。",
                        "Proxy core stopped unexpectedly. AI Leak Guard is blocking direct AI traffic to prevent real IP exposure. Click Restart Core in the tray menu.")
                    : L("代理内核异常中断且自动恢复失败，请右键托盘点击「立即重启代理内核」或查看日志。",
                        "Proxy core stopped unexpectedly and failed to auto-recover. Click Restart Core in the tray menu or inspect logs.");
                trayIcon_->showMessage(L("ClashFX 代理内核告警", "ClashFX Core Alert"), msg, QSystemTrayIcon::Critical, 10000);
            }
        } else if (coreRunning && wasInCoreAlert_) {
            wasInCoreAlert_ = false;
            lastAlertSig_.clear();
            trayIcon_->showMessage(
                QStringLiteral("ClashFX"),
                L("代理内核已恢复运行，代理与 AI 锁定保护正常在线。",
                  "Proxy core recovered and protection is active."),
                QSystemTrayIcon::Information,
                4000);
        }
    }
}

void TrayController::onTrayActivated(QSystemTrayIcon::ActivationReason reason) {
    if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
        AppLogger::instance().info(QStringLiteral("tray"), QStringLiteral("tray icon activated reason=%1").arg(static_cast<int>(reason)));
        openConsole();
    }
}

void TrayController::onOpenMainWindowHotkey() {
    AppLogger::instance().info(QStringLiteral("hotkey"), QStringLiteral("triggered openMainWindow"));
    if (consoleWindow_) {
        consoleWindow_->presentWindow();
    }
}

void TrayController::onToggleSystemProxyHotkey() {
    if (!client_ || snapshot_.isEmpty()) return;
    AppLogger::instance().info(QStringLiteral("hotkey"), QStringLiteral("triggered toggleSystemProxy"));
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    if (settings.value(QStringLiteral("claudeProxyLockEnabled")).toBool(false)) {
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("AI 专用锁定开启期间系统代理受保护不可关闭。",
                                 "System Proxy is locked on while AI Proxy Lock is active."));
        return;
    }
    const bool next = !settings.value(QStringLiteral("system_proxy_enabled")).toBool(false);
    QJsonObject p;
    p.insert(QStringLiteral("enabled"), next);
    client_->call(this, QStringLiteral("set_system_proxy"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
        if (!ok) {
            trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
        }
    });
}

void TrayController::onSwitchModeHotkey() {
    if (!client_ || snapshot_.isEmpty()) return;
    AppLogger::instance().info(QStringLiteral("hotkey"), QStringLiteral("triggered switchOutboundMode"));
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    if (settings.value(QStringLiteral("claudeProxyLockEnabled")).toBool(false)) {
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("AI 专用锁定开启期间出站模式固定为规则模式。",
                                 "Outbound mode is locked to Rule while AI Proxy Lock is active."));
        return;
    }
    const QString cur = settings.value(QStringLiteral("outbound_mode")).toString(QStringLiteral("rule")).toLower();
    QString next = QStringLiteral("rule");
    if (cur == QStringLiteral("rule")) next = QStringLiteral("global");
    else if (cur == QStringLiteral("global")) next = QStringLiteral("direct");

    QJsonObject p;
    p.insert(QStringLiteral("mode"), next);
    client_->call(this, QStringLiteral("set_outbound_mode"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
        if (!ok) {
            trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
        }
    });
}

bool TrayController::isMenuTreeVisible() const {
    if (!trayMenu_) {
        return false;
    }
    if (trayMenu_->isVisible()) {
        return true;
    }
    const auto subMenus = trayMenu_->findChildren<QMenu*>();
    for (QMenu* sub : subMenus) {
        if (sub && sub->isVisible()) {
            return true;
        }
    }
    return false;
}

QByteArray TrayController::buildMenuSignature() const {
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    QJsonObject sig;
    sig.insert(QStringLiteral("connected"), connected_);
    sig.insert(QStringLiteral("core_running"), snapshot_.value(QStringLiteral("core_running")).toBool(false));
    sig.insert(QStringLiteral("core_health"), snapshot_.value(QStringLiteral("core_health")).toString());
    sig.insert(QStringLiteral("ai_guard_mode"), snapshot_.value(QStringLiteral("ai_guard")).toObject().value(QStringLiteral("mode")).toString());
    sig.insert(QStringLiteral("lang"), I18n::instance().language());
    sig.insert(QStringLiteral("preset"), settings.value(QStringLiteral("tray_icon_preset")));
    sig.insert(QStringLiteral("show_speed"), settings.value(QStringLiteral("show_tray_speed")).toBool(true));
    sig.insert(QStringLiteral("sys"), settings.value(QStringLiteral("system_proxy_enabled")));
    sig.insert(QStringLiteral("tun"), settings.value(QStringLiteral("enhanced_mode")));
    sig.insert(QStringLiteral("ai_en"), settings.value(QStringLiteral("claudeProxyLockEnabled")));
    sig.insert(QStringLiteral("ai_tgt"), settings.value(QStringLiteral("claudeProxyLockTarget")));
    sig.insert(QStringLiteral("mode"), settings.value(QStringLiteral("outbound_mode")));
    sig.insert(QStringLiteral("prof"), settings.value(QStringLiteral("selected_profile")));
    sig.insert(QStringLiteral("allow_lan"), settings.value(QStringLiteral("allow_lan")));
    sig.insert(QStringLiteral("ipv6"), settings.value(QStringLiteral("ipv6")));
    sig.insert(QStringLiteral("bypass_cn"), settings.value(QStringLiteral("bypass_cn_apps")));
    sig.insert(QStringLiteral("as_is"), settings.value(QStringLiteral("custom_config_as_is")));
    sig.insert(QStringLiteral("autostart"), settings.value(QStringLiteral("launch_at_login")));
    sig.insert(QStringLiteral("mixed_port"), runtime.value(QStringLiteral("mixed_port")));
    sig.insert(QStringLiteral("profiles"), snapshot_.value(QStringLiteral("profiles")));
    sig.insert(QStringLiteral("groups"), snapshot_.value(QStringLiteral("proxy_groups")));
    sig.insert(QStringLiteral("sub_info"), snapshot_.value(QStringLiteral("active_subscription_info")));
    sig.insert(QStringLiteral("custom_rules"), settings.value(QStringLiteral("custom_rules")));
    sig.insert(QStringLiteral("hk_open"), resolveOpenMainWindowChord(settings));
    return QJsonDocument(sig).toJson(QJsonDocument::Compact);
}

void TrayController::handleConfigMutationResult(const QString& actionTitle,
                                                const std::function<void()>& retryAction,
                                                bool ok,
                                                const QString& err) {
    if (ok || smokeMode_ || daemonQuitSent_) {
        return;
    }
    const QString localizedErr = I18n::translateBackendText(err);
    const bool aiLocked = snapshot_.value(QStringLiteral("settings"))
                              .toObject()
                              .value(QStringLiteral("claudeProxyLockEnabled"))
                              .toBool(false);
    if (aiLocked && retryAction) {
        QMessageBox box(modalDialogParent());
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(actionTitle);
        box.setText(actionTitle + L("失败：\n", " failed:\n") + localizedErr +
                    L("\n\n当前已启用 AI 专用锁定（要求目标配置包含锁定的具体节点）。是否停用 AI 专用锁定并立即重试？",
                      "\n\nAI Proxy Lock is active (which requires the locked node to exist in the profile). Disable AI Proxy Lock and retry now?"));
        auto* disableRetryBtn = box.addButton(L("停用 AI 锁定并重试", "Disable AI Lock & Retry"), QMessageBox::AcceptRole);
        box.addButton(L("取消", "Cancel"), QMessageBox::RejectRole);
        box.exec();
        if (box.clickedButton() == disableRetryBtn && client_) {
            QJsonObject p;
            p.insert(QStringLiteral("enabled"), false);
            p.insert(QStringLiteral("target"), QString());
            p.insert(QStringLiteral("allow_uac"), false);
            client_->call(this, QStringLiteral("set_ai_lock"), p, [this, actionTitle, retryAction](bool disOk, const QJsonValue&, const QString& disErr, const QString&) {
                if (!disOk) {
                    if (!smokeMode_ && !daemonQuitSent_) {
                        QMessageBox::warning(modalDialogParent(), actionTitle, I18n::translateBackendText(disErr));
                    }
                    return;
                }
                retryAction();
            });
        }
        return;
    }
    trayIcon_->showMessage(QStringLiteral("ClashFX"), actionTitle + QStringLiteral(": ") + localizedErr, QSystemTrayIcon::Warning);
}

bool TrayController::isTraySpeedEnabled() const {
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    if (!settings.contains(QStringLiteral("show_tray_speed"))) {
        return true;
    }
    return settings.value(QStringLiteral("show_tray_speed")).toBool(true);
}

bool TrayController::shouldStreamTraffic() const {
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt(0);
    return connected_ && coreRunning && apiPort > 0 && isTraySpeedEnabled();
}

QString TrayController::formatMenuSpeedTitle() const {
    const QString upStr = formatSpeedRate(liveUpRate_);
    const QString downStr = formatSpeedRate(liveDownRate_);
    return L("代理速率: ", "Proxy Speed: ") + QStringLiteral("↑ %1   ↓ %2").arg(upStr, downStr);
}

QString TrayController::buildEffectiveTooltip() const {
    QString base = TrayIconGenerator::buildTooltip(connected_, snapshot_);
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    if (!connected_ || snapshot_.isEmpty() || !coreRunning || !isTraySpeedEnabled()) {
        return base;
    }
    const QString speedLine = L("代理速率: ", "Speed: ") +
                              QStringLiteral("↑ %1  ↓ %2")
                                  .arg(formatSpeedRate(liveUpRate_), formatSpeedRate(liveDownRate_));
    QStringList lines = base.split(QLatin1Char('\n'));
    if (!lines.isEmpty()) {
        lines.insert(1, speedLine);
    } else {
        lines << speedLine;
    }
    QString full = lines.join(QLatin1Char('\n'));
    if (full.size() > 124) {
        full = full.left(121) + QStringLiteral("...");
    }
    return full;
}

void TrayController::syncTrafficStream() {
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt(0);
    const QString secret = runtime.value(QStringLiteral("api_secret")).toString();
    if (!shouldStreamTraffic() || apiPort <= 0) {
        stopTrafficStream(true);
        return;
    }
    if (trafficReply_ && activeTrafficPort_ == apiPort && activeTrafficSecret_ == secret) {
        return;
    }
    startTrafficStream(apiPort, secret);
}

void TrayController::startTrafficStream(int apiPort, const QString& secret) {
    stopTrafficStream(false);
    if (!netMgr_ || apiPort <= 0) {
        return;
    }

    activeTrafficPort_ = apiPort;
    activeTrafficSecret_ = secret;

    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/traffic").arg(apiPort)));
    if (!secret.isEmpty()) {
        req.setRawHeader("Authorization", QByteArray("Bearer ") + secret.toUtf8());
    }

    QNetworkReply* reply = netMgr_->get(req);
    trafficReply_ = reply;

    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (!reply || reply != trafficReply_) {
            return;
        }
        trafficBuffer_.append(reply->readAll());
        bool gotUpdate = false;
        while (true) {
            const int nl = trafficBuffer_.indexOf('\n');
            if (nl < 0) {
                break;
            }
            const QByteArray line = trafficBuffer_.left(nl).trimmed();
            trafficBuffer_.remove(0, nl + 1);
            if (line.isEmpty()) {
                continue;
            }
            const QJsonDocument doc = QJsonDocument::fromJson(line);
            if (!doc.isObject()) {
                continue;
            }
            const QJsonObject obj = doc.object();
            liveUpRate_ = static_cast<qint64>(obj.value(QStringLiteral("up")).toDouble(0));
            liveDownRate_ = static_cast<qint64>(obj.value(QStringLiteral("down")).toDouble(0));
            gotUpdate = true;
        }
        if (gotUpdate) {
            updateLiveSpeedDisplay();
        }
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (trafficReply_ == reply) {
            trafficReply_ = nullptr;
            activeTrafficPort_ = 0;
            activeTrafficSecret_.clear();
            liveUpRate_ = 0;
            liveDownRate_ = 0;
            updateLiveSpeedDisplay();
            if (shouldStreamTraffic() && trafficReconnectTimer_) {
                trafficReconnectTimer_->start(1500);
            }
        }
        reply->deleteLater();
    });
}

void TrayController::stopTrafficStream(bool resetRates) {
    if (trafficReconnectTimer_) {
        trafficReconnectTimer_->stop();
    }
    if (trafficReply_) {
        trafficReply_->disconnect(this);
        trafficReply_->abort();
        trafficReply_->deleteLater();
        trafficReply_ = nullptr;
    }
    trafficBuffer_.clear();
    activeTrafficPort_ = 0;
    activeTrafficSecret_.clear();
    if (resetRates) {
        liveUpRate_ = 0;
        liveDownRate_ = 0;
    }
}

void TrayController::updateLiveSpeedDisplay() {
    if (liveSpeedAction_) {
        liveSpeedAction_->setText(formatMenuSpeedTitle());
    }
    const QString tooltip = buildEffectiveTooltip();
    if (tooltip != lastTooltip_) {
        lastTooltip_ = tooltip;
        trayIcon_->setToolTip(tooltip);
    }
}

void TrayController::rebuildTrayVisualsAndMenu(bool forceMenu) {
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    const QString preset = settings.value(QStringLiteral("tray_icon_preset")).toString(QStringLiteral("default"));
    const bool sysProxy = settings.value(QStringLiteral("system_proxy_enabled")).toBool(false);
    const bool enhanced = settings.value(QStringLiteral("enhanced_mode")).toBool(false);
    const bool aiLocked = settings.value(QStringLiteral("claudeProxyLockEnabled")).toBool(false);
    const QJsonArray profiles = snapshot_.value(QStringLiteral("profiles")).toArray();
    const bool armedStandby = profiles.isEmpty() && !aiLocked;
    const QString coreHealth = snapshot_.value(QStringLiteral("core_health")).toString();
    const QString guardMode = snapshot_.value(QStringLiteral("ai_guard")).toObject().value(QStringLiteral("mode")).toString();

    TrayVisualState vis = TrayVisualState::Disconnected;
    if (connected_ && !snapshot_.isEmpty()) {
        if (coreRunning) {
            if (armedStandby) vis = TrayVisualState::Idle;
            else if (enhanced) vis = TrayVisualState::EnhancedTun;
            else if (sysProxy) vis = TrayVisualState::SystemProxy;
            else vis = TrayVisualState::Idle;
        } else if (coreHealth == QStringLiteral("crash_loop") ||
                   coreHealth == QStringLiteral("restarting") ||
                   guardMode == QStringLiteral("blocking_leaks") ||
                   aiLocked) {
            vis = TrayVisualState::Alert;
        }
    }

    const QString iconKey = QStringLiteral("%1|%2|%3")
                                .arg(preset)
                                .arg(static_cast<int>(vis))
                                .arg(aiLocked ? 1 : 0);
    if (iconKey != lastIconKey_) {
        lastIconKey_ = iconKey;
        trayIcon_->setIcon(TrayIconGenerator::generate(preset, vis, aiLocked));
    }

    syncTrafficStream();
    updateLiveSpeedDisplay();

    const QByteArray nextSig = buildMenuSignature();
    if (!forceMenu && !menuDirty_ && nextSig == lastMenuSig_) {
        return;
    }
    if (isMenuTreeVisible()) {
        menuDirty_ = true;
        return;
    }
    rebuildMenuContents();
}

void TrayController::rebuildMenuContents() {
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);

    const QString preset = settings.value(QStringLiteral("tray_icon_preset")).toString(QStringLiteral("default"));
    const bool showSpeed = isTraySpeedEnabled();
    const bool sysProxy = settings.value(QStringLiteral("system_proxy_enabled")).toBool(false);
    const bool enhanced = settings.value(QStringLiteral("enhanced_mode")).toBool(false);
    const bool aiLocked = settings.value(QStringLiteral("claudeProxyLockEnabled")).toBool(false);
    const QString aiTarget = settings.value(QStringLiteral("claudeProxyLockTarget")).toString();
    const QString mode = settings.value(QStringLiteral("outbound_mode")).toString(QStringLiteral("rule")).toLower();
    const QString selProfile = settings.value(QStringLiteral("selected_profile")).toString(QStringLiteral("config"));
    const int mixedPort = runtime.value(QStringLiteral("mixed_port")).toInt(7890);

    lastMenuSig_ = buildMenuSignature();
    menuDirty_ = false;
    liveSpeedAction_.clear();

    const auto oldSubMenus = trayMenu_->findChildren<QMenu*>(QString(), Qt::FindDirectChildrenOnly);
    trayMenu_->clear();
    for (QMenu* sub : oldSubMenus) {
        sub->deleteLater();
    }

    if (connected_ && !snapshot_.isEmpty() && !coreRunning) {
        const QString coreHealth = snapshot_.value(QStringLiteral("core_health")).toString();
        const QString guardMode = snapshot_.value(QStringLiteral("ai_guard")).toObject().value(QStringLiteral("mode")).toString();
        QString warnText = L("⚠ 代理内核未运行（点击查看诊断）", "⚠ Proxy core stopped (Inspect)");
        if (coreHealth == QStringLiteral("restarting")) {
            warnText = L("↻ 代理内核正在自动恢复中…", "↻ Proxy core auto-recovering…");
        } else if (guardMode == QStringLiteral("blocking_leaks")) {
            warnText = L("🛡 内核中断 · AI 防漏网护栏已拦截直连", "🛡 Core Down · AI Leak Guard Blocking Direct");
        }
        QAction* coreWarnAct = trayMenu_->addAction(warnText);
        connect(coreWarnAct, &QAction::triggered, this, [this]() { openDiagnosticsDialog(); });
        QAction* restartNowAct = trayMenu_->addAction(L("↻ 立即重启代理内核", "↻ Restart Proxy Core Now"));
        connect(restartNowAct, &QAction::triggered, this, [this]() {
            if (!client_) return;
            QJsonObject p;
            p.insert(QStringLiteral("allow_uac"), true);
            client_->call(this, QStringLiteral("restart_core"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
                if (!ok && trayIcon_) {
                    trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
                }
            });
        });
        trayMenu_->addSeparator();
    }

    // 0. Live proxy speed & top subscription quota/expiry status row
    bool hasTopStatus = false;
    if (showSpeed && coreRunning) {
        QAction* speedAct = trayMenu_->addAction(formatMenuSpeedTitle());
        speedAct->setEnabled(false);
        liveSpeedAction_ = speedAct;
        hasTopStatus = true;
    }

    const QJsonObject activeSubInfo = snapshot_.value(QStringLiteral("active_subscription_info")).toObject();
    const QString subStatusLine = buildTopSubscriptionStatusText(selProfile, activeSubInfo);
    if (!subStatusLine.isEmpty()) {
        QAction* subStatusAct = trayMenu_->addAction(subStatusLine);
        subStatusAct->setEnabled(false);
        hasTopStatus = true;
    }
    if (hasTopStatus) {
        trayMenu_->addSeparator();
    }

    // 1. Open Console
    const QString openChord = resolveOpenMainWindowChord(settings);
    QString openTitle = L("打开控制台 (MetaCubeXD)", "Open Console (MetaCubeXD)");
    if (!openChord.isEmpty()) {
        openTitle += QLatin1Char('\t') + openChord;
    }
    QAction* openAct = trayMenu_->addAction(openTitle,
                                            this,
                                            &TrayController::openConsole);
    QFont boldFont = openAct->font();
    boldFont.setBold(true);
    openAct->setFont(boldFont);

    trayMenu_->addSeparator();

    // 2. Outbound Mode submenu
    QString modeTitle = L("出站模式", "Outbound Mode") + QStringLiteral(" (%1)").arg(mode.toUpper());
    if (aiLocked) {
        modeTitle += L(" [AI 锁定中]", " [AI Locked]");
    }
    QMenu* modeMenu = trayMenu_->addMenu(modeTitle);
    auto* modeGroup = new QActionGroup(modeMenu);
    const QList<QPair<QString, QString>> modes = {
        {QStringLiteral("rule"), L("规则判断 (Rule)", "Rule")},
        {QStringLiteral("global"), L("全局连接 (Global)", "Global")},
        {QStringLiteral("direct"), L("直接连接 (Direct)", "Direct")},
    };
    for (const auto& pair : modes) {
        QAction* act = modeMenu->addAction(pair.second);
        act->setCheckable(true);
        act->setChecked(mode == pair.first);
        act->setEnabled(connected_ && !aiLocked);
        modeGroup->addAction(act);
        const QString targetMode = pair.first;
        connect(act, &QAction::triggered, this, [this, targetMode]() {
            QJsonObject p;
            p.insert(QStringLiteral("mode"), targetMode);
            client_->call(this, QStringLiteral("set_outbound_mode"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
                if (!ok) {
                    trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
                }
            });
        });
    }

    // 3. Dynamic Proxy Groups (Selector groups prioritized first; relative YAML order preserved)
    const QJsonArray rawGroups = snapshot_.value(QStringLiteral("proxy_groups")).toArray();
    QList<QJsonObject> orderedGroups;
    orderedGroups.reserve(rawGroups.size());
    for (const QJsonValue& gv : rawGroups) {
        orderedGroups.append(gv.toObject());
    }
    std::stable_sort(orderedGroups.begin(), orderedGroups.end(), [](const QJsonObject& a, const QJsonObject& b) {
        return proxyGroupSortTier(a.value(QStringLiteral("type")).toString()) <
               proxyGroupSortTier(b.value(QStringLiteral("type")).toString());
    });

    bool addedGroupsSep = false;
    for (const QJsonObject& g : orderedGroups) {
        const QString gName = g.value(QStringLiteral("name")).toString();
        const QString gType = g.value(QStringLiteral("type")).toString();
        const QString now = g.value(QStringLiteral("now")).toString();
        const bool hasManual = g.value(QStringLiteral("has_manual_override")).toBool(false);

        if (gName == QStringLiteral("GLOBAL") && mode != QStringLiteral("global")) {
            continue;
        }
        if (!addedGroupsSep) {
            trayMenu_->addSeparator();
            addedGroupsSep = true;
        }

        const bool isLoadBalance = (gType.compare(QStringLiteral("LoadBalance"), Qt::CaseInsensitive) == 0 ||
                                    gType.compare(QStringLiteral("load-balance"), Qt::CaseInsensitive) == 0);
        const bool isRelay = (gType.compare(QStringLiteral("Relay"), Qt::CaseInsensitive) == 0);
        const bool isAutoGroup = (gType.compare(QStringLiteral("URLTest"), Qt::CaseInsensitive) == 0 ||
                                  gType.compare(QStringLiteral("Fallback"), Qt::CaseInsensitive) == 0);

        QString groupMenuTitle = gName;
        if (isLoadBalance) {
            groupMenuTitle = QStringLiteral("%1  (%2)").arg(gName, L("负载均衡", "Load Balance"));
        } else if (!now.isEmpty()) {
            groupMenuTitle = QStringLiteral("%1  (%2)").arg(gName, now);
        }
        if (hasManual) {
            groupMenuTitle += L(" [固定]", " [Pinned]");
        }
        QMenu* gMenu = trayMenu_->addMenu(groupMenuTitle);

        QAction* benchGrpAct = gMenu->addAction(L("测试本组延迟", "Test Group Latency"));
        benchGrpAct->setEnabled(connected_ && coreRunning);
        connect(benchGrpAct, &QAction::triggered, this, [this, gName]() {
            QJsonObject p;
            p.insert(QStringLiteral("group"), gName);
            client_->call(this, QStringLiteral("benchmark_group"), p, [this, gName](bool ok, const QJsonValue&, const QString& err, const QString&) {
                if (!ok) {
                    trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
                    return;
                }
                trayIcon_->showMessage(QStringLiteral("ClashFX"),
                                       L("策略组延迟测试已完成: ", "Latency test finished for group: ") + gName);
            });
        });
        gMenu->addSeparator();

        const QJsonArray items = g.value(QStringLiteral("items")).toArray();
        for (const QJsonValue& iv : items) {
            const QJsonObject it = iv.toObject();
            const QString itemName = it.value(QStringLiteral("name")).toString();
            const int delay = it.value(QStringLiteral("delay_ms")).toInt(0);
            const bool tested = it.value(QStringLiteral("tested")).toBool(false);
            QString title = itemName;
            if (delay > 0) {
                title += QStringLiteral("   (%1 ms)").arg(delay);
            } else if (tested && itemName != QStringLiteral("DIRECT") && itemName != QStringLiteral("REJECT")) {
                title += QStringLiteral("   (%1)").arg(L("超时", "Timeout"));
            }
            QAction* itemAct = gMenu->addAction(title);
            if (isLoadBalance || isRelay) {
                itemAct->setEnabled(false);
            } else {
                itemAct->setCheckable(true);
                itemAct->setChecked(itemName == now);
                connect(itemAct, &QAction::triggered, this, [this, gName, itemName]() {
                    QJsonObject p;
                    p.insert(QStringLiteral("group"), gName);
                    p.insert(QStringLiteral("target"), itemName);
                    client_->call(this, QStringLiteral("select_proxy"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
                        if (!ok) {
                            trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
                        }
                    });
                });
            }
        }

        const bool showDiag = (!isLoadBalance && !now.isEmpty() &&
                               now != QStringLiteral("DIRECT") && now != QStringLiteral("REJECT"));
        if (isAutoGroup || showDiag) {
            gMenu->addSeparator();
            if (isAutoGroup) {
                if (hasManual) {
                    QAction* autoAct = gMenu->addAction(L("恢复自动选择", "Restore Automatic Selection"));
                    connect(autoAct, &QAction::triggered, this, [this, gName]() {
                        QJsonObject p;
                        p.insert(QStringLiteral("group"), gName);
                        client_->call(this, QStringLiteral("restore_auto_selection"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
                            if (!ok) {
                                trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
                            }
                        });
                    });
                } else {
                    QAction* autoHintAct = gMenu->addAction(L("自动测速择优中", "Automatic Selection Active"));
                    autoHintAct->setEnabled(false);
                }
            }
            if (showDiag) {
                QAction* diagAct = gMenu->addAction(L("诊断当前节点…", "Diagnose Current Node…"));
                connect(diagAct, &QAction::triggered, this, [this, now]() {
                    openDiagnosticsDialog(now);
                });
            }
        }
    }

    trayMenu_->addSeparator();

    // 4. System Proxy / Enhanced TUN / Turn Off All
    if (aiLocked) {
        QAction* lockHint = trayMenu_->addAction(
            L("已由 AI 专用锁定接管代理开关与规则模式", "Proxy & Rule mode managed by AI Proxy Lock"));
        lockHint->setEnabled(false);
    }
    QAction* sysAct = trayMenu_->addAction(L("设置为系统代理", "Set as System Proxy"));
    sysAct->setCheckable(true);
    sysAct->setChecked(sysProxy);
    sysAct->setEnabled(connected_ && !aiLocked);
    connect(sysAct, &QAction::triggered, this, [this](bool checked) {
        QJsonObject p;
        p.insert(QStringLiteral("enabled"), checked);
        client_->call(this, QStringLiteral("set_system_proxy"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
            if (!ok) {
                trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
            }
        });
    });

    QAction* tunAct = trayMenu_->addAction(L("增强模式 (TUN)", "Enhanced Mode (TUN)"));
    tunAct->setCheckable(true);
    tunAct->setChecked(enhanced);
    tunAct->setEnabled(connected_ && !aiLocked);
    connect(tunAct, &QAction::triggered, this, [this](bool checked) {
        QJsonObject p;
        p.insert(QStringLiteral("enabled"), checked);
        p.insert(QStringLiteral("allow_uac"), true);
        client_->call(this, QStringLiteral("set_enhanced_mode"), p, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
            if (!ok) {
                trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
            }
        });
    });

    QAction* offAllAct = trayMenu_->addAction(L("关闭所有代理模式", "Turn Off All Proxy Modes"));
    offAllAct->setEnabled(connected_ && !aiLocked);
    connect(offAllAct, &QAction::triggered, this, [this]() {
        client_->call(this, QStringLiteral("turn_off_all_proxies"), QJsonObject(), [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
            if (!ok) {
                trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
            }
        });
    });

    trayMenu_->addSeparator();

    // 5. Exclusive features: AI Proxy Lock & Multi-Node Proxies
    QString aiMenuTitle = L("AI 专用锁定…", "AI Proxy Lock…");
    if (aiLocked && !aiTarget.isEmpty()) {
        aiMenuTitle += QStringLiteral("  [%1]").arg(aiTarget);
    }
    trayMenu_->addAction(aiMenuTitle, this, &TrayController::openAiLockDialog);
    trayMenu_->addAction(L("多节点固定端口代理…", "Multiple Node Proxies…"), this, &TrayController::openMultiNodeDialog);

    trayMenu_->addSeparator();

    // 6. Config submenu
    const QJsonArray profiles = snapshot_.value(QStringLiteral("profiles")).toArray();
    const QString cfgMenuTitle = profiles.isEmpty()
        ? L("配置管理", "Config")
        : (L("配置管理", "Config") + QStringLiteral(" (%1)").arg(selProfile));
    QMenu* cfgMenu = trayMenu_->addMenu(cfgMenuTitle);
    if (profiles.isEmpty()) {
        QAction* emptyAct = cfgMenu->addAction(L("暂无已导入订阅", "No Subscriptions"));
        emptyAct->setEnabled(false);
    } else {
        for (const QJsonValue& pv : profiles) {
            const QString pName = pv.toString();
            QAction* pAct = cfgMenu->addAction(pName);
            pAct->setCheckable(true);
            pAct->setChecked(pName == selProfile);
            connect(pAct, &QAction::triggered, this, [this, pName]() {
                auto doSelect = [this, pName]() {
                    QJsonObject p;
                    p.insert(QStringLiteral("name"), pName);
                    client_->call(this, QStringLiteral("select_profile"), p, [this, pName](bool ok, const QJsonValue&, const QString& err, const QString&) {
                        handleConfigMutationResult(
                            L("切换配置", "Switch Profile"),
                            [this, pName]() {
                                QJsonObject retryP;
                                retryP.insert(QStringLiteral("name"), pName);
                                client_->call(this, QStringLiteral("select_profile"), retryP);
                            },
                            ok,
                            err);
                    });
                };
                doSelect();
            });
        }
    }
    cfgMenu->addSeparator();
    cfgMenu->addAction(L("重载当前配置", "Reload Config"), this, [this]() {
        const QJsonObject p{{QStringLiteral("allow_uac"), true}};
        client_->call(this, QStringLiteral("reload_config"), p, [this, p](bool ok, const QJsonValue&, const QString& err, const QString&) {
            handleConfigMutationResult(
                L("重载当前配置", "Reload Config"),
                [this, p]() { client_->call(this, QStringLiteral("reload_config"), p); },
                ok,
                err);
        });
    });
    cfgMenu->addAction(L("配置补丁 (Profile Mixin)…", "Config Patch (Profile Mixin)…"), this, &TrayController::openRuleEditorDialog);
    cfgMenu->addAction(L("打开配置文件夹", "Open Config Folder"), this, [this]() {
        const QString dir = snapshot_.value(QStringLiteral("config_dir")).toString();
        if (!dir.isEmpty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
        }
    });
    cfgMenu->addAction(L("托管订阅管理…", "Managed Subscriptions…"), this, &TrayController::openSubscriptionsDialog);
    cfgMenu->addAction(L("更新 GEO 数据库 (MMDB / GeoSite)", "Update GEO Databases"), this, [this]() {
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("正在后台下载更新 GEO 数据库…", "Updating GEO databases in background…"));
        client_->call(this, QStringLiteral("update_geo_databases"), QJsonObject(), [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
            trayIcon_->showMessage(
                QStringLiteral("ClashFX"),
                ok ? L("GEO 数据库更新完成并已热重载。", "GEO databases updated and hot-reloaded.")
                   : I18n::translateBackendText(err),
                ok ? QSystemTrayIcon::Information : QSystemTrayIcon::Warning);
        });
    });

    // 7. Speed test & Copy terminal command
    QAction* benchAllAct = trayMenu_->addAction(L("一键延迟测速", "Latency Speed Test"), this, [this]() {
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("正在并发测试所有节点延迟…", "Testing latency across proxy nodes…"));
        client_->call(this, QStringLiteral("benchmark_all"), QJsonObject(), [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
            trayIcon_->showMessage(
                QStringLiteral("ClashFX"),
                ok ? L("全节点延迟测试已完成。", "Latency speed test finished.")
                   : I18n::translateBackendText(err),
                ok ? QSystemTrayIcon::Information : QSystemTrayIcon::Warning);
        });
    });
    benchAllAct->setEnabled(connected_ && coreRunning);

    QMenu* copyCmdMenu = trayMenu_->addMenu(L("复制终端代理命令", "Copy Terminal Proxy Command"));
    copyCmdMenu->addAction(QStringLiteral("PowerShell"), this, [this, mixedPort]() {
        const QString cmd = QStringLiteral(
            "$env:HTTP_PROXY=\"http://127.0.0.1:%1\"; $env:HTTPS_PROXY=\"http://127.0.0.1:%1\"; $env:ALL_PROXY=\"socks5://127.0.0.1:%1\"")
                                .arg(mixedPort);
        QApplication::clipboard()->setText(cmd);
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("PowerShell 代理环境变量命令已复制到剪贴板。", "PowerShell proxy command copied to clipboard."));
    });
    copyCmdMenu->addAction(QStringLiteral("CMD"), this, [this, mixedPort]() {
        const QString cmd = QStringLiteral(
            "set HTTP_PROXY=http://127.0.0.1:%1 & set HTTPS_PROXY=http://127.0.0.1:%1 & set ALL_PROXY=socks5://127.0.0.1:%1")
                                .arg(mixedPort);
        QApplication::clipboard()->setText(cmd);
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("CMD 代理环境变量命令已复制到剪贴板。", "CMD proxy command copied to clipboard."));
    });
    copyCmdMenu->addAction(QStringLiteral("Bash / WSL"), this, [this, mixedPort]() {
        const QString cmd = QStringLiteral(
            "export https_proxy=http://127.0.0.1:%1 http_proxy=http://127.0.0.1:%1 all_proxy=socks5://127.0.0.1:%1")
                                .arg(mixedPort);
        QApplication::clipboard()->setText(cmd);
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("Bash / WSL 代理环境变量命令已复制到剪贴板。", "Bash / WSL proxy command copied to clipboard."));
    });

    // 8. Settings submenu
    QMenu* settingsMenu = trayMenu_->addMenu(L("设置", "Settings"));
    settingsMenu->addAction(L("偏好设置…", "Preferences…"), this, &TrayController::openSettingsDialog);
    settingsMenu->addSeparator();

    auto addToggleSetting = [&](const QString& title, const QString& jsonKey, bool defaultVal = false) {
        QAction* act = settingsMenu->addAction(title);
        act->setCheckable(true);
        const bool checked = settings.contains(jsonKey) ? settings.value(jsonKey).toBool(defaultVal) : defaultVal;
        act->setChecked(checked);
        act->setEnabled(connected_);
        connect(act, &QAction::triggered, this, [this, jsonKey](bool checked) {
            mutateSettingBool(jsonKey, checked);
        });
    };

    addToggleSetting(L("显示 ClashFX 代理速率", "Show Proxy Speed"), QStringLiteral("show_tray_speed"), true);
    addToggleSetting(L("允许局域网连接 (Allow LAN)", "Allow LAN"), QStringLiteral("allow_lan"));
    addToggleSetting(L("启用 IPv6", "Enable IPv6"), QStringLiteral("ipv6"));
    addToggleSetting(L("绕过常用国内应用", "Bypass Common Chinese Apps"), QStringLiteral("bypass_cn_apps"));
    addToggleSetting(L("增强模式按原样使用配置", "Use Custom Config as-is"), QStringLiteral("custom_config_as_is"));
    addToggleSetting(L("开机自动启动", "Launch at Login"), QStringLiteral("launch_at_login"));

    settingsMenu->addSeparator();

    QMenu* iconStyleMenu = settingsMenu->addMenu(L("托盘图标风格", "Tray Icon Style"));
    const QList<QPair<QString, QString>> presets = {
        {QStringLiteral("default"), L("经典猫咪 (Default)", "Default Cat")},
        {QStringLiteral("monochrome"), L("极简闪电 (Monochrome)", "Monochrome Lightning")},
        {QStringLiteral("ocean"), L("海洋护盾 (Ocean)", "Ocean Shield")},
    };
    for (const auto& pr : presets) {
        QAction* act = iconStyleMenu->addAction(pr.second);
        act->setCheckable(true);
        act->setChecked(preset.compare(pr.first, Qt::CaseInsensitive) == 0);
        const QString val = pr.first;
        connect(act, &QAction::triggered, this, [this, val]() {
            mutateSettingString(QStringLiteral("tray_icon_preset"), val);
        });
    }

    QMenu* langMenu = settingsMenu->addMenu(L("语言 / Language", "Language / 语言"));
    for (const auto& lp : QList<QPair<QString, QString>>{
             {QStringLiteral("zh_CN"), QStringLiteral("简体中文")},
             {QStringLiteral("en_US"), QStringLiteral("English")},
         }) {
        QAction* act = langMenu->addAction(lp.second);
        act->setCheckable(true);
        act->setChecked(I18n::instance().language() == lp.first);
        const QString langCode = lp.first;
        connect(act, &QAction::triggered, this, [this, langCode]() {
            I18n::instance().setLanguage(langCode);
            mutateSettingString(QStringLiteral("language"), langCode);
        });
    }

    // 9. Help submenu
    QMenu* helpMenu = trayMenu_->addMenu(L("帮助与诊断", "Help & Diagnostics"));
    helpMenu->addAction(L("单节点测速诊断…", "Single-Node Diagnostic…"), this, [this]() { openDiagnosticsDialog(); });
    helpMenu->addAction(L("复制脱敏诊断报告", "Copy Redacted Diagnostic Info"), this, &TrayController::copyDiagnosticInfo);
    helpMenu->addAction(L("打开日志文件夹", "Open Logs Folder"), this, [this]() {
        const QString dir = snapshot_.value(QStringLiteral("logs_dir")).toString();
        if (!dir.isEmpty()) {
            QDir().mkpath(dir);
            QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
        }
    });
    helpMenu->addAction(L("检查版本更新…", "Check for Updates…"), this, &TrayController::checkForUpdates);
    helpMenu->addAction(L("关于 ClashFX", "About ClashFX"), this, &TrayController::showAboutBox);

    trayMenu_->addSeparator();
    trayMenu_->addAction(L("退出 ClashFX", "Quit ClashFX"), this, &TrayController::requestInteractiveQuit);
}

void TrayController::mutateSettingBool(const QString& key, bool value) {
    if (!client_) return;
    QJsonObject settings;
    settings.insert(key, value);
    QJsonObject params;
    params.insert(QStringLiteral("settings"), settings);
    client_->call(this, QStringLiteral("update_settings"), params, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
        if (!ok) {
            trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
        }
    });
}

void TrayController::mutateSettingString(const QString& key, const QString& value) {
    if (!client_) return;
    QJsonObject settings;
    settings.insert(key, value);
    QJsonObject params;
    params.insert(QStringLiteral("settings"), settings);
    client_->call(this, QStringLiteral("update_settings"), params, [this](bool ok, const QJsonValue&, const QString& err, const QString&) {
        if (!ok) {
            trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
        }
    });
}

void TrayController::importSchemeUri(const QString& uri) {
    if (!client_ || uri.isEmpty()) return;
    QJsonObject params;
    params.insert(QStringLiteral("uri"), uri);
    client_->call(this, QStringLiteral("import_url_scheme"), params, [this](bool ok, const QJsonValue& data, const QString& err, const QString&) {
        if (!ok) {
            trayIcon_->showMessage(QStringLiteral("ClashFX"),
                                   L("导入订阅链接失败: ", "Failed to import URI: ") + I18n::translateBackendText(err),
                                   QSystemTrayIcon::Warning);
            return;
        }
        const QString name = data.toObject().value(QStringLiteral("name")).toString();
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("已成功导入并激活配置: ", "Imported and activated profile: ") + name);
        client_->call(this, QStringLiteral("get_state"));
        openSubscriptionsDialog();
    });
}

void TrayController::copyDiagnosticInfo() {
    if (!client_) return;
    client_->call(this, QStringLiteral("get_diagnostic_info"), QJsonObject(), [this](bool ok, const QJsonValue& data, const QString& err, const QString&) {
        if (!ok) {
            trayIcon_->showMessage(QStringLiteral("ClashFX"), I18n::translateBackendText(err), QSystemTrayIcon::Warning);
            return;
        }
        const QString rep = data.toObject().value(QStringLiteral("report")).toString();
        QApplication::clipboard()->setText(rep);
        trayIcon_->showMessage(QStringLiteral("ClashFX"),
                               L("脱敏诊断信息已复制到剪贴板。", "Redacted diagnostic info copied to clipboard."));
    });
}

void TrayController::checkForUpdates() {
    if (!client_ || smokeMode_) return;
    client_->call(this, QStringLiteral("check_updates"), QJsonObject(), [this](bool ok, const QJsonValue& data, const QString& err, const QString&) {
        if (smokeMode_ || daemonQuitSent_) return;
        if (!ok) {
            QMessageBox::warning(modalDialogParent(), L("检查更新", "Check for Updates"), I18n::translateBackendText(err));
            return;
        }
        const QJsonObject res = data.toObject();
        const QString curVer = res.value(QStringLiteral("current_version")).toString();
        const bool avail = res.value(QStringLiteral("update_available")).toBool(false);
        const QString latest = res.value(QStringLiteral("latest_version")).toString();
        const QString url = res.value(QStringLiteral("download_url")).toString().isEmpty()
                                ? res.value(QStringLiteral("release_url")).toString()
                                : res.value(QStringLiteral("download_url")).toString();
        if (!avail) {
            QMessageBox::information(modalDialogParent(),
                                     L("检查更新", "Check for Updates"),
                                     L("当前已是最新版本 (", "You are running the latest version (") + curVer + QStringLiteral(")."));
            return;
        }
        const auto btn = QMessageBox::question(
            modalDialogParent(),
            L("发现新版本", "Update Available"),
            L("发现新版本 ", "New version available: ") + latest +
                L("\n是否立即在浏览器打开下载页面？", "\nOpen download page in browser now?"));
        if (btn == QMessageBox::Yes && !url.isEmpty()) {
            const QUrl parsedUrl(url.trimmed());
            const QString scheme = parsedUrl.scheme().toLower();
            if (parsedUrl.isValid() && (scheme == QLatin1String("http") || scheme == QLatin1String("https"))) {
                QDesktopServices::openUrl(parsedUrl);
            }
        }
    });
}

void TrayController::showAboutBox() {
    const QString ver = snapshot_.value(QStringLiteral("version")).toString(QStringLiteral("1.19.24"));
    QString coreVer = snapshot_.value(QStringLiteral("core_version")).toString().trimmed();
    if (coreVer.isEmpty()) {
        coreVer = QStringLiteral("v1.19.24");
    }
    const QString arch = snapshot_.value(QStringLiteral("arch")).toString();
    QMessageBox::about(
        modalDialogParent(),
        L("关于 ClashFX", "About ClashFX"),
        QStringLiteral("<h3>ClashFX for Windows</h3>"
                       "<p>Version: <b>%1</b> (%2)</p>"
                       "<p>Qt %3 + Microsoft Edge WebView2 + Mihomo Core %4</p>"
                       "<p>Features: AI Proxy Lock, Multi-Node Fixed Ports &amp; 204 Recovery, Wintun Service.</p>")
            .arg(ver, arch, QString::fromLatin1(qVersion()), coreVer));
}

void TrayController::openConsole() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::Dashboard);
    consoleWindow_->presentWindow();
}

void TrayController::openAiLockDialog() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::AiLock);
    consoleWindow_->presentWindow();
}

void TrayController::openMultiNodeDialog() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::MultiNode);
    consoleWindow_->presentWindow();
}

void TrayController::openRuleEditorDialog() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::Rules, 0);
    consoleWindow_->presentWindow();
}

void TrayController::openActiveRulesDialog() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::Rules, 2);
    consoleWindow_->presentWindow();
}

void TrayController::openSubscriptionsDialog() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::Subscriptions);
    consoleWindow_->presentWindow();
}

void TrayController::openDiagnosticsDialog(const QString& preselectNode) {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::Diagnostics, -1, preselectNode);
    consoleWindow_->presentWindow();
}

void TrayController::openSettingsDialog() {
    if (!consoleWindow_) {
        return;
    }
    consoleWindow_->navigateTo(ConsolePage::Settings);
    consoleWindow_->presentWindow();
}

void TrayController::requestInteractiveQuit() {
    if (promptingQuit_ || daemonQuitSent_) {
        return;
    }
    const QJsonObject settings = snapshot_.value(QStringLiteral("settings")).toObject();
    const bool aiLocked = settings.value(QStringLiteral("claudeProxyLockEnabled")).toBool(false);
    if (!aiLocked || !connected_ || !client_ || smokeMode_) {
        quitAll(false, false);
        return;
    }

    promptingQuit_ = true;
    client_->call(this, QStringLiteral("list_running_ai_clients"), QJsonObject(),
                  [this](bool ok, const QJsonValue& data, const QString&, const QString&) {
        if (daemonQuitSent_ || smokeMode_ || !connected_) {
            promptingQuit_ = false;
            return;
        }

        QStringList names;
        if (ok && data.isObject()) {
            const QJsonArray arr = data.toObject().value(QStringLiteral("names")).toArray();
            for (const QJsonValue& v : arr) {
                const QString n = v.toString().trimmed();
                if (!n.isEmpty()) {
                    names.append(n);
                }
            }
        }

        QMessageBox box(modalDialogParent());
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(L("退出 ClashFX（AI 专用锁定已开启）", "Quit ClashFX (AI Proxy Lock Active)"));
        if (!names.isEmpty()) {
            const QString zhList = names.join(QStringLiteral("、"));
            const QString enList = names.join(QStringLiteral(", "));
            box.setText(L("检测到正在运行的受保护 AI 工具：", "Running protected AI tools detected: ")
                        + (I18n::instance().isChinese() ? zhList : enList)
                        + L("。\n\n退出 ClashFX 将自动关闭系统代理并恢复本机直连上网。是否先关闭这些 AI 工具，防止它们在退出后直连窜网？",
                            ".\n\nQuitting ClashFX will turn off System Proxy and restore direct network access. Close these AI tools first so they cannot reconnect directly?"));
        } else {
            box.setText(L("当前已开启 AI 专用锁定（暂未检测到运行中的受保护 AI 工具）。\n\n退出 ClashFX 将自动关闭系统代理并恢复本机直连上网。是否在退出前仍检查并关闭 AI 工具以防窜网？",
                          "AI Proxy Lock is active (no running protected AI tools currently detected).\n\nQuitting ClashFX will turn off System Proxy and restore direct network access. Check and close any AI tools before exiting?"));
        }

        QPushButton* closeAiBtn = box.addButton(L("关闭 AI 工具并退出", "Close AI Tools & Quit"), QMessageBox::AcceptRole);
        QPushButton* quitOnlyBtn = box.addButton(L("仅退出 ClashFX", "Quit ClashFX Only"), QMessageBox::DestructiveRole);
        QPushButton* cancelBtn = box.addButton(L("取消", "Cancel"), QMessageBox::RejectRole);
        box.setDefaultButton(closeAiBtn);
        box.setEscapeButton(cancelBtn);
        box.exec();
        promptingQuit_ = false;

        if (daemonQuitSent_) {
            return;
        }
        if (box.clickedButton() == closeAiBtn) {
            AppLogger::instance().info(QStringLiteral("app"), QStringLiteral("AI lock quit prompt -> Close AI Tools & Quit (detected=%1)").arg(names.size()));
            quitAll(false, true);
        } else if (box.clickedButton() == quitOnlyBtn) {
            AppLogger::instance().info(QStringLiteral("app"), QStringLiteral("AI lock quit prompt -> Quit Only (detected=%1)").arg(names.size()));
            quitAll(false, false);
        } else {
            AppLogger::instance().info(QStringLiteral("app"), QStringLiteral("AI lock quit prompt -> Cancel"));
        }
    });
}

void TrayController::logAppHeartbeat() {
    const qint64 uptimeMin = qMax<qint64>(0, (QDateTime::currentMSecsSinceEpoch() - launchedEpochMs_) / 60000);
    const double memMB = AppLogger::processMemoryMB();
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    const int apiPort = snapshot_.value(QStringLiteral("runtime")).toObject().value(QStringLiteral("api_port")).toInt();
    const QString consoleSummary = consoleWindow_ ? consoleWindow_->diagnosticSummary() : QStringLiteral("none");
    AppLogger::instance().info(
        QStringLiteral("heartbeat"),
        QStringLiteral("uptime=%1m memMB=%2 daemonConnected=%3 coreRunning=%4 apiPort=%5 console=(%6)")
            .arg(uptimeMin)
            .arg(QString::number(memMB, 'f', 1))
            .arg(connected_ ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(coreRunning ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(apiPort)
            .arg(consoleSummary));
}

void TrayController::quitAll(bool forceRestoreProxy, bool killAiClients, bool killAiIfLocked) {
    AppLogger::instance().info(
        QStringLiteral("app"),
        QStringLiteral("quitAll forceRestore=%1 killAi=%2 killAiIfLocked=%3 connected=%4")
            .arg(forceRestoreProxy ? 1 : 0)
            .arg(killAiClients ? 1 : 0)
            .arg(killAiIfLocked ? 1 : 0)
            .arg((client_ && client_->isConnected()) ? 1 : 0));
    stopTrafficStream(false);
    if (forceRestoreProxy) {
        forceRestoreOnQuit_ = true;
    }
    if (killAiClients) {
        killAiClientsOnQuit_ = true;
    }
    if (killAiIfLocked) {
        killAiIfLockedOnQuit_ = true;
    }
    if (consoleWindow_) {
        consoleWindow_->setAllowClose(true);
        consoleWindow_->close();
    }
    if (client_ && client_->isConnected()) {
        daemonQuitSent_ = true;
        client_->stopReconnect();
        QJsonObject params;
        if (forceRestoreOnQuit_) {
            params.insert(QStringLiteral("force_restore_proxy"), true);
        }
        if (killAiClientsOnQuit_) {
            params.insert(QStringLiteral("kill_ai_clients"), true);
        }
        if (killAiIfLockedOnQuit_) {
            params.insert(QStringLiteral("kill_ai_if_locked"), true);
        }
        client_->call(QStringLiteral("quit_daemon"), params, [](bool, const QJsonValue&, const QString&, const QString&) {
            QTimer::singleShot(120, qApp, &QCoreApplication::quit);
        });
        QTimer::singleShot(800, qApp, &QCoreApplication::quit);
    } else {
        if (client_) {
            daemonQuitSent_ = true;
            client_->sendQuitDaemonSync(forceRestoreOnQuit_, 500, killAiClientsOnQuit_, killAiIfLockedOnQuit_);
        }
        QCoreApplication::quit();
    }
}

} // namespace clashfx
