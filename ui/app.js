// app.js — 前端与 C++ 宿主的消息桥（会话管理版）
(function () {
  'use strict';

  var statusEl = document.getElementById('status');
  var statusText = document.getElementById('statusText');
  var sessionList = document.getElementById('sessionList');
  var logView = document.getElementById('logView');
  var candidates = [];       // scanProcesses 结果
  var checked = {};          // 勾选的 pid
  var sessions = [];         // 已注入会话

  function post(obj) {
    if (window.chrome && window.chrome.webview) {
      window.chrome.webview.postMessage(JSON.stringify(obj));
    } else {
      appendLog('[本地预览] ' + JSON.stringify(obj));
    }
  }
  function appendLog(line) {
    if (logView.textContent.indexOf('（点击') === 0) logView.textContent = '';
    logView.textContent += line + '\n';
    logView.scrollTop = logView.scrollHeight;
  }
  function setOnline(on, text) {
    statusEl.classList.toggle('online', on);
    statusText.textContent = text;
  }
  function esc(s) {
    return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
  }

  // WebView2 的 PostWebMessageAsJson 是从 window.chrome.webview 的 message 事件送达的，
  // 不是 window 的 message 事件（后者用于 iframe postMessage）。两处都监听以兼容。
  function onHostMessage(e) {
    var d = e.data;
    if (typeof d === 'string') { try { d = JSON.parse(d); } catch (_) { return; } }
    if (!d || !d.event) return;
    switch (d.event) {
      case 'ready':
        markConnected();
        setOnline(true, '已连接'); appendLog('[系统] 控制层已就绪');
        post({ cmd: 'getLog' });
        break;
      case 'pong':
        markConnected();
        setOnline(true, '连接正常'); appendLog('[系统] 连接测试通过'); break;
      case 'processList':
        // 只更新候选进程表；不能覆盖 sessions（候选对象不含 windows/screenshot 等完整字段，
        // 覆盖会让已注入会话的控制区变空白，直到下一次 sessions 快照才恢复）。
        candidates = d.processes || [];
        renderCandidates();
        appendLog('[系统] 扫描到 ' + candidates.length + ' 个候选进程');
        break;
      case 'sessions':
        sessions = d.sessions || []; renderSessions(); break;
      case 'config':
        fillConfig(d); break;
      case 'configReloaded':
        appendLog('[系统] 配置已保存并热加载，无需重启');
        break;
      case 'log':
        logView.textContent = d.text || ''; logView.scrollTop = logView.scrollHeight; break;
      case 'error':
        appendLog('[错误] ' + (d.message || '未知错误')); break;
    }
  }

  // 关键：WebView2 下行消息在 window.chrome.webview 上派发；同时兼容 window message。
  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.addEventListener('message', onHostMessage);
  }
  window.addEventListener('message', onHostMessage);

  function renderCandidates() {
    var host = document.getElementById('candidateList');
    if (!candidates.length) { host.innerHTML = '<div class="empty-inline">未扫描到候选进程</div>'; return; }
    var html = '<table class="tbl"><thead><tr><th></th><th>PID</th><th>进程</th><th>窗口数</th><th>状态</th></tr></thead><tbody>';
    candidates.forEach(function (p) {
      var isChecked = checked[p.pid] ? 'checked' : '';
      var tag = p.injected ? '<span class="tag on">已注入</span>' : '<span class="tag">未注入</span>';
      html += '<tr><td><input type="checkbox" data-pid="' + p.pid + '" ' + isChecked + ' ' + (p.injected ? 'disabled' : '') + '></td>' +
        '<td>' + p.pid + '</td><td>' + esc(p.name) + '</td><td>' + p.windows + '</td><td>' + tag + '</td></tr>';
    });
    html += '</tbody></table>';
    host.innerHTML = html;
    Array.prototype.forEach.call(host.querySelectorAll('input[type=checkbox]'), function (cb) {
      cb.addEventListener('change', function () {
        var pid = parseInt(cb.getAttribute('data-pid'), 10);
        if (cb.checked) checked[pid] = true; else delete checked[pid];
      });
    });
  }

  function renderSessions() {
    if (!sessions.length) {
      sessionList.innerHTML = '<div class="empty"><div class="empty-icon"></div><p>暂无被管控的窗口</p><span>在候选进程里勾选后点击“注入选中”</span></div>';
      return;
    }
    var html = '';
    sessions.forEach(function (s) {
      html += '<div class="session"><div class="session-head">' +
        '<div><div class="session-title">' + esc(s.name) + '</div>' +
        '<div class="session-meta">PID ' + s.pid + ' · ' + (s.windows ? s.windows.length : 0) + ' 个窗口</div></div>' +
        '<div class="session-flags">' +
        '<span class="tag ' + (s.screenshot ? 'on' : '') + '">防截图' + (s.screenshot ? '开' : '关') + '</span> ' +
        '<span class="tag ' + (s.taskbarHidden ? 'on' : '') + '">任务栏隐藏</span> ' +
        '<button class="toggle-shot" data-shot="' + s.pid + '">' + (s.screenshot ? '关闭防截图' : '开启防截图') + '</button> ' +
        '<button class="danger" data-remove="' + s.pid + '">移除</button></div></div>';
      if (s.windows && s.windows.length) {
        html += '<div class="windows">';
        s.windows.forEach(function (w) {
          var state = w.minimized ? '最小化' : (w.visible ? '显示中' : '隐藏');
          html += '<div class="window-row"><span class="win-title" title="' + esc(w.title) + '">' + esc(w.title) + '</span>' +
            '<span class="win-state">' + state + '</span>' +
            '<button data-act="restore" data-hwnd="' + esc(w.hwnd) + '" data-pid="' + s.pid + '">还原并切换</button>' +
            '<button data-act="maximize" data-hwnd="' + esc(w.hwnd) + '" data-pid="' + s.pid + '">最大化</button>' +
            '<button data-act="minimize" data-hwnd="' + esc(w.hwnd) + '" data-pid="' + s.pid + '">最小化</button>' +
            '<button data-act="hide" data-hwnd="' + esc(w.hwnd) + '" data-pid="' + s.pid + '">隐藏</button>' +
            '<button data-act="show" data-hwnd="' + esc(w.hwnd) + '" data-pid="' + s.pid + '">显示</button>' +
            '<button class="toggle-camo ' + (w.camo ? 'active' : '') + '" data-camo="' + esc(w.hwnd) + '">' + (w.camo ? '关闭迷彩' : '开启迷彩') + '</button></div>';
        });
        html += '</div>';
      }
      html += '</div>';
    });
    sessionList.innerHTML = html;

    Array.prototype.forEach.call(sessionList.querySelectorAll('[data-remove]'), function (b) {
      b.addEventListener('click', function () {
        var pid = parseInt(b.getAttribute('data-remove'), 10);
        post({ cmd: 'removeTarget', pid: pid });
      });
    });
    Array.prototype.forEach.call(sessionList.querySelectorAll('[data-shot]'), function (b) {
      b.addEventListener('click', function () {
        var pid = parseInt(b.getAttribute('data-shot'), 10);
        post({ cmd: 'toggleScreenshot', pid: pid });
      });
    });
    Array.prototype.forEach.call(sessionList.querySelectorAll('[data-camo]'), function (b) {
      b.addEventListener('click', function () {
        post({ cmd: 'toggleCamo', hwnd: b.getAttribute('data-camo') });
      });
    });
    // 窗口控制按钮：还原并切换 / 最大化 / 最小化 / 隐藏
    Array.prototype.forEach.call(sessionList.querySelectorAll('button[data-act]'), function (b) {
      b.addEventListener('click', function () {
        post({
          cmd: 'windowAction',
          action: b.getAttribute('data-act'),
          hwnd: b.getAttribute('data-hwnd'),
          pid: parseInt(b.getAttribute('data-pid'), 10)
        });
      });
    });
  }

  document.getElementById('btnPing').addEventListener('click', function () {
    setOnline(false, '测试中…'); post({ cmd: 'ping' });
  });
  document.getElementById('btnScan').addEventListener('click', function () {
    setOnline(false, '扫描中…'); post({ cmd: 'scanProcesses' });
  });
  document.getElementById('btnInject').addEventListener('click', function () {
    var pids = Object.keys(checked).map(function (k) { return parseInt(k, 10); });
    if (!pids.length) { appendLog('[提示] 请先勾选候选进程'); return; }
    post({ cmd: 'injectTargets', pids: pids });
    appendLog('[系统] 请求注入 ' + pids.length + ' 个进程');
  });
  document.getElementById('btnLog').addEventListener('click', function () {
    post({ cmd: 'getLog' });
  });

  var quickDraft = '';       // 快捷名单输入框最近一次输入值（含输入法组合中文本），防点击保存时组合被取消导致误清空

  function fillConfig(c) {
    var map = {
      cfg_hide_taskbar: c.hide_taskbar, cfg_block_screenshot: c.block_screenshot,
      cfg_webview_protect: c.webview_protect, cfg_base_alpha: c.base_alpha,
      cfg_tint_alpha: c.tint_alpha, cfg_tint_enable: c.tint_enable, cfg_refresh_ms: c.refresh_ms,
      cfg_hide_all_screenshot: c.hide_all_screenshot, cfg_hide_all_camouflage: c.hide_all_camouflage
    };
    Object.keys(map).forEach(function (id) {
      var el = document.getElementById(id);
      if (!el) return;
      if (el.type === 'checkbox') el.checked = !!map[id];
      else el.value = map[id];
    });
    var q = document.getElementById('cfg_quick');
    if (q) { q.value = c.quick || ''; quickDraft = q.value; }
    var hk = document.getElementById('cfg_hide_all_hotkey');
    if (hk) hk.value = c.hide_all_hotkey || '';
  }

  /* 主动握手：页面加载完成时后端可能还没注册好桥，或 ready 消息已提前发丢。
     因此前端主动发 hello，后端收到后回 ready+config+sessions 全量初始数据。
     若短时间内仍未连上则重试，直到收到 ready 为止。 */
  var handshakeTimer = null;
  var connected = false;
  function markConnected() {
    connected = true;
    if (handshakeTimer) { clearInterval(handshakeTimer); handshakeTimer = null; }
  }
  function startHandshake() {
    if (!window.chrome || !window.chrome.webview) return;   // 非 WebView 环境（本地预览）
    var tries = 0;
    function send() {
      if (connected) return;
      post({ cmd: 'hello' });
      if (++tries > 30 && handshakeTimer) { clearInterval(handshakeTimer); handshakeTimer = null; }
    }
    send();
    handshakeTimer = setInterval(send, 300);
  }

  var cfgQuickInput = document.getElementById('cfg_quick');
  if (cfgQuickInput) {
    ['input', 'compositionend', 'change'].forEach(function (ev) {
      cfgQuickInput.addEventListener(ev, function () { quickDraft = cfgQuickInput.value; });
    });
  }

  var btnSaveCfg = document.getElementById('btnSaveCfg');
  if (btnSaveCfg) btnSaveCfg.addEventListener('click', function () {
    function val(id) { var e = document.getElementById(id); return e ? (e.type === 'checkbox' ? (e.checked ? 1 : 0) : e.value) : ''; }
    // 中文输入法组合状态下直接点保存，输入框的值可能被浏览器取消成空；此时回退到最近一次输入草稿
    var qv = val('cfg_quick');
    if (!qv && quickDraft) qv = quickDraft;
    post({
      cmd: 'saveConfig',
      hide_taskbar: parseInt(val('cfg_hide_taskbar'), 10) || 0,
      block_screenshot: parseInt(val('cfg_block_screenshot'), 10) || 0,
      webview_protect: parseInt(val('cfg_webview_protect'), 10) || 0,
      base_alpha: parseInt(val('cfg_base_alpha'), 10) || 200,
      tint_alpha: parseInt(val('cfg_tint_alpha'), 10) || 70,
      tint_enable: parseInt(val('cfg_tint_enable'), 10) || 0,
      refresh_ms: parseInt(val('cfg_refresh_ms'), 10) || 200,
      hide_all_screenshot: parseInt(val('cfg_hide_all_screenshot'), 10) || 0,
      hide_all_camouflage: parseInt(val('cfg_hide_all_camouflage'), 10) || 0,
      hide_all_hotkey: val('cfg_hide_all_hotkey') || '',
      quick: qv || ''
    });
  });

  // 页面就绪后开始主动握手
  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', startHandshake);
  } else {
    startHandshake();
  }
})();
