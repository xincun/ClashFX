const pendingRpc = new Map();
const pendingMihomo = new Map();
const pendingNative = new Map();
const listeners = new Set();

let nextId = 1;
const collapsedGroups = new Set();

const detectDefaultPlatform = () => {
  const nav = typeof navigator !== 'undefined' ? `${navigator.platform || ''} ${navigator.userAgent || ''}` : '';
  return /mac/i.test(nav) ? 'darwin' : 'windows';
};

export const store = {
  connected: false,
  platform: detectDefaultPlatform(),
  snapshot: {},
  language: 'zh_CN',
  theme: 'dark',
  maximized: false,
  fullscreen: false,
  page: 0,
  subTab: -1,
  diagNode: '',
  telemetry: {
    up: 0,
    down: 0,
    upTotal: 0,
    downTotal: 0,
    memInuse: 0,
    connectionCount: 0,
    connections: [],
  },
  telemetryHistory: Array.from({ length: 36 }, () => ({ up: 0, down: 0 })),
  collapsedGroups,
  proxySearch: '',
  pendingNav: null,
  preferredRuleProvider: '',
  smokeMode: false,
};

function syncDocumentPlatformFlags() {
  if (typeof document === 'undefined') return;
  document.documentElement.dataset.platform = store.platform || 'windows';
  document.documentElement.dataset.fullscreen = store.fullscreen ? '1' : '0';
}

syncDocumentPlatformFlags();

export function t(zh, en) {
  return store.language === 'en_US' ? en : zh;
}

export function esc(val) {
  return String(val ?? '')
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

export function postNative(msg) {
  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.postMessage(msg);
  } else if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.clashfx) {
    window.webkit.messageHandlers.clashfx.postMessage(msg);
  }
}

const appLogCooldown = new Map();

export function sanitizeLogText(raw) {
  return String(raw ?? '')
    .replace(/([?&#]secret=)[^&#\s"'<>]+/gi, '$1[REDACTED]')
    .replace(/\bbearer\s+\S+/gi, 'Bearer [REDACTED]');
}

export function appLog(level, source, message, detail = null, opts = {}) {
  try {
    const normLevel = String(level || 'INFO').toUpperCase();
    const normSource = String(source || 'app-web');
    const normMsg = sanitizeLogText(message);
    const cooldownMs = typeof opts.cooldownMs === 'number' ? opts.cooldownMs : 0;
    if (cooldownMs > 0) {
      const key = `${normLevel}|${normSource}|${normMsg}`;
      const now = Date.now();
      const prev = appLogCooldown.get(key) || 0;
      if (now - prev < cooldownMs) return;
      appLogCooldown.set(key, now);
      if (appLogCooldown.size > 128) {
        for (const [k, ts] of appLogCooldown) {
          if (now - ts > 60000) appLogCooldown.delete(k);
        }
      }
    }
    const payload = {
      type: 'app_log',
      level: normLevel,
      source: normSource,
      message: normMsg,
    };
    if (detail !== null && detail !== undefined) {
      payload.detail = typeof detail === 'string' ? sanitizeLogText(detail) : detail;
    }
    postNative(payload);
  } catch (_) {}
}

export function subscribe(fn) {
  listeners.add(fn);
  return () => listeners.delete(fn);
}

function notify(eventType, payload) {
  for (const fn of listeners) {
    try {
      fn(eventType, payload);
    } catch (err) {
      console.error('Store listener error:', err);
      appLog('ERROR', 'app-web', `store listener error (${eventType}): ${err?.message || String(err)}`, err?.stack ? String(err.stack).slice(0, 400) : null, { cooldownMs: 5000 });
    }
  }
}

const LONG_RPC_METHODS = new Set([
  'benchmark_all',
  'benchmark_group',
  'update_geo_databases',
  'upsert_subscription',
  'refresh_subscription',
  'import_url_scheme',
  'diagnose_node',
  'node_refresh_direct',
  'node_check_connectivity',
  'node_speed_test_start',
  'check_updates',
  'upgrade_core',
  'restart_core',
  'set_enhanced_mode',
  'set_ai_lock',
  'install_service',
  'reload_config',
  'update_settings',
]);

const READ_ONLY_RPC_METHODS = new Set([
  'ping',
  'get_state',
  'get_profile_mixin',
  'get_effective_rules',
  'get_diagnostic_info',
  'list_running_ai_clients',
  'convert_profile_mixin',
]);

export function rpc(method, params = {}, options = {}) {
  const { allowUacPrompt = true, silent = false } = options;
  const sendOnce = (p) =>
    new Promise((resolve) => {
      const id = nextId++;
      const startedAt = Date.now();
      pendingRpc.set(id, (res) => {
        const elapsedMs = Date.now() - startedAt;
        if (!res.ok) {
          if (res.error_code !== 'SERVICE_INSTALL_REQUIRED') {
            appLog('WARN', 'app-action', `rpc ${method} failed (${elapsedMs}ms)`, { error: res.error || '', code: res.error_code || '' });
          }
        } else if (!READ_ONLY_RPC_METHODS.has(method) || elapsedMs >= 1000) {
          appLog('INFO', 'app-action', `rpc ${method} ok (${elapsedMs}ms)`);
        }
        resolve(res);
      });
      postNative({ type: 'rpc', id, method, params: p || {} });
      const timeoutMs = LONG_RPC_METHODS.has(method) || Boolean(p && p.allow_uac) ? 120000 : 40000;
      setTimeout(() => {
        if (pendingRpc.has(id)) {
          pendingRpc.delete(id);
          appLog('WARN', 'bridge', `RPC timeout: ${method} (${timeoutMs}ms)`);
          resolve({ ok: false, error: t('请求超时', 'Request timed out'), error_code: 'TIMEOUT' });
        }
      }, timeoutMs);
    });

  return sendOnce(params).then(async (res) => {
    if (!res.ok && res.error_code === 'SERVICE_INSTALL_REQUIRED' && allowUacPrompt) {
      const isMac = store.platform === 'darwin';
      const yes = await showConfirm({
        title: t('需要管理员权限安装核心服务', 'Administrator Elevation Required'),
        message: isMac
          ? t(
              '启用 TUN 增强模式或 AI 锁定需要以系统特权服务运行。是否立即请求 macOS 管理员授权安装并启用 ClashFX 服务？',
              'Enabling Enhanced TUN Mode or AI Lock requires the privileged ClashFX system service. Grant macOS administrator authorization to install and start the LaunchDaemon now?'
            )
          : t(
              '启用 TUN 增强模式或 AI 锁定需要以系统服务权限运行。是否立即请求 Windows UAC 授权安装并启用 ClashFX 服务？',
              'Enabling Enhanced TUN Mode or AI Lock requires the ClashFX system service. Grant Windows UAC elevation to install and start the service now?'
            ),
        confirmText: t('授权并启用', 'Elevate & Enable'),
      });
      if (!yes) {
        return res;
      }
      const retryRes = await sendOnce({ ...params, allow_uac: true });
      if (!retryRes.ok && !silent) {
        showToast(retryRes.error || t('操作失败', 'Action failed'), 'err');
      }
      return retryRes;
    }
    if (!res.ok && !silent) {
      showToast(res.error || t('操作失败', 'Action failed'), 'err');
    }
    return res;
  });
}

export function mihomo(method, path, body = undefined) {
  return new Promise((resolve) => {
    const id = nextId++;
    pendingMihomo.set(id, resolve);
    const msg = { type: 'mihomo_api', id, method, path };
    if (body !== undefined) msg.body = body;
    postNative(msg);
    setTimeout(() => {
      if (pendingMihomo.has(id)) {
        pendingMihomo.delete(id);
        appLog('WARN', 'bridge', `Mihomo API timeout: ${method} ${path} (10000ms)`, null, { cooldownMs: 10000 });
        resolve({ ok: false, status: 0, error: 'Timeout' });
      }
    }, 10000);
  });
}

export function native(action, payload = {}, opts = {}) {
  const timeoutMs = opts && typeof opts.timeoutMs === 'number' ? opts.timeoutMs : 15000;
  return new Promise((resolve) => {
    const id = nextId++;
    const logAction = action !== 'copy_text' && action !== 'read_clipboard' && action !== 'set_hotkey_recording' && action !== 'probe_console_health';
    pendingNative.set(id, (res) => {
      if (logAction || !res.ok) {
        appLog(res.ok ? 'INFO' : 'WARN', 'app-action', `native ${action} ${res.ok ? 'ok' : 'failed'}`, res.ok ? null : { error: res.error || '' });
      }
      resolve(res);
    });
    postNative({ type: 'native_action', id, action, ...payload });
    if (timeoutMs > 0) {
      setTimeout(() => {
        if (pendingNative.has(id)) {
          pendingNative.delete(id);
          appLog('WARN', 'bridge', `Native action timeout: ${action} (${timeoutMs}ms)`);
          resolve({ ok: false, error: 'Timeout' });
        }
      }, timeoutMs);
    }
  });
}

export function applyTheme(theme) {
  const next = theme === 'light' ? 'light' : 'dark';
  store.theme = next;
  document.documentElement.setAttribute('data-theme', next);
  appLog('INFO', 'app-action', `theme -> ${next}`);
  postNative({ type: 'set_theme', theme: next });
  notify('theme', next);
}

export async function toggleLanguage() {
  const next = store.language === 'en_US' ? 'zh_CN' : 'en_US';
  store.language = next;
  appLog('INFO', 'app-action', `language -> ${next}`);
  postNative({ type: 'set_language', language: next });
  rpc('update_settings', { settings: { language: next } }, { silent: true });
  notify('language', next);
}

export function formatSpeed(bytesPerSec = 0) {
  const n = Number(bytesPerSec) || 0;
  if (n < 1024) return `${n.toFixed(0)} B/s`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(n < 10240 ? 1 : 0)} KB/s`;
  if (n < 1024 * 1024 * 1024) return `${(n / (1024 * 1024)).toFixed(2)} MB/s`;
  return `${(n / (1024 * 1024 * 1024)).toFixed(2)} GB/s`;
}

export function formatBytes(bytes = 0) {
  const n = Number(bytes) || 0;
  if (n <= 0) return '0 B';
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
  if (n < 1024 * 1024 * 1024) return `${(n / (1024 * 1024)).toFixed(1)} MB`;
  if (n < 1024 * 1024 * 1024 * 1024) return `${(n / (1024 * 1024 * 1024)).toFixed(2)} GB`;
  return `${(n / (1024 * 1024 * 1024 * 1024)).toFixed(2)} TB`;
}

export function formatRelativeTime(epochSec) {
  if (!epochSec) return t('未同步', 'Never');
  const diff = Math.max(0, Math.floor(Date.now() / 1000) - Number(epochSec));
  if (diff < 60) return t('刚刚', 'Just now');
  if (diff < 3600) return t(`${Math.floor(diff / 60)} 分钟前`, `${Math.floor(diff / 60)}m ago`);
  if (diff < 86400) return t(`${Math.floor(diff / 3600)} 小时前`, `${Math.floor(diff / 3600)}h ago`);
  return t(`${Math.floor(diff / 86400)} 天前`, `${Math.floor(diff / 86400)}d ago`);
}

export function formatExpireDate(expireEpoch, expireText = '') {
  if (expireText) return expireText;
  if (!expireEpoch || Number(expireEpoch) <= 0) return t('长期有效', 'Unlimited');
  const d = new Date(Number(expireEpoch) * 1000);
  if (Number.isNaN(d.getTime())) return '--';
  const y = d.getFullYear();
  const m = String(d.getMonth() + 1).padStart(2, '0');
  const day = String(d.getDate()).padStart(2, '0');
  const daysLeft = Math.ceil((d.getTime() - Date.now()) / 86400000);
  const dateStr = `${y}-${m}-${day}`;
  if (daysLeft < 0) return `${dateStr} (${t('已过期', 'Expired')})`;
  return `${dateStr} (${daysLeft}d)`;
}

export function buildSparklineSvg(history) {
  const pts = history && history.length ? history : [{ up: 0, down: 0 }];
  const maxVal = Math.max(10240, ...pts.map((p) => Math.max(p.up || 0, p.down || 0)));
  const W = 280;
  const H = 44;
  const toPath = (key, fill) => {
    const coords = pts.map((p, idx) => {
      const x = pts.length === 1 ? W : (idx / (pts.length - 1)) * W;
      const y = H - 3 - Math.min(1, (p[key] || 0) / maxVal) * (H - 8);
      return `${x.toFixed(1)},${y.toFixed(1)}`;
    });
    if (!fill) {
      return `M ${coords.join(' L ')}`;
    }
    return `M 0,${H} L ${coords.join(' L ')} L ${W},${H} Z`;
  };
  return `<svg viewBox="0 0 ${W} ${H}" preserveAspectRatio="none">
    <defs>
      <linearGradient id="dlGrad" x1="0" y1="0" x2="0" y2="1">
        <stop offset="0%" stop-color="#14b8a6" stop-opacity="0.34"/>
        <stop offset="100%" stop-color="#14b8a6" stop-opacity="0.02"/>
      </linearGradient>
    </defs>
    <path d="${toPath('down', true)}" fill="url(#dlGrad)"/>
    <path d="${toPath('down', false)}" fill="none" stroke="#14b8a6" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"/>
    <path d="${toPath('up', false)}" fill="none" stroke="#3b82f6" stroke-width="1.5" stroke-dasharray="3 2" stroke-linecap="round"/>
  </svg>`;
}

export function showToast(message, tone = 'info', durationMs = 3400) {
  const container = document.getElementById('toast-container');
  if (!container) return () => {};
  const el = document.createElement('div');
  el.className = `toast ${tone}`;
  el.textContent = String(message || '');
  container.appendChild(el);
  let dismissed = false;
  const dismiss = () => {
    if (dismissed) return;
    dismissed = true;
    el.style.opacity = '0';
    el.style.transform = 'translateY(6px)';
    el.style.transition = 'all 0.16s ease';
    setTimeout(() => el.remove(), 180);
  };
  if (durationMs > 0) {
    setTimeout(dismiss, durationMs);
  }
  return dismiss;
}

let activeConfirmClose = null;

export function showConfirm({ title, message, confirmText, cancelText, danger = false }) {
  return new Promise((resolve) => {
    const root = document.getElementById('modal-root');
    if (!root) {
      resolve(false);
      return;
    }
    if (activeConfirmClose) {
      activeConfirmClose(false);
    }
    root.innerHTML = `
      <div class="modal-card" role="dialog" aria-modal="true">
        <div class="modal-title">${esc(title)}</div>
        <div class="modal-body">${esc(message)}</div>
        <div class="modal-actions">
          <button type="button" class="btn" id="modal-cancel">${esc(cancelText || t('取消', 'Cancel'))}</button>
          <button type="button" class="btn ${danger ? 'btn-danger' : 'btn-primary'}" id="modal-ok">${esc(confirmText || t('确认', 'Confirm'))}</button>
        </div>
      </div>`;
    root.classList.add('open');
    root.setAttribute('aria-hidden', 'false');
    let settled = false;
    const onKeyDown = (e) => {
      if (e.key === 'Escape') {
        e.preventDefault();
        close(false);
      }
    };
    const close = (val) => {
      if (settled) return;
      settled = true;
      if (activeConfirmClose === close) activeConfirmClose = null;
      document.removeEventListener('keydown', onKeyDown, true);
      root.onclick = null;
      root.classList.remove('open');
      root.setAttribute('aria-hidden', 'true');
      root.innerHTML = '';
      resolve(val);
    };
    activeConfirmClose = close;
    document.addEventListener('keydown', onKeyDown, true);
    root.querySelector('#modal-cancel')?.addEventListener('click', () => close(false));
    root.querySelector('#modal-ok')?.addEventListener('click', () => close(true));
    root.onclick = (e) => {
      if (e.target === root) close(false);
    };
  });
}

function dispatchIncoming(raw) {
  let msg;
  try {
    msg = typeof raw === 'string' ? JSON.parse(raw) : raw;
  } catch (err) {
    appLog('ERROR', 'bridge', `dispatchIncoming JSON parse error: ${err?.message || String(err)}`, null, { cooldownMs: 5000 });
    return;
  }
  if (!msg || typeof msg !== 'object') return;

  switch (msg.type) {
    case 'init':
      store.connected = Boolean(msg.connected);
      store.snapshot = msg.snapshot || {};
      if (msg.platform || store.snapshot.platform) {
        store.platform = msg.snapshot.platform || msg.platform;
      }
      store.language = msg.language || 'zh_CN';
      store.theme = msg.theme === 'light' ? 'light' : 'dark';
      store.maximized = Boolean(msg.maximized);
      store.fullscreen = Boolean(msg.fullscreen);
      store.smokeMode = Boolean(msg.smokeMode);
      store.page = Number.isInteger(msg.page) ? msg.page : 0;
      store.subTab = Number.isInteger(msg.subTab) ? msg.subTab : -1;
      store.diagNode = msg.diagNode || '';
      document.documentElement.setAttribute('data-theme', store.theme);
      document.documentElement.classList.toggle('is-maximized', store.maximized);
      syncDocumentPlatformFlags();
      notify('init', msg);
      break;
    case 'state':
      store.connected = Boolean(msg.connected);
      store.snapshot = msg.snapshot || {};
      if (store.snapshot.platform) {
        store.platform = store.snapshot.platform;
        syncDocumentPlatformFlags();
      }
      notify('state', msg);
      break;
    case 'navigate':
      store.page = Number.isInteger(msg.page) ? msg.page : 0;
      store.subTab = Number.isInteger(msg.subTab) ? msg.subTab : -1;
      store.diagNode = msg.diagNode || '';
      notify('navigate', msg);
      break;
    case 'run_smoke_test':
      store.smokeMode = true;
      notify('smoke_start', msg);
      void runDomSmokeTest(Number(msg.dwellMs) || 45);
      break;
    case 'language':
      store.language = msg.language || 'zh_CN';
      notify('language', msg.language);
      break;
    case 'window_state':
      store.maximized = Boolean(msg.maximized);
      if ('fullscreen' in msg) {
        store.fullscreen = Boolean(msg.fullscreen);
        syncDocumentPlatformFlags();
      }
      document.documentElement.classList.toggle('is-maximized', store.maximized);
      notify('window_state', msg);
      break;
    case 'window_activity':
      notify('window_activity', {
        active: Boolean(msg.active),
        visible: Boolean(msg.visible),
      });
      break;
    case 'telemetry':
      store.telemetry = {
        ...store.telemetry,
        up: Number(msg.up) || 0,
        down: Number(msg.down) || 0,
        upTotal: msg.upTotal ?? store.telemetry.upTotal,
        downTotal: msg.downTotal ?? store.telemetry.downTotal,
        memInuse: Number(msg.memory || msg.memInuse || store.telemetry.memInuse || 0),
        connectionCount: msg.connectionCount ?? store.telemetry.connectionCount,
        connections: Array.isArray(msg.connections) ? msg.connections : store.telemetry.connections,
      };
      if ('up' in msg || 'down' in msg) {
        store.telemetryHistory = [
          ...store.telemetryHistory.slice(1),
          { up: store.telemetry.up, down: store.telemetry.down },
        ];
      }
      notify('telemetry', store.telemetry);
      break;
    case 'rpc_result': {
      const cb = pendingRpc.get(msg.id);
      if (cb) {
        pendingRpc.delete(msg.id);
        cb({ ok: Boolean(msg.ok), data: msg.data, error: msg.error || '', error_code: msg.error_code || '' });
      }
      break;
    }
    case 'mihomo_result': {
      const cb = pendingMihomo.get(msg.id);
      if (cb) {
        pendingMihomo.delete(msg.id);
        cb({ ok: Boolean(msg.ok), status: msg.status || 0, data: msg.data, error: msg.error || '' });
      }
      break;
    }
    case 'native_result': {
      const cb = pendingNative.get(msg.id);
      if (cb) {
        pendingNative.delete(msg.id);
        cb({ ok: Boolean(msg.ok), data: msg.data, error: msg.error || '' });
      }
      break;
    }
    default:
      break;
  }
}

async function runDomSmokeTest(dwellMs = 45) {
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));
  const report = { steps: [], errors: [], platform: store.platform, ok: true };
  const sequence = [1, 2, 3, 4, 5, 6, 2];
  try {
    for (const pageId of sequence) {
      const btn = document.querySelector(`#sidebar-nav [data-nav-id="${pageId}"]`);
      if (!btn) {
        report.errors.push(`missing nav button ${pageId}`);
        continue;
      }
      btn.click();
      await wait(dwellMs);
      if (pageId === 1) {
        const subText = document.getElementById('page-content')?.textContent || '';
        if (subText.includes('本地 YAML') || subText.includes('Local YAML')) {
          report.errors.push('unexpected local YAML card rendered on subscriptions page');
        }
      }
      if (pageId === 6) {
        const exInp = document.getElementById('set-tun-excludes');
        const saveBtn = document.getElementById('set-save');
        if (!exInp || !saveBtn) {
          report.errors.push('missing settings save controls');
        } else {
          exInp.dispatchEvent(new Event('input', { bubbles: true }));
          saveBtn.click();
          const saveDeadline = performance.now() + 1500;
          while (performance.now() < saveDeadline) {
            if (document.getElementById('set-save-bar')?.hidden) break;
            await wait(30);
          }
          if (!document.getElementById('set-save-bar')?.hidden) {
            report.errors.push('settings save failed');
          }
        }
      }
      const pageEl = document.getElementById('page-content');
      report.steps.push({
        page: store.page,
        activeNav: document.querySelector('#sidebar-nav .nav-item.active')?.getAttribute('data-nav-id') || '',
        contentLen: pageEl ? pageEl.textContent.trim().length : 0,
      });
    }
    const effTab = document.querySelector('[data-rule-tab="2"]');
    if (effTab) {
      effTab.click();
      await wait(dwellMs);
      report.steps.push({
        page: store.page,
        subTab: 2,
        hasEffSearch: Boolean(document.getElementById('eff-search')),
        rows: document.querySelectorAll('#page-content tbody tr[data-eff-row-type]').length,
      });
    } else {
      report.errors.push('missing data-rule-tab="2"');
    }
    const homeBtn = document.querySelector('#sidebar-nav [data-nav-id="0"]');
    if (homeBtn) {
      homeBtn.click();
      await wait(dwellMs);
    }
    const consoleHost = document.getElementById('console-host');
    const consoleVisible = Boolean(consoleHost && !consoleHost.classList.contains('is-inactive'));
    if (!consoleVisible) report.errors.push('console-host still inactive after returning home');
    report.steps.push({
      page: store.page,
      consoleActive: consoleVisible,
    });
  } catch (err) {
    report.ok = false;
    report.errors.push(err?.message || String(err));
  }
  report.ok = report.ok && report.errors.length === 0;
  postNative({ type: 'smoke_report', dom: report });
  return report;
}

export function initBridgeListener() {
  window.__clashfxReceive = dispatchIncoming;
  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.addEventListener('message', (event) => {
      dispatchIncoming(event.data);
    });
  }
}
