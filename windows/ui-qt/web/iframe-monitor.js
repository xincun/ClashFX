(function () {
  'use strict';
  if (window === window.top) return;
  if (location.hostname !== '127.0.0.1' && location.hostname !== 'localhost') return;
  if (window.__CLASHFX_IFRAME_MONITOR__) return;
  window.__CLASHFX_IFRAME_MONITOR__ = true;

  var logCount = 0;
  var fetchErrSeen = {};
  var lastErr = '';

  function resolveParentOrigin() {
    try {
      if (location.ancestorOrigins && location.ancestorOrigins.length > 0 && location.ancestorOrigins[0]) {
        return location.ancestorOrigins[0];
      }
    } catch (_) {}
    return String(window.__CLASHFX_PARENT_ORIGIN__ || 'http://app.clashfx.local');
  }

  function sanitizeUrl(u) {
    return String(u || '').replace(/([?&#]secret=)[^&#\s"'<>]+/gi, '$1[REDACTED]');
  }

  function report(level, event, detail) {
    if (logCount >= 40) return;
    logCount += 1;
    try {
      if (window.parent && window.parent !== window) {
        window.parent.postMessage({
          type: 'clashfx_iframe_log',
          level: level || 'INFO',
          event: String(event || ''),
          detail: detail || {},
          href: sanitizeUrl(location.href),
          readyState: document.readyState || '',
          ts: Date.now()
        }, resolveParentOrigin());
      }
    } catch (_) {}
  }

  function probeDom(stage) {
    try {
      var body = document.body;
      var root = document.getElementById('root') || document.getElementById('app') || document.getElementById('__nuxt');
      var textLen = body && body.innerText ? body.innerText.trim().length : 0;
      var bodyChildren = body ? body.children.length : 0;
      var rootChildren = root ? root.children.length : -1;
      var bg = '';
      try { bg = body ? (window.getComputedStyle(body).backgroundColor || '') : ''; } catch (_) {}
      var looksBlank = (textLen === 0 && (rootChildren <= 0 || bodyChildren === 0));
      var level = (looksBlank && stage === 'check_5s') ? 'ERROR' : (looksBlank ? 'WARN' : 'INFO');
      report(level, looksBlank ? 'iframe_blank_check' : 'iframe_dom_ready', {
        stage: stage,
        textLen: textLen,
        bodyChildren: bodyChildren,
        rootId: root ? root.id : '',
        rootChildren: rootChildren,
        viewport: window.innerWidth + 'x' + window.innerHeight,
        visibility: document.visibilityState || '',
        bg: bg,
        compatFallback: Boolean(window.__CLASHFX_DASHBOARD_COMPAT__ && window.__CLASHFX_DASHBOARD_COMPAT__.fallbackInstalled),
        lastErr: lastErr
      });
    } catch (_) {}
  }

  report('INFO', 'iframe_boot', {
    compatRev: (window.__CLASHFX_DASHBOARD_COMPAT__ && window.__CLASHFX_DASHBOARD_COMPAT__.revision) || ''
  });

  window.addEventListener('error', function (ev) {
    try {
      var tgt = ev && ev.target;
      if (tgt && tgt !== window && (tgt.tagName === 'SCRIPT' || tgt.tagName === 'LINK' || tgt.tagName === 'IMG')) {
        var resUrl = sanitizeUrl(tgt.src || tgt.href || '');
        lastErr = 'resource:' + tgt.tagName + ':' + resUrl;
        report('ERROR', 'iframe_resource_error', { tag: tgt.tagName, url: resUrl });
        return;
      }
      var msg = (ev && ev.message) ? String(ev.message) : 'window error';
      lastErr = msg;
      report('ERROR', 'iframe_js_error', {
        message: msg,
        filename: sanitizeUrl(ev && ev.filename),
        lineno: (ev && ev.lineno) || 0,
        colno: (ev && ev.colno) || 0,
        stack: (ev && ev.error && ev.error.stack) ? String(ev.error.stack).slice(0, 400) : ''
      });
    } catch (_) {}
  }, true);

  window.addEventListener('unhandledrejection', function (ev) {
    try {
      var reason = ev && ev.reason;
      var msg = (reason && reason.message) ? String(reason.message) : String(reason || 'unhandled rejection');
      lastErr = msg;
      report('ERROR', 'iframe_unhandledrejection', {
        message: msg,
        stack: (reason && reason.stack) ? String(reason.stack).slice(0, 400) : ''
      });
    } catch (_) {}
  });

  document.addEventListener('DOMContentLoaded', function () {
    report('INFO', 'iframe_dom_content_loaded', {
      scripts: document.scripts ? document.scripts.length : 0,
      viewport: window.innerWidth + 'x' + window.innerHeight
    });
    setTimeout(function () { probeDom('check_1.5s'); }, 1500);
    setTimeout(function () { probeDom('check_5s'); }, 5000);
  });

  window.addEventListener('load', function () {
    report('INFO', 'iframe_window_load', {
      viewport: window.innerWidth + 'x' + window.innerHeight
    });
  });

  window.addEventListener('message', function (ev) {
    var allowedOrigin = resolveParentOrigin();
    if (ev.origin !== allowedOrigin &&
        ev.origin !== 'http://app.clashfx.local' &&
        ev.origin !== 'https://app.clashfx.local') {
      return;
    }
    var d = ev.data;
    if (d && d.type === 'clashfx_probe_iframe') {
      probeDom(String(d.stage || 'parent_probe'));
    }
  });

  var origFetch = window.fetch;
  if (typeof origFetch === 'function') {
    window.fetch = function (input, init) {
      var method = ((init && init.method) || (typeof input !== 'string' && input && input.method) || 'GET').toUpperCase();
      var rawUrl = (typeof input === 'string') ? input : (input && input.url ? input.url : '');
      var pathname = '';
      var isSameOrigin = false;
      try {
        var parsed = new URL(rawUrl, window.location.href);
        isSameOrigin = (parsed.origin === location.origin);
        pathname = parsed.pathname.replace(/\/+$/, '') || '/';
      } catch (_) {}

      var p = origFetch.apply(this, arguments);
      if (!isSameOrigin) return p;
      return p.then(function (resp) {
        if (resp && !resp.ok && pathname !== '/api/control/info') {
          var fk = method + ' ' + pathname + ' ' + resp.status;
          if (!fetchErrSeen[fk]) {
            fetchErrSeen[fk] = true;
            lastErr = 'fetch:' + fk;
            report('WARN', 'iframe_fetch_http_error', { method: method, pathname: pathname, status: resp.status });
          }
        }
        return resp;
      }).catch(function (err) {
        var fk = method + ' ' + pathname + ' ERR';
        if (!fetchErrSeen[fk]) {
          fetchErrSeen[fk] = true;
          lastErr = 'fetch:' + fk + ':' + String(err && err.message ? err.message : err);
          report('WARN', 'iframe_fetch_network_error', {
            method: method,
            pathname: pathname,
            error: String(err && err.message ? err.message : err)
          });
        }
        throw err;
      });
    };
  }
})();
