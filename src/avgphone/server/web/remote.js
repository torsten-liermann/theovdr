'use strict';

(() => {
  const byId = id => document.getElementById(id);
  const banner = byId('rcBanner');
  const pairCard = byId('pairCard');
  const remotePad = byId('remotePad');
  const pairBadge = byId('pairBadge');
  const pinInput = byId('pinInput');
  const curChannel = byId('curChannel');
  const vdrHint = byId('vdrHint');
  const qrImg = byId('qrImg');

  function showMsg(text, kind) {
    banner.textContent = text;
    banner.className = 'banner' + (kind ? ' ' + kind : '');
    banner.hidden = !text;
  }

  async function api(path, method = 'GET', body = null) {
    const opts = { method, credentials: 'same-origin', headers: { 'X-ReelBox': '1' } };
    if (body !== null) {
      opts.headers['Content-Type'] = 'application/json';
      opts.body = JSON.stringify(body);
    }
    const res = await fetch(path, opts);
    const data = await res.json().catch(() => ({}));
    if (!res.ok) throw new Error(data.error || ('Fehler ' + res.status));
    return data;
  }

  async function refreshStatus() {
    try {
      const st = await api('/api/status');
      const paired = !!st.paired;
      pairCard.hidden = paired;
      remotePad.hidden = !paired;
      pairBadge.textContent = paired ? 'Gekoppelt' : 'Nicht gekoppelt';
      pairBadge.className = 'pill' + (paired ? ' paired' : '');
      if (!st.vdrOnline) {
        vdrHint.textContent = 'VDR nicht erreichbar';
        showMsg('VDR ist derzeit nicht erreichbar. Verbindung wird automatisch wiederhergestellt.', 'error');
      } else {
        vdrHint.textContent = 'VDR ' + (st.vdrVersion || '2.8.4');
        curChannel.textContent = st.currentChannel || 'Kein Sender gewählt';
      }
      if (paired && !qrImg.src) {
        qrImg.src = '/api/pair/qr.svg?t=' + Date.now();
      }
    } catch (e) {
      showMsg(e.message, 'error');
    }
  }

  async function pairWith(secret) {
    try {
      showMsg('Kopplung wird geprüft …', '');
      await api('/api/pair', 'POST', { secret });
      pinInput.value = '';
      if (location.hash.startsWith('#q=')) {
        history.replaceState(null, '', '/');
      }
      showMsg('Gerät gekoppelt.', 'ok');
      await refreshStatus();
    } catch (e) {
      showMsg('Kopplung fehlgeschlagen: ' + e.message, 'error');
    }
  }

  byId('pairSubmit').addEventListener('click', () => {
    const pin = pinInput.value.trim();
    if (pin.length !== 6) {
      showMsg('Bitte den 6-stelligen Code eingeben.', 'warn');
      return;
    }
    pairWith(pin);
  });

  pinInput.addEventListener('keydown', e => {
    if (e.key === 'Enter') byId('pairSubmit').click();
  });

  byId('showOnTvBtn').addEventListener('click', async () => {
    try {
      await api('/api/pair/show-tv', 'POST', {});
      showMsg('Der 6-stellige Code wird jetzt am Fernseher eingeblendet.', 'ok');
    } catch (e) {
      showMsg(e.message, 'error');
    }
  });

  byId('unpairBtn').addEventListener('click', async () => {
    try {
      await api('/api/unpair', 'POST', {});
      qrImg.removeAttribute('src');
      showMsg('Kopplung getrennt.', '');
      await refreshStatus();
    } catch (e) {
      showMsg(e.message, 'error');
    }
  });

  byId('refreshQrBtn').addEventListener('click', () => {
    qrImg.src = '/api/pair/qr.svg?t=' + Date.now();
  });

  document.querySelectorAll('[data-key]').forEach(btn => {
    btn.addEventListener('click', async () => {
      try {
        await api('/api/key', 'POST', { key: btn.dataset.key });
        showMsg('', '');
      } catch (e) {
        showMsg(e.message, 'error');
      }
    });
  });

  document.querySelectorAll('[data-vol]').forEach(btn => {
    btn.addEventListener('click', async () => {
      try {
        const res = await api('/api/volume', 'POST', { value: btn.dataset.vol });
        showMsg(res.volume || '', '');
      } catch (e) {
        showMsg(e.message, 'error');
      }
    });
  });

  // Auto-pair if opened via QR code URL (#q=<ticket>)
  if (location.hash.startsWith('#q=')) {
    const ticket = decodeURIComponent(location.hash.slice(3));
    if (ticket) pairWith('q:' + ticket);
  }

  refreshStatus();
  setInterval(refreshStatus, 8000);
})();
