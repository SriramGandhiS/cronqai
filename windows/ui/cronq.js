'use strict';
(() => {
  const $ = id => document.getElementById(id);
  let state = {app: 'home', popup: false, loading: false, url: ''};
  let toastTimer, slotFrame, pendingUrlFocus = false;
  const host = window.chrome && window.chrome.webview;
  const post = (type, fields = {}) => { if (host) host.postMessage({type, ...fields}); };
  const icon = (element, name) => element.replaceChildren($(name).content.cloneNode(true));
  let typerRevertTimer;
  function setTyperIcon(name) {
    const btn = $('typer');
    if (!btn) return;
    const oldSvg = btn.querySelector('svg');
    const tpl = $(name);
    if (oldSvg && tpl) oldSvg.replaceWith(tpl.content.cloneNode(true));
  }
  function setTyperState(st) {
    clearTimeout(typerRevertTimer);
    if (st === 'typing') setTyperIcon('icon-ghost-typing');
    else if (st === 'done') {
      setTyperIcon('icon-check');
      typerRevertTimer = setTimeout(() => setTyperIcon('icon-typer'), 2000);
    } else if (st === 'failed') {
      setTyperIcon('icon-failed');
      typerRevertTimer = setTimeout(() => setTyperIcon('icon-typer'), 2000);
    } else setTyperIcon('icon-typer');
  }
  function setSnapIcon(name) {
    const btn = $('snap');
    if (!btn) return;
    const oldSvg = btn.querySelector('svg');
    const tpl = $(name);
    if (oldSvg && tpl) oldSvg.replaceWith(tpl.content.cloneNode(true));
  }
  function setSnapState(st) {
    if (st === 'snapping') setSnapIcon('icon-snapping');
    else if (st === 'done') setSnapIcon('icon-check');
    else if (st === 'failed') setSnapIcon('icon-failed');
    else setSnapIcon('icon-camera');
  }
  function slot() {
    cancelAnimationFrame(slotFrame);
    slotFrame = requestAnimationFrame(() => {
      const target = state.popup ? $('popup-slot') : $(state.app)?.querySelector('.content-slot');
      if (!target) return;
      const r = target.getBoundingClientRect(), d = window.devicePixelRatio;
      // DECISION: reserve the toast row while visible; windowed content otherwise covers HTML.
      const bottom = $('toast').classList.contains('visible') ? Math.min(r.bottom, $('toast').getBoundingClientRect().top - 6) : r.bottom;
      post('slot', {app: state.app, popup: state.popup, x: Math.round(r.x*d), y: Math.round(r.y*d), w: Math.round(r.width*d), h: Math.max(0,Math.round((bottom-r.top)*d))});
    });
  }
  function apply(next) {
    const old = state;
    state = next;
    if (state.palette) {
      const root = document.documentElement;
      root.dataset.appearance = String(state.appearance >= 2 ? 2 : state.appearance);
      root.style.colorScheme = state.palette.light ? 'light' : 'dark';
      for (const key of ['background','surface','raised','text','muted','border']) {
        root.style.setProperty(`--theme-${key}`, state.palette[key]);
      }
      root.style.opacity = state.appearance >= 2 && state.opacity != null ? String(state.opacity) : '';
      const name = ['Dark','Light','Camo Light','Camo Dark'][state.appearance] || 'Dark';
      $('appearance').textContent = name;
      // No `title` tooltips anywhere: they are native windows that screen-capture exclusion cannot hide.
      $('appearance').setAttribute('aria-label', `Appearance: ${name}. Alt+X or Alt+Shift+C toggles transparent mode; Alt+T switches text color`);
    }
    for (const app of ['home','browser','chatgpt','claude','gemini','localai','live','ghost']) $(app).hidden = app !== state.app;
    $('mode').className = `nav-pill ${state.mode === 'exclusive' ? 'pill-excl' : 'pill-mirror'}`;
    $('mode').setAttribute('aria-label', state.mode === 'exclusive' ? 'Exclusive' : 'Mirror');
    $('ghost-pill').className = `nav-pill ${state.ghost ? 'pill-ghost' : 'pill-solid'}`;
    $('ghost-pill').setAttribute('aria-label', state.ghost ? 'Ghost' : 'Solid');
    $('grab').hidden = state.grab !== 'failed';
    $('back').disabled = state.app === 'home';
    for (const b of document.querySelectorAll('.bottom-nav [data-app]')) b.classList.toggle('nav-selected', b.dataset.app === state.app);
    // Do not overwrite an address that is being edited on unrelated state updates.
    if (old.url !== state.url) $('url').value = state.url;
    $('progress').hidden = !state.loading;
    $('progress').firstElementChild.style.width = `${Math.max(0,Math.min(1,state.progress))*100}%`;
    icon($('reload'), state.loading ? 'icon-stop' : 'icon-reload');
    $('reload').setAttribute('aria-label', state.loading ? 'Stop loading' : 'Reload page');
    $('popup').hidden = !state.popup;
    if (pendingUrlFocus && state.app === 'browser') { pendingUrlFocus = false; $('url').focus(); }
    slot();
  }
  function toast(text) {
    clearTimeout(toastTimer);
    $('toast').firstElementChild.textContent = text;
    $('toast').classList.add('visible');
    slot();
    toastTimer = setTimeout(() => { $('toast').classList.remove('visible'); slot(); }, 2200);
  }
  if (host) host.addEventListener('message', e => {
    const m = e.data;
    if (!m || typeof m !== 'object') return;
    if (m.type === 'state') apply(m);
    else if (m.type === 'toast') toast(m.text);
    else if (m.type === 'reset-editor') { $('editor').value = ''; $('url').value = ''; updateEditor(); }
    else if (m.type === 'snap-state') setSnapState(m.state);
    else if (m.type === 'localai-reply') handleLocalAiReply(m.text);
    else if (m.type === 'ghost-status') {
      $('ghost-status').textContent = m.text || 'Ready';
      if (m.eta) {
        $('eta').textContent = m.eta;
        $('eta').hidden = false;
      } else {
        $('eta').hidden = true;
      }
      if (m.button) $('start').textContent = m.button;
      setTyperState(m.state);
    } else if (m.type === 'ghost-settings') {
      $('human').checked = m.human;
      $('safe').checked = m.safe;
      $('human-options').hidden = !m.human;
      const eng = (m.engine !== undefined) ? Number(m.engine) : 0;
      for (const b of document.querySelectorAll('.engine-btn')) b.setAttribute('aria-checked', String(Number(b.dataset.engine) === eng));
      for (const b of document.querySelectorAll('[data-speed]')) b.setAttribute('aria-checked',String(Number(b.dataset.speed)===m.speed));
    } else if (m.type === 'set-text') {
      $('editor').value = m.value || '';
      updateEditor();
    }
  });
  for (const b of document.querySelectorAll('[data-app]')) {
    b.setAttribute('aria-label', b.textContent.trim());
    b.addEventListener('click', () => post('nav', {app: b.dataset.app}));
  }
  $('appearance').addEventListener('click', () => post('appearance', {mode: ((state.appearance || 0) + 1) % 4}));
  for (const b of document.querySelectorAll('[data-action]')) b.addEventListener('click', () => post(b.dataset.action));
  for (const b of document.querySelectorAll('[data-pill]')) b.addEventListener('click', () => post('pill', {which: b.dataset.pill}));
  for (const b of document.querySelectorAll('[data-window]')) b.addEventListener('click', () => post('window', {action: b.dataset.window}));
  $('home-search').addEventListener('click', () => { pendingUrlFocus = true; post('search-home'); });
  $('url-form').addEventListener('submit', e => { e.preventDefault(); post('url', {value: $('url').value}); });
  $('url').addEventListener('focusin', () => post('focus', {where: 'url'}));
  $('url').addEventListener('focusout', () => post('focus', {where: 'page'}));
  $('reload').addEventListener('click', () => post(state.loading ? 'stop' : 'reload'));
  $('popup-close').addEventListener('click', () => post('popup-close'));
  $('handle').addEventListener('mousedown', e => { if (e.button === 0) { e.preventDefault(); post('drag', {kind:'move'}); } });
  $('handle').addEventListener('dblclick', () => post('dblclick-handle'));
  for (const edge of document.querySelectorAll('[data-edges]')) edge.addEventListener('mousedown', e => {
    if (e.button === 0) {e.preventDefault(); post('drag', {kind:'resize', edges:Number(edge.dataset.edges)});}
  });
  function updateEditor() {
    const text = $('editor').value, lines = text.split('\n').length;
    $('count').textContent = `${Array.from(text).length} chars · ${lines} line${lines === 1 ? '' : 's'}`;
    $('editor').style.height = '72px';
    $('editor').style.height = `${Math.min(180, Math.max(72, $('editor').scrollHeight+2))}px`;
  }
  let ghostTextTimer;
  function onEditorInput() {
    updateEditor();
    clearTimeout(ghostTextTimer);
    ghostTextTimer = setTimeout(() => {
      post('ghost-text', {value: $('editor').value});
    }, 100);
  }
  $('editor').addEventListener('input', onEditorInput);

  function sendGhostSettings() {
    let engine = 0;
    for (const b of document.querySelectorAll('.engine-btn')) {
      if (b.getAttribute('aria-checked') === 'true') {
        engine = Number(b.dataset.engine);
        break;
      }
    }
    const human = (engine === 1) ? false : $('human').checked;
    const safe = $('safe').checked;
    let speed = 0;
    for (const b of document.querySelectorAll('[data-speed]')) {
      if (b.getAttribute('aria-checked') === 'true') {
        speed = Number(b.dataset.speed);
        break;
      }
    }
    post('ghost-settings', {human, speed, safe, engine});
  }
  for (const b of document.querySelectorAll('.engine-btn')) {
    b.addEventListener('click', () => {
      for (const btn of document.querySelectorAll('.engine-btn')) btn.setAttribute('aria-checked', String(btn === b));
      const eng = Number(b.dataset.engine);
      if (eng === 1) { // ForcePaste Instant
        $('human').checked = false;
        $('human-options').hidden = true;
      } else if (eng === 0 || eng === 2) {
        $('human').checked = true;
        $('human-options').hidden = false;
      }
      sendGhostSettings();
    });
  }
  $('human').addEventListener('change', () => {
    $('human-options').hidden = !$('human').checked;
    sendGhostSettings();
  });
  $('safe').addEventListener('change', sendGhostSettings);
  for (const b of document.querySelectorAll('[data-speed]')) {
    b.addEventListener('click', () => {
      for (const mode of document.querySelectorAll('[data-speed]')) mode.setAttribute('aria-checked', String(mode === b));
      sendGhostSettings();
    });
  }
  $('start').addEventListener('click', () => { clearTimeout(ghostTextTimer); post('ghost-text',{value:$('editor').value}); post('ghost-start'); });
  new ResizeObserver(slot).observe($('viewport'));
  window.addEventListener('resize', slot);
  
  // Local AI Chat Logic
  const localMessages = $('local-messages');
  const localInput = $('local-input');
  const localSend = $('local-send');
  let localChatHistory = [];
  let isLocalGenerating = false;

  function appendLocalMessage(role, text) {
    if (!localMessages) return null;
    const msgDiv = document.createElement('div');
    msgDiv.className = `local-msg local-msg-${role}`;
    msgDiv.textContent = text;
    localMessages.appendChild(msgDiv);
    localMessages.scrollTop = localMessages.scrollHeight;
    return msgDiv;
  }

  let currentAssistantMsgDiv = null;

  function sendLocalChat() {
    if (!localInput || isLocalGenerating) return;
    const query = localInput.value.trim();
    if (!query) return;
    localInput.value = '';
    appendLocalMessage('user', query);
    
    isLocalGenerating = true;
    localSend.disabled = true;
    currentAssistantMsgDiv = appendLocalMessage('assistant', 'Thinking...');
    post('localai-query', {prompt: query});
  }

  function handleLocalAiReply(msgText) {
    if (currentAssistantMsgDiv) {
      // unescape newlines
      const clean = msgText.replace(/\\n/g, '\n').replace(/\\r/g, '').replace(/\\"/g, '"');
      currentAssistantMsgDiv.textContent = clean;
      localMessages.scrollTop = localMessages.scrollHeight;
    }
    isLocalGenerating = false;
    if (localSend) localSend.disabled = false;
    if (localInput) localInput.focus();
  }

  if (localSend) localSend.addEventListener('click', sendLocalChat);
  if (localInput) localInput.addEventListener('keydown', e => {
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      sendLocalChat();
    }
  });

  post('ready');
})();

// ---- CRONQ Live UI (ParakeetAI Layout) ----
(() => {
  const sendLive = (type, data) => {
    if (window.chrome && window.chrome.webview) {
      window.chrome.webview.postMessage(Object.assign({ type }, data || {}));
    }
  };
  const startBtn = document.getElementById('live-start');
  const pauseBtn = document.getElementById('live-pause');
  const stopBtn = document.getElementById('live-stop');
  const clearBtn = document.getElementById('live-clear');
  const answerNowBtn = document.getElementById('live-answer-now');
  const keysBtn = document.getElementById('live-keys-btn');
  const keysPanel = document.getElementById('live-keys-panel');
  const keysSave = document.getElementById('live-keys-save');
  const dgInput = document.getElementById('live-dg-key');
  const gmInput = document.getElementById('live-gm-key');
  const dot = document.getElementById('live-dot');
  const badge = document.getElementById('live-badge');
  const timerEl = document.getElementById('live-timer');
  const tList = document.getElementById('live-transcript-list');
  const interimEl = document.getElementById('live-interim');
  const ansView = document.getElementById('live-answer-view');
  const prevBtn = document.getElementById('live-prev');
  const nextBtn = document.getElementById('live-next');
  const copyAnsBtn = document.getElementById('live-copy-ans');
  const clearAnsBtn = document.getElementById('live-clear-ans');
  const errBtn = document.getElementById('live-err-btn');
  let lastLiveError = 'No error recorded yet.';
  const inputEl = document.getElementById('live-input');
  const sendBtn = document.getElementById('live-send');

  let qaList = [];
  let qaIndex = -1;
  let lastFinalText = '';
  let timerId = null;
  let seconds = 0;

  const nowTime = () => {
    const d = new Date();
    return String(d.getHours()).padStart(2, '0') + ':' + String(d.getMinutes()).padStart(2, '0');
  };

  const updateTimer = () => {
    const m = String(Math.floor(seconds / 60)).padStart(2, '0');
    const s = String(seconds % 60).padStart(2, '0');
    if (timerEl) timerEl.textContent = m + ':' + s;
  };

  const renderAnswer = () => {
    if (!ansView) return;
    if (qaIndex < 0 || qaIndex >= qaList.length) {
      ansView.innerHTML = '<div class="pk-empty">AI answers will stream here automatically when a question is detected.</div>';
      if (prevBtn) prevBtn.disabled = true;
      if (nextBtn) nextBtn.disabled = true;
      return;
    }
    const item = qaList[qaIndex];
    ansView.innerHTML = '';
    const qDiv = document.createElement('div');
    qDiv.className = 'pk-q';
    qDiv.textContent = '💬 Question: ' + item.q;
    const aDiv = document.createElement('div');
    aDiv.className = 'pk-a';
    aDiv.textContent = '⭐ Answer: ' + item.a;
    const mDiv = document.createElement('div');
    mDiv.className = 'pk-a-meta';
    mDiv.textContent = 'Answer (' + (qaIndex + 1) + '/' + qaList.length + ') · ' + item.time;
    ansView.appendChild(qDiv);
    ansView.appendChild(aDiv);
    ansView.appendChild(mDiv);
    ansView.scrollTop = ansView.scrollHeight;
    if (prevBtn) prevBtn.disabled = qaIndex <= 0;
    if (nextBtn) nextBtn.disabled = qaIndex >= qaList.length - 1;
  };

  if (startBtn) startBtn.onclick = () => sendLive('live-start');
  if (pauseBtn) pauseBtn.onclick = () => sendLive('live-pause');
  if (stopBtn) stopBtn.onclick = () => sendLive('live-stop');
  if (prevBtn) prevBtn.onclick = () => { if (qaIndex > 0) { qaIndex--; renderAnswer(); } };
  if (nextBtn) nextBtn.onclick = () => { if (qaIndex < qaList.length - 1) { qaIndex++; renderAnswer(); } };
  if (errBtn) errBtn.onclick = () => {
    if (ansView) {
      ansView.innerHTML = '<div class="pk-q">Last Error Details (copied):</div><div class="pk-a" style="color:#fca5a5">' + lastLiveError + '</div>';
    }
    if (navigator.clipboard) navigator.clipboard.writeText(lastLiveError);
  };
  if (clearAnsBtn) clearAnsBtn.onclick = () => { sendLive('live-clear'); qaList = []; qaIndex = -1; renderAnswer(); };
  if (copyAnsBtn) copyAnsBtn.onclick = () => {
    if (qaIndex >= 0 && qaList[qaIndex] && navigator.clipboard) {
      navigator.clipboard.writeText(qaList[qaIndex].a);
    }
  };
  if (keysBtn && keysPanel) keysBtn.onclick = () => { keysPanel.hidden = !keysPanel.hidden; };
  if (keysSave) keysSave.onclick = () => {
    sendLive('live-save-keys', { deepgram: dgInput ? dgInput.value.trim() : '', gemini: gmInput ? gmInput.value.trim() : '' });
    if (keysPanel) keysPanel.hidden = true;
  };
  if (answerNowBtn) answerNowBtn.onclick = () => {
    const txt = (lastFinalText || (interimEl && interimEl.textContent) || '').trim();
    if (txt) sendLive('live-ask', { text: txt });
  };
  if (clearBtn) clearBtn.onclick = () => {
    sendLive('live-clear');
    qaList = []; qaIndex = -1; lastFinalText = '';
    if (tList) tList.innerHTML = '<div class="pk-empty">Cleared.</div>';
    if (interimEl) { interimEl.textContent = ''; interimEl.hidden = true; }
    renderAnswer();
  };
  const submitManual = () => {
    const q = (inputEl && inputEl.value || '').trim();
    if (!q) return;
    inputEl.value = '';
    sendLive('live-ask', { text: q });
  };
  if (sendBtn) sendBtn.onclick = submitManual;
  if (inputEl) inputEl.onkeydown = (e) => { if (e.key === 'Enter') submitManual(); };

  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.addEventListener('message', (ev) => {
      const msg = typeof ev.data === 'string' ? JSON.parse(ev.data) : ev.data;
      if (!msg || !msg.type) return;
      if (msg.type === 'live-state' && badge) {
        if (dot) dot.className = 'live-dot ' + msg.state;
        badge.textContent = msg.state === 'listening' ? 'Listening' : (msg.state === 'paused' ? 'Paused' : 'Ready');
        if (timerEl) timerEl.className = 'pk-timer-pill' + (msg.state === 'listening' ? ' active' : '');
        if (startBtn) startBtn.disabled = msg.state === 'listening';
        if (pauseBtn) pauseBtn.disabled = msg.state !== 'listening';
        if (stopBtn) stopBtn.disabled = msg.state === 'idle';
        if (msg.state === 'listening' && !timerId) {
          timerId = setInterval(() => { seconds++; updateTimer(); }, 1000);
        } else if (msg.state !== 'listening' && timerId) {
          clearInterval(timerId); timerId = null;
          if (msg.state === 'idle') { seconds = 0; updateTimer(); }
        }
      } else if (msg.type === 'live-transcript') {
        if (msg.final) {
          lastFinalText = msg.text;
          if (interimEl) { interimEl.textContent = ''; interimEl.hidden = true; }
          if (tList) {
            if (tList.querySelector('.pk-empty')) tList.innerHTML = '';
            const row = document.createElement('div');
            row.className = 'pk-t-item';
            row.textContent = msg.text;
            const meta = document.createElement('div');
            meta.className = 'pk-t-meta';
            meta.textContent = 'Live · ' + nowTime();
            row.appendChild(meta);
            tList.appendChild(row);
            tList.scrollTop = tList.scrollHeight;
          }
        } else if (interimEl) {
          interimEl.textContent = msg.text;
          interimEl.hidden = !msg.text;
        }
      } else if (msg.type === 'live-answer-start') {
        qaList.push({ q: msg.question, a: '', time: nowTime() });
        qaIndex = qaList.length - 1;
        renderAnswer();
      } else if (msg.type === 'live-answer-delta' && qaIndex >= 0 && qaList[qaIndex]) {
        qaList[qaIndex].a += msg.delta;
        renderAnswer();
      } else if (msg.type === 'live-error' && ansView) {
        if (qaIndex >= 0 && qaList[qaIndex] && !qaList[qaIndex].a) {
          const qText = qaList[qaIndex].q;
          fetch('http://127.0.0.1:9931/v1/chat/completions', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({
              stream: true,
              temperature: 0.3,
              max_tokens: 350,
              messages: [
                { role: 'system', content: 'You are CRONQ Live. Answer directly and concisely in 2-4 sentences or brief bullets.' },
                { role: 'user', content: qText }
              ]
            })
          }).then(async (res) => {
            if (!res.ok || !res.body) throw new Error('HTTP ' + res.status);
            const reader = res.body.getReader();
            const dec = new TextDecoder();
            let buf = '';
            while (true) {
              const { value, done } = await reader.read();
              if (done) break;
              buf += dec.decode(value, { stream: true });
              const lines = buf.split('\n');
              buf = lines.pop() || '';
              for (const line of lines) {
                if (!line.startsWith('data: ')) continue;
                const d = line.slice(6).trim();
                if (d === '[DONE]') continue;
                try {
                  const j = JSON.parse(d);
                  const delta = j.choices && j.choices[0] && j.choices[0].delta && j.choices[0].delta.content;
                  if (delta) { qaList[qaIndex].a += delta; renderAnswer(); }
                } catch {}
              }
            }
          }).catch((e) => {
            const err = document.createElement('div');
            err.style.color = '#fca5a5';
            err.style.marginTop = '6px';
            err.textContent = msg.error + ' (' + e.message + ')';
            ansView.appendChild(err);
          });
        } else {
          const err = document.createElement('div');
          err.style.color = '#fca5a5';
          err.style.marginTop = '6px';
          err.textContent = msg.error;
          ansView.appendChild(err);
        }
      }
    });
  }
})();

(() => {
  const sendApp = (type) => {
    if (window.chrome && window.chrome.webview) window.chrome.webview.postMessage({ type });
  };
  const cBtn = document.getElementById('btn-cicada');
  const clBtn = document.getElementById('btn-cicadalive');
  if (cBtn) cBtn.onclick = () => sendApp('launch-cicada');
  if (clBtn) clBtn.onclick = () => sendApp('launch-cicadalive');
})();

(() => {
  const pkBtn = document.getElementById('btn-pikabaka');
  if (pkBtn && window.chrome && window.chrome.webview) {
    pkBtn.onclick = () => window.chrome.webview.postMessage({ type: 'url', value: 'http://localhost:5180/' });
  }
})();

