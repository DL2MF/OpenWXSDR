/*
 * OpenWXSDR2 - operator events panel (top right)
 * Bell button with unread count; the panel lists service starts, sonde start/end,
 * manual frequencies and saved waterfalls from /api/events. New events pop up as
 * short notes. Save = CSV download, Clear = delete all (kept on the server).
 * Copyright (C) 2026 by Meinhard F. Guenther, DL2MF - OpenWX.de
 */
(function () {
    'use strict';

    const POLL_MS = 10000;
    const ICONS = { service: 'bi-power', sonde: 'bi-broadcast-pin', manual: 'bi-keyboard',
                    waterfall: 'bi-image', candidate: 'bi-binoculars', signal: 'bi-question-diamond',
                    iq: 'bi-record-circle', report: 'bi-journal-text' };
    const COLORS = { success: '#34d399', info: '#60a5fa', warning: '#fbbf24', error: '#f87171' };

    const st = { events: [], lastId: 0, seenId: 0, open: false, first: true };

    const CSS = `
    .owx-ev-btn{position:relative;background:transparent;border:1px solid rgba(255,255,255,.35);color:#e2e8f0;
      border-radius:6px;padding:2px 9px;font-size:.95rem;line-height:1.6;cursor:pointer}
    .owx-ev-btn:hover{background:rgba(255,255,255,.1)}
    .owx-ev-btn.owx-ev-float{position:fixed;top:12px;right:14px;z-index:2001;background:#1e293b;
      border-color:#475569;box-shadow:0 4px 14px rgba(0,0,0,.25)}
    .owx-ev-badge{position:absolute;top:-6px;right:-7px;background:#ef4444;color:#fff;border-radius:9px;
      font-size:.68rem;padding:0 5px;min-width:17px;text-align:center;line-height:17px;display:none}
    .owx-ev-panel{position:fixed;top:54px;right:12px;width:min(460px,calc(100vw - 24px));max-height:75vh;
      z-index:2000;background:#0f172a;color:#e2e8f0;border:1px solid #334155;border-radius:10px;
      box-shadow:0 16px 40px rgba(0,0,0,.45);display:flex;flex-direction:column;
      transform:translateY(-12px);opacity:0;pointer-events:none;transition:all .18s ease;
      font-family:system-ui,-apple-system,'Segoe UI',sans-serif}
    .owx-ev-panel.open{transform:none;opacity:1;pointer-events:auto}
    .owx-ev-head{display:flex;align-items:center;gap:8px;padding:10px 12px;border-bottom:1px solid #1e293b}
    .owx-ev-head h6{margin:0;font-size:.95rem;font-weight:600;flex:1}
    .owx-ev-head button{background:#1e293b;border:1px solid #334155;color:#cbd5e1;border-radius:6px;
      font-size:.78rem;padding:2px 8px;cursor:pointer}
    .owx-ev-head button:hover{background:#334155}
    .owx-ev-sum{padding:6px 12px;font-size:.75rem;color:#94a3b8;border-bottom:1px solid #1e293b}
    .owx-ev-list{overflow-y:auto;padding:4px 0}
    .owx-ev-item{display:grid;grid-template-columns:18px 1fr;gap:2px 8px;padding:6px 12px;
      border-bottom:1px solid rgba(51,65,85,.45);font-size:.8rem}
    .owx-ev-item i{grid-row:span 2;font-size:.95rem;margin-top:1px}
    .owx-ev-title{font-weight:600;display:flex;justify-content:space-between;gap:8px}
    .owx-ev-time{font-weight:400;color:#94a3b8;white-space:nowrap;font-variant-numeric:tabular-nums}
    .owx-ev-text{color:#cbd5e1}
    .owx-ev-empty{padding:18px;text-align:center;color:#64748b;font-size:.85rem}
    .owx-ev-toasts{position:fixed;top:54px;right:12px;z-index:1999;display:flex;flex-direction:column;
      gap:6px;width:min(340px,calc(100vw - 24px));pointer-events:none}
    .owx-ev-toast{background:#0f172a;color:#e2e8f0;border-left:4px solid #60a5fa;border-radius:6px;
      padding:7px 10px;font-size:.8rem;box-shadow:0 8px 20px rgba(0,0,0,.35);
      font-family:system-ui,-apple-system,'Segoe UI',sans-serif;transition:opacity .4s}
    `;

    function el(tag, cls, text) {
        const e = document.createElement(tag);
        if (cls) e.className = cls;
        if (text !== undefined) e.textContent = text;
        return e;
    }

    function fmtTime(ts) {
        const d = new Date(ts * 1000);
        const p = n => String(n).padStart(2, '0');
        return `${d.getUTCFullYear()}-${p(d.getUTCMonth() + 1)}-${p(d.getUTCDate())} ` +
               `${p(d.getUTCHours())}:${p(d.getUTCMinutes())}:${p(d.getUTCSeconds())}Z`;
    }

    function itemNode(e) {
        const row = el('div', 'owx-ev-item');
        const icon = el('i', `bi ${/ landed$/.test(e.title) ? 'bi-geo-alt-fill' : (ICONS[e.kind] || 'bi-info-circle')}`);
        icon.style.color = COLORS[e.level] || COLORS.info;
        const title = el('div', 'owx-ev-title');
        title.append(el('span', '', e.title), el('span', 'owx-ev-time', fmtTime(e.ts)));
        row.append(icon, title, el('div', 'owx-ev-text', e.text || ''));
        return row;
    }

    function renderList() {
        const list = document.getElementById('owxEvList');
        list.innerHTML = '';
        if (!st.events.length) {
            list.append(el('div', 'owx-ev-empty', 'No events yet'));
        } else {
            for (let i = st.events.length - 1; i >= 0; i--) list.append(itemNode(st.events[i]));
        }
        const starts = st.events.filter(e => e.kind === 'service' && e.title === 'Service started');
        const last = starts.length ? fmtTime(starts[starts.length - 1].ts) : '-';
        const today = new Date().toISOString().slice(0, 10);
        const sondesToday = st.events.filter(e => e.kind === 'sonde' && e.title.endsWith('decoding') &&
            new Date(e.ts * 1000).toISOString().slice(0, 10) === today).length;
        document.getElementById('owxEvSum').textContent =
            `${st.events.length} events · last start ${last} · ${sondesToday} sondes today (UTC) · ` +
            `${st.active || 0} decoding now`;
    }

    function updateBadge() {
        const n = st.events.filter(e => e.id > st.seenId).length;
        const b = document.getElementById('owxEvBadge');
        b.textContent = n > 99 ? '99+' : String(n);
        b.style.display = n ? 'block' : 'none';
    }

    function toast(e) {
        if (st.open) return;
        const box = document.getElementById('owxEvToasts');
        const t = el('div', 'owx-ev-toast');
        t.style.borderLeftColor = COLORS[e.level] || COLORS.info;
        t.append(el('strong', '', e.title), document.createElement('br'), el('span', '', e.text || ''));
        box.append(t);
        while (box.children.length > 4) box.firstChild.remove();
        setTimeout(() => { t.style.opacity = '0'; setTimeout(() => t.remove(), 450); }, 7000);
    }

    async function poll() {
        try {
            const r = await (await fetch('/api/events?since_id=' + st.lastId)).json();
            st.active = r.active_sondes;
            if (r.last_id < st.lastId) {          // cleared elsewhere
                st.events = []; st.lastId = 0; return poll();
            }
            const fresh = r.events || [];
            if (fresh.length) {
                st.events = st.events.concat(fresh).slice(-2000);
                st.lastId = r.last_id;
                if (!st.first) fresh.slice(-4).forEach(toast);
            }
            if (st.first) {
                st.first = false;
                try { st.seenId = parseInt(localStorage.getItem('owxEventsSeen') || '0', 10) || 0; }
                catch (e) { st.seenId = 0; }
                if (st.seenId > st.lastId) st.seenId = 0;   // log cleared and restarted: ids start again
            }
            if (st.open) markSeen();
            renderList();
            updateBadge();
        } catch (e) {
            console.error('Events:', e);
        }
    }

    function markSeen() {
        st.seenId = st.lastId;
        try { localStorage.setItem('owxEventsSeen', String(st.seenId)); } catch (e) { /* no storage */ }
        updateBadge();
    }

    function toggle(open) {
        st.open = open === undefined ? !st.open : open;
        document.getElementById('owxEvPanel').classList.toggle('open', st.open);
        if (st.open) { markSeen(); document.getElementById('owxEvToasts').innerHTML = ''; }
    }

    function init() {
        const style = document.createElement('style');
        style.textContent = CSS;
        document.head.append(style);

        const btn = el('button', 'owx-ev-btn');
        btn.type = 'button';
        btn.title = 'Events';
        btn.innerHTML = '<i class="bi bi-bell"></i>';
        const badge = el('span', 'owx-ev-badge');
        badge.id = 'owxEvBadge';
        btn.append(badge);
        const anchor = document.getElementById('owxEventsAnchor');
        if (anchor) anchor.append(btn); else { btn.classList.add('owx-ev-float'); document.body.append(btn); }

        const panel = el('div', 'owx-ev-panel');
        panel.id = 'owxEvPanel';
        panel.innerHTML = `
          <div class="owx-ev-head"><h6><i class="bi bi-bell"></i> Events</h6>
            <button type="button" id="owxEvClear" title="Delete all events"><i class="bi bi-trash"></i> Clear</button>
            <button type="button" id="owxEvSave" title="Download as CSV"><i class="bi bi-download"></i> Save</button>
            <button type="button" id="owxEvClose" title="Close"><i class="bi bi-x-lg"></i></button></div>
          <div class="owx-ev-sum" id="owxEvSum"></div>
          <div class="owx-ev-list" id="owxEvList"></div>`;
        document.body.append(panel);
        const toasts = el('div', 'owx-ev-toasts');
        toasts.id = 'owxEvToasts';
        document.body.append(toasts);

        btn.addEventListener('click', ev => { ev.stopPropagation(); toggle(); });
        panel.addEventListener('click', ev => ev.stopPropagation());
        document.addEventListener('click', () => { if (st.open) toggle(false); });
        document.addEventListener('keydown', ev => { if (ev.key === 'Escape' && st.open) toggle(false); });
        document.getElementById('owxEvClose').addEventListener('click', () => toggle(false));
        document.getElementById('owxEvSave').addEventListener('click', () => { window.location = '/api/events/export'; });
        document.getElementById('owxEvClear').addEventListener('click', async () => {
            if (!confirm('Delete all events?')) return;
            await fetch('/api/events/clear', { method: 'POST' });
            st.events = []; st.lastId = 0; markSeen(); renderList();
        });

        poll();
        setInterval(poll, POLL_MS);
    }

    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init);
    else init();
})();
