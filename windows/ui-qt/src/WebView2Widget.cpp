#include "WebView2Widget.h"
#include "AppLogger.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHideEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QResizeEvent>
#include <QShowEvent>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include <atomic>

#ifdef Q_OS_WIN
#include <windows.h>
#include <objbase.h>
#include <WebView2.h>
#endif

namespace clashfx {

#ifdef Q_OS_WIN
namespace {

template <typename Interface, typename Arg2, typename Fn>
class ComHandler final : public Interface {
public:
    explicit ComHandler(Fn fn) : fn_(std::move(fn)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Interface)) {
            *ppv = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refCount_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, Arg2 arg) override {
        return fn_(result, arg);
    }

private:
    ~ComHandler() = default;
    std::atomic<ULONG> refCount_{1};
    Fn fn_;
};

template <typename Interface, typename SenderT, typename ArgsT, typename Fn>
class ComEventHandler final : public Interface {
public:
    explicit ComEventHandler(Fn fn) : fn_(std::move(fn)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Interface)) {
            *ppv = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refCount_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE Invoke(SenderT sender, ArgsT args) override {
        return fn_(sender, args);
    }

private:
    ~ComEventHandler() = default;
    std::atomic<ULONG> refCount_{1};
    Fn fn_;
};

template <typename Interface, typename Arg2, typename Fn>
Interface* makeComHandler(Fn fn) {
    return new ComHandler<Interface, Arg2, Fn>(std::move(fn));
}

template <typename Interface, typename SenderT, typename ArgsT, typename Fn>
Interface* makeComEventHandler(Fn fn) {
    return new ComEventHandler<Interface, SenderT, ArgsT, Fn>(std::move(fn));
}

QString hexHr(HRESULT hr) {
    return QStringLiteral("0x%1").arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'));
}

QString processFailedKindName(COREWEBVIEW2_PROCESS_FAILED_KIND kind) {
    switch (kind) {
    case COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED: return QStringLiteral("BROWSER_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED: return QStringLiteral("RENDER_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE: return QStringLiteral("RENDER_PROCESS_UNRESPONSIVE");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_FRAME_RENDER_PROCESS_EXITED: return QStringLiteral("FRAME_RENDER_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_UTILITY_PROCESS_EXITED: return QStringLiteral("UTILITY_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_SANDBOX_HELPER_PROCESS_EXITED: return QStringLiteral("SANDBOX_HELPER_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_GPU_PROCESS_EXITED: return QStringLiteral("GPU_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_PPAPI_PLUGIN_PROCESS_EXITED: return QStringLiteral("PPAPI_PLUGIN_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_PPAPI_BROKER_PROCESS_EXITED: return QStringLiteral("PPAPI_BROKER_PROCESS_EXITED");
    case COREWEBVIEW2_PROCESS_FAILED_KIND_UNKNOWN_PROCESS_EXITED: return QStringLiteral("UNKNOWN_PROCESS_EXITED");
    }
    return QStringLiteral("KIND_%1").arg(static_cast<int>(kind));
}

QString processFailedReasonName(COREWEBVIEW2_PROCESS_FAILED_REASON reason) {
    switch (reason) {
    case COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED: return QStringLiteral("UNEXPECTED");
    case COREWEBVIEW2_PROCESS_FAILED_REASON_UNRESPONSIVE: return QStringLiteral("UNRESPONSIVE");
    case COREWEBVIEW2_PROCESS_FAILED_REASON_TERMINATED: return QStringLiteral("TERMINATED");
    case COREWEBVIEW2_PROCESS_FAILED_REASON_CRASHED: return QStringLiteral("CRASHED");
    case COREWEBVIEW2_PROCESS_FAILED_REASON_LAUNCH_FAILED: return QStringLiteral("LAUNCH_FAILED");
    case COREWEBVIEW2_PROCESS_FAILED_REASON_OUT_OF_MEMORY: return QStringLiteral("OUT_OF_MEMORY");
    case COREWEBVIEW2_PROCESS_FAILED_REASON_PROFILE_DELETED: return QStringLiteral("PROFILE_DELETED");
    }
    return QStringLiteral("REASON_%1").arg(static_cast<int>(reason));
}

QString webErrorStatusName(COREWEBVIEW2_WEB_ERROR_STATUS status) {
    switch (status) {
    case COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN: return QStringLiteral("UNKNOWN");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT: return QStringLiteral("CERT_CN_MISMATCH");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED: return QStringLiteral("CERT_EXPIRED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS: return QStringLiteral("CLIENT_CERT_ERROR");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED: return QStringLiteral("CERT_REVOKED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID: return QStringLiteral("CERT_INVALID");
    case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE: return QStringLiteral("SERVER_UNREACHABLE");
    case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT: return QStringLiteral("TIMEOUT");
    case COREWEBVIEW2_WEB_ERROR_STATUS_ERROR_HTTP_INVALID_SERVER_RESPONSE: return QStringLiteral("INVALID_HTTP_RESPONSE");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED: return QStringLiteral("CONNECTION_ABORTED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET: return QStringLiteral("CONNECTION_RESET");
    case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED: return QStringLiteral("DISCONNECTED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT: return QStringLiteral("CANNOT_CONNECT");
    case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED: return QStringLiteral("DNS_NOT_RESOLVED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED: return QStringLiteral("OPERATION_CANCELED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_REDIRECT_FAILED: return QStringLiteral("REDIRECT_FAILED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_UNEXPECTED_ERROR: return QStringLiteral("UNEXPECTED_ERROR");
    case COREWEBVIEW2_WEB_ERROR_STATUS_VALID_AUTHENTICATION_CREDENTIALS_REQUIRED: return QStringLiteral("AUTH_REQUIRED");
    case COREWEBVIEW2_WEB_ERROR_STATUS_VALID_PROXY_AUTHENTICATION_REQUIRED: return QStringLiteral("PROXY_AUTH_REQUIRED");
    }
    return QStringLiteral("STATUS_%1").arg(static_cast<int>(status));
}

} // namespace
#endif

WebView2Widget::WebView2Widget(QWidget* parent)
    : QWidget(parent) {
    setAttribute(Qt::WA_NativeWindow, true);
    setFocusPolicy(Qt::StrongFocus);
}

WebView2Widget::~WebView2Widget() {
    cleanupWebView();
}

void WebView2Widget::cleanupWebView() {
    ++initGeneration_;
    initStarted_ = false;
    navigated_ = false;
    subframeScriptsInstalled_ = false;
#ifdef Q_OS_WIN
    if (webview_ || controller_ || env_) {
        AppLogger::instance().info(
            QStringLiteral("webview2"),
            QStringLiteral("cleanupWebView gen=%1 browserPid=%2").arg(initGeneration_).arg(browserPid_));
    }
    if (webview_ && webMessageTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(webMessageTokenValue_);
        webview_->remove_WebMessageReceived(token);
        webMessageTokenValue_ = 0;
    }
    if (webview_ && newWindowTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(newWindowTokenValue_);
        webview_->remove_NewWindowRequested(token);
        newWindowTokenValue_ = 0;
    }
    if (webview_ && navStartingTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(navStartingTokenValue_);
        webview_->remove_NavigationStarting(token);
        navStartingTokenValue_ = 0;
    }
    if (webview_ && navCompletedTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(navCompletedTokenValue_);
        webview_->remove_NavigationCompleted(token);
        navCompletedTokenValue_ = 0;
    }
    if (webview_ && frameNavStartingTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(frameNavStartingTokenValue_);
        webview_->remove_FrameNavigationStarting(token);
        frameNavStartingTokenValue_ = 0;
    }
    if (webview_ && frameNavCompletedTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(frameNavCompletedTokenValue_);
        webview_->remove_FrameNavigationCompleted(token);
        frameNavCompletedTokenValue_ = 0;
    }
    if (webview_ && processFailedTokenValue_ != 0) {
        EventRegistrationToken token{};
        token.value = static_cast<__int64>(processFailedTokenValue_);
        webview_->remove_ProcessFailed(token);
        processFailedTokenValue_ = 0;
    }
    if (webview_ && (webResResponseTokenValue_ != 0 || domLoadedTokenValue_ != 0)) {
        ICoreWebView2_2* webview2 = nullptr;
        if (SUCCEEDED(webview_->QueryInterface(IID_PPV_ARGS(&webview2))) && webview2) {
            if (webResResponseTokenValue_ != 0) {
                EventRegistrationToken token{};
                token.value = static_cast<__int64>(webResResponseTokenValue_);
                webview2->remove_WebResourceResponseReceived(token);
            }
            if (domLoadedTokenValue_ != 0) {
                EventRegistrationToken token{};
                token.value = static_cast<__int64>(domLoadedTokenValue_);
                webview2->remove_DOMContentLoaded(token);
            }
            webview2->Release();
        }
        webResResponseTokenValue_ = 0;
        domLoadedTokenValue_ = 0;
    }
    browserPid_ = 0;
    if (controller_) {
        controller_->Close();
        controller_->Release();
        controller_ = nullptr;
    }
    if (webview_) {
        webview_->Release();
        webview_ = nullptr;
    }
    if (env_) {
        env_->Release();
        env_ = nullptr;
    }
#endif
}

void WebView2Widget::setUiRootDir(const QString& dirPath) {
    uiRootDir_ = dirPath.trimmed();
    if (webview_ && !navigated_) {
        configureMappingAndNavigate();
    }
}

void WebView2Widget::setThemeDark(bool dark) {
    if (themeDark_ == dark) return;
    themeDark_ = dark;
    applyBackgroundColor();
}

void WebView2Widget::setPageActive(bool active) {
    const bool changed = (pageActive_ != active);
    pageActive_ = active;
#ifdef Q_OS_WIN
    if (controller_) {
        const HRESULT hr = controller_->put_IsVisible(active ? TRUE : FALSE);
        if (FAILED(hr)) {
            AppLogger::instance().error(
                QStringLiteral("webview2"),
                QStringLiteral("controller->put_IsVisible(%1) failed hr=%2").arg(active ? 1 : 0).arg(hexHr(hr)));
        } else if (changed) {
            AppLogger::instance().info(
                QStringLiteral("webview2"),
                QStringLiteral("setPageActive=%1 size=%2x%3").arg(active ? QStringLiteral("true") : QStringLiteral("false")).arg(width()).arg(height()));
        }
        if (active) {
            syncBounds();
        }
    }
#else
    Q_UNUSED(changed);
#endif
}

void WebView2Widget::postJsonMessage(const QJsonObject& message) {
#ifdef Q_OS_WIN
    if (!webview_) {
        const QString msgType = message.value(QStringLiteral("type")).toString();
        if (msgType != QLatin1String("telemetry")) {
            AppLogger::instance().logThrottled(
                QStringLiteral("postmsg-null-") + msgType, 15000,
                QStringLiteral("webview2"), QStringLiteral("WARN"),
                QStringLiteral("postJsonMessage(%1) dropped: webview_ is null").arg(msgType));
        }
        return;
    }
    const QString json = QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact));
    const std::wstring wJson = json.toStdWString();
    const HRESULT hr = webview_->PostWebMessageAsJson(wJson.c_str());
    if (FAILED(hr)) {
        const QString msgType = message.value(QStringLiteral("type")).toString();
        AppLogger::instance().logThrottled(
            QStringLiteral("postmsg-fail-") + msgType,
            (msgType == QLatin1String("telemetry") || msgType == QLatin1String("state")) ? 20000 : 3000,
            QStringLiteral("webview2"),
            QStringLiteral("ERROR"),
            QStringLiteral("PostWebMessageAsJson(%1) FAILED hr=%2 browserPid=%3").arg(msgType, hexHr(hr)).arg(browserPid_));
    }
#else
    Q_UNUSED(message);
#endif
}

void WebView2Widget::reloadApp() {
#ifdef Q_OS_WIN
    if (webview_) {
        const HRESULT hr = webview_->Navigate(L"http://app.clashfx.local/index.html");
        if (FAILED(hr)) {
            AppLogger::instance().error(
                QStringLiteral("webview2"),
                QStringLiteral("reloadApp Navigate FAILED hr=%1; summary=%2").arg(hexHr(hr), diagnosticSummary()));
        } else {
            AppLogger::instance().info(QStringLiteral("webview2"), QStringLiteral("reloadApp Navigate started"));
        }
    } else {
        AppLogger::instance().warn(QStringLiteral("webview2"), QStringLiteral("reloadApp called with null webview_; calling retryInitialize"));
        retryInitialize();
    }
#endif
}

void WebView2Widget::retryInitialize() {
    AppLogger::instance().info(QStringLiteral("webview2"), QStringLiteral("retryInitialize requested"));
    cleanupWebView();
    ensureInitialized();
}

void WebView2Widget::runHealthProbe(const QString& reason) {
#ifdef Q_OS_WIN
    if (!webview_) {
        AppLogger::instance().warn(
            QStringLiteral("webview2"),
            QStringLiteral("healthProbe(%1) skipped: webview_ is null (%2)").arg(reason, diagnosticSummary()));
        return;
    }
    QString safeReason = reason;
    safeReason.replace(QLatin1Char('\''), QStringLiteral("\\'"));
    const QString script = QStringLiteral(
        "typeof window.__clashfxHealthProbe === 'function' "
        "? JSON.stringify(window.__clashfxHealthProbe('%1')) "
        ": ('readyState=' + document.readyState + ',bodyChildren=' + (document.body ? document.body.children.length : -1))")
        .arg(safeReason);
    const std::wstring wScript = script.toStdWString();
    QPointer<WebView2Widget> self(this);
    auto* handler = makeComHandler<ICoreWebView2ExecuteScriptCompletedHandler, LPCWSTR>(
        [self, reason](HRESULT hr, LPCWSTR result) -> HRESULT {
            if (FAILED(hr)) {
                AppLogger::instance().error(
                    QStringLiteral("webview2"),
                    QStringLiteral("healthProbe(%1) ExecuteScript FAILED hr=%2 (%3)")
                        .arg(reason, hexHr(hr), self ? self->diagnosticSummary() : QStringLiteral("widget-gone")));
            } else {
                const QString resStr = result ? QString::fromWCharArray(result) : QStringLiteral("<null>");
                AppLogger::instance().info(
                    QStringLiteral("webview2"),
                    QStringLiteral("healthProbe(%1): %2").arg(reason, resStr));
            }
            return S_OK;
        });
    const HRESULT callHr = webview_->ExecuteScript(wScript.c_str(), handler);
    handler->Release();
    if (FAILED(callHr)) {
        AppLogger::instance().error(
            QStringLiteral("webview2"),
            QStringLiteral("healthProbe(%1) ExecuteScript call FAILED hr=%2 (%3)")
                .arg(reason, hexHr(callHr), diagnosticSummary()));
    }
#else
    Q_UNUSED(reason);
#endif
}

QString WebView2Widget::diagnosticSummary() const {
#ifdef Q_OS_WIN
    QString source = QStringLiteral("<none>");
    if (webview_) {
        LPWSTR rawSrc = nullptr;
        const HRESULT srcHr = webview_->get_Source(&rawSrc);
        if (SUCCEEDED(srcHr) && rawSrc) {
            source = AppLogger::sanitize(QString::fromWCharArray(rawSrc));
            CoTaskMemFree(rawSrc);
        } else {
            source = QStringLiteral("<err:%1>").arg(hexHr(srcHr));
        }
    }
    return QStringLiteral("env=%1 ctrl=%2 wv=%3 pid=%4 ver=%5 navigated=%6 active=%7 visible=%8 size=%9x%10 src=%11 lastProcFail=%12 lastNavErr=%13")
        .arg(env_ ? 1 : 0)
        .arg(controller_ ? 1 : 0)
        .arg(webview_ ? 1 : 0)
        .arg(browserPid_)
        .arg(browserVersion_.isEmpty() ? QStringLiteral("unknown") : browserVersion_)
        .arg(navigated_ ? 1 : 0)
        .arg(pageActive_ ? 1 : 0)
        .arg(isVisible() ? 1 : 0)
        .arg(width())
        .arg(height())
        .arg(source)
        .arg(lastProcessFailed_.isEmpty() ? QStringLiteral("none") : lastProcessFailed_)
        .arg(lastNavError_.isEmpty() ? QStringLiteral("none") : lastNavError_);
#else
    return QStringLiteral("non-windows");
#endif
}

void WebView2Widget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    ensureInitialized();
    setPageActive(true);
    QTimer::singleShot(0, this, [this]() { syncBounds(); });
}

void WebView2Widget::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    setPageActive(false);
}

void WebView2Widget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    syncBounds();
}

QString WebView2Widget::resolvedUiRootDir() const {
    if (!uiRootDir_.isEmpty()) {
        return QDir::cleanPath(uiRootDir_);
    }
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString packagedDir = QDir(appDir).filePath(QStringLiteral("resources/ui"));
    if (QFileInfo::exists(QDir(packagedDir).filePath(QStringLiteral("index.html")))) {
        return packagedDir;
    }
    const QString devFallback = QDir(appDir).filePath(QStringLiteral("../../windows/ui-qt/web"));
    if (QFileInfo::exists(QDir(devFallback).filePath(QStringLiteral("index.html")))) {
        return QDir::cleanPath(devFallback);
    }
    return packagedDir;
}

void WebView2Widget::applyBackgroundColor() {
#ifdef Q_OS_WIN
    if (!controller_) return;
    ICoreWebView2Controller2* controller2 = nullptr;
    if (SUCCEEDED(controller_->QueryInterface(IID_PPV_ARGS(&controller2))) && controller2) {
        const COREWEBVIEW2_COLOR color = themeDark_
            ? COREWEBVIEW2_COLOR{255, 11, 13, 18}
            : COREWEBVIEW2_COLOR{255, 244, 246, 250};
        controller2->put_DefaultBackgroundColor(color);
        controller2->Release();
    }
#endif
}

void WebView2Widget::ensureInitialized() {
#ifdef Q_OS_WIN
    if (initStarted_) return;
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    if (!hwnd) return;
    initStarted_ = true;

    QString userDataDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (userDataDir.isEmpty()) {
        userDataDir = QDir::tempPath() + QStringLiteral("/ClashFX");
    }
    userDataDir = QDir::toNativeSeparators(userDataDir + QStringLiteral("/WebView2Data"));
    QDir().mkpath(userDataDir);

    QPointer<WebView2Widget> self(this);
    const unsigned long long gen = initGeneration_;
    const std::wstring wDataDir = userDataDir.toStdWString();

    auto* envHandler = makeComHandler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
                                      ICoreWebView2Environment*>(
        [self, hwnd, gen](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            if (!self || self->initGeneration_ != gen) return S_OK;
            if (FAILED(hr) || !env) {
                const QString msg = QStringLiteral("WebView2 environment creation failed (0x%1)")
                                        .arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'));
                AppLogger::instance().error(QStringLiteral("webview2"), msg);
                QMetaObject::invokeMethod(self, [self, msg]() {
                    if (self) emit self->webViewFailed(msg);
                }, Qt::QueuedConnection);
                return S_OK;
            }

            if (self->env_) {
                self->env_->Release();
                self->env_ = nullptr;
            }
            env->AddRef();
            self->env_ = env;

            LPWSTR rawVer = nullptr;
            if (SUCCEEDED(env->get_BrowserVersionString(&rawVer)) && rawVer) {
                self->browserVersion_ = QString::fromWCharArray(rawVer);
                CoTaskMemFree(rawVer);
            }
            AppLogger::instance().info(
                QStringLiteral("webview2"),
                QStringLiteral("environment ready runtimeVersion=%1 gen=%2").arg(self->browserVersion_).arg(gen));

            auto* ctrlHandler =
                makeComHandler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
                               ICoreWebView2Controller*>(
                    [self, gen](HRESULT ctrlHr, ICoreWebView2Controller* controller) -> HRESULT {
                        if (!self || self->initGeneration_ != gen) {
                            if (controller) {
                                controller->Close();
                            }
                            return S_OK;
                        }
                        if (FAILED(ctrlHr) || !controller) {
                            const QString msg = QStringLiteral("WebView2 controller creation failed (0x%1)")
                                                    .arg(static_cast<quint32>(ctrlHr), 8, 16, QLatin1Char('0'));
                            AppLogger::instance().error(QStringLiteral("webview2"), msg);
                            QMetaObject::invokeMethod(self, [self, msg]() {
                                if (self) emit self->webViewFailed(msg);
                            }, Qt::QueuedConnection);
                            return S_OK;
                        }

                        controller->AddRef();
                        self->controller_ = controller;
                        controller->get_CoreWebView2(&self->webview_);

                        self->applyBackgroundColor();

                        if (self->webview_) {
                            UINT32 pid = 0;
                            if (SUCCEEDED(self->webview_->get_BrowserProcessId(&pid))) {
                                self->browserPid_ = pid;
                            }
                            AppLogger::instance().info(
                                QStringLiteral("webview2"),
                                QStringLiteral("controller ready browserPid=%1 runtimeVersion=%2 size=%3x%4")
                                    .arg(self->browserPid_)
                                    .arg(self->browserVersion_)
                                    .arg(self->width())
                                    .arg(self->height()));
                            ICoreWebView2Settings* settings = nullptr;
                            if (SUCCEEDED(self->webview_->get_Settings(&settings)) && settings) {
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_IsZoomControlEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                ICoreWebView2Settings2* settings2 = nullptr;
                                if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&settings2))) && settings2) {
                                    LPWSTR rawUa = nullptr;
                                    if (SUCCEEDED(settings2->get_UserAgent(&rawUa)) && rawUa) {
                                        QString ua = QString::fromWCharArray(rawUa);
                                        CoTaskMemFree(rawUa);
                                        if (!ua.contains(QStringLiteral("ClashFX Runtime"))) {
                                            ua += QStringLiteral(" ClashFX Runtime");
                                            const std::wstring wUa = ua.toStdWString();
                                            settings2->put_UserAgent(wUa.c_str());
                                        }
                                    }
                                    settings2->Release();
                                }
                                ICoreWebView2Settings3* settings3 = nullptr;
                                if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&settings3))) && settings3) {
                                    settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
                                    settings3->Release();
                                }
                                settings->Release();
                            }

                            EventRegistrationToken token{};
                            auto* msgHandler = makeComEventHandler<
                                ICoreWebView2WebMessageReceivedEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2WebMessageReceivedEventArgs*>(
                                [self](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    LPWSTR rawSource = nullptr;
                                    QString srcUrl;
                                    if (SUCCEEDED(args->get_Source(&rawSource)) && rawSource) {
                                        srcUrl = QString::fromWCharArray(rawSource);
                                        CoTaskMemFree(rawSource);
                                    }
                                    if (!srcUrl.startsWith(QLatin1String("http://app.clashfx.local/")) &&
                                        !srcUrl.startsWith(QLatin1String("https://app.clashfx.local/"))) {
                                        AppLogger::instance().logThrottled(
                                            QStringLiteral("wv2-msg-origin-reject"), 15000,
                                            QStringLiteral("webview2"), QStringLiteral("WARN"),
                                            QStringLiteral("rejected WebMessage from source=%1").arg(AppLogger::sanitize(srcUrl)));
                                        return S_OK;
                                    }
                                    LPWSTR rawJson = nullptr;
                                    if (SUCCEEDED(args->get_WebMessageAsJson(&rawJson)) && rawJson) {
                                        const QString jsonStr = QString::fromWCharArray(rawJson);
                                        CoTaskMemFree(rawJson);
                                        const QByteArray utf8 = jsonStr.toUtf8();
                                        const QJsonDocument doc = QJsonDocument::fromJson(utf8);
                                        QJsonObject obj;
                                        if (doc.isObject()) {
                                            obj = doc.object();
                                        } else {
                                            const QJsonDocument wrapped = QJsonDocument::fromJson(
                                                QByteArrayLiteral("[") + utf8 + QByteArrayLiteral("]"));
                                            if (wrapped.isArray() && !wrapped.array().isEmpty() &&
                                                wrapped.array().at(0).isString()) {
                                                const QJsonDocument inner = QJsonDocument::fromJson(
                                                    wrapped.array().at(0).toString().toUtf8());
                                                if (inner.isObject()) {
                                                    obj = inner.object();
                                                }
                                            }
                                        }
                                        if (!obj.isEmpty()) {
                                            QMetaObject::invokeMethod(self, [self, obj]() {
                                                if (self) emit self->webMessageReceived(obj);
                                            }, Qt::QueuedConnection);
                                        }
                                    }
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_WebMessageReceived(msgHandler, &token))) {
                                self->webMessageTokenValue_ = static_cast<unsigned long long>(token.value);
                            }
                            msgHandler->Release();

                            auto isExternalBrowserUrl = [](const QUrl& url) {
                                if (!url.isValid()) return false;
                                const QString scheme = url.scheme().toLower();
                                if (scheme != QLatin1String("http") && scheme != QLatin1String("https")) return false;
                                const QString host = url.host().toLower();
                                return host != QLatin1String("app.clashfx.local") &&
                                       host != QLatin1String("127.0.0.1") &&
                                       host != QLatin1String("localhost");
                            };
                            auto isAllowedMainFrameUrl = [](const QUrl& url) {
                                if (!url.isValid()) return false;
                                const QString scheme = url.scheme().toLower();
                                if (scheme == QLatin1String("about")) return true;
                                if (scheme != QLatin1String("http") && scheme != QLatin1String("https")) return false;
                                return url.host().toLower() == QLatin1String("app.clashfx.local");
                            };

                            EventRegistrationToken newWinToken{};
                            auto* newWinHandler = makeComEventHandler<
                                ICoreWebView2NewWindowRequestedEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2NewWindowRequestedEventArgs*>(
                                [self, isExternalBrowserUrl](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    args->put_Handled(TRUE);
                                    LPWSTR rawUri = nullptr;
                                    if (SUCCEEDED(args->get_Uri(&rawUri)) && rawUri) {
                                        const QUrl url(QString::fromWCharArray(rawUri));
                                        CoTaskMemFree(rawUri);
                                        if (isExternalBrowserUrl(url)) {
                                            QMetaObject::invokeMethod(self, [url]() {
                                                QDesktopServices::openUrl(url);
                                            }, Qt::QueuedConnection);
                                        }
                                    }
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_NewWindowRequested(newWinHandler, &newWinToken))) {
                                self->newWindowTokenValue_ = static_cast<unsigned long long>(newWinToken.value);
                            }
                            newWinHandler->Release();

                            EventRegistrationToken navToken{};
                            auto* navHandler = makeComEventHandler<
                                ICoreWebView2NavigationStartingEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2NavigationStartingEventArgs*>(
                                [self, isExternalBrowserUrl, isAllowedMainFrameUrl](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    LPWSTR rawUri = nullptr;
                                    if (SUCCEEDED(args->get_Uri(&rawUri)) && rawUri) {
                                        const QUrl url(QString::fromWCharArray(rawUri));
                                        CoTaskMemFree(rawUri);
                                        if (!isAllowedMainFrameUrl(url)) {
                                            AppLogger::instance().warn(
                                                QStringLiteral("webview2"),
                                                QStringLiteral("NavigationStarting CANCEL url=%1").arg(AppLogger::sanitize(url.toString())));
                                            args->put_Cancel(TRUE);
                                            if (isExternalBrowserUrl(url)) {
                                                QMetaObject::invokeMethod(self, [url]() {
                                                    QDesktopServices::openUrl(url);
                                                }, Qt::QueuedConnection);
                                            }
                                        }
                                    } else {
                                        AppLogger::instance().warn(QStringLiteral("webview2"), QStringLiteral("NavigationStarting CANCEL (null uri)"));
                                        args->put_Cancel(TRUE);
                                    }
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_NavigationStarting(navHandler, &navToken))) {
                                self->navStartingTokenValue_ = static_cast<unsigned long long>(navToken.value);
                            }
                            navHandler->Release();

                            EventRegistrationToken navDoneToken{};
                            auto* navDoneHandler = makeComEventHandler<
                                ICoreWebView2NavigationCompletedEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2NavigationCompletedEventArgs*>(
                                [self](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    BOOL isOk = FALSE;
                                    COREWEBVIEW2_WEB_ERROR_STATUS errStatus = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                                    UINT64 navId = 0;
                                    int httpStatus = 0;
                                    args->get_IsSuccess(&isOk);
                                    args->get_WebErrorStatus(&errStatus);
                                    args->get_NavigationId(&navId);
                                    ICoreWebView2NavigationCompletedEventArgs2* args2 = nullptr;
                                    if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) && args2) {
                                        args2->get_HttpStatusCode(&httpStatus);
                                        args2->Release();
                                    }
                                    QString curSrc;
                                    if (sender) {
                                        LPWSTR rawSrc = nullptr;
                                        if (SUCCEEDED(sender->get_Source(&rawSrc)) && rawSrc) {
                                            curSrc = AppLogger::sanitize(QString::fromWCharArray(rawSrc));
                                            CoTaskMemFree(rawSrc);
                                        }
                                    }
                                    if (isOk) {
                                        AppLogger::instance().info(
                                            QStringLiteral("webview2"),
                                            QStringLiteral("NavigationCompleted ok=true navId=%1 http=%2 url=%3")
                                                .arg(navId).arg(httpStatus).arg(curSrc));
                                    } else {
                                        const QString errSummary = QStringLiteral("navId=%1 status=%2 http=%3 url=%4")
                                                                       .arg(navId)
                                                                       .arg(webErrorStatusName(errStatus))
                                                                       .arg(httpStatus)
                                                                       .arg(curSrc);
                                        self->lastNavError_ = errSummary;
                                        AppLogger::instance().error(
                                            QStringLiteral("webview2"),
                                            QStringLiteral("NavigationCompleted FAILED %1").arg(errSummary));
                                    }
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_NavigationCompleted(navDoneHandler, &navDoneToken))) {
                                self->navCompletedTokenValue_ = static_cast<unsigned long long>(navDoneToken.value);
                            }
                            navDoneHandler->Release();

                            EventRegistrationToken frameNavStartToken{};
                            auto* frameNavStartHandler = makeComEventHandler<
                                ICoreWebView2NavigationStartingEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2NavigationStartingEventArgs*>(
                                [self](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    UINT64 navId = 0;
                                    BOOL isRedir = FALSE;
                                    args->get_NavigationId(&navId);
                                    args->get_IsRedirected(&isRedir);
                                    QString uriStr;
                                    LPWSTR rawUri = nullptr;
                                    if (SUCCEEDED(args->get_Uri(&rawUri)) && rawUri) {
                                        uriStr = AppLogger::sanitize(QString::fromWCharArray(rawUri));
                                        CoTaskMemFree(rawUri);
                                    }
                                    AppLogger::instance().info(
                                        QStringLiteral("webview2"),
                                        QStringLiteral("FrameNavigationStarting navId=%1 redir=%2 url=%3")
                                            .arg(navId).arg(isRedir ? 1 : 0).arg(uriStr));
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_FrameNavigationStarting(frameNavStartHandler, &frameNavStartToken))) {
                                self->frameNavStartingTokenValue_ = static_cast<unsigned long long>(frameNavStartToken.value);
                            }
                            frameNavStartHandler->Release();

                            EventRegistrationToken frameNavDoneToken{};
                            auto* frameNavDoneHandler = makeComEventHandler<
                                ICoreWebView2NavigationCompletedEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2NavigationCompletedEventArgs*>(
                                [self](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    BOOL isOk = FALSE;
                                    COREWEBVIEW2_WEB_ERROR_STATUS errStatus = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                                    UINT64 navId = 0;
                                    int httpStatus = 0;
                                    args->get_IsSuccess(&isOk);
                                    args->get_WebErrorStatus(&errStatus);
                                    args->get_NavigationId(&navId);
                                    ICoreWebView2NavigationCompletedEventArgs2* args2 = nullptr;
                                    if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) && args2) {
                                        args2->get_HttpStatusCode(&httpStatus);
                                        args2->Release();
                                    }
                                    if (isOk) {
                                        AppLogger::instance().info(
                                            QStringLiteral("webview2"),
                                            QStringLiteral("FrameNavigationCompleted ok=true navId=%1 http=%2")
                                                .arg(navId).arg(httpStatus));
                                    } else {
                                        const QString errSummary = QStringLiteral("frame navId=%1 status=%2 http=%3")
                                                                       .arg(navId)
                                                                       .arg(webErrorStatusName(errStatus))
                                                                       .arg(httpStatus);
                                        self->lastNavError_ = errSummary;
                                        AppLogger::instance().error(
                                            QStringLiteral("webview2"),
                                            QStringLiteral("FrameNavigationCompleted FAILED %1").arg(errSummary));
                                    }
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_FrameNavigationCompleted(frameNavDoneHandler, &frameNavDoneToken))) {
                                self->frameNavCompletedTokenValue_ = static_cast<unsigned long long>(frameNavDoneToken.value);
                            }
                            frameNavDoneHandler->Release();

                            EventRegistrationToken procFailToken{};
                            auto* procFailHandler = makeComEventHandler<
                                ICoreWebView2ProcessFailedEventHandler,
                                ICoreWebView2*,
                                ICoreWebView2ProcessFailedEventArgs*>(
                                [self](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                                    if (!self || !args) return S_OK;
                                    COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_UNKNOWN_PROCESS_EXITED;
                                    args->get_ProcessFailedKind(&kind);
                                    QString reasonStr = QStringLiteral("N/A");
                                    int exitCode = 0;
                                    QString procDesc;
                                    QStringList frameList;
                                    ICoreWebView2ProcessFailedEventArgs2* args2 = nullptr;
                                    if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) && args2) {
                                        COREWEBVIEW2_PROCESS_FAILED_REASON reason = COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED;
                                        if (SUCCEEDED(args2->get_Reason(&reason))) {
                                            reasonStr = processFailedReasonName(reason);
                                        }
                                        args2->get_ExitCode(&exitCode);
                                        LPWSTR rawDesc = nullptr;
                                        if (SUCCEEDED(args2->get_ProcessDescription(&rawDesc)) && rawDesc) {
                                            procDesc = QString::fromWCharArray(rawDesc);
                                            CoTaskMemFree(rawDesc);
                                        }
                                        ICoreWebView2FrameInfoCollection* frames = nullptr;
                                        if (SUCCEEDED(args2->get_FrameInfosForFailedProcess(&frames)) && frames) {
                                            ICoreWebView2FrameInfoCollectionIterator* iter = nullptr;
                                            if (SUCCEEDED(frames->GetIterator(&iter)) && iter) {
                                                BOOL hasCur = FALSE;
                                                while (SUCCEEDED(iter->get_HasCurrent(&hasCur)) && hasCur) {
                                                    ICoreWebView2FrameInfo* info = nullptr;
                                                    if (SUCCEEDED(iter->GetCurrent(&info)) && info) {
                                                        QString fName;
                                                        QString fSrc;
                                                        LPWSTR rawName = nullptr;
                                                        LPWSTR rawSrc = nullptr;
                                                        if (SUCCEEDED(info->get_Name(&rawName)) && rawName) {
                                                            fName = QString::fromWCharArray(rawName);
                                                            CoTaskMemFree(rawName);
                                                        }
                                                        if (SUCCEEDED(info->get_Source(&rawSrc)) && rawSrc) {
                                                            fSrc = AppLogger::sanitize(QString::fromWCharArray(rawSrc));
                                                            CoTaskMemFree(rawSrc);
                                                        }
                                                        frameList << QStringLiteral("%1(%2)").arg(fName, fSrc);
                                                        info->Release();
                                                    }
                                                    BOOL moved = FALSE;
                                                    if (FAILED(iter->MoveNext(&moved)) || !moved) break;
                                                }
                                                iter->Release();
                                            }
                                            frames->Release();
                                        }
                                        args2->Release();
                                    }
                                    const QString summary = QStringLiteral("kind=%1 reason=%2 exitCode=%3 desc=%4 frames=[%5] browserPid=%6 active=%7 visible=%8 size=%9x%10")
                                                                .arg(processFailedKindName(kind),
                                                                     reasonStr,
                                                                     QString::number(exitCode),
                                                                     procDesc,
                                                                     frameList.join(QStringLiteral(", ")))
                                                                .arg(self->browserPid_)
                                                                .arg(self->pageActive_ ? 1 : 0)
                                                                .arg(self->isVisible() ? 1 : 0)
                                                                .arg(self->width())
                                                                .arg(self->height());
                                    self->lastProcessFailed_ = summary;
                                    AppLogger::instance().error(
                                        QStringLiteral("webview2"),
                                        QStringLiteral("CRITICAL ProcessFailed! %1").arg(summary));
                                    return S_OK;
                                });
                            if (SUCCEEDED(self->webview_->add_ProcessFailed(procFailHandler, &procFailToken))) {
                                self->processFailedTokenValue_ = static_cast<unsigned long long>(procFailToken.value);
                            }
                            procFailHandler->Release();

                            ICoreWebView2_2* webview2 = nullptr;
                            if (SUCCEEDED(self->webview_->QueryInterface(IID_PPV_ARGS(&webview2))) && webview2) {
                                EventRegistrationToken resToken{};
                                auto* resHandler = makeComEventHandler<
                                    ICoreWebView2WebResourceResponseReceivedEventHandler,
                                    ICoreWebView2*,
                                    ICoreWebView2WebResourceResponseReceivedEventArgs*>(
                                    [self](ICoreWebView2*, ICoreWebView2WebResourceResponseReceivedEventArgs* args) -> HRESULT {
                                        if (!self || !args) return S_OK;
                                        ICoreWebView2WebResourceResponseView* resp = nullptr;
                                        if (FAILED(args->get_Response(&resp)) || !resp) return S_OK;
                                        int statusCode = 0;
                                        resp->get_StatusCode(&statusCode);
                                        if (statusCode == 0 || statusCode >= 400) {
                                            QString method;
                                            QString uriStr;
                                            QString reason;
                                            LPWSTR rawReason = nullptr;
                                            if (SUCCEEDED(resp->get_ReasonPhrase(&rawReason)) && rawReason) {
                                                reason = QString::fromWCharArray(rawReason);
                                                CoTaskMemFree(rawReason);
                                            }
                                            ICoreWebView2WebResourceRequest* req = nullptr;
                                            if (SUCCEEDED(args->get_Request(&req)) && req) {
                                                LPWSTR rawMethod = nullptr;
                                                LPWSTR rawUri = nullptr;
                                                if (SUCCEEDED(req->get_Method(&rawMethod)) && rawMethod) {
                                                    method = QString::fromWCharArray(rawMethod);
                                                    CoTaskMemFree(rawMethod);
                                                }
                                                if (SUCCEEDED(req->get_Uri(&rawUri)) && rawUri) {
                                                    uriStr = AppLogger::sanitize(QString::fromWCharArray(rawUri));
                                                    CoTaskMemFree(rawUri);
                                                }
                                                req->Release();
                                            }
                                            AppLogger::instance().logThrottled(
                                                QStringLiteral("res-http-%1-%2").arg(statusCode).arg(uriStr.left(120)),
                                                15000,
                                                QStringLiteral("webview2"),
                                                QStringLiteral("WARN"),
                                                QStringLiteral("WebResource HTTP %1 (%2) %3 %4")
                                                    .arg(statusCode).arg(reason, method, uriStr));
                                        }
                                        resp->Release();
                                        return S_OK;
                                    });
                                if (SUCCEEDED(webview2->add_WebResourceResponseReceived(resHandler, &resToken))) {
                                    self->webResResponseTokenValue_ = static_cast<unsigned long long>(resToken.value);
                                }
                                resHandler->Release();

                                EventRegistrationToken domToken{};
                                auto* domHandler = makeComEventHandler<
                                    ICoreWebView2DOMContentLoadedEventHandler,
                                    ICoreWebView2*,
                                    ICoreWebView2DOMContentLoadedEventArgs*>(
                                    [self](ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs* args) -> HRESULT {
                                        if (!self || !args) return S_OK;
                                        UINT64 navId = 0;
                                        args->get_NavigationId(&navId);
                                        AppLogger::instance().info(
                                            QStringLiteral("webview2"),
                                            QStringLiteral("DOMContentLoaded navId=%1").arg(navId));
                                        return S_OK;
                                    });
                                if (SUCCEEDED(webview2->add_DOMContentLoaded(domHandler, &domToken))) {
                                    self->domLoadedTokenValue_ = static_cast<unsigned long long>(domToken.value);
                                }
                                domHandler->Release();
                                webview2->Release();
                            }
                        }

                        self->syncBounds();
                        controller->put_IsVisible(self->pageActive_ ? TRUE : FALSE);
                        self->configureMappingAndNavigate();
                        QMetaObject::invokeMethod(self, [self]() {
                            if (self) emit self->webViewReady();
                        }, Qt::QueuedConnection);
                        return S_OK;
                    });

            const HRESULT ctrlCall = env->CreateCoreWebView2Controller(hwnd, ctrlHandler);
            ctrlHandler->Release();
            if (FAILED(ctrlCall)) {
                const QString msg = QStringLiteral("CreateCoreWebView2Controller failed (0x%1)")
                                        .arg(static_cast<quint32>(ctrlCall), 8, 16, QLatin1Char('0'));
                AppLogger::instance().error(QStringLiteral("webview2"), msg);
                QMetaObject::invokeMethod(self, [self, msg]() {
                    if (self) emit self->webViewFailed(msg);
                }, Qt::QueuedConnection);
            }
            return S_OK;
        });

    AppLogger::instance().info(
        QStringLiteral("webview2"),
        QStringLiteral("CreateCoreWebView2EnvironmentWithOptions userDataDir=%1 gen=%2").arg(userDataDir).arg(gen));
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, wDataDir.c_str(), nullptr, envHandler);
    envHandler->Release();
    if (FAILED(hr)) {
        const QString msg = QStringLiteral("WebView2 runtime unavailable (0x%1). Please install Microsoft Edge WebView2 Runtime.")
                                .arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'));
        AppLogger::instance().error(QStringLiteral("webview2"), msg);
        QMetaObject::invokeMethod(this, [self, msg]() {
            if (self) emit self->webViewFailed(msg);
        }, Qt::QueuedConnection);
    }
#endif
}

void WebView2Widget::configureMappingAndNavigate() {
#ifdef Q_OS_WIN
    if (!webview_) return;
    const QString uiDir = resolvedUiRootDir();
    const QString indexPath = QDir(uiDir).filePath(QStringLiteral("index.html"));
    if (!QFileInfo::exists(indexPath)) {
        emit webViewFailed(QStringLiteral("UI assets missing: %1").arg(indexPath));
        return;
    }

    ICoreWebView2_3* webview3 = nullptr;
    if (SUCCEEDED(webview_->QueryInterface(IID_PPV_ARGS(&webview3))) && webview3) {
        const std::wstring wUiDir = QDir::toNativeSeparators(uiDir).toStdWString();
        const HRESULT mapHr = webview3->SetVirtualHostNameToFolderMapping(
            L"app.clashfx.local",
            wUiDir.c_str(),
            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        webview3->Release();
        if (FAILED(mapHr)) {
            emit webViewFailed(QStringLiteral("SetVirtualHostNameToFolderMapping failed (0x%1)")
                                   .arg(static_cast<quint32>(mapHr), 8, 16, QLatin1Char('0')));
            return;
        }
    } else {
        emit webViewFailed(QStringLiteral("ICoreWebView2_3 interface unsupported on current WebView2 Runtime"));
        return;
    }

    installMetaCubeXDSubframeScripts();
    navigated_ = true;
    AppLogger::instance().info(
        QStringLiteral("webview2"),
        QStringLiteral("SetVirtualHostNameToFolderMapping app.clashfx.local -> %1; navigating index.html").arg(uiDir));
    const HRESULT navHr = webview_->Navigate(L"http://app.clashfx.local/index.html");
    if (FAILED(navHr)) {
        AppLogger::instance().error(
            QStringLiteral("webview2"),
            QStringLiteral("initial Navigate(index.html) FAILED hr=%1").arg(hexHr(navHr)));
    }
#endif
}

QString WebView2Widget::readBundledCompatibilityJS() {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates{
        QDir(appDir).filePath(QStringLiteral("resources/clashfx-compat.js")),
        QDir(appDir).filePath(QStringLiteral("resources/DashboardCompatibility/clashfx-compat.js")),
        QDir(appDir).filePath(QStringLiteral("../../macos/resources/DashboardCompatibility/clashfx-compat.js")),
    };
    for (const QString& path : candidates) {
        QFile f(path);
        if (f.exists() && f.open(QIODevice::ReadOnly)) {
            return QString::fromUtf8(f.readAll());
        }
    }
    return QString();
}

QString WebView2Widget::readBundledIframeMonitorJS() const {
    const QString path = QDir(resolvedUiRootDir()).filePath(QStringLiteral("iframe-monitor.js"));
    QFile f(path);
    if (f.exists() && f.open(QIODevice::ReadOnly)) {
        return QString::fromUtf8(f.readAll());
    }
    return QString();
}

void WebView2Widget::installMetaCubeXDSubframeScripts() {
#ifdef Q_OS_WIN
    if (!webview_ || subframeScriptsInstalled_) return;
    subframeScriptsInstalled_ = true;

    const QString compatJs = readBundledCompatibilityJS();
    const QString monitorJs = readBundledIframeMonitorJS();
    QString script = QStringLiteral(R"JS(
(function() {
  if (window === window.top) return;
  if (location.hostname !== '127.0.0.1' && location.hostname !== 'localhost') return;
  window.__CLASHFX_PARENT_ORIGIN__ = 'http://app.clashfx.local';
)JS");
    if (!monitorJs.isEmpty()) {
        script += QLatin1Char('\n');
        script += monitorJs;
        script += QLatin1Char('\n');
    }
    script += QStringLiteral(R"JS(

  var cfxSecret = '';
  var cfxTheme = '';
  var cfxLang = '';
  var cfxAi = false;
  try {
    var h = String(location.hash || '');
    var qPos = h.indexOf('?');
    if (qPos >= 0) {
      var sp = new URLSearchParams(h.slice(qPos + 1));
      cfxSecret = sp.get('secret') || '';
      cfxTheme = sp.get('cfx_theme') || '';
      cfxLang = sp.get('cfx_lang') || '';
      cfxAi = sp.get('cfx_ai') === '1';
    }
    window.__CLASHFX_AI_LOCKED__ = cfxAi;
    window.__METACUBEXD_CONFIG__ = Object.assign({}, window.__METACUBEXD_CONFIG__ || {}, {
      defaultBackendURL: location.origin,
      defaultBackendSecret: cfxSecret
    });
    if (localStorage.getItem('onboardingDismissed') === null) {
      localStorage.setItem('onboardingDismissed', 'true');
    }
    if ((cfxTheme === 'dark' || cfxTheme === 'light') &&
        (localStorage.getItem('theme') === null || localStorage.getItem('__cfx_theme_synced') !== cfxTheme)) {
      var mapped = cfxTheme === 'light' ? 'winter' : 'night';
      localStorage.setItem('theme', mapped);
      localStorage.setItem('__cfx_theme_synced', cfxTheme);
    }
    if ((cfxLang === 'zh' || cfxLang === 'en') && localStorage.getItem('__cfx_lang_synced') !== cfxLang) {
      document.cookie = 'metacubexd_lang=' + cfxLang + '; path=/; max-age=31536000';
      localStorage.setItem('__cfx_lang_synced', cfxLang);
    }
  } catch (_) {}
)JS");

    if (!compatJs.isEmpty()) {
        script += QLatin1Char('\n');
        script += compatJs;
        script += QLatin1Char('\n');
    }

    script += QStringLiteral(R"JS(
  var BANNER_ID = 'clashfx-stale-rules-banner';
  var NOTICE_ID = 'clashfx-guard-notice-banner';
  var rulesSnapshot = null;
  var rulePayloadByIndex = {};
  var aiLockIndices = [];
  var originalFetch = window.fetch;
  var pendingParentRpc = {};
  var nextParentRpcId = 1;

  function resolveParentTargetOrigin() {
    try {
      if (location.ancestorOrigins && location.ancestorOrigins.length > 0 && location.ancestorOrigins[0]) {
        return location.ancestorOrigins[0];
      }
    } catch (_) {}
    return 'http://app.clashfx.local';
  }
  function callParentIframeRpc(method, params, timeoutMs) {
    return new Promise(function(resolve) {
      if (!window.parent || window.parent === window) {
        resolve({ ok: false, error: 'Parent bridge unavailable' });
        return;
      }
      var id = nextParentRpcId++;
      var timer = setTimeout(function() {
        if (Object.prototype.hasOwnProperty.call(pendingParentRpc, id)) {
          delete pendingParentRpc[id];
          resolve({ ok: false, error: isEnLang() ? 'Request timed out' : '请求超时' });
        }
      }, timeoutMs || 125000);
      pendingParentRpc[id] = { resolve: resolve, timer: timer };
      try {
        window.parent.postMessage({
          type: 'clashfx_iframe_rpc',
          id: id,
          method: method,
          params: params || {}
        }, resolveParentTargetOrigin());
      } catch (err) {
        clearTimeout(timer);
        delete pendingParentRpc[id];
        resolve({ ok: false, error: String(err || 'postMessage failed') });
      }
    });
  }

  function isEnLang() {
    try {
      return document.cookie.indexOf('metacubexd_lang=en') !== -1 ||
             localStorage.getItem('__cfx_lang_synced') === 'en';
    } catch (_) {
      return false;
    }
  }
  function showInfoNotice(text, isErr) {
    var existing = document.getElementById(NOTICE_ID);
    if (existing) existing.remove();
    var toast = document.createElement('div');
    toast.id = NOTICE_ID;
    toast.textContent = text;
    var bg = isErr ? 'rgba(185,28,28,0.95)' : 'rgba(37,99,235,0.95)';
    toast.style.cssText = 'position:fixed;top:12px;left:50%;transform:translateX(-50%);z-index:2147483647;padding:8px 14px;border-radius:8px;background:' + bg + ';color:#fff;font:600 12px Segoe UI,sans-serif;box-shadow:0 4px 12px rgba(0,0,0,0.35);pointer-events:none;';
    (document.body || document.documentElement).appendChild(toast);
    setTimeout(function() { if (toast.parentNode) toast.remove(); }, 3400);
  }
  function showGuardNotice(text) {
    showInfoNotice(text, true);
  }
  function showStaleBanner() {
    if (document.getElementById(BANNER_ID)) return;
    var banner = document.createElement('div');
    banner.id = BANNER_ID;
    banner.textContent = isEnLang()
      ? 'Core reloading — showing last valid rules snapshot'
      : '内核重载中，当前显示最近一次规则快照';
    banner.style.cssText = 'position:fixed;top:10px;left:50%;transform:translateX(-50%);z-index:2147483647;padding:7px 12px;border-radius:8px;background:rgba(154,87,0,0.94);color:#fff;font:12px Segoe UI,sans-serif;box-shadow:0 2px 8px rgba(0,0,0,0.22);pointer-events:none;';
    (document.body || document.documentElement).appendChild(banner);
  }
  function hideStaleBanner() {
    var banner = document.getElementById(BANNER_ID);
    if (banner) banner.remove();
  }
  function parseBackendRequest(input, init) {
    var method = ((init && init.method) || (typeof input !== 'string' && input.method) || 'GET').toUpperCase();
    var rawURL = (typeof input === 'string') ? input : (input && input.url ? input.url : '');
    try {
      var url = new URL(rawURL, window.location.href);
      if (url.origin !== location.origin) return null;
      return { method: method, pathname: url.pathname.replace(/\/+$/, '') || '/' };
    } catch (_) {
      return null;
    }
  }
  function isMeaningfulRuleTime(count, value) {
    if (Number(count) <= 0 || typeof value !== 'string') return false;
    var ms = Date.parse(value);
    return isFinite(ms) && ms > 0;
  }
  function indexRuleMetadata(payload) {
    if (!payload || !Array.isArray(payload.rules)) return;
    var nextMap = {};
    var nextAi = [];
    for (var i = 0; i < payload.rules.length; i++) {
      var r = payload.rules[i];
      if (!r || typeof r !== 'object') continue;
      var idx = (typeof r.index === 'number') ? r.index : i;
      var pl = String(r.payload || '');
      nextMap[String(idx)] = pl;
      if (pl === 'clashfx-ai-lock') nextAi.push(String(idx));
    }
    rulePayloadByIndex = nextMap;
    aiLockIndices = nextAi;
  }
  function sanitizeRuleTimes(payload) {
    if (!payload || !Array.isArray(payload.rules)) return false;
    var changed = false;
    for (var i = 0; i < payload.rules.length; i++) {
      var extra = payload.rules[i] && payload.rules[i].extra;
      if (!extra || typeof extra !== 'object') continue;
      if (!isMeaningfulRuleTime(extra.hitCount, extra.hitAt) && Object.prototype.hasOwnProperty.call(extra, 'hitAt')) {
        delete extra.hitAt;
        changed = true;
      }
      if (!isMeaningfulRuleTime(extra.missCount, extra.missAt) && Object.prototype.hasOwnProperty.call(extra, 'missAt')) {
        delete extra.missAt;
        changed = true;
      }
    }
    return changed;
  }

  window.fetch = function(input, init) {
    try {
      var rawFetchUrl = (typeof input === 'string') ? input : (input && input.url ? input.url : '');
      if (rawFetchUrl && rawFetchUrl.indexOf('api.github.com/repos/MetaCubeX/metacubexd/releases/latest') !== -1) {
        var uiVer = String((window.__NUXT__ && window.__NUXT__.config && window.__NUXT__.config.public && window.__NUXT__.config.public.appVersion) || '1.266.1').replace(/^v/i, '');
        return Promise.resolve(new Response(JSON.stringify({ tag_name: 'v' + uiVer }), {
          status: 200, headers: {'Content-Type': 'application/json'}
        }));
      }
    } catch (_) {}

    var reqInfo = parseBackendRequest(input, init);
    if (!reqInfo) return originalFetch.apply(this, arguments);

    if (reqInfo.pathname === '/upgrade/ui' &&
        (reqInfo.method === 'POST' || reqInfo.method === 'PUT' || reqInfo.method === 'PATCH')) {
      showInfoNotice(isEnLang()
        ? 'Console UI is bundled with ClashFX; update ClashFX to upgrade it'
        : '控制台面板随 ClashFX 安装包内置分发，请随客户端版本更新', false);
      return Promise.resolve(new Response(JSON.stringify({status: 'ok'}), {
        status: 200, headers: {'Content-Type': 'application/json'}
      }));
    }

    if ((reqInfo.pathname === '/upgrade' || reqInfo.pathname === '/restart') &&
        (reqInfo.method === 'POST' || reqInfo.method === 'PUT' || reqInfo.method === 'PATCH')) {
      var isUpgrade = reqInfo.pathname === '/upgrade';
      var rpcMethod = isUpgrade ? 'upgrade_core' : 'restart_core';
      var timeoutMs = isUpgrade ? 125000 : 45000;
      showInfoNotice(isUpgrade
        ? (isEnLang() ? 'Checking and upgrading Mihomo core…' : '正在检查并更新核心…')
        : (isEnLang() ? 'Restarting Mihomo core…' : '正在重启核心…'), false);
      return callParentIframeRpc(rpcMethod, {}, timeoutMs).then(function(res) {
        if (res && res.ok) {
          return new Response(JSON.stringify({status: 'ok', data: res.data || {}}), {
            status: 200, headers: {'Content-Type': 'application/json'}
          });
        }
        var errMsg = (res && res.error) || (isEnLang() ? 'Operation failed' : '操作失败');
        showInfoNotice(errMsg, true);
        return new Response(JSON.stringify({message: errMsg}), {
          status: 500, headers: {'Content-Type': 'application/json'}
        });
      });
    }

    if (reqInfo.method === 'PATCH' && reqInfo.pathname === '/configs' && window.__CLASHFX_AI_LOCKED__) {
      if (init && typeof init.body === 'string') {
        try {
          var cfgPatch = JSON.parse(init.body);
          if (cfgPatch && typeof cfgPatch.mode === 'string' && cfgPatch.mode.toLowerCase() !== 'rule') {
            var aiMsg = isEnLang()
              ? 'Outbound mode is locked to Rule while AI Proxy Lock is active'
              : 'AI 专用锁定开启期间出站模式固定为规则模式';
            showGuardNotice(aiMsg);
            return Promise.resolve(new Response(JSON.stringify({message: aiMsg}), {
              status: 403, headers: {'Content-Type': 'application/json'}
            }));
          }
        } catch (_) {}
      }
    }

    if (reqInfo.method === 'PATCH' && reqInfo.pathname === '/rules/disable' && init && typeof init.body === 'string') {
      try {
        var patchMap = JSON.parse(init.body);
        if (patchMap && typeof patchMap === 'object') {
          var keys = Object.keys(patchMap);
          var touchedAiVal = null;
          for (var k = 0; k < keys.length; k++) {
            var plName = rulePayloadByIndex[keys[k]] || '';
            if (plName === 'clashfx-internal-direct') {
              var guardMsg = isEnLang()
                ? 'ClashFX internal loop-prevention guard cannot be disabled'
                : '系统防环回守护规则固定开启，不可停用';
              showGuardNotice(guardMsg);
              return Promise.resolve(new Response(JSON.stringify({message: guardMsg}), {
                status: 403, headers: {'Content-Type': 'application/json'}
              }));
            }
            if (plName === 'clashfx-ai-lock') {
              touchedAiVal = Boolean(patchMap[keys[k]]);
            }
          }
          if (touchedAiVal !== null && aiLockIndices.length > 1) {
            for (var a = 0; a < aiLockIndices.length; a++) {
              patchMap[aiLockIndices[a]] = touchedAiVal;
            }
            var clonedInit = Object.assign({}, init, { body: JSON.stringify(patchMap) });
            return originalFetch.call(this, input, clonedInit);
          }
        }
      } catch (_) {}
    }

    if (reqInfo.method !== 'GET' || reqInfo.pathname !== '/rules') {
      return originalFetch.apply(this, arguments);
    }

    var receiver = this, args = arguments;
    return originalFetch.apply(receiver, args).then(function(response) {
      if (response && response.ok) {
        return response.clone().text().then(function(text) {
          try {
            var payload = JSON.parse(text);
            if (!Array.isArray(payload.rules)) return response;
            indexRuleMetadata(payload);
            var changed = sanitizeRuleTimes(payload);
            var normalized = changed ? JSON.stringify(payload) : text;
            rulesSnapshot = normalized;
            hideStaleBanner();
            if (!changed) return response;
            var headers = new Headers(response.headers);
            headers.delete('content-length');
            return new Response(normalized, {status: response.status, statusText: response.statusText, headers: headers});
          } catch (_) {
            return response;
          }
        });
      }
      if (rulesSnapshot && response && response.status >= 500) {
        showStaleBanner();
        return new Response(rulesSnapshot, {status: 200, headers: {'Content-Type': 'application/json', 'X-ClashFX-Stale-Snapshot': 'rules'}});
      }
      return response;
    }).catch(function(err) {
      if (rulesSnapshot) {
        showStaleBanner();
        return new Response(rulesSnapshot, {status: 200, headers: {'Content-Type': 'application/json', 'X-ClashFX-Stale-Snapshot': 'rules'}});
      }
      throw err;
    });
  };

  var origXhrOpen = XMLHttpRequest.prototype.open;
  XMLHttpRequest.prototype.open = function(method, url) {
    this._cfxAction = '';
    try {
      var u = new URL(String(url || ''), window.location.href);
      var pn = u.pathname.replace(/\/+$/, '') || '/';
      if (u.origin === location.origin &&
          (pn === '/upgrade' || pn === '/restart' || pn === '/upgrade/ui') &&
          /^(POST|PUT|PATCH)$/i.test(String(method || ''))) {
        this._cfxAction = pn;
      }
    } catch (_) {}
    return origXhrOpen.apply(this, arguments);
  };
  var origXhrSend = XMLHttpRequest.prototype.send;
  XMLHttpRequest.prototype.send = function() {
    if (this._cfxAction) {
      var self = this;
      var action = this._cfxAction;
      var finishXhr = function(code, payload) {
        Object.defineProperty(self, 'readyState', {configurable: true, get: function() { return 4; }});
        Object.defineProperty(self, 'status', {configurable: true, get: function() { return code; }});
        Object.defineProperty(self, 'responseText', {configurable: true, get: function() { return JSON.stringify(payload); }});
        if (typeof self.onreadystatechange === 'function') self.onreadystatechange();
        if (typeof self.onload === 'function') self.onload();
      };
      if (action === '/upgrade/ui') {
        showInfoNotice(isEnLang()
          ? 'Console UI is bundled with ClashFX; update ClashFX to upgrade it'
          : '控制台面板随 ClashFX 安装包内置分发，请随客户端版本更新', false);
        finishXhr(200, {status: 'ok'});
        return;
      }
      var isUpgrade = action === '/upgrade';
      showInfoNotice(isUpgrade
        ? (isEnLang() ? 'Checking and upgrading Mihomo core…' : '正在检查并更新核心…')
        : (isEnLang() ? 'Restarting Mihomo core…' : '正在重启核心…'), false);
      callParentIframeRpc(isUpgrade ? 'upgrade_core' : 'restart_core', {}, isUpgrade ? 125000 : 45000).then(function(res) {
        if (res && res.ok) {
          finishXhr(200, {status: 'ok', data: res.data || {}});
        } else {
          var errMsg = (res && res.error) || (isEnLang() ? 'Operation failed' : '操作失败');
          showInfoNotice(errMsg, true);
          finishXhr(500, {message: errMsg});
        }
      });
      return;
    }
    return origXhrSend.apply(this, arguments);
  };

  window.addEventListener('message', function(ev) {
    if (ev.origin !== 'http://app.clashfx.local' && ev.origin !== 'https://app.clashfx.local') return;
    var d = ev.data;
    if (d && d.type === 'clashfx_iframe_rpc_result') {
      var entry = pendingParentRpc[d.id];
      if (entry) {
        clearTimeout(entry.timer);
        delete pendingParentRpc[d.id];
        entry.resolve(d);
      }
      return;
    }
    if (!d || d.type !== 'clashfx_sync') return;
    window.__CLASHFX_AI_LOCKED__ = Boolean(d.aiLocked);
    try {
      if (d.forceTheme && (d.theme === 'dark' || d.theme === 'light')) {
        var nextT = d.theme === 'light' ? 'winter' : 'night';
        var prevT = localStorage.getItem('theme');
        localStorage.setItem('theme', nextT);
        localStorage.setItem('__cfx_theme_synced', d.theme);
        if (prevT !== nextT) {
          window.dispatchEvent(new StorageEvent('storage', {
            key: 'theme', oldValue: prevT, newValue: nextT, storageArea: localStorage
          }));
        }
        if (document.documentElement) {
          document.documentElement.setAttribute('data-theme', nextT);
        }
      }
      if (d.forceLang) {
        var lc = d.language === 'en_US' ? 'en' : 'zh';
        if (localStorage.getItem('__cfx_lang_synced') !== lc) {
          document.cookie = 'metacubexd_lang=' + lc + '; path=/; max-age=31536000';
          localStorage.setItem('__cfx_lang_synced', lc);
          location.reload();
        }
      }
    } catch (_) {}
  });
})();
)JS");

    const std::wstring wScript = script.toStdWString();
    webview_->AddScriptToExecuteOnDocumentCreated(wScript.c_str(), nullptr);
#endif
}

void WebView2Widget::syncBounds() {
#ifdef Q_OS_WIN
    if (!controller_) return;
    RECT rc{};
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    if (!hwnd || !GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) {
        const qreal dpr = (window() && window()->windowHandle())
            ? window()->windowHandle()->devicePixelRatio()
            : devicePixelRatioF();
        rc.left = 0;
        rc.top = 0;
        rc.right = qMax(1, qRound(width() * dpr));
        rc.bottom = qMax(1, qRound(height() * dpr));
    }
    const HRESULT hr = controller_->put_Bounds(rc);
    if (FAILED(hr)) {
        AppLogger::instance().logThrottled(
            QStringLiteral("wv2-put-bounds-fail"), 15000,
            QStringLiteral("webview2"), QStringLiteral("ERROR"),
            QStringLiteral("put_Bounds(%1x%2) FAILED hr=%3").arg(rc.right - rc.left).arg(rc.bottom - rc.top).arg(hexHr(hr)));
    }
#endif
}

} // namespace clashfx
