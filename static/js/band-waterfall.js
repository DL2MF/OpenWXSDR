/*
 * OpenWXSDR2 - 24 h band waterfall (dashboard), 2.0.16.037/.038: colour range, layer select, right-click track on map;
 * .037 sondes layer coloured by signal level
 * One line per minute of 400-406 MHz in 10 kHz columns from /api/spectrum_history,
 * newest line on top. Decoded sondes are marked twice as wide as their bandwidth.
 * Copyright (C) 2026 by Meinhard F. Guenther, DL2MF - OpenWX.de
 */
(function () {
    'use strict';

    const ROLLING_S = 24 * 3600;
    const GAP_HOLD_MIN = 10;          // sweep gaps: hold a column's last value this long
    const MARGIN = { left: 48, right: 16, top: 6, bottom: 26 };
    const MARKER_COLOR = 'rgba(255, 43, 214, 0.55)';
    const SONDE_NO_LEVEL = 'rgba(148, 163, 184, 0.8)';   // sondes layer: no spectrum in that minute
    // Colour scale as the network waterfall (mqtt.openwx.de): dB above the
    // noise floor from -7 dB (black) up to the 'Colour range' (white), the
    // same for every SDR and gain. Absolute (dBFS) lines: noise floor up.
    const REL_LO_DB = -7;
    const RANGE_DEFAULT = 25;

    const state = {
        day: '',                      // '' = rolling last 24 h, else 'YYYY-MM-DD' (UTC)
        rows: new Map(),              // unix minute -> Float32Array (NaN = no data)
        markers: [],                  // {t, freq_hz, type, serial, bw_hz}
        info: null,                   // low_mhz, high_mhz, step_khz, columns, relative
        lastTime: 0,
        timer: null,
        busy: false,
        layer: 'both',                // both | spectrum | sondes
        rangeDb: RANGE_DEFAULT,       // colour range slider
    };

    // Waterfall palette: black, blue, cyan, yellow, red, white.
    const STOPS = [[0, 0, 0, 0], [0.25, 0, 0, 160], [0.5, 0, 200, 220], [0.72, 255, 230, 0],
                   [0.9, 255, 40, 0], [1, 255, 255, 255]];
    const PALETTE = (() => {
        const p = new Uint8Array(256 * 3);
        for (let i = 0; i < 256; i++) {
            const x = i / 255;
            let k = 0;
            while (k < STOPS.length - 2 && x > STOPS[k + 1][0]) k++;
            const a = STOPS[k], b = STOPS[k + 1];
            const f = (x - a[0]) / (b[0] - a[0]);
            for (let c = 0; c < 3; c++) p[i * 3 + c] = Math.round(a[c + 1] + f * (b[c + 1] - a[c + 1]));
        }
        return p;
    })();

    function $(id) { return document.getElementById(id); }

    function decode(resp) {
        const raw = atob(resp.data_b64 || '');
        const cols = resp.columns;
        (resp.times || []).forEach((t, r) => {
            const row = new Float32Array(cols);
            for (let c = 0; c < cols; c++) {
                const v = raw.charCodeAt(r * cols + c);
                row[c] = v ? resp.lo_db[r] + (v - 1) * resp.db_step : NaN;
            }
            state.rows.set(t, row);
            state.lastTime = Math.max(state.lastTime, t);
        });
        state.markers = state.markers.concat(resp.markers || []);
    }

    function range() {
        // [top, bottom] in unix time: rolling = now .. now-24 h, day = 24:00 .. 00:00 UTC.
        if (state.day) {
            const start = Date.parse(state.day + 'T00:00:00Z') / 1000;
            return [start + ROLLING_S, start];
        }
        const now = Math.floor(Date.now() / 60000) * 60;
        return [now + 60, now + 60 - ROLLING_S];
    }

    function prune() {
        if (state.day) return;
        const cutoff = range()[1];
        for (const t of state.rows.keys()) if (t < cutoff) state.rows.delete(t);
        state.markers = state.markers.filter(m => m.t >= cutoff);
    }

    function levels() {
        if (state.info && state.info.relative) return [REL_LO_DB, state.rangeDb];
        const vals = [];
        state.rows.forEach(row => { for (let c = 0; c < row.length; c += 3) if (!isNaN(row[c])) vals.push(row[c]); });
        if (!vals.length) return [0, 1];
        vals.sort((a, b) => a - b);
        // From the noise floor up (as waterfall_png.levels): lo a few dB under
        // the median, so a few low lines do not wash the picture out.
        const p5 = vals[Math.floor(vals.length * 0.05)];
        const p50 = vals[Math.floor(vals.length / 2)];
        const lo = Math.max(p5, p50 - 6);
        return [lo, lo + state.rangeDb - REL_LO_DB];
    }

    // Signal level of a decoded sonde: strongest column over its bandwidth
    // in that minute's line (NaN = no spectrum line / not covered).
    function sondeLevel(m, info) {
        const row = state.rows.get(m.t);
        if (!row) return NaN;
        const step = info.step_khz * 1000, bw = m.bw_hz || 10000;
        const c0 = Math.max(0, Math.floor((m.freq_hz - bw / 2 - info.low_mhz * 1e6) / step));
        const c1 = Math.min(row.length - 1, Math.floor((m.freq_hz + bw / 2 - info.low_mhz * 1e6) / step));
        let best = NaN;
        for (let c = c0; c <= c1; c++) if (!isNaN(row[c]) && !(row[c] <= best)) best = row[c];
        return best;
    }

    function render() {
        const canvas = $('bandWaterfallCanvas');
        const info = state.info;
        if (!canvas || !info) return;
        const wrap = canvas.parentElement;
        const dpr = window.devicePixelRatio || 1;
        const cssW = wrap.clientWidth;
        const tall = $('bandWaterfallTall') && $('bandWaterfallTall').checked;
        const cssH = (window.innerWidth < 768 ? 420 : 620) * (tall ? 2 : 1);
        canvas.style.height = cssH + 'px';
        canvas.width = Math.round(cssW * dpr);
        canvas.height = Math.round(cssH * dpr);
        const ctx = canvas.getContext('2d');
        ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
        ctx.fillStyle = '#0b1020';
        ctx.fillRect(0, 0, cssW, cssH);

        const plotW = cssW - MARGIN.left - MARGIN.right;
        const plotH = cssH - MARGIN.top - MARGIN.bottom;
        const cols = info.columns;
        const minutes = ROLLING_S / 60;
        const [top] = range();

        // One pixel per column and minute, scaled into the plot.
        const img = new ImageData(cols, minutes);
        const [lo, hi] = levels();
        const showSpec = state.layer !== 'sondes';
        const fill = $('bandWaterfallFillGaps') && $('bandWaterfallFillGaps').checked;
        const held = new Float32Array(cols).fill(NaN);
        const heldAge = new Int32Array(cols).fill(1e9);
        // Walk from oldest (bottom) to newest (top) so gaps hold older values.
        for (let r = minutes - 1; r >= 0; r--) {
            const t = top - 60 * (r + 1);
            const row = state.rows.get(t);
            for (let c = 0; c < cols; c++) {
                let v = row ? row[c] : NaN;
                if (!isNaN(v)) { held[c] = v; heldAge[c] = 0; }
                else if (fill && heldAge[c] < GAP_HOLD_MIN) { v = held[c]; }
                heldAge[c]++;
                const o = (r * cols + c) * 4;
                if (isNaN(v) || !showSpec) { img.data[o + 3] = 0; continue; }
                const i = Math.max(0, Math.min(255, Math.round((v - lo) / (hi - lo) * 255)));
                img.data[o] = PALETTE[i * 3]; img.data[o + 1] = PALETTE[i * 3 + 1];
                img.data[o + 2] = PALETTE[i * 3 + 2]; img.data[o + 3] = 255;
            }
        }
        const off = document.createElement('canvas');
        off.width = cols; off.height = minutes;
        off.getContext('2d').putImageData(img, 0, 0);
        ctx.imageSmoothingEnabled = false;
        ctx.drawImage(off, MARGIN.left, MARGIN.top, plotW, plotH);

        const xOf = mhz => MARGIN.left + (mhz - info.low_mhz) / (info.high_mhz - info.low_mhz) * plotW;
        const yOf = t => MARGIN.top + (top - t - 60) / ROLLING_S * plotH;

        // Sondes: a marker line right at the left edge of the signal (the
        // spectrum stays visible); the label is always shown.
        {
            const layer = state.layer;
            const lines = layer === 'both' && $('bandWaterfallMarkers') && $('bandWaterfallMarkers').checked;
            const rowH = Math.max(1.5, plotH / minutes);
            const newest = new Map();
            ctx.fillStyle = MARKER_COLOR;
            state.labels = [];
            if (layer !== 'spectrum') state.markers.forEach(m => {
                const f = m.freq_hz / 1e6, bw = (m.bw_hz || 10000) / 1e6;
                const y = yOf(m.t);
                if (y < MARGIN.top - 1 || y > MARGIN.top + plotH) return;
                // 'Sondes' layer: the decoded signal itself, at least 3 px wide, in the
                // colour of its signal level (strongest column of the sonde in that
                // minute, same scale as the spectrum); grey when no spectrum line.
                if (layer === 'sondes') {
                    const x0 = xOf(f - bw / 2), x1 = xOf(f + bw / 2);
                    const v = sondeLevel(m, info);
                    if (isNaN(v)) ctx.fillStyle = SONDE_NO_LEVEL;
                    else {
                        const i = Math.max(0, Math.min(255, Math.round((v - lo) / (hi - lo) * 255)));
                        ctx.fillStyle = `rgb(${PALETTE[i * 3]},${PALETTE[i * 3 + 1]},${PALETTE[i * 3 + 2]})`;
                    }
                    const w = Math.max(3, x1 - x0);
                    ctx.fillRect((x0 + x1) / 2 - w / 2, y, w, rowH);
                } else if (lines) ctx.fillRect(xOf(f - bw / 2) - 3, y, 2, rowH);
                const k = m.serial || m.freq_hz;
                if (!newest.has(k) || newest.get(k).t < m.t) newest.set(k, m);
            });
            ctx.font = '11px system-ui, sans-serif';
            ctx.textBaseline = 'top';
            const placed = [];
            [...newest.values()].sort((a, b) => b.t - a.t).forEach(m => {
                const label = `${m.type || ''} ${m.serial || ''} ${(m.freq_hz / 1e6).toFixed(3)}`.trim();
                let x = xOf(m.freq_hz / 1e6 + (m.bw_hz || 10000) / 1e6) + 3;
                const w = ctx.measureText(label).width;
                if (x + w > MARGIN.left + plotW) x = xOf(m.freq_hz / 1e6 - (m.bw_hz || 10000) / 2e6) - 7 - w;
                let y = Math.max(MARGIN.top, yOf(m.t) - 2);
                // Labels of sondes close in time and frequency: stacked, not overlapping.
                for (let i = 0; i < 20 && placed.some(p => x < p.x + p.w + 4 && p.x < x + w + 4 &&
                     y < p.y + 14 && p.y < y + 14); i++) y += 14;
                placed.push({ x, y, w });
                state.labels.push({ x: x - 2, y: y - 1, w: w + 4, h: 14, m });
                ctx.fillStyle = 'rgba(11,16,32,0.7)';
                ctx.fillRect(x - 2, y - 1, w + 4, 14);
                ctx.fillStyle = '#ffd6f6';
                ctx.fillText(label, x, y);
            });
        }

        // Axes: frequency every 0.5 MHz, time every 2 h (UTC).
        ctx.strokeStyle = 'rgba(255,255,255,0.25)';
        ctx.fillStyle = '#cbd5e1';
        ctx.font = '11px system-ui, sans-serif';
        ctx.textBaseline = 'top';
        ctx.textAlign = 'center';
        for (let f = Math.ceil(info.low_mhz * 2) / 2; f <= info.high_mhz + 1e-9; f += 0.5) {
            const x = xOf(f);
            ctx.beginPath(); ctx.moveTo(x, MARGIN.top + plotH); ctx.lineTo(x, MARGIN.top + plotH + 4); ctx.stroke();
            if (plotW > 420 || Math.abs(f - Math.round(f)) < 1e-9) ctx.fillText(f.toFixed(f % 1 ? 1 : 0), x, MARGIN.top + plotH + 7);
        }
        ctx.textAlign = 'right';
        ctx.textBaseline = 'middle';
        const firstHour = Math.ceil((top - ROLLING_S) / 7200) * 7200;
        for (let t = firstHour; t <= top; t += 7200) {
            const y = MARGIN.top + (top - t) / ROLLING_S * plotH;
            ctx.beginPath(); ctx.moveTo(MARGIN.left - 4, y); ctx.lineTo(MARGIN.left + plotW, y);
            ctx.strokeStyle = 'rgba(255,255,255,0.10)'; ctx.stroke();
            const d = new Date(t * 1000);
            const hh = String(d.getUTCHours()).padStart(2, '0');
            ctx.fillText(`${hh}:00`, MARGIN.left - 6, y);
        }
        ctx.textAlign = 'left';
        ctx.textBaseline = 'alphabetic';

        const covered = state.rows.size;
        $('bandWaterfallInfo').textContent =
            `${info.low_mhz.toFixed(1)}-${info.high_mhz.toFixed(1)} MHz, ${info.step_khz} kHz columns, ` +
            `${covered} of 1440 minutes recorded, colours ${lo.toFixed(0)}..${hi.toFixed(0)} dB` +
            (info.relative ? ' above noise floor' : '') + ', times UTC' +
            (state.day ? '' : ', newest line on top') +
            (state.layer === 'sondes' ? '. Sondes coloured by their signal level (grey = no spectrum that minute)' : '');
    }

    // Signal Intelligence view (2.0.16.017): a sonde label or marker is
    // clickable and selects that sonde in the list below
    // (candidates-panel.js listens for 'owx-sonde-select').
    function sigint() { return document.body && document.body.dataset.sigint === '1'; }
    function sondeAt(ev) {
        const canvas = $('bandWaterfallCanvas');
        const rect = canvas.getBoundingClientRect();
        const x = ev.clientX - rect.left, y = ev.clientY - rect.top;
        const hit = (state.labels || []).find(l => x >= l.x && x <= l.x + l.w && y >= l.y && y <= l.y + l.h);
        if (hit) return hit.m;
        const info = state.info;
        if (!info) return null;
        const plotW = rect.width - MARGIN.left - MARGIN.right;
        const plotH = rect.height - MARGIN.top - MARGIN.bottom;
        if (x < MARGIN.left || x > MARGIN.left + plotW || y < MARGIN.top || y > MARGIN.top + plotH) return null;
        const [top] = range();
        const t = top - 60 * (Math.floor((y - MARGIN.top) / plotH * 1440) + 1);
        const fMhz = info.low_mhz + (x - MARGIN.left) / plotW * (info.high_mhz - info.low_mhz);
        const near = state.markers.filter(k => Math.abs(k.t - t) <= 180 &&
            Math.abs(k.freq_hz / 1e6 - fMhz) <= (k.bw_hz || 10000) / 1e6 + 0.008);
        return near.sort((a, b) => Math.abs(a.t - t) - Math.abs(b.t - t))[0] || null;
    }
    function click(ev) {
        if (!sigint()) return;
        const m = sondeAt(ev);
        if (!m || !m.serial) return;
        window.dispatchEvent(new CustomEvent('owx-sonde-select',
            { detail: { serial: m.serial, t: m.t, freq_hz: m.freq_hz, type: m.type } }));
    }

    // Right-click on a sonde (label, marker or signal): menu with 'Show track
    // on map' -> the map page /?sonde=SERIAL (active sonde or its logfile).
    function hideMenu() { const m = $('bandWaterfallMenu'); if (m) m.style.display = 'none'; }
    function contextMenu(ev) {
        const menu = $('bandWaterfallMenu');
        if (!menu || state.layer === 'spectrum') return;
        const s = sondeAt(ev);
        if (!s || !s.serial) { hideMenu(); return; }
        ev.preventDefault();
        $('bandWaterfallTip').style.display = 'none';
        const url = '/?sonde=' + encodeURIComponent(s.serial);
        menu.innerHTML = '';
        const title = document.createElement('div');
        title.className = 'menu-title';
        title.textContent = `${s.type || ''} ${s.serial} ${(s.freq_hz / 1e6).toFixed(3)} MHz`.trim();
        const item = (text, icon, fn) => {
            const b = document.createElement('button');
            b.type = 'button';
            b.innerHTML = `<i class="bi ${icon}"></i> `;
            b.append(text);
            b.addEventListener('click', () => { hideMenu(); fn(); });
            menu.appendChild(b);
        };
        menu.appendChild(title);
        item('Show track on map', 'bi-geo-alt', () => { window.location.href = url; });
        item('Show track on map (new tab)', 'bi-box-arrow-up-right', () => { window.open(url, '_blank', 'noopener'); });
        if (sigint()) item('Select in the list', 'bi-list-check', () => window.dispatchEvent(new CustomEvent('owx-sonde-select',
            { detail: { serial: s.serial, t: s.t, freq_hz: s.freq_hz, type: s.type } })));
        const wrap = $('bandWaterfallCanvas').parentElement.getBoundingClientRect();
        menu.style.display = 'block';
        const x = ev.clientX - wrap.left, y = ev.clientY - wrap.top;
        menu.style.left = Math.max(0, Math.min(x, wrap.width - menu.offsetWidth - 4)) + 'px';
        menu.style.top = Math.max(0, Math.min(y, wrap.height - menu.offsetHeight - 4)) + 'px';
    }

    function hover(ev) {
        const canvas = $('bandWaterfallCanvas');
        const tip = $('bandWaterfallTip');
        const info = state.info;
        if (!info) return;
        const rect = canvas.getBoundingClientRect();
        const x = ev.clientX - rect.left, y = ev.clientY - rect.top;
        const plotW = rect.width - MARGIN.left - MARGIN.right;
        const plotH = rect.height - MARGIN.top - MARGIN.bottom;
        if (x < MARGIN.left || x > MARGIN.left + plotW || y < MARGIN.top || y > MARGIN.top + plotH) {
            tip.style.display = 'none';
            return;
        }
        const [top] = range();
        const col = Math.floor((x - MARGIN.left) / plotW * info.columns);
        const t = top - 60 * (Math.floor((y - MARGIN.top) / plotH * 1440) + 1);
        const fMhz = info.low_mhz + (col + 0.5) * info.step_khz / 1000;
        const row = state.rows.get(t);
        const v = row ? row[col] : NaN;
        const m = state.markers.find(k => Math.abs(k.t - t) <= 60 &&
            Math.abs(k.freq_hz / 1e6 - fMhz) <= (k.bw_hz || 10000) / 1e6 + 0.005);
        const d = new Date(t * 1000);
        tip.textContent = `${d.toISOString().slice(0, 16).replace('T', ' ')} UTC  ${fMhz.toFixed(3)} MHz  ` +
            (isNaN(v) ? 'no data' : `${v.toFixed(1)} dB${info.relative ? ' above noise' : ''}`) + (m ? `  ${m.type} ${m.serial}` : '');
        const s = state.layer === 'spectrum' ? null : sondeAt(ev);
        if (sigint()) {
            canvas.style.cursor = s && s.serial ? 'pointer' : '';
            if (s && s.serial) tip.textContent += `  (click: ${s.serial} in the list)`;
        }
        if (s && s.serial) tip.textContent += '  (right-click: track on map)';
        tip.style.display = 'block';
        tip.style.left = Math.min(x + 12, rect.width - tip.offsetWidth - 4) + 'px';
        tip.style.top = (y + 14) + 'px';
    }

    function fillDays(days) {
        const sel = $('bandWaterfallDay');
        const cur = sel.value;
        const want = [''].concat(days || []);
        if ([...sel.options].map(o => o.value).join() === want.join()) return;
        sel.innerHTML = '';
        want.forEach(d => {
            const o = document.createElement('option');
            o.value = d;
            o.textContent = d ? `${d} (UTC day)` : 'Last 24 h (rolling)';
            sel.appendChild(o);
        });
        sel.value = want.includes(cur) ? cur : '';
    }

    async function load(full) {
        if (state.busy) return;
        state.busy = true;
        let reload = false;
        try {
            $('bandWaterfallTip').style.display = 'none';
            if (full) { state.rows.clear(); state.markers = []; state.lastTime = 0; }
            const q = new URLSearchParams();
            if (state.day) q.set('day', state.day);
            else if (state.lastTime) q.set('since', state.lastTime);
            const resp = await (await fetch('/api/spectrum_history?' + q.toString())).json();
            const card = $('bandWaterfallCard');
            if (!resp.enabled) {
                card.style.display = resp.error ? '' : 'none';
                $('bandWaterfallInfo').textContent = resp.error ||
                    'Disabled (detection.spectrum_history.enabled: false)';
                return;
            }
            card.style.display = '';
            if (!full && state.info && !!state.info.relative !== !!resp.relative) {
                // Display mode changed (service restart): reload all lines in the new scale.
                reload = true;
                return;
            }
            state.info = resp;
            if ($('bandWaterfallReceivers')) {
                const names = [resp.station, (resp.receivers || []).join(', ')].filter(Boolean);
                $('bandWaterfallReceivers').textContent = names.map(n => ' - ' + n).join(' ');
            }
            if ($('bandWaterfallAutosave') && typeof resp.autosave_png === 'boolean')
                $('bandWaterfallAutosave').checked = resp.autosave_png;
            fillDays(resp.days);
            decode(resp);
            prune();
            render();
        } catch (e) {
            console.error('Band waterfall:', e);
        } finally {
            state.busy = false;
        }
        if (reload) load(true);
    }

    function init() {
        if (!$('bandWaterfallCanvas')) return;
        $('bandWaterfallDay').addEventListener('change', ev => { state.day = ev.target.value; load(true); });
        $('bandWaterfallMarkers').addEventListener('change', render);
        const layerSel = $('bandWaterfallLayer');
        if (layerSel) {
            try { const l = localStorage.getItem('owxBandWfLayer'); if (['both', 'spectrum', 'sondes'].includes(l)) state.layer = l; } catch (e) { /* no storage */ }
            layerSel.value = state.layer;
            $('bandWaterfallMarkers').disabled = state.layer !== 'both';
            layerSel.addEventListener('change', () => {
                state.layer = layerSel.value;
                $('bandWaterfallMarkers').disabled = state.layer !== 'both';
                try { localStorage.setItem('owxBandWfLayer', state.layer); } catch (e) { /* no storage */ }
                hideMenu();
                render();
            });
        }
        const rangeEl = $('bandWaterfallRange');
        if (rangeEl) {
            try { const r = +localStorage.getItem('owxBandWfRange'); if (r >= 10 && r <= 60) state.rangeDb = r; } catch (e) { /* no storage */ }
            rangeEl.value = state.rangeDb;
            $('bandWaterfallRangeVal').textContent = state.rangeDb + ' dB';
            let raf = 0;
            rangeEl.addEventListener('input', () => {
                state.rangeDb = +rangeEl.value;
                $('bandWaterfallRangeVal').textContent = state.rangeDb + ' dB';
                try { localStorage.setItem('owxBandWfRange', String(state.rangeDb)); } catch (e) { /* no storage */ }
                if (!raf) raf = requestAnimationFrame(() => { raf = 0; render(); });
            });
        }
        $('bandWaterfallFillGaps').addEventListener('change', render);
        const tall = $('bandWaterfallTall');
        try { tall.checked = localStorage.getItem('owxWaterfallTall') === '1'; } catch (e) { /* no storage */ }
        tall.addEventListener('change', () => {
            try { localStorage.setItem('owxWaterfallTall', tall.checked ? '1' : '0'); } catch (e) { /* no storage */ }
            render();
        });
        $('bandWaterfallAutosave').addEventListener('change', async ev => {
            try {
                await fetch('/api/spectrum_history/settings', {
                    method: 'POST', headers: { 'Content-Type': 'application/json' },
                    body: JSON.stringify({ autosave_png: ev.target.checked }),
                });
            } catch (e) { console.error('Band waterfall autosave:', e); }
        });
        $('bandWaterfallSavePng').addEventListener('click', async ev => {
            const btn = ev.currentTarget;
            btn.disabled = true;
            const msg = $('bandWaterfallSaveMsg');
            msg.textContent = 'Saving...';
            try {
                const r = await (await fetch('/api/spectrum_history/save_png', {
                    method: 'POST', headers: { 'Content-Type': 'application/json' },
                    body: JSON.stringify({ day: state.day || null, range_db: state.rangeDb }),
                })).json();
                if (r.success) {
                    msg.innerHTML = '';
                    const a = document.createElement('a');
                    a.href = r.url; a.textContent = `data/waterfall/${r.file}`;
                    msg.append('Saved ', a);
                } else {
                    msg.textContent = r.error || 'Save failed';
                }
            } catch (e) {
                msg.textContent = 'Save failed';
            } finally {
                btn.disabled = false;
            }
        });
        $('bandWaterfallCanvas').addEventListener('mousemove', hover);
        $('bandWaterfallCanvas').addEventListener('click', click);
        $('bandWaterfallCanvas').addEventListener('contextmenu', contextMenu);
        document.addEventListener('click', ev => { if (!ev.target.closest || !ev.target.closest('#bandWaterfallMenu')) hideMenu(); });
        document.addEventListener('keydown', ev => { if (ev.key === 'Escape') hideMenu(); });
        window.addEventListener('scroll', hideMenu, { passive: true });
        $('bandWaterfallCanvas').addEventListener('mouseleave', () => { $('bandWaterfallTip').style.display = 'none'; });
        let resizeTimer = null;
        window.addEventListener('resize', () => { clearTimeout(resizeTimer); resizeTimer = setTimeout(render, 200); });
        load(true);
        // A new line every minute; an archived day does not change.
        state.timer = setInterval(() => {
            const today = new Date().toISOString().slice(0, 10);
            if (!state.day) load(false);
            else if (state.day === today) load(true);
        }, 60000);
    }

    document.addEventListener('DOMContentLoaded', init);
})();
