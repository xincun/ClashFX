#include "ConsoleWindow.h"

#include "DaemonClient.h"
#include "I18n.h"
#include "ModernWidgets.h"
#include "TrayIconGenerator.h"
#include "AppLogger.h"
#include "WebView2Widget.h"

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonValue>
#include <QLabel>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QPushButton>
#include <QRect>
#include <QScreen>
#include <QSettings>
#include <QShowEvent>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace clashfx {

namespace {

QSettings uiSettings() {
    return QSettings(QStringLiteral("ClashFX"), QStringLiteral("ClashFXDesktop"));
}

int htCodeForEdge(const QString& edge) {
#ifdef Q_OS_WIN
    if (edge == QLatin1String("top")) return HTTOP;
    if (edge == QLatin1String("bottom")) return HTBOTTOM;
    if (edge == QLatin1String("left")) return HTLEFT;
    if (edge == QLatin1String("right")) return HTRIGHT;
    if (edge == QLatin1String("top-left")) return HTTOPLEFT;
    if (edge == QLatin1String("top-right")) return HTTOPRIGHT;
    if (edge == QLatin1String("bottom-left")) return HTBOTTOMLEFT;
    if (edge == QLatin1String("bottom-right")) return HTBOTTOMRIGHT;
#else
    Q_UNUSED(edge);
#endif
    return 0;
}

} // namespace

ConsoleWindow::ConsoleWindow(DaemonClient* client, bool smokeMode, QWidget* parent)
    : QMainWindow(parent),
      client_(client),
      netMgr_(new QNetworkAccessManager(this)),
      smokeMode_(smokeMode) {
    setObjectName(QStringLiteral("ClashConsoleWindow"));
    setWindowTitle(QStringLiteral("ClashFX"));
    setWindowIcon(TrayIconGenerator::appIcon());
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowMinimizeButtonHint |
                   Qt::WindowMaximizeButtonHint | Qt::WindowSystemMenuHint);
    setMinimumSize(960, 620);

    theme_ = uiSettings().value(QStringLiteral("ui/theme"), QStringLiteral("dark")).toString();
    if (theme_ != QLatin1String("light")) {
        theme_ = QStringLiteral("dark");
    }

    stack_ = new QStackedWidget(this);
    stack_->setContentsMargins(0, 0, 0, 0);
    setCentralWidget(stack_);

    webView_ = new WebView2Widget(stack_);
    webView_->setThemeDark(theme_ == QLatin1String("dark"));
    stack_->addWidget(webView_);

    // Minimal fallback screen shown only if WebView2 initialization fails
    fallbackWidget_ = new QWidget(stack_);
    fallbackWidget_->setStyleSheet(
        QStringLiteral("QWidget { background: #0b0d12; color: #f1f5f9; }"));
    auto* fbLayout = new QVBoxLayout(fallbackWidget_);
    fbLayout->setAlignment(Qt::AlignCenter);
    fbLayout->setSpacing(12);
    fallbackLabel_ = new QLabel(
        L("正在加载 ClashFX 界面...", "Loading ClashFX interface..."), fallbackWidget_);
    fallbackLabel_->setWordWrap(true);
    fallbackLabel_->setAlignment(Qt::AlignCenter);
    fallbackLabel_->setMaximumWidth(540);
    fallbackLabel_->setStyleSheet(QStringLiteral("font-size: 13px; color: #94a3b8;"));
    auto* retryBtn = new QPushButton(L("重新加载界面", "Reload UI"), fallbackWidget_);
    retryBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #3b82f6; color: #ffffff; border: none; border-radius: 8px; "
        "padding: 8px 18px; font-weight: 600; }"
        "QPushButton:hover { background: #2563eb; }"));
    fbLayout->addWidget(fallbackLabel_);
    fbLayout->addWidget(retryBtn, 0, Qt::AlignCenter);
    stack_->addWidget(fallbackWidget_);
    stack_->setCurrentWidget(webView_);

    connect(retryBtn, &QPushButton::clicked, this, [this]() {
        stack_->setCurrentWidget(webView_);
        webView_->retryInitialize();
    });
    connect(webView_, &WebView2Widget::webViewReady, this, [this]() {
        stack_->setCurrentWidget(webView_);
    });
    connect(webView_, &WebView2Widget::webViewFailed, this, &ConsoleWindow::onWebViewFailed);
    connect(webView_, &WebView2Widget::webMessageReceived, this, &ConsoleWindow::onWebMessageReceived);

    connect(&I18n::instance(), &I18n::languageChanged, this, [this](const QString& lang) {
        if (uiReady_) {
            webView_->postJsonMessage(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("language")},
                {QStringLiteral("language"), lang},
            });
        }
    });

    telemetryTimer_ = new QTimer(this);
    telemetryTimer_->setInterval(1500);
    connect(telemetryTimer_, &QTimer::timeout, this, &ConsoleWindow::pollTelemetrySnapshot);

    trafficReconnectTimer_ = new QTimer(this);
    trafficReconnectTimer_->setSingleShot(true);
    connect(trafficReconnectTimer_, &QTimer::timeout, this, &ConsoleWindow::syncTelemetryState);

    restoreWindowGeometry();
    Win11Dwm::applyFramelessRoundedChrome(this, theme_ == QLatin1String("dark"));
}

ConsoleWindow::~ConsoleWindow() {
    saveWindowGeometry();
    stopTrafficStream();
}

void ConsoleWindow::applySnapshot(bool connected, const QJsonObject& snapshot) {
    connected_ = connected;
    snapshot_ = snapshot;
    if (uiReady_) {
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("state")},
            {QStringLiteral("connected"), connected_},
            {QStringLiteral("snapshot"), snapshot_},
        });
    }
    syncTelemetryState();
}

void ConsoleWindow::navigateTo(ConsolePage page, int subTab, const QString& diagNode) {
    emit hotkeyRecordingChanged(false);
    currentPage_ = page;
    pendingSubTab_ = subTab;
    pendingDiagNode_ = diagNode;
    if (uiReady_) {
        QJsonObject msg{
            {QStringLiteral("type"), QStringLiteral("navigate")},
            {QStringLiteral("page"), static_cast<int>(page)},
            {QStringLiteral("subTab"), subTab},
        };
        if (!diagNode.isEmpty()) {
            msg.insert(QStringLiteral("diagNode"), diagNode);
        }
        webView_->postJsonMessage(msg);
    }
}

void ConsoleWindow::presentWindow() {
    const bool wasVisible = isVisible();
    const bool wasMin = isMinimized();
    if (isMinimized()) {
        showNormal();
    }
    show();
    raise();
    activateWindow();
#ifdef Q_OS_WIN
    if (HWND hwnd = reinterpret_cast<HWND>(winId())) {
        if (IsIconic(hwnd)) {
            ShowWindow(hwnd, SW_RESTORE);
        }
        SetForegroundWindow(hwnd);
    }
#endif
    Win11Dwm::applyFramelessRoundedChrome(this, theme_ == QLatin1String("dark"));
    webView_->setPageActive(true);
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt();
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    AppLogger::instance().info(
        QStringLiteral("console"),
        QStringLiteral("presentWindow wasVisible=%1 wasMin=%2 size=%3x%4 uiReady=%5 connected=%6 coreRunning=%7 apiPort=%8 page=%9 wv=(%10)")
            .arg(wasVisible ? 1 : 0)
            .arg(wasMin ? 1 : 0)
            .arg(width())
            .arg(height())
            .arg(uiReady_ ? 1 : 0)
            .arg(connected_ ? 1 : 0)
            .arg(coreRunning ? 1 : 0)
            .arg(apiPort)
            .arg(static_cast<int>(currentPage_))
            .arg(webView_->diagnosticSummary()));
    pushWindowState();
    syncTelemetryState();
    if (!smokeMode_ && smokeTestMs_ <= 0 && uiReady_) {
        webView_->runHealthProbe(QStringLiteral("present_window"));
    }
}

void ConsoleWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    Win11Dwm::applyFramelessRoundedChrome(this, theme_ == QLatin1String("dark"));
    webView_->setPageActive(true);
    pushWindowState();
    syncTelemetryState();
}

void ConsoleWindow::hideEvent(QHideEvent* event) {
    emit hotkeyRecordingChanged(false);
    QMainWindow::hideEvent(event);
    AppLogger::instance().info(
        QStringLiteral("console"),
        QStringLiteral("hideEvent page=%1 uiReady=%2").arg(static_cast<int>(currentPage_)).arg(uiReady_ ? 1 : 0));
    webView_->setPageActive(false);
    stopTrafficStream();
    if (telemetryTimer_) {
        telemetryTimer_->stop();
    }
}

void ConsoleWindow::closeEvent(QCloseEvent* event) {
    saveWindowGeometry();
    bool sessionEnding = false;
#ifndef QT_NO_SESSIONMANAGER
    if (auto* guiApp = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        sessionEnding = guiApp->isSavingSession();
    }
#endif
    if (allowClose_ || sessionEnding) {
        stopTrafficStream();
        event->accept();
        return;
    }
    hide();
    event->ignore();
}

void ConsoleWindow::changeEvent(QEvent* event) {
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        pushWindowState();
    }
}

bool ConsoleWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
#ifdef Q_OS_WIN
    if (eventType == "windows_generic_MSG" || eventType == "windows_dispatcher_MSG") {
        MSG* msg = static_cast<MSG*>(message);
        if (msg->message == WM_QUERYENDSESSION || msg->message == WM_ENDSESSION) {
            AppLogger::instance().info(QStringLiteral("power"), QStringLiteral("WM_ENDSESSION/QUERYENDSESSION msg=0x%1").arg(msg->message, 0, 16));
            allowClose_ = true;
        }
        if (msg->message == WM_POWERBROADCAST) {
            if (msg->wParam == PBT_APMSUSPEND) {
                AppLogger::instance().info(QStringLiteral("power"), QStringLiteral("WM_POWERBROADCAST PBT_APMSUSPEND visible=%1").arg(isVisible() ? 1 : 0));
            } else if (msg->wParam == PBT_APMRESUMEAUTOMATIC || msg->wParam == PBT_APMRESUMESUSPEND) {
                AppLogger::instance().info(
                    QStringLiteral("power"),
                    QStringLiteral("WM_POWERBROADCAST resume wParam=0x%1 visible=%2 uiReady=%3 wv=(%4)")
                        .arg(static_cast<qulonglong>(msg->wParam), 0, 16)
                        .arg(isVisible() ? 1 : 0)
                        .arg(uiReady_ ? 1 : 0)
                        .arg(webView_ ? webView_->diagnosticSummary() : QStringLiteral("null")));
                if (isVisible() && webView_ && !smokeMode_ && smokeTestMs_ <= 0) {
                    webView_->runHealthProbe(QStringLiteral("power_resume"));
                }
            }
        }
        if (msg->message == WM_DISPLAYCHANGE
#ifdef WM_DPICHANGED
            || msg->message == WM_DPICHANGED
#endif
        ) {
            AppLogger::instance().info(
                QStringLiteral("console"),
                QStringLiteral("display/DPI change msg=0x%1 visible=%2 size=%3x%4")
                    .arg(msg->message, 0, 16)
                    .arg(isVisible() ? 1 : 0)
                    .arg(width())
                    .arg(height()));
        }
        if (msg->message == WM_NCCALCSIZE && msg->wParam == TRUE) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(msg->lParam);
            if (IsZoomed(msg->hwnd)) {
                HMONITOR mon = MonitorFromWindow(msg->hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(mon, &mi)) {
                    params->rgrc[0] = mi.rcWork;
                }
            }
            *result = 0;
            return true;
        }
        if (msg->message == WM_GETMINMAXINFO) {
            HMONITOR mon = MonitorFromWindow(msg->hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(msg->lParam);
                mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
                mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
                mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
                mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
            }
            *result = 0;
            return false;
        }
    }
#else
    Q_UNUSED(eventType);
    Q_UNUSED(message);
    Q_UNUSED(result);
#endif
    return QMainWindow::nativeEvent(eventType, message, result);
}

void ConsoleWindow::onWebViewFailed(const QString& reason) {
    AppLogger::instance().error(
        QStringLiteral("console"),
        QStringLiteral("onWebViewFailed: %1 (wv=%2)").arg(reason, webView_ ? webView_->diagnosticSummary() : QStringLiteral("null")));
    if (fallbackLabel_) {
        fallbackLabel_->setText(reason);
    }
    stack_->setCurrentWidget(fallbackWidget_);
}

void ConsoleWindow::pushWindowState() {
    if (!uiReady_) return;
    webView_->postJsonMessage(QJsonObject{
        {QStringLiteral("type"), QStringLiteral("window_state")},
        {QStringLiteral("maximized"), isMaximized()},
        {QStringLiteral("fullscreen"), isFullScreen()},
    });
}

void ConsoleWindow::pushInitPayload() {
    QJsonObject initMsg{
        {QStringLiteral("type"), QStringLiteral("init")},
        {QStringLiteral("connected"), connected_},
        {QStringLiteral("platform"), QStringLiteral("windows")},
        {QStringLiteral("snapshot"), snapshot_},
        {QStringLiteral("language"), I18n::instance().language()},
        {QStringLiteral("theme"), theme_},
        {QStringLiteral("page"), static_cast<int>(currentPage_)},
        {QStringLiteral("subTab"), pendingSubTab_},
        {QStringLiteral("maximized"), isMaximized()},
        {QStringLiteral("fullscreen"), isFullScreen()},
        {QStringLiteral("smokeMode"), smokeMode_ || smokeTestMs_ > 0},
    };
    if (!pendingDiagNode_.isEmpty()) {
        initMsg.insert(QStringLiteral("diagNode"), pendingDiagNode_);
    }
    webView_->postJsonMessage(initMsg);
}

void ConsoleWindow::onWebMessageReceived(const QJsonObject& msg) {
    const QString type = msg.value(QStringLiteral("type")).toString();

    if (type == QLatin1String("ui_ready")) {
        uiReady_ = true;
        const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
        const int apiPort = runtime.value(QStringLiteral("api_port")).toInt();
        const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
        AppLogger::instance().info(
            QStringLiteral("webview2"),
            QStringLiteral("received ui_ready connected=%1 coreRunning=%2 apiPort=%3 page=%4")
                .arg(connected_ ? 1 : 0)
                .arg(coreRunning ? 1 : 0)
                .arg(apiPort)
                .arg(static_cast<int>(currentPage_)));
        pushInitPayload();
        syncTelemetryState();
        return;
    }

    if (type == QLatin1String("app_log")) {
        const QString level = msg.value(QStringLiteral("level")).toString(QStringLiteral("INFO"));
        const QString source = msg.value(QStringLiteral("source")).toString(QStringLiteral("app-web"));
        const QString text = msg.value(QStringLiteral("message")).toString();
        QString detailSuffix;
        const QJsonValue detailVal = msg.value(QStringLiteral("detail"));
        if (detailVal.isString() && !detailVal.toString().isEmpty()) {
            detailSuffix = QStringLiteral(" detail=") + detailVal.toString();
        } else if (detailVal.isObject()) {
            detailSuffix = QStringLiteral(" detail=") + QString::fromUtf8(QJsonDocument(detailVal.toObject()).toJson(QJsonDocument::Compact));
        } else if (detailVal.isArray()) {
            detailSuffix = QStringLiteral(" detail=") + QString::fromUtf8(QJsonDocument(detailVal.toArray()).toJson(QJsonDocument::Compact));
        }
        AppLogger::instance().log(source, level, text + detailSuffix);
        return;
    }

    if (type == QLatin1String("smoke_report")) {
        finishSmokeTest(msg.value(QStringLiteral("dom")).toObject(), QString());
        return;
    }

    if (type == QLatin1String("nav_sync")) {
        const int pageIdx = msg.value(QStringLiteral("page")).toInt(0);
        if (pageIdx >= 0 && pageIdx <= 6) {
            currentPage_ = static_cast<ConsolePage>(pageIdx);
        }
        pendingSubTab_ = msg.value(QStringLiteral("subTab")).toInt(-1);
        pendingDiagNode_.clear();
        return;
    }

    if (type == QLatin1String("rpc")) {
        handleRpcMessage(msg);
        return;
    }

    if (type == QLatin1String("mihomo_api")) {
        handleMihomoMessage(msg);
        return;
    }

    if (type == QLatin1String("native_action")) {
        handleNativeAction(msg);
        return;
    }

    if (type == QLatin1String("set_theme")) {
        applyThemePreference(msg.value(QStringLiteral("theme")).toString());
        return;
    }

    if (type == QLatin1String("set_language")) {
        const QString lang = msg.value(QStringLiteral("language")).toString();
        if (lang == QLatin1String("zh_CN") || lang == QLatin1String("en_US")) {
            I18n::instance().setLanguage(lang);
        }
        return;
    }

    if (type == QLatin1String("telemetry_subscribe")) {
        const bool enabled = msg.value(QStringLiteral("enabled")).toBool(false);
        const bool includeConn = msg.value(QStringLiteral("include_connections")).toBool(false);
        telemetryConnections_ = enabled && includeConn;
        syncTelemetryState();
        return;
    }

    if (type == QLatin1String("window_drag")) {
#ifdef Q_OS_WIN
        ReleaseCapture();
        POINT pt{};
        GetCursorPos(&pt);
        SendMessageW(reinterpret_cast<HWND>(winId()), WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(pt.x, pt.y));
#endif
        return;
    }

    if (type == QLatin1String("window_resize")) {
#ifdef Q_OS_WIN
        if (!isMaximized()) {
            const int ht = htCodeForEdge(msg.value(QStringLiteral("edge")).toString());
            if (ht != 0) {
                ReleaseCapture();
                POINT pt{};
                GetCursorPos(&pt);
                SendMessageW(reinterpret_cast<HWND>(winId()), WM_NCLBUTTONDOWN, ht, MAKELPARAM(pt.x, pt.y));
            }
        }
#endif
        return;
    }

    if (type == QLatin1String("window_control")) {
        const QString action = msg.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("minimize")) {
            showMinimized();
        } else if (action == QLatin1String("maximize") || action == QLatin1String("toggle_maximize")) {
            if (isMaximized()) {
                showNormal();
            } else {
                showMaximized();
            }
        } else if (action == QLatin1String("close")) {
            close();
        }
        return;
    }
}

void ConsoleWindow::handleRpcMessage(const QJsonObject& msg) {
    const QJsonValue id = msg.value(QStringLiteral("id"));
    const QString method = msg.value(QStringLiteral("method")).toString();
    const QJsonObject params = msg.value(QStringLiteral("params")).toObject();

    if (!client_) {
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("rpc_result")},
            {QStringLiteral("id"), id},
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("DaemonClient unavailable")},
        });
        return;
    }

    client_->call(this, method, params, [this, id](bool ok, const QJsonValue& data, const QString& err, const QString& code) {
        if (!uiReady_) return;
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("rpc_result")},
            {QStringLiteral("id"), id},
            {QStringLiteral("ok"), ok},
            {QStringLiteral("data"), data},
            {QStringLiteral("error"), I18n::translateBackendText(err)},
            {QStringLiteral("error_code"), code},
        });
    });
}

void ConsoleWindow::handleMihomoMessage(const QJsonObject& msg) {
    const QJsonValue id = msg.value(QStringLiteral("id"));
    const QString verb = msg.value(QStringLiteral("method")).toString(QStringLiteral("GET")).toUpper();
    QString path = msg.value(QStringLiteral("path")).toString();
    if (!path.startsWith(QLatin1Char('/'))) {
        path.prepend(QLatin1Char('/'));
    }

    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt();
    const QString secret = runtime.value(QStringLiteral("api_secret")).toString();
    if (apiPort <= 0) {
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("mihomo_result")},
            {QStringLiteral("id"), id},
            {QStringLiteral("ok"), false},
            {QStringLiteral("status"), 0},
            {QStringLiteral("error"), QStringLiteral("Mihomo API port unavailable")},
        });
        return;
    }

    const QUrl url(QStringLiteral("http://127.0.0.1:%1%2").arg(apiPort).arg(path));
    QNetworkRequest req(url);
    req.setTransferTimeout(8000);
    if (!secret.isEmpty()) {
        req.setRawHeader("Authorization", QByteArray("Bearer ") + secret.toUtf8());
    }

    QByteArray bodyBytes;
    const QJsonValue bodyVal = msg.value(QStringLiteral("body"));
    if (!bodyVal.isUndefined() && !bodyVal.isNull() && verb != QLatin1String("GET") && verb != QLatin1String("DELETE")) {
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        if (bodyVal.isObject()) {
            bodyBytes = QJsonDocument(bodyVal.toObject()).toJson(QJsonDocument::Compact);
        } else if (bodyVal.isArray()) {
            bodyBytes = QJsonDocument(bodyVal.toArray()).toJson(QJsonDocument::Compact);
        } else {
            bodyBytes = bodyVal.toString().toUtf8();
        }
    }

    QNetworkReply* reply = netMgr_->sendCustomRequest(req, verb.toUtf8(), bodyBytes);
    connect(reply, &QNetworkReply::finished, this, [this, reply, id, verb, path, apiPort]() {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray payload = reply->readAll();
        const bool netOk = (reply->error() == QNetworkReply::NoError);
        const QString errStr = netOk ? QString() : reply->errorString();
        reply->deleteLater();

        const bool callOk = (netOk && status >= 200 && status < 300);
        if (!callOk) {
            AppLogger::instance().logThrottled(
                QStringLiteral("mihomo-%1-%2-%3").arg(verb, path).arg(status),
                15000,
                QStringLiteral("mihomo-api"),
                QStringLiteral("WARN"),
                QStringLiteral("%1 %2 failed (port=%3, status=%4, err=%5)").arg(verb, path).arg(apiPort).arg(status).arg(errStr));
        }

        QJsonValue parsed;
        if (!payload.trimmed().isEmpty()) {
            const QJsonDocument doc = QJsonDocument::fromJson(payload);
            if (doc.isObject()) parsed = doc.object();
            else if (doc.isArray()) parsed = doc.array();
            else parsed = QString::fromUtf8(payload);
        }

        if (!uiReady_) return;
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("mihomo_result")},
            {QStringLiteral("id"), id},
            {QStringLiteral("ok"), callOk},
            {QStringLiteral("status"), status},
            {QStringLiteral("data"), parsed},
            {QStringLiteral("error"), errStr},
        });
    });
}

void ConsoleWindow::handleNativeAction(const QJsonObject& msg) {
    const QJsonValue id = msg.value(QStringLiteral("id"));
    const QString action = msg.value(QStringLiteral("action")).toString();

    auto reply = [this, id](bool ok, const QJsonValue& data = QJsonValue(), const QString& err = QString()) {
        if (!uiReady_ || id.isUndefined()) return;
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("native_result")},
            {QStringLiteral("id"), id},
            {QStringLiteral("ok"), ok},
            {QStringLiteral("data"), data},
            {QStringLiteral("error"), err},
        });
    };

    if (action == QLatin1String("copy_text")) {
        if (auto* cb = QApplication::clipboard()) {
            cb->setText(msg.value(QStringLiteral("text")).toString());
        }
        reply(true, QJsonObject{{QStringLiteral("copied"), true}});
        return;
    }

    if (action == QLatin1String("read_clipboard")) {
        const QString text = QApplication::clipboard() ? QApplication::clipboard()->text() : QString();
        reply(true, QJsonObject{{QStringLiteral("text"), text}});
        return;
    }

    if (action == QLatin1String("open_path")) {
        const QString path = msg.value(QStringLiteral("path")).toString();
        const bool ok = !path.isEmpty() && QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        reply(ok, QJsonValue(), ok ? QString() : QStringLiteral("Failed to open path"));
        return;
    }

    if (action == QLatin1String("open_url")) {
        const QUrl url(msg.value(QStringLiteral("url")).toString());
        const bool allowed = url.isValid() &&
                             (url.scheme() == QLatin1String("http") || url.scheme() == QLatin1String("https"));
        const bool ok = allowed && QDesktopServices::openUrl(url);
        reply(ok, QJsonValue(), ok ? QString() : QStringLiteral("Invalid or blocked URL"));
        return;
    }

    if (action == QLatin1String("pick_directory")) {
        const QString title = msg.value(QStringLiteral("title")).toString(
            L("选择目录", "Select Directory"));
        const QString initial = msg.value(QStringLiteral("initial")).toString();
        const QString picked = QFileDialog::getExistingDirectory(this, title, initial);
        reply(true, QJsonObject{{QStringLiteral("path"), picked}});
        return;
    }

    if (action == QLatin1String("launch_chrome_proxy")) {
        const int port = msg.value(QStringLiteral("port")).toInt();
        if (port <= 0 || port > 65535) {
            reply(false, QJsonValue(), L("代理端口无效", "Invalid proxy port"));
            return;
        }
        const QString exe = findChromiumExecutable();
        if (exe.isEmpty()) {
            reply(false, QJsonValue(), L("未找到 Chrome / Edge / Brave / Chromium 浏览器", "Chrome / Edge / Brave / Chromium browser not found"));
            return;
        }
        const QString dataBase = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        const QString profileDir = QDir::toNativeSeparators(
            QStringLiteral("%1/ChromeProfiles/port_%2").arg(dataBase).arg(port));
        QDir().mkpath(profileDir);
        const QStringList args{
            QStringLiteral("--proxy-server=http://127.0.0.1:%1").arg(port),
            QStringLiteral("--user-data-dir=%1").arg(profileDir),
            QStringLiteral("--no-first-run"),
            QStringLiteral("--no-default-browser-check"),
        };
        const bool launched = QProcess::startDetached(exe, args);
        reply(launched, QJsonObject{{QStringLiteral("exe"), exe}},
              launched ? QString() : L("启动浏览器失败", "Failed to launch browser"));
        return;
    }

    if (action == QLatin1String("reload_ui")) {
        AppLogger::instance().info(
            QStringLiteral("webview2"),
            QStringLiteral("native reload_ui requested (%1)").arg(webView_->diagnosticSummary()));
        webView_->reloadApp();
        reply(true);
        return;
    }

    if (action == QLatin1String("probe_console_health")) {
        const QString reason = msg.value(QStringLiteral("reason")).toString(QStringLiteral("unknown"));
        probeConsoleBackendHealth(reason);
        reply(true, QJsonObject{{QStringLiteral("probed"), true}});
        return;
    }

    if (action == QLatin1String("set_hotkey_recording")) {
        const bool active = msg.value(QStringLiteral("active")).toBool(false);
        emit hotkeyRecordingChanged(active);
        reply(true, QJsonObject{{QStringLiteral("active"), active}});
        return;
    }

    reply(false, QJsonValue(), QStringLiteral("Unknown native action"));
}

QString ConsoleWindow::diagnosticSummary() const {
    return QStringLiteral("visible=%1 size=%2x%3 uiReady=%4 page=%5 wv=(%6)")
        .arg(isVisible() ? 1 : 0)
        .arg(width())
        .arg(height())
        .arg(uiReady_ ? 1 : 0)
        .arg(static_cast<int>(currentPage_))
        .arg(webView_ ? webView_->diagnosticSummary() : QStringLiteral("null"));
}

void ConsoleWindow::probeConsoleBackendHealth(const QString& reason) {
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt();
    const QString secret = runtime.value(QStringLiteral("api_secret")).toString();
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    const QString dashUrl = snapshot_.value(QStringLiteral("dashboard_url")).toString();
    AppLogger::instance().info(
        QStringLiteral("console-probe"),
        QStringLiteral("start reason=%1 visible=%2 uiReady=%3 connected=%4 coreRunning=%5 apiPort=%6 secretSet=%7 dashUrl=%8 wv=(%9)")
            .arg(reason)
            .arg(isVisible() ? 1 : 0)
            .arg(uiReady_ ? 1 : 0)
            .arg(connected_ ? 1 : 0)
            .arg(coreRunning ? 1 : 0)
            .arg(apiPort)
            .arg(secret.isEmpty() ? 0 : 1)
            .arg(AppLogger::sanitize(dashUrl))
            .arg(webView_ ? webView_->diagnosticSummary() : QStringLiteral("null")));

    if (apiPort <= 0) {
        AppLogger::instance().warn(
            QStringLiteral("console-probe"),
            QStringLiteral("skipping HTTP probe (reason=%1): apiPort=%2").arg(reason).arg(apiPort));
        return;
    }

    const QStringList endpoints{QStringLiteral("/version"), QStringLiteral("/ui/")};
    for (const QString& endpoint : endpoints) {
        QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(apiPort).arg(endpoint)));
        req.setTransferTimeout(4000);
        req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        if (!secret.isEmpty()) {
            req.setRawHeader("Authorization", QByteArray("Bearer ") + secret.toUtf8());
        }
        const qint64 startedMs = QDateTime::currentMSecsSinceEpoch();
        QNetworkReply* reply = netMgr_->get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, apiPort, endpoint, startedMs]() {
            const qint64 elapsedMs = QDateTime::currentMSecsSinceEpoch() - startedMs;
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray body = reply->readAll();
            const bool netOk = (reply->error() == QNetworkReply::NoError);
            const QString errStr = reply->errorString();
            reply->deleteLater();
            if (!netOk && status == 0) {
                AppLogger::instance().error(
                    QStringLiteral("console-probe"),
                    QStringLiteral("GET 127.0.0.1:%1%2 FAILED (%3ms): %4").arg(apiPort).arg(endpoint).arg(elapsedMs).arg(errStr));
            } else if (status < 200 || status >= 400) {
                const QString preview = QString::fromUtf8(body.left(160));
                AppLogger::instance().warn(
                    QStringLiteral("console-probe"),
                    QStringLiteral("GET 127.0.0.1:%1%2 HTTP %3 bytes=%4 (%5ms) body=%6")
                        .arg(apiPort).arg(endpoint).arg(status).arg(body.size()).arg(elapsedMs).arg(preview));
            } else {
                AppLogger::instance().info(
                    QStringLiteral("console-probe"),
                    QStringLiteral("GET 127.0.0.1:%1%2 HTTP %3 bytes=%4 (%5ms)")
                        .arg(apiPort).arg(endpoint).arg(status).arg(body.size()).arg(elapsedMs));
            }
        });
    }
}

void ConsoleWindow::applyThemePreference(const QString& theme) {
    theme_ = (theme == QLatin1String("light")) ? QStringLiteral("light") : QStringLiteral("dark");
    uiSettings().setValue(QStringLiteral("ui/theme"), theme_);
    const bool dark = (theme_ == QLatin1String("dark"));
    Win11Dwm::applyFramelessRoundedChrome(this, dark);
    webView_->setThemeDark(dark);
}

namespace {

void abortNdjsonStream(QObject* owner, QNetworkReply*& replySlot, QByteArray& buffer) {
    if (replySlot) {
        replySlot->disconnect(owner);
        replySlot->abort();
        replySlot->deleteLater();
        replySlot = nullptr;
    }
    buffer.clear();
}

} // namespace

void ConsoleWindow::syncTelemetryState() {
    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    const int apiPort = snapshot_.value(QStringLiteral("runtime")).toObject().value(QStringLiteral("api_port")).toInt();
    const bool active = isVisible() && uiReady_ && connected_ && coreRunning && apiPort > 0;

    if (!active) {
        stopTrafficStream();
        if (telemetryTimer_->isActive()) telemetryTimer_->stop();
        lastUpRate_ = 0;
        lastDownRate_ = 0;
        return;
    }

    startTrafficStream();
    if (telemetryConnections_) {
        if (!telemetryTimer_->isActive()) {
            telemetryTimer_->start();
            pollTelemetrySnapshot();
        }
    } else if (telemetryTimer_->isActive()) {
        telemetryTimer_->stop();
    }
}

void ConsoleWindow::startTrafficStream() {
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt();
    const QString secret = runtime.value(QStringLiteral("api_secret")).toString();
    if (apiPort <= 0) return;

    if (trafficReply_ && lastTrafficPort_ == apiPort && lastTrafficSecret_ == secret) {
        return;
    }
    stopTrafficStream();

    lastTrafficPort_ = apiPort;
    lastTrafficSecret_ = secret;

    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/traffic").arg(apiPort)));
    if (!secret.isEmpty()) {
        req.setRawHeader("Authorization", QByteArray("Bearer ") + secret.toUtf8());
    }

    QNetworkReply* reply = netMgr_->get(req);
    trafficReply_ = reply;
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (!reply || reply != trafficReply_) return;
        trafficBuffer_.append(reply->readAll());
        while (true) {
            const int nl = trafficBuffer_.indexOf('\n');
            if (nl < 0) break;
            const QByteArray line = trafficBuffer_.left(nl).trimmed();
            trafficBuffer_.remove(0, nl + 1);
            if (line.isEmpty()) continue;
            const QJsonDocument doc = QJsonDocument::fromJson(line);
            if (!doc.isObject()) continue;
            const QJsonObject obj = doc.object();
            lastUpRate_ = static_cast<qint64>(obj.value(QStringLiteral("up")).toDouble(0));
            lastDownRate_ = static_cast<qint64>(obj.value(QStringLiteral("down")).toDouble(0));
            if (uiReady_) {
                webView_->postJsonMessage(QJsonObject{
                    {QStringLiteral("type"), QStringLiteral("telemetry")},
                    {QStringLiteral("up"), lastUpRate_},
                    {QStringLiteral("down"), lastDownRate_},
                });
            }
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (trafficReply_ == reply) {
            if (reply->error() != QNetworkReply::NoError && reply->error() != QNetworkReply::OperationCanceledError) {
                AppLogger::instance().logThrottled(
                    QStringLiteral("traffic-stream-err"), 30000,
                    QStringLiteral("telemetry"), QStringLiteral("WARN"),
                    QStringLiteral("traffic stream ended on port %1: code=%2 err=%3")
                        .arg(lastTrafficPort_)
                        .arg(static_cast<int>(reply->error()))
                        .arg(reply->errorString()));
            }
            trafficReply_ = nullptr;
            lastTrafficPort_ = 0;
            lastTrafficSecret_.clear();
            lastUpRate_ = 0;
            lastDownRate_ = 0;
            const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
            const int curPort = snapshot_.value(QStringLiteral("runtime")).toObject().value(QStringLiteral("api_port")).toInt();
            if (isVisible() && uiReady_ && connected_ && coreRunning && curPort > 0 && trafficReconnectTimer_) {
                trafficReconnectTimer_->start(1500);
            }
        }
        reply->deleteLater();
    });
}

void ConsoleWindow::stopTrafficStream() {
    if (trafficReconnectTimer_) {
        trafficReconnectTimer_->stop();
    }
    abortNdjsonStream(this, trafficReply_, trafficBuffer_);
    lastTrafficPort_ = 0;
    lastTrafficSecret_.clear();
}

void ConsoleWindow::pollTelemetrySnapshot() {
    if (!isVisible() || !uiReady_ || !telemetryConnections_) return;
    const QJsonObject runtime = snapshot_.value(QStringLiteral("runtime")).toObject();
    const int apiPort = runtime.value(QStringLiteral("api_port")).toInt();
    const QString secret = runtime.value(QStringLiteral("api_secret")).toString();
    if (apiPort <= 0) return;

    // Fetch /connections only while viewing Diagnostics -> Live Connections
    QNetworkRequest connReq(QUrl(QStringLiteral("http://127.0.0.1:%1/connections").arg(apiPort)));
    connReq.setTransferTimeout(2000);
    if (!secret.isEmpty()) {
        connReq.setRawHeader("Authorization", QByteArray("Bearer ") + secret.toUtf8());
    }
    QNetworkReply* connReply = netMgr_->get(connReq);
    connect(connReply, &QNetworkReply::finished, this, [this, connReply]() {
        const bool ok = (connReply->error() == QNetworkReply::NoError);
        const QByteArray data = connReply->readAll();
        connReply->deleteLater();
        if (!ok || !uiReady_ || !telemetryConnections_) return;
        const QJsonDocument doc = QJsonDocument::fromJson(data);
        if (!doc.isObject()) return;
        const QJsonObject obj = doc.object();
        const QJsonArray conns = obj.value(QStringLiteral("connections")).toArray();
        QJsonArray cappedConns;
        const qsizetype keepCount = qMin<qsizetype>(conns.size(), 250);
        for (qsizetype i = 0; i < keepCount; ++i) {
            cappedConns.append(conns.at(i));
        }
        const QJsonObject payload{
            {QStringLiteral("type"), QStringLiteral("telemetry")},
            {QStringLiteral("up"), lastUpRate_},
            {QStringLiteral("down"), lastDownRate_},
            {QStringLiteral("upTotal"), obj.value(QStringLiteral("uploadTotal"))},
            {QStringLiteral("downTotal"), obj.value(QStringLiteral("downloadTotal"))},
            {QStringLiteral("memory"), obj.value(QStringLiteral("memory"))},
            {QStringLiteral("connectionCount"), conns.size()},
            {QStringLiteral("connections"), cappedConns},
        };
        webView_->postJsonMessage(payload);
    });
}

void ConsoleWindow::saveWindowGeometry() {
    auto s = uiSettings();
    s.setValue(QStringLiteral("window/maximized"), isMaximized());
    if (!isMaximized()) {
        s.setValue(QStringLiteral("window/geometry"), saveGeometry());
    }
}

void ConsoleWindow::restoreWindowGeometry() {
    const auto s = uiSettings();
    const QByteArray geom = s.value(QStringLiteral("window/geometry")).toByteArray();
    bool restored = false;
    if (!geom.isEmpty()) {
        restored = restoreGeometry(geom);
    }
    if (!restored) {
        QRect avail(0, 0, 1440, 900);
        if (auto* screen = QGuiApplication::primaryScreen()) {
            avail = screen->availableGeometry();
        }
        const int w = qBound(980, qRound(avail.width() * 0.78), 1320);
        const int h = qBound(640, qRound(avail.height() * 0.82), 860);
        resize(w, h);
        move(avail.center() - rect().center());
    }
}

QString ConsoleWindow::findChromiumExecutable() {
#ifdef Q_OS_WIN
    const QString localApp = qEnvironmentVariable("LOCALAPPDATA");
    const QString pf = qEnvironmentVariable("ProgramFiles");
    const QString pf86 = qEnvironmentVariable("ProgramFiles(x86)");
    const QStringList candidates{
        pf + QStringLiteral("/Google/Chrome/Application/chrome.exe"),
        pf86 + QStringLiteral("/Google/Chrome/Application/chrome.exe"),
        localApp + QStringLiteral("/Google/Chrome/Application/chrome.exe"),
        pf + QStringLiteral("/Microsoft/Edge/Application/msedge.exe"),
        pf86 + QStringLiteral("/Microsoft/Edge/Application/msedge.exe"),
        pf + QStringLiteral("/BraveSoftware/Brave-Browser/Application/brave.exe"),
        pf86 + QStringLiteral("/BraveSoftware/Brave-Browser/Application/brave.exe"),
        localApp + QStringLiteral("/BraveSoftware/Brave-Browser/Application/brave.exe"),
        pf + QStringLiteral("/Chromium/Application/chrome.exe"),
        localApp + QStringLiteral("/Chromium/Application/chrome.exe"),
    };
    for (const QString& c : candidates) {
        if (QFileInfo::exists(c)) return QDir::toNativeSeparators(c);
    }
#endif
    return QString();
}

void ConsoleWindow::configureSmokeTest(int dwellMs, const QString& reportPath) {
    if (dwellMs <= 0) return;
    smokeTestMs_ = dwellMs;
    smokeReportPath_ = reportPath;
    smokeInitEpochMs_ = QDateTime::currentMSecsSinceEpoch();

    if (!smokePollTimer_) {
        smokePollTimer_ = new QTimer(this);
        smokePollTimer_->setInterval(200);
        connect(smokePollTimer_, &QTimer::timeout, this, [this]() {
            if (smokeStarted_ || smokeCompleted_) {
                smokePollTimer_->stop();
                return;
            }
            const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - smokeInitEpochMs_;
            const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
            const bool ready = uiReady_ && connected_ && coreRunning;
            if ((ready && elapsed >= 1200) || elapsed >= qMax(2000, smokeTestMs_)) {
                smokePollTimer_->stop();
                beginSmokeWalk();
            }
        });
    }
    smokePollTimer_->start();
}

void ConsoleWindow::beginSmokeWalk() {
    if (smokeStarted_ || smokeCompleted_) return;
    smokeStarted_ = true;

    if (!smokeDeadlineTimer_) {
        smokeDeadlineTimer_ = new QTimer(this);
        smokeDeadlineTimer_->setSingleShot(true);
        connect(smokeDeadlineTimer_, &QTimer::timeout, this, [this]() {
            finishSmokeTest(QJsonObject(), QStringLiteral("Timed out waiting for WebView smoke report"));
        });
    }
    smokeDeadlineTimer_->start(4500);

    if (uiReady_ && webView_) {
        webView_->postJsonMessage(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("run_smoke_test")},
            {QStringLiteral("dwellMs"), qBound(35, smokeTestMs_ / 15, 120)},
        });
    } else {
        finishSmokeTest(QJsonObject(), QStringLiteral("WebView did not reach ui_ready state"));
    }
}

void ConsoleWindow::finishSmokeTest(const QJsonObject& dom, const QString& timeoutErr) {
    if (smokeCompleted_) return;
    smokeCompleted_ = true;
    if (smokePollTimer_) smokePollTimer_->stop();
    if (smokeDeadlineTimer_) smokeDeadlineTimer_->stop();

    const bool coreRunning = snapshot_.value(QStringLiteral("core_running")).toBool(false);
    QJsonObject finalDom = dom;
    if (!timeoutErr.isEmpty() && finalDom.isEmpty()) {
        finalDom.insert(QStringLiteral("ok"), false);
        finalDom.insert(QStringLiteral("errors"), QJsonArray{timeoutErr});
    }
    const bool domOk = finalDom.value(QStringLiteral("ok")).toBool(false);
    const bool passed = uiReady_ && connected_ && domOk;

    QJsonObject report{
        {QStringLiteral("ui_ready"), uiReady_},
        {QStringLiteral("daemon_connected"), connected_},
        {QStringLiteral("core_running"), coreRunning},
        {QStringLiteral("platform"), snapshot_.value(QStringLiteral("platform")).toString()},
        {QStringLiteral("arch"), snapshot_.value(QStringLiteral("arch")).toString()},
        {QStringLiteral("dom"), finalDom},
    };
    if (!smokeReportPath_.isEmpty()) {
        QFile f(smokeReportPath_);
        const QString parentDir = QFileInfo(f).absolutePath();
        if (!parentDir.isEmpty()) {
            QDir().mkpath(parentDir);
        }
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
            f.close();
        }
    }

    setAllowClose(true);
    close();
    if (client_ && client_->isConnected()) {
        client_->stopReconnect();
        client_->call(QStringLiteral("quit_daemon"), QJsonObject(), [passed](bool, const QJsonValue&, const QString&, const QString&) {
            QCoreApplication::exit(passed ? 0 : 1);
        });
    } else if (client_) {
        client_->stopReconnect();
    }
    QTimer::singleShot(900, qApp, [passed]() {
        QCoreApplication::exit(passed ? 0 : 1);
    });
}

} // namespace clashfx
