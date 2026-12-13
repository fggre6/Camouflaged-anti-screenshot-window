// app.js — 前端与 C++ 宿主的消息桥
(function () {
  'use strict';

  var statusEl = document.getElementById('status');
  var statusText = document.getElementById('statusText');
  var sessionList = document.getElementById('sessionList');
  var logView = document.getElementById('logView');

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

  // 接收来自 C++ 的事件
  window.addEventListener('message', function (e) {
    var data = e.data;
    if (typeof data === 'string') { try { data = JSON.parse(data); } catch (_) { return; } }
    if (!data || !data.event) return;

    switch (data.event) {
      case 'ready':
        setOnline(true, '已连接');
        appendLog('[系统] 控制层已就绪');
        break;
      case 'pong':
        setOnline(true, '连接正常');
        appendLog('[系统] 连接测试通过');
        break;
      case 'sessions':
        renderSessions(data.sessions || []);
        break;
      case 'log':
        logView.textContent = data.text || '';
        break;
      case 'error':
        appendLog('[错误] ' + (data.message || '未知错误'));
        break;
    }
  });

  function renderSessions(list) {
    if (!list.length) {
      sessionList.innerHTML = '<div class="empty"><div class="empty-icon"></div>' +
        '<p>暂无被管控的窗口</p><span>点击“扫描进程”选择要注入的程序</span></div>';
      return;
    }
    // 骨架阶段：仅展示结构，后续接入真实会话数据
    sessionList.innerHTML = list.map(function (s) {
      return '<div class="session"><div class="session-title">' +
        (s.name || ('PID ' + s.pid)) + '</div><div class="session-meta">PID ' + s.pid +
        ' · ' + (s.windows || 0) + ' 个窗口</div></div>';
    }).join('');
  }

  document.getElementById('btnPing').addEventListener('click', function () {
    setOnline(false, '测试中…');
    post({ cmd: 'ping' });
  });
  document.getElementById('btnScan').addEventListener('click', function () {
    post({ cmd: 'scanProcesses' });
  });
  document.getElementById('btnLog').addEventListener('click', function () {
    post({ cmd: 'getLog' });
  });
})();
