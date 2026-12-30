'use strict';

(() => {
  const TZ = 'Europe/Berlin';
  const byId = id => document.getElementById(id);
  const state = {
    tab: location.pathname === '/status' ? 'status' : (location.hash.slice(1) || 'epg'),
    paired: false,
    vdrOnline: false,
    channels: [],
    groups: [],
    epgGroup: '',
    chanGroup: '',
    timers: [],
    searchTimers: [],
    recordings: [],
    lastRecSeq: 0,
    matrixOffsetMin: 0,
    matrixPrimeTime: false,
    selectedEvent: null,
    selectedChannel: null,
    detailSeq: 0,
    nasStatus: null,
    player: {
      sessionId: null, kind: null, recFileName: null, recTitle: '',
      durationSec: 0, basePos: 0, timer: null, uiTimer: null, hbTimer: null, ms: null, seen: new Set(), radio: false,
    },
  };

  const banner = byId('globalBanner');
  const pairToggleBtn = byId('pairToggleBtn');
  const vdrStatePill = byId('vdrStatePill');
  const pairDialog = byId('pairDialog');
  const recDialog = byId('recDialog');
  const confirmDialog = byId('confirmDialog');

  function showBanner(text, kind = '') {
    banner.textContent = text;
    banner.className = 'banner' + (kind ? ' ' + kind : '');
    banner.hidden = !text;
  }

  function esc(s) {
    return String(s ?? '').replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  }

  function fmtTime(sec) {
    return new Date(sec * 1000).toLocaleTimeString('de-DE', { timeZone: TZ, hour: '2-digit', minute: '2-digit' });
  }

  function fmtDateISO(d) {
    const parts = new Intl.DateTimeFormat('en-CA', { timeZone: TZ, year: 'numeric', month: '2-digit', day: '2-digit' }).formatToParts(d);
    const get = t => parts.find(p => p.type === t)?.value || '';
    return `${get('year')}-${get('month')}-${get('day')}`;
  }

  function fmtDurSec(sec) {
    const s = Math.max(0, Math.floor(sec || 0));
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const r = s % 60;
    return h > 0
      ? `${h}:${String(m).padStart(2, '0')}:${String(r).padStart(2, '0')}`
      : `${String(m).padStart(2, '0')}:${String(r).padStart(2, '0')}`;
  }

  function askConfirm(title, message, yesLabel = 'Ja, ausführen') {
    return new Promise(resolve => {
      byId('confirmDlgTitle').textContent = title;
      byId('confirmDlgMsg').textContent = message;
      const yesBtn = byId('confirmDlgYes');
      const noBtn = byId('confirmDlgNo');
      yesBtn.textContent = yesLabel;
      const done = ans => {
        yesBtn.onclick = null;
        noBtn.onclick = null;
        confirmDialog.oncancel = null;
        if (confirmDialog.open) confirmDialog.close();
        resolve(ans);
      };
      yesBtn.onclick = () => done(true);
      noBtn.onclick = () => done(false);
      confirmDialog.oncancel = e => { e.preventDefault(); done(false); };
      confirmDialog.showModal();
    });
  }

  async function waitForJob(jobId) {
    showBanner('Aktion läuft noch in VDR – Ergebnis wird abgefragt …', 'warn');
    const deadline = Date.now() + 15000;
    while (Date.now() < deadline) {
      await new Promise(r => setTimeout(r, 250));
      const job = await api('/api/jobs/' + encodeURIComponent(String(jobId)));
      if (job.status === 'running') continue;
      if (job.ok) return job.result || {};
      const err = new Error(job.result?.error || 'Aktion in VDR fehlgeschlagen');
      err.status = job.httpStatus || 409;
      err.data = job.result || {};
      throw err;
    }
    const err = new Error('VDR-Auftrag hat auch nach 15 Sekunden kein Ergebnis geliefert – Anzeige wird aktualisiert.');
    err.status = 503;
    err.data = { code: 'job_poll_timeout' };
    throw err;
  }

  async function api(path, method = 'GET', body = null) {
    const opts = { method, credentials: 'same-origin', headers: { 'X-ReelBox': '1' } };
    if (body !== null) {
      opts.headers['Content-Type'] = 'application/json';
      opts.body = JSON.stringify(body);
    }
    const res = await fetch(path, opts);
    const data = await res.json().catch(() => ({}));
    if (res.status === 202 && data && data.pending && data.jobId) {
      return await waitForJob(data.jobId);
    }
    if (!res.ok) {
      if (res.status === 401) {
        pairDialog.showModal();
      }
      const err = new Error(data.error || ('Fehler ' + res.status));
      err.status = res.status;
      err.data = data;
      throw err;
    }
    return data;
  }

  // Einheitlicher Zustandsschutz für alle ändernden Schaltflächen:
  // Eine Schaltfläche führt ausschließlich die angezeigte Aktion aus.
  // Hat sich der Zustand in VDR geändert, wird die Anzeige erneuert, der Grund erklärt und nichts ausgeführt.
  const STATE_DRIFT_CODES = new Set([
    'state_changed', 'mismatch', 'not_found', 'exists', 'in_use', 'edited_target_changed',
  ]);

  async function runGuardedAction({ btn = null, preCheck = null, execute, refresh = null }) {
    if (btn) btn.disabled = true;
    try {
      if (preCheck) {
        const chk = await preCheck();
        if (!chk.ok) {
          if (refresh) await refresh();
          showBanner(chk.reason || 'Zustand hat sich geändert – Anzeige wurde aktualisiert, keine Aktion ausgeführt.', 'warn');
          return false;
        }
      }
      await execute();
      return true;
    } catch (e) {
      if (e.status === 409 && (STATE_DRIFT_CODES.has(e.data?.code) || !e.data?.requiresConfirm)) {
        if (refresh) await refresh();
        showBanner(e.message || 'Zustand hat sich geändert – Anzeige wurde aktualisiert, keine Aktion ausgeführt.', 'warn');
        return false;
      }
      if (e.status === 503 && refresh) {
        await refresh().catch(() => {});
      }
      showBanner(e.message, 'error');
      return false;
    } finally {
      if (btn) btn.disabled = false;
    }
  }

  function eventActionMeta(timerState) {
    const action = timerState?.action || 'record';
    if (action === 'delete') {
      return {
        intent: 'delete',
        label: 'Timer löschen',
        timerId: Number(timerState?.timerId || 0),
        timerCheck: String(timerState?.timerCheck || ''),
        recording: !!timerState?.recording,
        disabled: false,
      };
    }
    if (action === 'timers') {
      return { intent: 'timers', label: 'Timer öffnen', timerId: 0, timerCheck: '', recording: false, disabled: false };
    }
    if (action === 'none') {
      return { intent: 'none', label: 'Vergangen', timerId: 0, timerCheck: '', recording: false, disabled: true };
    }
    return { intent: 'record', label: 'Aufnehmen', timerId: 0, timerCheck: '', recording: false, disabled: false };
  }

  async function runEventAction({ btn, ch, ev, displayedMeta, refresh, onStateUpdated = null }) {
    if (displayedMeta.intent === 'none') return false;
    if (displayedMeta.intent === 'timers') {
      showBanner('Timer-Zuordnung ist mehrdeutig – bitte direkt in der Timerliste bearbeiten.', 'warn');
      switchTab('timers');
      return true;
    }
    return runGuardedAction({
      btn,
      preCheck: async () => {
        const params = new URLSearchParams({
          channelId: ch.id,
          eventId: String(ev.eventId || 0),
          start: String(ev.start || 0),
        });
        const tState = await api('/api/epg/timer?' + params.toString());
        ev.timer = tState;
        if (onStateUpdated) onStateUpdated(tState);
        const liveMeta = eventActionMeta(tState);
        if (displayedMeta.intent === 'record' && liveMeta.intent !== 'record') {
          const detail = liveMeta.intent === 'none'
            ? `„${ev.title}“ ist inzwischen beendet`
            : `für „${ev.title}“ existiert inzwischen bereits ein Timer`;
          return {
            ok: false,
            reason: `Zustand geändert (${detail}) – Anzeige wurde aktualisiert, Schaltfläche „${displayedMeta.label}“ nicht ausgeführt.`,
          };
        }
        if (displayedMeta.intent === 'delete' && (
          liveMeta.intent !== 'delete' ||
          liveMeta.timerId !== displayedMeta.timerId ||
          liveMeta.timerCheck !== displayedMeta.timerCheck
        )) {
          return {
            ok: false,
            reason: `Zustand geändert (Timer für „${ev.title}“ wurde inzwischen geändert oder entfernt) – Anzeige wurde aktualisiert, keine Aktion ausgeführt.`,
          };
        }
        return { ok: true };
      },
      execute: async () => {
        if (displayedMeta.intent === 'delete') {
          const deleted = await deleteTimerSafe({
            id: displayedMeta.timerId,
            check: displayedMeta.timerCheck,
            file: ev.title,
            recording: displayedMeta.recording,
          });
          if (deleted) {
            showBanner(`Timer "${ev.title}" in VDR gelöscht.`, 'ok');
            if (refresh) await refresh();
          }
          return;
        }
        const created = await api('/api/timers', 'POST', {
          channelId: ch.id,
          eventId: ev.eventId,
          eventStart: ev.start,
        });
        showBanner(created.storageNotice || `Aufnahme "${ev.title}" in VDR geplant.`, created.storageNotice ? 'warn' : 'ok');
        if (refresh) await refresh();
      },
      refresh,
    });
  }

  function updateClock() {
    byId('headerClock').textContent = new Date().toLocaleTimeString('de-DE', { timeZone: TZ, hour: '2-digit', minute: '2-digit' });
  }
  updateClock();
  setInterval(updateClock, 15000);

  // --- Tabs ---
  function switchTab(tab) {
    const valid = ['epg', 'channels', 'timers', 'searchtimers', 'recordings', 'nas', 'status'];
    if (!valid.includes(tab)) tab = 'epg';
    state.tab = tab;
    document.querySelectorAll('.navtabs button').forEach(b => b.classList.toggle('active', b.dataset.tab === tab));
    valid.forEach(t => { byId('tab-' + t).hidden = t !== tab; });
    if (tab === 'epg') loadEPG();
    if (tab === 'channels') loadChannels();
    if (tab === 'timers') loadTimers();
    if (tab === 'searchtimers') loadSearchTimers();
    if (tab === 'recordings') loadRecordings();
    if (tab === 'nas') loadNAS();
    if (tab === 'status') loadStatus();
  }
  document.querySelectorAll('.navtabs button').forEach(b => b.addEventListener('click', () => switchTab(b.dataset.tab)));

  // --- Pairing Dialog ---
  function syncPairUI() {
    pairToggleBtn.textContent = state.paired ? 'Gekoppelt' : 'Nur ansehen · Koppeln';
    pairToggleBtn.className = 'pill' + (state.paired ? ' paired' : '');
    byId('pairDialogForm').hidden = state.paired;
    byId('pairDialogActive').hidden = !state.paired;
    if (state.paired) {
      byId('dlgQrImg').src = '/api/pair/qr.svg?t=' + Date.now();
    }
  }
  pairToggleBtn.addEventListener('click', () => {
    syncPairUI();
    pairDialog.showModal();
  });
  byId('dlgCloseBtn').addEventListener('click', () => pairDialog.close());
  byId('dlgCloseBtn2').addEventListener('click', () => pairDialog.close());
  byId('dlgShowTvBtn').addEventListener('click', async () => {
    try {
      await api('/api/pair/show-tv', 'POST', {});
      showBanner('Kopplungscode wird am Fernseher angezeigt.', 'ok');
    } catch (e) {
      showBanner(e.message, 'error');
    }
  });
  byId('dlgPairBtn').addEventListener('click', async () => {
    const pin = byId('dlgPin').value.trim();
    try {
      await api('/api/pair', 'POST', { secret: pin });
      byId('dlgPin').value = '';
      state.paired = true;
      syncPairUI();
      pairDialog.close();
      showBanner('Gerät gekoppelt. Änderungen sind jetzt freigeschaltet.', 'ok');
    } catch (e) {
      showBanner('Kopplung fehlgeschlagen: ' + e.message, 'error');
    }
  });
  byId('dlgUnpairBtn').addEventListener('click', async () => {
    try {
      await api('/api/unpair', 'POST', {});
      state.paired = false;
      syncPairUI();
      pairDialog.close();
      showBanner('Kopplung getrennt.', '');
    } catch (e) {
      showBanner(e.message, 'error');
    }
  });

  // --- Webplayer (fMP4-HLS via Native HLS or MSE + Recording Seek + Android Fullscreen) ---
  const playerStage = byId('playerStage');
  const videoEl = byId('videoEl');
  const audioEl = byId('audioEl');
  const recSeekBarWrap = byId('recSeekBarWrap');
  const recSeekRange = byId('recSeekRange');
  const recSeekTime = byId('recSeekTime');
  let fsQuietTimer = null;

  function bumpFSControls() {
    playerStage.classList.remove('quiet');
    clearTimeout(fsQuietTimer);
    if (document.fullscreenElement === playerStage) {
      fsQuietTimer = setTimeout(() => playerStage.classList.add('quiet'), 3500);
    }
  }
  playerStage.addEventListener('pointerdown', bumpFSControls);
  playerStage.addEventListener('mousemove', bumpFSControls);
  document.addEventListener('fullscreenchange', () => {
    if (document.fullscreenElement === playerStage) {
      screen.orientation?.lock?.('landscape').catch(() => {});
      bumpFSControls();
    } else {
      playerStage.classList.remove('quiet');
      screen.orientation?.unlock?.();
    }
  });

  byId('fullscreenBtn').addEventListener('click', () => {
    if (document.fullscreenElement) {
      document.exitFullscreen?.().catch(() => {});
    } else if (playerStage.requestFullscreen) {
      playerStage.requestFullscreen().catch(() => videoEl.webkitEnterFullscreen?.());
    } else if (videoEl.webkitEnterFullscreen) {
      videoEl.webkitEnterFullscreen();
    }
  });

  function currentPlaybackPos() {
    const el = state.player.radio ? audioEl : videoEl;
    return Math.max(0, Math.round((state.player.basePos + (el.currentTime || 0)) * 10) / 10);
  }

  function updateSeekUI() {
    if (state.player.kind !== 'recording' || state.player.durationSec <= 0) {
      recSeekBarWrap.hidden = true;
      return;
    }
    recSeekBarWrap.hidden = false;
    const dur = Math.max(1, Math.floor(state.player.durationSec));
    const pos = Math.min(dur, Math.floor(currentPlaybackPos()));
    recSeekRange.max = String(dur);
    if (document.activeElement !== recSeekRange) {
      recSeekRange.value = String(pos);
    }
    recSeekTime.textContent = `${fmtDurSec(pos)} / ${fmtDurSec(dur)}`;
  }

  function startHeartbeat(sessionId) {
    if (state.player.hbTimer) clearInterval(state.player.hbTimer);
    state.player.hbTimer = setInterval(() => {
      if (state.player.sessionId !== sessionId) return;
      fetch(`/api/watch/${encodeURIComponent(sessionId)}/ping`, {
        method: 'POST', credentials: 'same-origin', headers: { 'X-ReelBox': '1' },
      }).catch(() => {});
    }, 15000);
  }

  async function seekRecordingTo(targetSec) {
    if (!state.player.sessionId || state.player.kind !== 'recording') return;
    const maxSec = state.player.durationSec > 0 ? Math.max(0, Math.floor(state.player.durationSec) - 1) : targetSec;
    const clamped = Math.max(0, Math.min(maxSec, Math.floor(targetSec)));
    try {
      byId('playerStatus').textContent = `Springe zu ${fmtDurSec(clamped)} …`;
      const sess = await api(`/api/watch/${encodeURIComponent(state.player.sessionId)}/seek`, 'POST', { startSec: clamped });
      if (state.player.timer) clearInterval(state.player.timer);
      state.player.sessionId = sess.id;
      state.player.basePos = clamped;
      state.player.seen = new Set();
      startHeartbeat(sess.id);
      attachHLS(state.player.radio ? audioEl : videoEl, sess.playlist, !!sess.radio);
      updateSeekUI();
    } catch (e) {
      showBanner('Sprung fehlgeschlagen: ' + e.message, 'error');
    }
  }

  recSeekRange.addEventListener('change', () => seekRecordingTo(Number(recSeekRange.value) || 0));
  byId('seekBackBtn').addEventListener('click', () => seekRecordingTo(currentPlaybackPos() - 30));
  byId('seekFwdBtn').addEventListener('click', () => seekRecordingTo(currentPlaybackPos() + 30));

  async function stopPlayer() {
    if (state.player.timer) clearInterval(state.player.timer);
    if (state.player.uiTimer) clearInterval(state.player.uiTimer);
    if (state.player.hbTimer) clearInterval(state.player.hbTimer);
    if (state.player.sessionId) {
      const id = state.player.sessionId;
      state.player.sessionId = null;
      fetch('/api/watch/' + encodeURIComponent(id), { method: 'DELETE', headers: { 'X-ReelBox': '1' }, keepalive: true }).catch(() => {});
    }
    videoEl.pause();
    videoEl.removeAttribute('src');
    videoEl.load();
    audioEl.pause();
    audioEl.removeAttribute('src');
    audioEl.load();
    state.player = {
      sessionId: null, kind: null, recFileName: null, recTitle: '',
      durationSec: 0, basePos: 0, timer: null, uiTimer: null, hbTimer: null, ms: null, seen: new Set(), radio: false,
    };
    playerStage.hidden = true;
    recSeekBarWrap.hidden = true;
    byId('saveResumeBtn').hidden = true;
  }
  byId('stopPlayerBtn').addEventListener('click', () => { stopPlayer(); });

  window.addEventListener('pagehide', () => {
    if (state.player.sessionId) {
      fetch('/api/watch/' + encodeURIComponent(state.player.sessionId), {
        method: 'DELETE', headers: { 'X-ReelBox': '1' }, keepalive: true,
      }).catch(() => {});
    }
  });

  async function saveCurrentResume() {
    if (!state.player.recFileName) return;
    const pos = currentPlaybackPos();
    await runGuardedAction({
      btn: byId('saveResumeBtn'),
      execute: async () => {
        await api('/api/recordings/resume', 'PUT', {
          fileName: state.player.recFileName,
          seconds: pos,
        });
        showBanner(`Fortsetzungsposition ${fmtDurSec(pos)} in VDR gespeichert (gilt auch am Fernseher).`, 'ok');
      },
      refresh: () => (state.tab === 'recordings' ? loadRecordings() : null),
    });
  }
  byId('saveResumeBtn').addEventListener('click', saveCurrentResume);

  async function startPlayback(req, title, recMeta = null) {
    try {
      const prevId = state.player.sessionId || '';
      const sess = await api('/api/watch', 'POST', { ...req, replaceId: prevId });
      if (state.player.timer) clearInterval(state.player.timer);
      if (state.player.uiTimer) clearInterval(state.player.uiTimer);
      if (state.player.hbTimer) clearInterval(state.player.hbTimer);
      state.player = {
        sessionId: sess.id,
        kind: sess.kind,
        recFileName: recMeta ? recMeta.fileName : (req.fileName || null),
        recTitle: title,
        durationSec: recMeta ? (recMeta.durationSeconds || 0) : 0,
        basePos: req.startSec || 0,
        timer: null,
        uiTimer: null,
        hbTimer: null,
        ms: null,
        seen: new Set(),
        radio: !!sess.radio,
      };
      startHeartbeat(sess.id);
      playerStage.hidden = false;
      byId('playerTitle').textContent = title;
      byId('playerMeta').textContent = sess.radio ? 'Radio · streamdev fMP4-HLS' : 'TV/Aufnahme · streamdev fMP4-HLS';
      byId('videoWrap').hidden = !!sess.radio;
      byId('radioWrap').hidden = !sess.radio;
      byId('radioName').textContent = title;
      byId('saveResumeBtn').hidden = sess.kind !== 'recording';
      byId('playerStatus').textContent = 'Stream wird aufgebaut …';
      updateSeekUI();
      if (sess.kind === 'recording') {
        state.player.uiTimer = setInterval(updateSeekUI, 1000);
      }
      attachHLS(sess.radio ? audioEl : videoEl, sess.playlist, !!sess.radio);
      playerStage.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    } catch (e) {
      showBanner('Wiedergabe fehlgeschlagen: ' + e.message, 'error');
    }
  }

  function attachHLS(mediaEl, playlistUrl, isAudio) {
    if (mediaEl.canPlayType('application/vnd.apple.mpegurl')) {
      mediaEl.src = playlistUrl;
      mediaEl.play().catch(() => {});
      byId('playerStatus').textContent = 'Läuft (HLS)';
      return;
    }
    if (!window.MediaSource) {
      byId('playerStatus').textContent = 'Browser unterstützt kein MSE/HLS.';
      return;
    }
    const ms = new MediaSource();
    state.player.ms = ms;
    mediaEl.src = URL.createObjectURL(ms);
    const baseDir = playlistUrl.slice(0, playlistUrl.lastIndexOf('/') + 1);
    const queue = [];
    let sb = null;
    let initLoaded = false;
    let endlistSeen = false;
    const expectedSession = state.player.sessionId;

    const pump = () => {
      if (!sb || sb.updating) return;
      if (queue.length > 0) {
        try { sb.appendBuffer(queue.shift()); } catch { /* wait */ }
      } else if (endlistSeen && ms.readyState === 'open') {
        try { ms.endOfStream(); } catch { /* ignore */ }
      }
    };

    ms.addEventListener('sourceopen', () => {
      const mime = isAudio ? 'audio/mp4; codecs="mp4a.40.2"' : 'video/mp4; codecs="avc1.640028,mp4a.40.2"';
      try {
        sb = ms.addSourceBuffer(MediaSource.isTypeSupported(mime) ? mime : 'video/mp4; codecs="avc1.42E01E,mp4a.40.2"');
        sb.addEventListener('updateend', pump);
      } catch (e) {
        byId('playerStatus').textContent = 'Codec-Fehler: ' + e.message;
        return;
      }

      const poll = async () => {
        if (state.player.sessionId !== expectedSession) return;
        // Backpressure in browser: keep MSE buffer ahead <= 12s for recordings so transmux tracks viewer!
        if (state.player.kind === 'recording' && mediaEl.buffered.length > 0) {
          const bufEnd = mediaEl.buffered.end(mediaEl.buffered.length - 1);
          if (bufEnd - mediaEl.currentTime > 12) return;
        }
        try {
          const r = await fetch(playlistUrl, { cache: 'no-store' });
          if (!r.ok) return;
          const text = await r.text();
          if (!initLoaded) {
            const ir = await fetch(baseDir + 'init.mp4', { cache: 'no-store' });
            if (ir.ok) {
              queue.push(await ir.arrayBuffer());
              initLoaded = true;
              pump();
            }
          }
          const lines = text.split('\n').map(l => l.trim()).filter(l => l.endsWith('.m4s'));
          for (const seg of lines) {
            if (state.player.seen.has(seg)) continue;
            // Fetch one new segment per tick for recordings when buffered ahead, keeping RAM bounded.
            state.player.seen.add(seg);
            const sr = await fetch(baseDir + seg, { cache: 'no-store' });
            if (sr.ok) {
              queue.push(await sr.arrayBuffer());
              pump();
              byId('playerStatus').textContent = 'Läuft';
            }
            if (state.player.kind === 'recording' && queue.length >= 2) break;
          }
          if (text.includes('#EXT-X-ENDLIST') && lines.every(s => state.player.seen.has(s))) {
            endlistSeen = true;
            pump();
          }
        } catch { /* retry next tick */ }
      };
      poll();
      state.player.timer = setInterval(poll, 1000);
      mediaEl.play().catch(() => {});
    });
  }

  // --- EPG Matrix (Desktop) & Now/Next (Mobile) ---
  // Timer-Zuordnung und Prüfung erfolgen ausschließlich in VDR (Plugin avgweb).
  async function deleteTimerSafe(timerObj) {
    const payload = { id: timerObj.id, check: timerObj.check };
    if (timerObj.recording) {
      const ok = await askConfirm(
        'Laufende Aufnahme abbrechen?',
        `Für „${timerObj.file}“ läuft gerade eine Aufnahme. Soll die laufende Aufnahme wirklich abgebrochen und der Timer gelöscht werden?`,
        'Aufnahme abbrechen & löschen',
      );
      if (!ok) return false;
      payload.confirmRecording = true;
    }
    try {
      await api('/api/timers', 'DELETE', payload);
      return true;
    } catch (e) {
      if (e.status === 409 && e.data?.requiresConfirm && e.data?.code === 'timer_recording') {
        const ok = await askConfirm('Laufende Aufnahme abbrechen?', e.message, 'Aufnahme abbrechen & löschen');
        if (!ok) return false;
        await api('/api/timers', 'DELETE', { id: timerObj.id, check: timerObj.check, confirmRecording: true });
        return true;
      }
      throw e;
    }
  }

  async function toggleTimerSafe(timerObj) {
    const nextToggle = timerObj.active ? 'off' : 'on';
    const payload = { id: timerObj.id, check: timerObj.check, toggle: nextToggle };
    try {
      await api('/api/timers', 'PUT', payload);
      return true;
    } catch (e) {
      if (e.status === 409 && e.data?.requiresConfirm && e.data?.code === 'timer_recording') {
        const ok = await askConfirm('Laufende Aufnahme stoppen?', e.message, 'Stoppen & deaktivieren');
        if (!ok) return false;
        await api('/api/timers', 'PUT', { id: timerObj.id, check: timerObj.check, toggle: nextToggle, confirmRecording: true });
        return true;
      }
      throw e;
    }
  }

  async function loadEPG() {
    try {
      const isMobile = window.innerWidth < 768;
      if (isMobile) {
        const params = new URLSearchParams({ mode: 'nownext', limit: '40', offset: '0' });
        if (state.epgGroup) params.set('group', state.epgGroup);
        const epg = await api('/api/epg?' + params.toString());
        state.groups = epg.groups || [];
        renderGroupChips('epgGroups', state.groups, state.epgGroup, g => { state.epgGroup = g; loadEPG(); });
        renderMobileEPG(epg);
        return;
      }

      const nowSec = Math.floor(Date.now() / 1000);
      let fromSec;
      if (state.matrixPrimeTime) {
        const todayISO = fmtDateISO(new Date());
        const d = new Date(`${todayISO}T20:00:00`);
        fromSec = Math.floor(d.getTime() / 1000);
      } else {
        const base = nowSec + state.matrixOffsetMin * 60;
        fromSec = Math.floor(base / 1800) * 1800;
      }
      const toSec = fromSec + 150 * 60;
      const params = new URLSearchParams({ from: String(fromSec), to: String(toSec), limit: '40', offset: '0' });
      if (state.epgGroup) params.set('group', state.epgGroup);
      const epg = await api('/api/epg?' + params.toString());
      state.groups = epg.groups || [];
      renderGroupChips('epgGroups', state.groups, state.epgGroup, g => { state.epgGroup = g; loadEPG(); });
      renderMatrix(epg, fromSec, toSec);
      renderMobileEPG(epg);
    } catch (e) {
      showBanner(e.message, 'error');
    }
  }

  function renderGroupChips(containerId, groups, active, onPick) {
    const el = byId(containerId);
    const items = [''].concat(groups || []);
    el.innerHTML = items.map(g =>
      `<button type="button" class="chip${g === active ? ' active' : ''}" data-g="${esc(g)}">${esc(g || 'Alle')}</button>`
    ).join('');
    el.querySelectorAll('button').forEach(b => b.addEventListener('click', () => onPick(b.dataset.g)));
  }

  function renderMatrix(epg, fromSec, toSec) {
    const span = toSec - fromSec;
    const dayFmt = new Date(fromSec * 1000).toLocaleDateString('de-DE', { timeZone: TZ, weekday: 'long', day: '2-digit', month: '2-digit' });
    byId('matrixHeading').textContent = `Programm · ${dayFmt}`;
    byId('matrixRange').textContent = `${fmtTime(fromSec)} – ${fmtTime(toSec)}`;

    const ruler = byId('matrixRulerTrack');
    ruler.replaceChildren();
    for (let t = fromSec; t < toSec; t += 1800) {
      const pct = ((t - fromSec) / span) * 100;
      const tick = document.createElement('span');
      tick.className = 'ruler-tick';
      tick.style.left = pct.toFixed(2) + '%';
      tick.textContent = fmtTime(t);
      ruler.appendChild(tick);
    }

    const nowRatio = (epg.now - fromSec) / span;
    const grid = byId('matrixGrid');
    const rows = epg.rows || [];
    if (rows.length === 0) {
      grid.innerHTML = '<div class="row-sub">Keine Sender in dieser Gruppe.</div>';
      return;
    }

    grid.innerHTML = '';
    // Durchgehende Jetzt-Linie auf Layer 1 hinter den Sendungszellen (wie tvguide am TV).
    if (nowRatio >= 0 && nowRatio <= 1) {
      const line = document.createElement('div');
      line.className = 'matrix-now-line';
      line.style.left = `calc(var(--matrix-ch-col) + (100% - var(--matrix-ch-col)) * ${nowRatio.toFixed(5)})`;
      grid.appendChild(line);
    }

    let firstSel = null;
    rows.forEach(row => {
      const rEl = document.createElement('div');
      rEl.className = 'matrix-row';
      const chBtn = document.createElement('div');
      chBtn.className = 'matrix-ch';
      chBtn.innerHTML = `<span class="matrix-ch-num">${row.channel.number}</span><span class="matrix-ch-name">${esc(row.channel.name)}</span>`;
      chBtn.addEventListener('click', () => startPlayback({ kind: row.channel.radio ? 'radio' : 'tv', channelId: row.channel.id }, row.channel.name));
      rEl.appendChild(chBtn);

      const track = document.createElement('div');
      track.className = 'matrix-track';
      const evs = row.events || [];
      evs.forEach((ev, idx) => {
        const s = Math.max(ev.start, fromSec);
        const e = Math.min(ev.end, toSec);
        if (e <= s) return;
        const left = ((s - fromSec) / span) * 100;
        const width = ((e - s) / span) * 100;
        const btn = document.createElement('button');
        btn.type = 'button';
        btn.className = 'matrix-ev' + (idx % 2 === 0 ? ' alt' : '');
        btn.style.left = left.toFixed(2) + '%';
        btn.style.width = `max(24px, calc(${width.toFixed(2)}% - 3px))`;
        const hasTimer = !!ev.timer?.willRecord;
        btn.innerHTML = `<span class="matrix-ev-title">${esc(ev.title)}</span>${hasTimer ? '<span class="rec-dot" title="Aufnahme geplant"></span>' : ''}`;
        btn.addEventListener('click', () => selectMatrixEvent(row.channel, ev, btn, rEl));
        track.appendChild(btn);
        if (!firstSel) firstSel = { ch: row.channel, ev, btn, rEl };
      });
      rEl.appendChild(track);
      grid.appendChild(rEl);
    });

    if (firstSel) {
      selectMatrixEvent(firstSel.ch, firstSel.ev, firstSel.btn, firstSel.rEl);
    }
  }

  function applyRedButtonLabel(timerState) {
    const meta = eventActionMeta(timerState);
    const redBtn = byId('ckRed');
    byId('ckRedLabel').textContent = meta.label;
    redBtn.dataset.intent = meta.intent;
    redBtn.dataset.timerId = String(meta.timerId || 0);
    redBtn.dataset.timerCheck = meta.timerCheck || '';
    redBtn.dataset.recording = meta.recording ? '1' : '0';
    redBtn.disabled = meta.disabled;
  }

  function selectMatrixEvent(ch, ev, btn, rEl) {
    document.querySelectorAll('.matrix-ev.selected').forEach(el => el.classList.remove('selected'));
    document.querySelectorAll('.matrix-row.selected').forEach(el => el.classList.remove('selected'));
    btn.classList.add('selected');
    rEl.classList.add('selected');
    state.selectedChannel = ch;
    state.selectedEvent = ev;

    byId('detTitle').textContent = ev.title;
    byId('detTime').textContent = `${fmtTime(ev.start)} – ${fmtTime(ev.end)}`;
    const remMin = Math.max(0, Math.round((ev.end - Date.now() / 1000) / 60));
    byId('detSub').textContent = [ch.name, ev.subtitle, remMin > 0 ? `noch ${remMin} Min.` : ''].filter(Boolean).join(' · ');
    byId('detDesc').textContent = ev.description || '';
    applyRedButtonLabel(ev.timer);

    // Langtext und frische VDR-Timerzuordnung erst beim Öffnen der Sendung holen.
    const seq = ++state.detailSeq;
    const params = new URLSearchParams({
      channelId: ch.id,
      eventId: String(ev.eventId || 0),
      start: String(ev.start || 0),
    });
    api('/api/epg/event?' + params.toString()).then(detail => {
      if (state.detailSeq !== seq) return;
      ev.description = detail.description || '';
      ev.timer = detail.timer || ev.timer;
      byId('detDesc').textContent = ev.description;
      applyRedButtonLabel(ev.timer);
    }).catch(() => {});
  }

  byId('ckRed').addEventListener('click', async () => {
    if (!state.selectedChannel || !state.selectedEvent) return;
    const redBtn = byId('ckRed');
    const displayedMeta = {
      intent: redBtn.dataset.intent || 'record',
      label: byId('ckRedLabel').textContent.trim(),
      timerId: Number(redBtn.dataset.timerId || 0),
      timerCheck: redBtn.dataset.timerCheck || '',
      recording: redBtn.dataset.recording === '1',
    };
    await runEventAction({
      btn: redBtn,
      ch: state.selectedChannel,
      ev: state.selectedEvent,
      displayedMeta,
      refresh: () => loadEPG(),
      onStateUpdated: tState => applyRedButtonLabel(tState),
    });
  });
  byId('ckGreen').addEventListener('click', () => { state.matrixPrimeTime = false; state.matrixOffsetMin -= 60; loadEPG(); });
  byId('ckYellow').addEventListener('click', () => { state.matrixPrimeTime = false; state.matrixOffsetMin += 60; loadEPG(); });
  byId('ckBlue').addEventListener('click', () => { state.matrixPrimeTime = true; loadEPG(); });
  byId('detWatchBtn').addEventListener('click', () => {
    if (state.selectedChannel) {
      startPlayback({ kind: state.selectedChannel.radio ? 'radio' : 'tv', channelId: state.selectedChannel.id }, state.selectedChannel.name);
    }
  });
  byId('detTuneBtn').addEventListener('click', async () => {
    if (!state.selectedChannel) return;
    const ch = state.selectedChannel;
    await runGuardedAction({
      btn: byId('detTuneBtn'),
      execute: async () => {
        await api('/api/channel/tune', 'POST', {
          channel: ch.id,
          identity: { channelId: ch.id, name: ch.name },
        });
        showBanner(`Fernseher auf ${ch.name} umgeschaltet.`, 'ok');
      },
      refresh: () => loadEPG(),
    });
  });

  function renderMobileEPG(epg) {
    const list = byId('epgMobileList');
    const now = epg.now;
    const rows = epg.rows || [];
    list.innerHTML = '';
    rows.forEach(row => {
      const card = document.createElement('article');
      card.className = 'mob-card';
      const cur = row.now;
      const nxt = row.next;
      const pct = cur && cur.duration > 0 ? Math.min(100, Math.max(0, ((now - cur.start) / cur.duration) * 100)) : 0;
      card.innerHTML = `
        <div class="mob-ch-head">
          <span class="mob-ch-title">${row.channel.number}. ${esc(row.channel.name)}${row.channel.favorite ? ' ★' : ''}</span>
          <button type="button" class="primary mob-play">▶</button>
        </div>
        ${cur ? `
          <div class="mob-now">${esc(cur.title)}</div>
          <div class="mob-time">${fmtTime(cur.start)} – ${fmtTime(cur.end)}</div>
          <div class="progress"><span class="prog-bar"></span></div>
        ` : '<div class="row-sub">Keine aktuelle Sendung</div>'}
        ${nxt ? `<div class="mob-next">Danach: ${fmtTime(nxt.start)} · ${esc(nxt.title)}</div>` : ''}
      `;
      const pb = card.querySelector('.prog-bar');
      if (pb) pb.style.width = pct.toFixed(1) + '%';
      card.querySelector('.mob-play').addEventListener('click', () =>
        startPlayback({ kind: row.channel.radio ? 'radio' : 'tv', channelId: row.channel.id }, row.channel.name));
      list.appendChild(card);
    });
  }

  // EPG Search
  async function runEPGSearch() {
    const q = byId('epgSearchInput').value.trim();
    if (!q) { clearEPGSearch(); return; }
    try {
      const data = await api('/api/epg?q=' + encodeURIComponent(q));
      byId('epgMatrixWrap').hidden = true;
      byId('epgMobileList').hidden = true;
      const box = byId('epgSearchResults');
      box.hidden = false;
      byId('epgSearchClear').hidden = false;
      const hits = data.hits || [];
      if (hits.length === 0) {
        box.innerHTML = '<div class="card">Keine Sendungen gefunden.</div>';
        return;
      }
      box.innerHTML = '';
      hits.forEach(h => {
        const meta = eventActionMeta(h.event.timer);
        const div = document.createElement('div');
        div.className = 'row-item';
        div.innerHTML = `
          <div class="row-info">
            <div class="row-title">${esc(h.event.title)}</div>
            <div class="row-sub">${esc(h.channel.name)} · ${fmtTime(h.event.start)} – ${fmtTime(h.event.end)} ${h.event.subtitle ? '· ' + esc(h.event.subtitle) : ''}</div>
          </div>
          <div class="row-actions">
            <button type="button" class="${meta.intent === 'delete' ? 'danger' : 'primary'}"${meta.disabled ? ' disabled' : ''}>${esc(meta.label)}</button>
          </div>`;
        const btn = div.querySelector('button');
        btn.addEventListener('click', () => runEventAction({
          btn,
          ch: h.channel,
          ev: h.event,
          displayedMeta: meta,
          refresh: () => runEPGSearch(),
        }));
        box.appendChild(div);
      });
    } catch (e) {
      showBanner(e.message, 'error');
    }
  }
  function clearEPGSearch() {
    byId('epgSearchInput').value = '';
    byId('epgSearchResults').hidden = true;
    byId('epgSearchClear').hidden = true;
    byId('epgMatrixWrap').hidden = false;
    byId('epgMobileList').hidden = false;
  }
  byId('epgSearchBtn').addEventListener('click', runEPGSearch);
  byId('epgSearchClear').addEventListener('click', clearEPGSearch);
  byId('epgSearchInput').addEventListener('keydown', e => { if (e.key === 'Enter') runEPGSearch(); });

  // --- Channels ---
  async function loadChannels() {
    try {
      const data = await api('/api/channels');
      state.channels = data.channels || [];
      state.groups = data.groups || [];
      populateTimerChannels();
      renderGroupChips('channelGroups', state.groups, state.chanGroup, g => { state.chanGroup = g; renderChannels(); });
      renderChannels();
    } catch (e) { showBanner(e.message, 'error'); }
  }

  function populateTimerChannels() {
    const sel = byId('tChannel');
    if (!sel || state.channels.length === 0) return;
    sel.innerHTML = state.channels.map(c => `<option value="${esc(c.id)}">${c.number}. ${esc(c.name)}</option>`).join('');
  }

  function renderChannels() {
    const filter = byId('channelFilter').value.trim().toLowerCase();
    const list = byId('channelsList');
    list.innerHTML = '';
    state.channels.filter(c => {
      if (state.chanGroup && c.group !== state.chanGroup) return false;
      if (filter && !c.name.toLowerCase().includes(filter)) return false;
      return true;
    }).forEach(ch => {
      const div = document.createElement('div');
      div.className = 'row-item';
      div.innerHTML = `
        <div class="row-info">
          <div class="row-title">${ch.number}. ${esc(ch.name)} ${ch.radio ? '<span class="badge">Radio</span>' : ''} ${ch.favorite ? '<span class="badge lime">Favorit</span>' : ''}</div>
          <div class="row-sub">Gruppe: ${esc(ch.group)} · ${esc(ch.id)}</div>
        </div>
        <div class="row-actions">
          <button type="button" class="primary act-watch">▶ ${ch.radio ? 'Hören' : 'Ansehen'}</button>
          <button type="button" class="act-tune">TV</button>
          <button type="button" class="act-fav">${ch.favorite ? '★ Entfernen' : '☆ Favorit'}</button>
        </div>`;
      div.querySelector('.act-watch').addEventListener('click', () =>
        startPlayback({ kind: ch.radio ? 'radio' : 'tv', channelId: ch.id }, ch.name));
      const tuneBtn = div.querySelector('.act-tune');
      tuneBtn.addEventListener('click', () => runGuardedAction({
        btn: tuneBtn,
        execute: async () => {
          await api('/api/channel/tune', 'POST', { channel: ch.id, identity: ch.identity });
          showBanner(`TV auf ${ch.name}.`, 'ok');
        },
        refresh: () => loadChannels(),
      }));
      const favBtn = div.querySelector('.act-fav');
      favBtn.addEventListener('click', () => runGuardedAction({
        btn: favBtn,
        execute: async () => {
          await api('/api/channels/favorite', 'POST', { identity: ch.identity, favorite: !ch.favorite });
          showBanner('Favoriten in VDR aktualisiert.', 'ok');
          await loadChannels();
        },
        refresh: () => loadChannels(),
      }));
      list.appendChild(div);
    });
  }
  byId('channelFilter').addEventListener('input', renderChannels);

  // --- Timers ---
  async function loadTimers() {
    if (state.channels.length === 0) await loadChannels();
    if (!byId('tDay').value) byId('tDay').value = fmtDateISO(new Date());
    try {
      const data = await api('/api/timers');
      state.timers = data.timers || [];
      const list = byId('timersList');
      list.innerHTML = '';
      if (state.timers.length === 0) {
        list.innerHTML = '<div class="card">Keine Timer in VDR geplant.</div>';
        return;
      }
      state.timers.forEach(t => {
        const div = document.createElement('div');
        div.className = 'row-item';
        div.innerHTML = `
          <div class="row-info">
            <div class="row-title">${esc(t.file)} ${t.recording ? '<span class="badge rec">Läuft</span>' : (t.active ? '<span class="badge lime">Aktiv</span>' : '<span class="badge">Pausiert</span>')}</div>
            <div class="row-sub">${esc(t.channelName || t.channelId)} · ${esc(t.day)} · ${t.start.slice(0, 2)}:${t.start.slice(2)} – ${t.stop.slice(0, 2)}:${t.stop.slice(2)}</div>
          </div>
          <div class="row-actions">
            <button type="button" class="act-toggle">${t.active ? 'Deaktivieren' : 'Aktivieren'}</button>
            <button type="button" class="danger act-del">Löschen</button>
          </div>`;
        const togBtn = div.querySelector('.act-toggle');
        togBtn.addEventListener('click', () => runGuardedAction({
          btn: togBtn,
          execute: async () => {
            if (await toggleTimerSafe(t)) await loadTimers();
          },
          refresh: () => loadTimers(),
        }));
        const delBtn = div.querySelector('.act-del');
        delBtn.addEventListener('click', () => runGuardedAction({
          btn: delBtn,
          execute: async () => {
            if (await deleteTimerSafe(t)) {
              showBanner('Timer gelöscht.', 'ok');
              await loadTimers();
            }
          },
          refresh: () => loadTimers(),
        }));
        list.appendChild(div);
      });
    } catch (e) { showBanner(e.message, 'error'); }
  }

  byId('createTimerBtn').addEventListener('click', async () => {
    try {
      const created = await api('/api/timers', 'POST', {
        channelId: byId('tChannel').value,
        title: byId('tTitle').value.trim() || 'Aufnahme',
        day: byId('tDay').value,
        start: byId('tStart').value.replace(':', ''),
        stop: byId('tStop').value.replace(':', ''),
      });
      byId('tTitle').value = '';
      showBanner(created.storageNotice || 'Timer in VDR angelegt.', created.storageNotice ? 'warn' : 'ok');
      loadTimers();
    } catch (e) { showBanner(e.message, 'error'); }
  });

  // --- Search Timers (epgsearch) ---
  async function loadSearchTimers() {
    try {
      const data = await api('/api/searchtimers');
      state.searchTimers = data.searchTimers || [];
      const list = byId('searchTimersList');
      list.innerHTML = '';
      if (state.searchTimers.length === 0) {
        list.innerHTML = '<div class="card">Keine Suchtimer in epgsearch angelegt.</div>';
        return;
      }
      state.searchTimers.forEach(st => {
        const div = document.createElement('div');
        div.className = 'row-item';
        div.innerHTML = `
          <div class="row-info">
            <div class="row-title">${esc(st.query)} ${st.active ? '<span class="badge lime">Aktiv</span>' : '<span class="badge">Aus</span>'}</div>
            <div class="row-sub">Vor-/Nachlauf: ${st.marginStart}/${st.marginStop} Min.${st.directory ? ' · Ordner: ' + esc(st.directory) : ''}</div>
          </div>
          <div class="row-actions">
            <button type="button" class="act-prev">Treffer</button>
            <button type="button" class="act-tog">${st.active ? 'Pausieren' : 'Aktivieren'}</button>
            <button type="button" class="danger act-del">Löschen</button>
          </div>`;
        div.querySelector('.act-prev').addEventListener('click', async () => {
          try {
            const p = await api(`/api/searchtimers/${st.id}/preview`);
            renderSTPreview(p.matches || []);
          } catch (e) { showBanner(e.message, 'error'); }
        });
        const stTogBtn = div.querySelector('.act-tog');
        stTogBtn.addEventListener('click', () => runGuardedAction({
          btn: stTogBtn,
          execute: async () => {
            await api('/api/searchtimers/' + st.id, 'PUT', { identity: st.identity, toggle: st.active ? 'off' : 'on' });
            await loadSearchTimers();
          },
          refresh: () => loadSearchTimers(),
        }));
        const stDelBtn = div.querySelector('.act-del');
        stDelBtn.addEventListener('click', () => runGuardedAction({
          btn: stDelBtn,
          execute: async () => {
            await api('/api/searchtimers/' + st.id, 'DELETE', { identity: st.identity });
            showBanner('Suchtimer gelöscht.', 'ok');
            await loadSearchTimers();
          },
          refresh: () => loadSearchTimers(),
        }));
        list.appendChild(div);
      });
    } catch (e) { showBanner(e.message, 'error'); }
  }

  function renderSTPreview(matches) {
    const box = byId('stPreviewBox');
    box.hidden = false;
    if (matches.length === 0) {
      box.innerHTML = '<div class="row-sub">Keine passenden Sendungen im aktuellen EPG.</div>';
      return;
    }
    box.innerHTML = matches.map(m =>
      `<div class="row-item"><div class="row-info"><div class="row-title">${esc(m.title)}</div><div class="row-sub">${fmtTime(m.start)} – ${fmtTime(m.end)} · ${esc(m.channelId)}</div></div></div>`
    ).join('');
  }

  function currentSTForm() {
    return {
      query: byId('stQuery').value.trim(),
      mode: Number(byId('stMode').value),
      directory: byId('stDir').value.trim(),
      marginStart: Number(byId('stBefore').value) || 2,
      marginStop: Number(byId('stAfter').value) || 10,
      useTitle: true,
      useSubtitle: true,
      useDescription: false,
      active: true,
    };
  }
  byId('createSearchTimerBtn').addEventListener('click', async () => {
    try {
      await api('/api/searchtimers', 'POST', currentSTForm());
      byId('stQuery').value = '';
      showBanner('Suchtimer in epgsearch gespeichert.', 'ok');
      loadSearchTimers();
    } catch (e) { showBanner(e.message, 'error'); }
  });
  byId('previewSearchTimerBtn').addEventListener('click', async () => {
    try {
      const p = await api('/api/searchtimers/preview', 'POST', currentSTForm());
      renderSTPreview(p.matches || []);
    } catch (e) { showBanner(e.message, 'error'); }
  });

  // --- Recordings (Play, Seek, Rename, Delete, Marks, Cut, Shared Resume) ---
  async function loadRecordings() {
    try {
      const data = await api('/api/recordings');
      state.recordings = data.recordings || [];
      if (data.seq) state.lastRecSeq = data.seq;
      renderRecordings();
    } catch (e) { showBanner(e.message, 'error'); }
  }

  function renderRecordings() {
    const filter = byId('recFilter').value.trim().toLowerCase();
    const list = byId('recordingsList');
    list.innerHTML = '';
    const items = state.recordings.filter(r => !filter || r.rawTitle.toLowerCase().includes(filter));
    if (items.length === 0) {
      list.innerHTML = '<div class="card">Keine Aufnahmen vorhanden.</div>';
      return;
    }
    items.forEach(rec => {
      const div = document.createElement('div');
      div.className = 'row-item';
      const resumeText = rec.resumeSeconds > 0 ? `Fortsetzen ab ${fmtDurSec(rec.resumeSeconds)}` : '';
      const sizeText = rec.sizeMB > 0 ? `${rec.sizeMB} MiB` : '';
      const metaHint = rec.metaTimeout ? 'NAS antwortet gerade nicht' : '';
      div.innerHTML = `
        <div class="row-info">
          <div class="row-title">${rec.folder ? '<span class="badge">' + esc(rec.folder) + '</span> ' : ''}${esc(rec.title)} ${rec.isNew ? '<span class="badge lime">Neu</span>' : ''} ${rec.inUse ? '<span class="badge rec">' + esc(rec.inUseReason || 'In Benutzung') + '</span>' : ''}</div>
          <div class="row-sub">${esc(rec.date)} ${esc(rec.time)} ${rec.duration ? '· ' + esc(rec.duration) : ''} ${sizeText ? '· ' + esc(sizeText) : ''} ${rec.channelName ? '· ' + esc(rec.channelName) : ''} ${resumeText ? '· ' + resumeText : ''} ${metaHint ? '· ' + esc(metaHint) : '· ' + (rec.marks || []).length + ' Marken'}</div>
        </div>
        <div class="row-actions">
          ${rec.resumeSeconds > 0 ? `<button type="button" class="primary act-resume">▶ ${esc(resumeText)}</button>` : ''}
          <button type="button" class="${rec.resumeSeconds > 0 ? '' : 'primary '}act-play">▶ Ab Anfang</button>
          <button type="button" class="act-tv">TV</button>
          <button type="button" class="act-marks">Marken &amp; Schnitt</button>
          <button type="button" class="act-rename">Umbenennen</button>
          <button type="button" class="danger act-del">Löschen</button>
        </div>`;
      div.querySelector('.act-play').addEventListener('click', () =>
        startPlayback({ kind: 'recording', fileName: rec.fileName, startSec: 0, radio: !rec.hasVideo }, rec.title, rec));
      div.querySelector('.act-resume')?.addEventListener('click', () =>
        startPlayback({ kind: 'recording', fileName: rec.fileName, startSec: Math.floor(rec.resumeSeconds), radio: !rec.hasVideo }, rec.title, rec));
      const tvBtn = div.querySelector('.act-tv');
      tvBtn.addEventListener('click', () => runGuardedAction({
        btn: tvBtn,
        execute: async () => {
          await api('/api/recordings/play', 'POST', { fileName: rec.fileName });
          showBanner(`Wiedergabe „${rec.title}“ am Fernseher gestartet.`, 'ok');
        },
        refresh: () => loadRecordings(),
      }));
      div.querySelector('.act-rename').addEventListener('click', () => openRenameDialog(rec));
      div.querySelector('.act-marks').addEventListener('click', () => openMarksDialog(rec));
      const recDelBtn = div.querySelector('.act-del');
      recDelBtn.addEventListener('click', () => runGuardedAction({
        btn: recDelBtn,
        execute: async () => {
          await api('/api/recordings', 'DELETE', { fileName: rec.fileName });
          showBanner('Aufnahme gelöscht.', 'ok');
          await loadRecordings();
        },
        refresh: () => loadRecordings(),
      }));
      list.appendChild(div);
    });
  }
  byId('recFilter').addEventListener('input', renderRecordings);
  byId('recRefreshBtn').addEventListener('click', loadRecordings);
  byId('recDlgClose').addEventListener('click', () => recDialog.close());

  function openRenameDialog(rec) {
    byId('recDlgTitle').textContent = 'Aufnahme umbenennen';
    const body = byId('recDlgBody');
    body.innerHTML = `
      <div class="field mb-10">
        <label for="renInput">Neuer Name (Ordner mit ~ trennen)</label>
        <input id="renInput" type="text" value="${esc(rec.rawTitle)}">
      </div>
      <button id="renSave" type="button" class="primary">Speichern</button>`;
    const renSaveBtn = body.querySelector('#renSave');
    renSaveBtn.addEventListener('click', () => runGuardedAction({
      btn: renSaveBtn,
      execute: async () => {
        await api('/api/recordings/rename', 'POST', {
          fileName: rec.fileName,
          name: body.querySelector('#renInput').value.trim(),
        });
        recDialog.close();
        showBanner('Aufnahme in VDR umbenannt.', 'ok');
        await loadRecordings();
      },
      refresh: () => loadRecordings(),
    }));
    recDialog.showModal();
  }

  function openMarksDialog(rec) {
    byId('recDlgTitle').textContent = 'Schnittmarken & Schnitt · ' + rec.title;
    const body = byId('recDlgBody');
    const marks = (rec.marks || []).map(m => ({ seconds: m.seconds, comment: m.comment || '' }));
    const draw = () => {
      body.innerHTML = `
        <div class="list mb-10">
          ${marks.length ? marks.map((m, i) => `
            <div class="row-item">
              <span>${fmtDurSec(m.seconds)} ${esc(m.comment)}</span>
              <button type="button" class="danger rm-mark" data-i="${i}">Entfernen</button>
            </div>`).join('') : '<div class="row-sub">Noch keine Schnittmarken gesetzt.</div>'}
        </div>
        <div class="form-grid">
          <div class="field"><label for="mkSec">Position (Sek.)</label><input id="mkSec" type="number" min="0" step="1" value="60"></div>
          <div class="field"><label for="mkCom">Hinweis</label><input id="mkCom" type="text" placeholder="Anfang / Ende"></div>
        </div>
        <div class="row-actions">
          <button id="addMarkBtn" type="button">Marke hinzufügen</button>
          <button id="saveMarksBtn" type="button" class="primary">Marken speichern</button>
          <button id="cutNowBtn" type="button">VDR-Schnitt starten</button>
        </div>`;
      body.querySelectorAll('.rm-mark').forEach(b => b.addEventListener('click', () => {
        marks.splice(Number(b.dataset.i), 1);
        draw();
      }));
      body.querySelector('#addMarkBtn').addEventListener('click', () => {
        marks.push({ seconds: Number(body.querySelector('#mkSec').value) || 0, comment: body.querySelector('#mkCom').value.trim() });
        draw();
      });
      const saveMarksBtn = body.querySelector('#saveMarksBtn');
      saveMarksBtn.addEventListener('click', () => runGuardedAction({
        btn: saveMarksBtn,
        execute: async () => {
          await api('/api/recordings/marks', 'PUT', { fileName: rec.fileName, marks });
          showBanner('Schnittmarken gespeichert.', 'ok');
          await loadRecordings();
        },
        refresh: () => loadRecordings(),
      }));
      const cutNowBtn = body.querySelector('#cutNowBtn');
      cutNowBtn.addEventListener('click', () => runGuardedAction({
        btn: cutNowBtn,
        execute: async () => {
          let payload = { fileName: rec.fileName };
          for (let attempt = 0; attempt < 3; attempt++) {
            try {
              await api('/api/recordings/cut', 'POST', payload);
              recDialog.close();
              showBanner(payload.confirmOverwrite
                ? `VDR-Schnitt gestartet (${payload.editedFileName} wird überschrieben).`
                : 'VDR-Schnitt gestartet.', 'ok');
              await loadRecordings();
              return;
            } catch (e) {
              if (e.status === 409 && e.data?.requiresConfirm &&
                  (e.data?.code === 'edited_exists' || e.data?.code === 'edited_target_changed') &&
                  e.data?.editedFileName) {
                const target = e.data.editedFileName;
                if (e.data.code === 'edited_target_changed') {
                  await loadRecordings();
                }
                const title = e.data.code === 'edited_target_changed'
                  ? 'Schnittziel hat sich geändert – neu bestätigen?'
                  : 'Vorhandene Schnittfassung überschreiben?';
                const ok = await askConfirm(
                  title,
                  `${e.message}\n\nVollständiges Schnittziel:\n${target}`,
                  'Dieses Ziel überschreiben',
                );
                if (!ok) return;
                payload = { fileName: rec.fileName, confirmOverwrite: true, editedFileName: target };
                continue;
              }
              throw e;
            }
          }
          await loadRecordings();
          showBanner('Schnittziel hat sich mehrfach geändert – Vorgang abgebrochen, Anzeige aktualisiert.', 'warn');
        },
        refresh: () => loadRecordings(),
      }));
    };
    draw();
    recDialog.showModal();
  }

  // --- NAS (SMB 3.1.1 & NFS 4.1) ---
  function syncNASProto() {
    const isSMB = byId('nasProto').value === 'smb';
    byId('nasUserField').hidden = !isSMB;
    byId('nasPassField').hidden = !isSMB;
  }
  byId('nasProto').addEventListener('change', syncNASProto);
  syncNASProto();

  async function loadNAS() {
    try {
      const st = await api('/api/nas');
      state.nasStatus = st;
      const freeGB = st.freeBytes ? ` · ${(st.freeBytes / (1024 ** 3)).toFixed(1)} GiB frei` : '';
      const fb = st.localSwitchPending || st.phase === 'local_pending'
        ? ' · Aufnahme auf dem NAS läuft noch, Umschaltung auf lokales Archiv nach Aufnahmeende'
        : (st.remountPending || st.phase === 'remount_pending'
          ? ' · NAS wieder erreichbar, Umschaltung nach Aufnahmeende'
          : (st.fallbackActive
            ? ' · RÜCKFALL AUF INTERNE PLATTE AKTIV'
            : (st.detachPending ? ` · ABLÖSEN AUSSTEHEND (Versuch ${st.detachAttempts || 1}, wird weiter versucht)` : '')));
      byId('nasStatusLine').textContent = `Modus: ${st.mode} · Phase: ${st.phase}${freeGB}${fb}${st.message ? ' · ' + st.message : ''}`;
      if (st.detachPending || st.phase === 'detach_pending' || st.phase === 'unmount_failed') {
        showBanner(st.message || 'NAS-Ablösen fehlgeschlagen – wird weiter versucht.', 'error');
      } else if (st.localSwitchPending || st.phase === 'local_pending') {
        showBanner(st.message || 'Aufnahme auf dem NAS läuft noch, Umschaltung auf lokales Archiv nach Aufnahmeende', 'warn');
      } else if (st.remountPending || st.phase === 'remount_pending') {
        showBanner(st.message || 'NAS wieder erreichbar, Umschaltung nach Aufnahmeende', 'warn');
      } else if (st.fallbackActive || st.phase === 'fallback' || st.phase === 'degraded') {
        showBanner(st.message || 'NAS abgelöst – Aufnahmen laufen auf der internen Platte.', 'warn');
      }
      if (st.target) {
        byId('nasProto').value = st.target.protocol || 'smb';
        byId('nasAddr').value = st.target.address || '';
        byId('nasShare').value = st.target.share || '';
        byId('nasUser').value = st.target.user || '';
        syncNASProto();
      }
      byId('nasActivateBtn').disabled = !st.hasChecked;
    } catch (e) { showBanner(e.message, 'error'); }
  }

  function nasPayload(action) {
    const proto = byId('nasProto').value;
    const p = {
      action,
      protocol: proto,
      address: byId('nasAddr').value.trim(),
      share: byId('nasShare').value.trim(),
    };
    if (proto === 'smb') {
      p.user = byId('nasUser').value.trim();
      const pw = byId('nasPass').value;
      if (pw) p.password = pw;
    }
    return p;
  }
  byId('nasCheckBtn').addEventListener('click', async () => {
    try {
      const st = await api('/api/nas', 'POST', nasPayload('check'));
      byId('nasPass').value = '';
      showBanner(st.message || 'Freigabe geprüft.', 'ok');
      loadNAS();
    } catch (e) { showBanner(e.message, 'error'); }
  });
  byId('nasActivateBtn').addEventListener('click', () => runGuardedAction({
    btn: byId('nasActivateBtn'),
    preCheck: async () => {
      const live = await api('/api/nas');
      if (!live.hasChecked) {
        return { ok: false, reason: 'NAS-Prüfung ist nicht mehr gültig – Anzeige aktualisiert, bitte Freigabe zuerst erneut prüfen.' };
      }
      return { ok: true };
    },
    execute: async () => {
      const st = await api('/api/nas', 'POST', nasPayload('activate'));
      byId('nasPass').value = '';
      const kind = (st.remountPending || st.phase === 'remount_pending') ? 'warn' : 'ok';
      showBanner(st.message || 'Netzarchiv aktiviert.', kind);
      await loadNAS();
    },
    refresh: () => loadNAS(),
  }));
  byId('nasLocalBtn').addEventListener('click', () => runGuardedAction({
    btn: byId('nasLocalBtn'),
    preCheck: async () => {
      const live = await api('/api/nas');
      if (live.mode === 'local' && live.phase === 'idle' && !live.remountPending) {
        return { ok: false, reason: 'Lokales Archiv ist bereits aktiv – Anzeige aktualisiert, keine Aktion ausgeführt.' };
      }
      if (live.localSwitchPending || live.phase === 'local_pending') {
        return { ok: false, reason: 'Wechsel zum lokalen Archiv ist nach Aufnahmeende bereits vorgemerkt.' };
      }
      return { ok: true };
    },
    execute: async () => {
      const st = await api('/api/nas', 'POST', { action: 'local' });
      byId('nasPass').value = '';
      const kind = (st.localSwitchPending || st.phase === 'local_pending') ? 'warn' : 'ok';
      showBanner(st.message || 'Lokales Archiv aktiv.', kind);
      await loadNAS();
    },
    refresh: () => loadNAS(),
  }));

  // --- Status / Fehlersuche ---
  async function loadStatus() {
    try {
      const st = await api('/api/status');
      state.paired = !!st.paired;
      state.vdrOnline = !!st.vdrOnline;
      syncPairUI();
      vdrStatePill.textContent = st.vdrOnline ? `VDR ${st.vdrVersion || '2.8.4'}` : 'VDR offline';
      vdrStatePill.className = 'pill' + (st.vdrOnline ? ' paired' : ' offline');
      if (st.nas?.detachPending) {
        showBanner(st.nas.message || 'NAS-Ablösen fehlgeschlagen – wird weiter versucht.', 'error');
      } else if (st.nas?.localSwitchPending || st.nas?.phase === 'local_pending') {
        showBanner(st.nas.message || 'Aufnahme auf dem NAS läuft noch, Umschaltung auf lokales Archiv nach Aufnahmeende', 'warn');
      } else if (st.nas?.remountPending || st.nas?.phase === 'remount_pending') {
        showBanner(st.nas.message || 'NAS wieder erreichbar, Umschaltung nach Aufnahmeende', 'warn');
      } else if (st.nas?.fallbackActive) {
        showBanner(st.nas.message || 'NAS abgelöst – Rückfall auf interne Platte aktiv.', 'warn');
      }

      const grid = byId('statusGrid');
      const disk = st.disk;
      const diskHTML = disk
        ? `<div class="row-title">${Math.round(disk.freeMB / 1024)} GiB frei von ${Math.round(disk.totalMB / 1024)} GiB (${disk.usedPercent}% belegt)</div>
           <div class="progress"><span class="disk-bar"></span></div>`
        : '<div class="row-sub">Keine Speicherdaten</div>';
      const tuners = st.tuners || [];
      const tunerHTML = tuners.length
        ? tuners.map(t => `<div class="row-sub">#${t.device} ${esc(t.name || (t.primary ? 'Primärgerät' : 'Tuner'))} ${t.status ? '· ' + esc(t.status) : ''} ${t.strength ? '· Strg ' + esc(t.strength) : ''} ${t.quality ? '· Qual ' + esc(t.quality) : ''}</div>`).join('')
        : '<div class="row-sub">Keine Tuner gemeldet</div>';
      const mcliSummary = (() => {
        if (!st.mcli) return '';
        let total = 0;
        const parts = [];
        for (const ln of String(st.mcli).split(/\r?\n/)) {
          const m = ln.trim().match(/^DVB_([A-Z0-9]+)_DEVICES=(\d+)$/);
          if (m) {
            const n = Number(m[2]);
            total += n;
            if (n > 0) parts.push(`DVB-${m[1]}: ${n}`);
          }
        }
        return parts.length ? `${total} Tuner (${parts.join(', ')})` : String(st.mcli).replace(/\s+/g, ' ');
      })();
      const cams = st.cams || [];
      const camHTML = cams.length
        ? cams.map(c => {
            const detail = c.status === 'ready'
              ? (c.module ? `${c.module} (${c.statusText || 'bereit'})` : (c.statusText || 'bereit'))
              : (c.statusText || c.status || 'unbekannt');
            return `<div class="row-sub">${esc(c.label || ('Schacht ' + (c.slot + 1)))}: ${esc(detail)}</div>`;
          }).join('')
        : '<div class="row-sub">Keine CI-Schächte gemeldet</div>';
      const card = st.card || {};
      const cardPairs = Object.entries(card).map(([k, v]) => `${esc(k)}=${esc(v)}`).join(' · ');

      const prod = st.product || {};
      const hw = st.hardware || {};
      grid.innerHTML = `
        <article class="card">
          <h3>System &amp; Version</h3>
          <div class="row-title">${esc(prod.nameVersion || st.appVersion)}</div>
          ${prod.subtitle ? `<div class="row-sub">${esc(prod.subtitle)}</div>` : ''}
          <div class="row-sub">VDR: ${st.vdrOnline ? 'Online (' + esc(st.vdrVersion) + ')' : 'Nicht erreichbar'} · Laufzeit: ${fmtDurSec(st.uptimeSeconds)}</div>
          <div class="row-sub">Aktiver Sender: ${esc(st.currentChannel || '–')}</div>
          <div class="row-sub">Zuschauer: ${st.viewers?.active ?? 0} / ${st.viewers?.max ?? 6} · Gekoppelte Geräte: ${st.pairedSessions ?? 0}</div>
        </article>
        <article class="card">
          <h3>Hardware &amp; Diagnose</h3>
          <div class="row-sub">${esc(hw.mainboard || 'unbekannt')}${hw.ramMiB ? ' · ' + esc(String(hw.ramMiB)) + ' MiB RAM' : ''}</div>
          ${hw.notice ? `<div class="row-sub mt-6">${esc(hw.notice)}</div>` : ''}
          <div class="mt-6"><a class="btn" href="/api/diagnose" download>Diagnosebericht laden (ohne persönliche Daten)</a></div>
        </article>
        <article class="card">
          <h3>eHD-Ausgabekarte</h3>
          <div class="row-title">${esc(card.state || 'unbekannt')}</div>
          <div class="row-sub">${cardPairs || 'Keine Rückmeldung vom reelbox-Plugin'}</div>
        </article>
        <article class="card">
          <h3>Empfang je Tuner</h3>
          ${tunerHTML}
          ${mcliSummary ? `<div class="row-sub mt-6">NetCeiver (mcli): ${esc(mcliSummary)}</div>` : ''}
        </article>
        <article class="card">
          <h3>CI-Module (CAM)</h3>
          ${camHTML}
        </article>
        <article class="card">
          <h3>Aufnahmen &amp; Timer</h3>
          <div class="row-title">${st.recordings?.count ?? 0} Aufnahmen im Archiv</div>
          <div class="row-sub">Laufende Aufnahmen: ${(st.recordings?.activeTimers || []).length} · Geplante Timer: ${st.recordings?.scheduledCount ?? 0}</div>
        </article>
        <article class="card">
          <h3>Speicher &amp; NAS</h3>
          ${diskHTML}
          <div class="row-sub mt-6">Archiv: ${esc(st.nas?.mode || 'local')} (${esc(st.nas?.phase || 'idle')})${st.nas?.localSwitchPending ? ' · Wechsel zu lokalem Archiv nach Aufnahmeende' : (st.nas?.remountPending ? ' · NAS wieder erreichbar, Umschaltung nach Aufnahmeende' : (st.nas?.fallbackActive ? ' · Rückfall auf interne Platte' : (st.nas?.detachPending ? ' · Ablösen wird weiter versucht' : '')))}</div>
          ${st.nas?.message ? `<div class="row-sub">${esc(st.nas.message)}</div>` : ''}
        </article>
        <article class="card">
          <h3>Geladene VDR-Plugins</h3>
          <div class="row-sub">${(st.plugins || []).map(p => esc(p.name) + ' ' + esc(p.version)).join(', ') || '–'}</div>
        </article>
        <article class="card" id="datenCard">
          <h3>Anbieterdaten &amp; Aktualisierung</h3>
          <div class="row-sub" id="datenInfo">Wird geladen...</div>
          <div class="row-sub mt-6" id="updateInfo"></div>
          <div class="mt-6"><button type="button" id="btnDatenSync" class="btn">Erneut prüfen</button></div>
        </article>
        <article class="card" id="modeCard">
          <h3>Betriebsart &amp; VLC / Kodi (M3U + XMLTV)</h3>
          <div class="row-sub" id="modeInfo">Wird geladen...</div>
          <div class="row-sub mt-6">M3U: <code>${esc(location.origin)}/tv.m3u</code> · XMLTV: <code>${esc(location.origin)}/epg.xml</code></div>
          <div class="mt-6"><button type="button" id="btnModeToggle" class="btn">Modus wechseln</button></div>
        </article>`;
      const db = grid.querySelector('.disk-bar');
      if (db && disk) db.style.width = disk.usedPercent + '%';
      api('/api/mode').then(m => {
        const el = byId('modeInfo');
        const btn = byId('btnModeToggle');
        if (el) {
          el.textContent = (m.networkOnly
            ? 'Nur Netzwerk (HD-Karte aus, alle Tuner für Netzwerk & Aufnahmen frei)'
            : 'Fernseher + Netzwerk')
            + (m.tunerCount ? ` · ${m.tunerCount} Tuner` : '')
            + (m.switchHint ? ' · ' + m.switchHint : '');
        }
        if (btn) {
          if (m.switching) {
            btn.disabled = true;
            btn.textContent = 'Umschaltung läuft …';
            setTimeout(loadStatus, 2500);
          } else {
            btn.disabled = false;
            btn.textContent = m.networkOnly ? 'Fernseher-Ausgabe aktivieren' : 'Auf „Nur Netzwerk“ umschalten';
            btn.onclick = async () => {
              btn.disabled = true;
              btn.textContent = 'Umschaltung läuft …';
              try {
                const target = m.networkOnly ? 'tv' : 'network-only';
                const res = await api('/api/mode', 'POST', { mode: target });
                showBanner(res.message || 'Betriebsart umgestellt.', 'ok');
                setTimeout(loadStatus, 2500);
              } catch (e) {
                showBanner(e.message, 'error');
                btn.disabled = false;
                btn.textContent = m.networkOnly ? 'Fernseher-Ausgabe aktivieren' : 'Auf „Nur Netzwerk“ umschalten';
              }
            };
          }
        }
      }).catch(() => {});
      const fmtIso = (iso) => {
        if (!iso) return '';
        const d = new Date(iso);
        if (isNaN(d.getTime())) return iso;
        return d.toLocaleString('de-DE', { day: '2-digit', month: '2-digit', year: 'numeric', hour: '2-digit', minute: '2-digit' });
      };
      api('/api/daten').then(d => {
        const el = byId('datenInfo');
        if (el) {
          const labels = {
            lokal: 'nicht online geprüft',
            aktualisiert: 'signiert geprüft',
            keine_neuigkeiten: 'nicht signiert bestätigt (404)',
            uebersprungen_tageslimit: 'signiert geprüft (heute)',
            wird_wiederholt: 'wird in Kürze wiederholt',
            nicht_eingerichtet: 'nicht eingerichtet',
            fehler: 'Prüfung fehlgeschlagen',
          };
          const stLabel = labels[d.lastResult] || d.lastResult || 'lokal';
          const ts = d.lastSuccess ? ` · Zuletzt erfolgreich: ${fmtIso(d.lastSuccess)}` : (d.lastCheck ? ` · Letzter Versuch: ${fmtIso(d.lastCheck)}` : '');
          el.textContent = `Stand: ${d.stand || '–'} (Gen. ${d.generation || 0}) · ${d.providerCount || 0} Anbieter · Status: ${stLabel}${ts}${d.lastError ? ' (' + d.lastError + ')' : ''}`;
        }
      }).catch(() => {});
      api('/api/update').then(u => {
        const el = byId('updateInfo');
        if (!el) return;
        if (u.available) {
          const warn = u.checkState === 'error' ? ` (Letzte Online-Prüfung fehlgeschlagen seit ${fmtIso(u.failedSince || u.lastCheck)})` : '';
          el.textContent = `Neue Software ${u.latestVersion} (installiert: ${u.currentVersion}, freier Platz: ${u.freeSlot || '–'}) – Installation nur nach Bestätigung am Fernseher.${warn}`;
          el.style.color = '';
        } else if (u.checkState === 'pending') {
          const hint = u.checkHint || 'Neue Daten werden gerade verteilt – Prüfung wird automatisch wiederholt.';
          el.textContent = `Software ${u.currentVersion || '–'} (Slot: ${u.activeSlot || 'ram'}): ${hint}`;
          el.style.color = '';
        } else if (u.checkState === 'ok') {
          el.textContent = `Software ${u.currentVersion || '–'} ist auf dem aktuellen Stand (signiert geprüft${u.lastSuccess ? ' am ' + fmtIso(u.lastSuccess) : ''}, Slot: ${u.activeSlot || 'ram'}).`;
          el.style.color = 'var(--ok, #4ade80)';
        } else if (u.checkState === 'error') {
          const since = u.failedSince ? `seit ${fmtIso(u.failedSince)}` : (u.lastCheck ? `seit ${fmtIso(u.lastCheck)}` : 'Zeitpunkt unbekannt');
          const lastOk = u.lastSuccess ? ` · Letzte erfolgreiche Prüfung: ${fmtIso(u.lastSuccess)}` : ' · Bisher keine erfolgreiche Prüfung';
          const errTxt = u.checkError ? ` · Ursache: ${u.checkError}` : '';
          const hint = u.checkHint ? ` · ${u.checkHint}` : ' · Netzwerk/DNS prüfen und „Erneut prüfen“ klicken.';
          el.textContent = `Prüfung auf Aktualisierungen nicht möglich (${since}${lastOk})${errTxt}${hint}`;
          el.style.color = 'var(--err, #f87171)';
        } else {
          const hint = u.checkHint || 'Noch kein signierter Online-Abruf – „Erneut prüfen“ klicken.';
          el.textContent = `Software ${u.currentVersion || '–'} (Slot: ${u.activeSlot || 'ram'}): aktueller Stand nicht online bestätigt. ${hint}`;
          el.style.color = 'var(--warn, #facc15)';
        }
      }).catch(() => {});
      const syncBtn = byId('btnDatenSync');
      if (syncBtn) {
        syncBtn.onclick = async () => {
          syncBtn.disabled = true;
          try {
            const r = await api('/api/daten/sync', 'POST', {});
            if (r.ok && r.status?.lastResult === 'wird_wiederholt') {
              showBanner('Online-Daten werden gerade verteilt – Prüfung wird automatisch wiederholt.', 'ok');
            } else if (r.ok && r.status?.verified) {
              showBanner('Online-Prüfung erfolgreich (signiert bestätigt).', 'ok');
            } else if (r.ok && r.status?.lastResult === 'keine_neuigkeiten') {
              showBanner('Keine signierte Datenquelle erreichbar (404) – Stand nicht online bestätigt.', 'warn');
            } else {
              showBanner('Prüfung nicht möglich: ' + (r.error || 'Fehler'), 'error');
            }
            loadStatus();
          } catch (e) {
            showBanner(e.message, 'error');
          } finally {
            syncBtn.disabled = false;
          }
        };
      }
    } catch (e) {
      vdrStatePill.textContent = 'Offline';
      vdrStatePill.className = 'pill offline';
      showBanner(e.message, 'error');
    }
  }

  // Initial boot
  loadStatus();
  switchTab(state.tab);
  setInterval(() => {
    api('/api/status').then(st => {
      state.paired = !!st.paired;
      state.vdrOnline = !!st.vdrOnline;
      syncPairUI();
      vdrStatePill.textContent = st.vdrOnline ? `VDR ${st.vdrVersion || '2.8.4'}` : 'VDR offline';
      vdrStatePill.className = 'pill' + (st.vdrOnline ? ' paired' : ' offline');
      if (st.nas?.detachPending) {
        showBanner(st.nas.message || 'NAS-Ablösen fehlgeschlagen – wird weiter versucht.', 'error');
      } else if (st.nas?.localSwitchPending || st.nas?.phase === 'local_pending') {
        showBanner(st.nas.message || 'Aufnahme auf dem NAS läuft noch, Umschaltung auf lokales Archiv nach Aufnahmeende', 'warn');
      } else if (st.nas?.remountPending || st.nas?.phase === 'remount_pending') {
        showBanner(st.nas.message || 'NAS wieder erreichbar, Umschaltung nach Aufnahmeende', 'warn');
      } else if (st.nas?.fallbackActive) {
        showBanner(st.nas.message || 'NAS abgelöst – Rückfall auf interne Platte aktiv.', 'warn');
      }
      if (state.tab === 'recordings' && st.recordings?.seq && state.lastRecSeq && st.recordings.seq !== state.lastRecSeq) {
        loadRecordings();
      }
    }).catch(() => {});
  }, 10000);
})();
