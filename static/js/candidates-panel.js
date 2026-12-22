/*
 * OpenWXSDR2 dashboard: unidentified sondes / dropsonde candidates and
 * unexplained signals (unidentified sonde detection mode, 2.0.16.013),
 * IQ recordings (2.0.16.014): /api/iq/*.
 * A click on a frequency opens the spectrum popup (signal-spectrum.js, 2.0.16.015).
 * Data: /api/analysis/tracks, /api/analysis/signals; verdicts via
 * /api/analysis/confirm, background re-analysis via /api/analysis/rescan.
 */
(function () {
    'use strict';
    const $ = id => document.getElementById(id);
    if (!$('candTable')) { return; }

    const DEP = {
        possible_dropsonde: ['Possible dropsonde', 'bg-danger'],
        descent_only: ['Descent only', 'bg-warning text-dark'],
        balloon: ['Balloon', 'bg-success'],
        unknown: ['Unknown', 'bg-secondary'],
    };
    const CONF = { confirmed: 'bg-success', rejected: 'bg-secondary', campaign_match: 'bg-info text-dark',
                   unconfirmed: 'bg-light text-dark border' };

    function esc(s) {
        return String(s == null ? '' : s).replace(/[&<>"']/g,
            c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
    }
    function utc(t) {
        return t ? new Date(t * 1000).toISOString().replace('T', ' ').slice(0, 16) : '';
    }
    function m(v) { return (v === null || v === undefined) ? '-' : Math.round(v) + ' m'; }
    function dur(s) {
        s = Math.max(0, s || 0);
        if (s < 60) { return Math.round(s) + ' s'; }
        return s >= 3600 ? (s / 3600).toFixed(1) + ' h' : Math.round(s / 60) + ' min';
    }

    async function confirm(key, status) {
        let note = '';
        if (status !== 'unconfirmed') {
            note = window.prompt(`Note for "${status}" (source, operator feedback, ...):`, '');
            if (note === null) { return; }
        }
        await fetch('/api/analysis/confirm', {
            method: 'POST', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ key, status, note }),
        });
        load();
    }

    function trackRow(r) {
        const v = r.variant || {};
        const dep = DEP[r.deployment] || DEP.unknown;
        const ind = Object.entries(r.indicators || {}).map(([k, t]) =>
            `<div title="${esc(k)}">&bull; ${esc(t)}</div>`).join('') +
            (v.notes || []).map(n => `<div class="text-muted">&#9432; ${esc(n)}</div>`).join('');
        const conf = r.confirmation || 'unconfirmed';
        const desc = r.descent_rate_mps != null ? `${r.descent_rate_mps} m/s` : '-';
        const tr = document.createElement('tr');
        tr.dataset.serial = r.serial || '';
        tr.dataset.first = r.first_t || 0;
        tr.dataset.last = (r.first_t || 0) + (r.duration_s || 0);
        tr.innerHTML =
            `<td>${utc(r.first_t)}<div class="text-muted">${dur(r.duration_s)}, ${r.frames} frames</div></td>` +
            `<td><b>${esc(r.serial)}</b><div class="text-muted">${esc((r.freqs_mhz || []).join(', '))}</div></td>` +
            `<td>${esc(v.subtype || v.family || '?')}${v.ptu ? '' : ' <span class="badge bg-light text-dark border">no PTU</span>'}</td>` +
            `<td>${m(r.first_alt)} / ${m(r.max_alt)}${r.first_range_km != null ? `<div class="text-muted">${r.first_range_km} km away</div>` : ''}</td>` +
            `<td>${r.ascent_observed ? 'ascent seen' : 'no ascent'}<div class="text-muted">${desc}</div></td>` +
            `<td><span class="badge ${dep[1]}">${dep[0]}</span>${r.confidence ? `<div class="text-muted">${esc(r.confidence)}</div>` : ''}` +
            `${r.group && r.group.length ? `<div class="text-muted">group of ${r.group.length + 1}</div>` : ''}</td>` +
            `<td>${ind || '-'}</td>` +
            `<td><span class="badge ${CONF[conf] || CONF.unconfirmed}">${esc(conf.replace('_', ' '))}</span>` +
            `${r.campaign ? `<div class="text-muted">${esc(r.campaign)}</div>` : ''}` +
            `${r.note ? `<div class="text-muted">${esc(r.note)}</div>` : ''}` +
            `<div class="btn-group btn-group-sm mt-1">` +
            `<button class="btn btn-outline-success" data-s="confirmed" title="Confirmed"><i class="bi bi-check-lg"></i></button>` +
            `<button class="btn btn-outline-secondary" data-s="rejected" title="Rejected"><i class="bi bi-x-lg"></i></button>` +
            `<button class="btn btn-outline-light text-dark border" data-s="unconfirmed" title="Reset"><i class="bi bi-arrow-counterclockwise"></i></button>` +
            `</div></td>`;
        tr.querySelectorAll('button[data-s]').forEach(b =>
            b.addEventListener('click', () => confirm(r.id, b.dataset.s)));
        return tr;
    }

    function sigRow(r) {
        const fam = r.family && r.family !== '--' && r.family !== 'Unknown' ? r.family : '';
        const what = r.kind === 'framing_no_decode' ? (fam ? `${esc(fam)} framing, decoder rejected` : 'sync word found, decoder rejected')
            : r.kind === 'carrier_no_framing' ? 'carrier, no known framing' : 'carrier, no sonde decoded';
        const lvl = r.source === 'channel' ? (r.max_snr != null ? `SNR ${r.max_snr.toFixed(1)} dB` : '-')
            : `${r.max_db} dB above noise`;
        const tr = document.createElement('tr');
        tr.innerHTML =
            `<td>${utc(r.last)}</td><td><a href="#" class="ss-open" title="Show the spectrum of this signal">${(r.freq_hz / 1e6).toFixed(3)} MHz</a></td>` +
            `<td>${r.source === 'channel' ? esc('owxrx ' + (r.device || '')) : 'waterfall'}</td>` +
            `<td>${what}${r.sync_words ? ` <span class="text-muted">(${r.sync_words} sync words)</span>` : ''}` +
            `${r.blacklisted ? ' <span class="badge bg-light text-dark border">blacklisted</span>' : ''}` +
            `${r.recurring ? ' <span class="badge bg-light text-dark border">recurring</span>' : ''}` +
            `${r.modulation === 'none' ? ' <span class="badge bg-light text-dark border" title="IQ analysis: unmodulated carrier, recording removed">no modulation</span>' : ''}</td>` +
            `<td>${dur(r.duration_s)}</td><td>${lvl}</td><td>${r.sightings || 1}x</td>`;
        spectrumLink(tr, { freq_hz: r.freq_hz, first: r.first, last: r.last });
        return tr;
    }

    // Frequency link -> spectrum popup (signal-spectrum.js, 2.0.16.015).
    function spectrumLink(tr, opts) {
        const a = tr.querySelector('a.ss-open');
        if (!a) { return; }
        a.addEventListener('click', ev => {
            ev.preventDefault();
            if (window.owxSignalSpectrum) { window.owxSignalSpectrum.open(opts); }
        });
    }

    function fill(body, rows, cols, empty) {
        body.innerHTML = '';
        if (!rows.length) {
            body.innerHTML = `<tr><td colspan="${cols}" class="text-muted">${empty}</td></tr>`;
        }
        rows.forEach(r => body.appendChild(r));
    }

    async function load() {
        const days = $('candDays').value;
        try {
            const [t, s] = await Promise.all([
                fetch(`/api/analysis/tracks?days=${days}&all=${$('candAll').checked ? 1 : 0}`).then(r => r.json()),
                fetch(`/api/analysis/signals?days=${days === '0' ? 0 : days}`).then(r => r.json()),
            ]);
            fill($('candTable'), (t.tracks || []).slice(0, 300).map(trackRow), 8,
                 t.enabled === false ? 'Unidentified mode is off (detection.unidentified.enabled).'
                     : 'No candidates. Flights are analysed when a sonde goes silent; "Re-analyse logs" checks the history.');
            const j = t.job || {};
            $('candJob').textContent = j.running ? `Analysing ${j.done}/${j.total} logs...`
                : (j.finished ? `Last re-analysis ${utc(j.finished)}: ${j.flights || 0} flights, ${j.flagged || 0} flagged` : '')
                  + ` · ${t.campaigns || 0} campaign(s) in ${t.campaigns_file || 'data/campaigns.yaml'}`;
            if (j.running) { setTimeout(load, 3000); }
            const open = (s.open || []).length;
            $('sigInfo').textContent = open ? `- ${open} undecoded channel(s) open now` : '';
            fill($('sigTable'), (s.signals || []).slice(0, 300).map(sigRow), 7, 'No unexplained signals.');
        } catch (e) {
            $('candJob').textContent = 'Analysis data not available: ' + e;
        }
    }

    // --- IQ recordings (phase 2) ---
    function iqRow(r) {
        const tr = document.createElement('tr');
        const f = n => `/api/iq/file/${encodeURIComponent(r.name)}/${n}`;
        const size = r.bytes != null ? (r.bytes / 1e6).toFixed(1) + ' MB' : '';
        tr.innerHTML =
            `<td>${utc(r.start)}</td><td><a href="#" class="ss-open" title="Show the spectrum of this recording">${(r.freq_hz / 1e6).toFixed(3)} MHz</a></td>` +
            `<td>${esc(r.device || '')}</td>` +
            `<td>${esc(r.reason || '')}${r.why ? `<div class="text-muted">stopped: ${esc(r.why)}</div>` : ''}</td>` +
            `<td>${r.recording ? '<span class="badge bg-danger">recording</span>' : dur(r.duration_s)}` +
            `${r.pre_s ? `<div class="text-muted">${Math.round(r.pre_s)} s before trigger</div>` : ''}` +
            `${r.gaps ? `<div class="text-muted">${r.gaps} gap(s)</div>` : ''}</td>` +
            `<td>${size}</td><td>${esc((r.serials || []).join(', ')) || '-'}</td>` +
            `<td>${r.recording ? '' : `<a href="${f('data')}">data</a> · <a href="${f('meta')}">meta</a>` +
                (r.frames_file ? ` · <a href="${f('frames')}">frames</a>` : '')}</td>` +
            `<td>${r.recording ? '' : `<input type="checkbox" class="form-check-input" ${r.keep ? 'checked' : ''}>`}</td>` +
            `<td style="white-space:nowrap">${r.recording ? '' :
                `<button type="button" class="btn btn-sm btn-outline-primary py-0 iq-decode" title="Decode this recording again with owxrx">` +
                `<i class="bi bi-arrow-repeat"></i> Decode</button> ` +
                `<button type="button" class="btn btn-sm btn-outline-secondary py-0 iq-listen" title="Listen to the FM-demodulated signal">` +
                `<i class="bi bi-volume-up"></i> Listen</button>` +
                (r.modulation ? `<div class="text-muted">${r.modulation === 'modulated' ? 'modulated' : r.modulation === 'unmodulated' ? 'plain carrier' : esc(r.modulation)}</div>` : '')}</td>`;
        if (!r.recording) {
            tr.querySelector('.iq-decode').addEventListener('click', () => openDetail(tr, r, 'decode', true));
            tr.querySelector('.iq-listen').addEventListener('click', () => openDetail(tr, r, 'listen', true));
        }
        spectrumLink(tr, { freq_hz: r.freq_hz, first: r.start, last: (r.start || 0) + (r.duration_s || 60),
                           recording: r.recording ? null : r });
        const cb = tr.querySelector('input[type=checkbox]');
        if (cb) {
            cb.addEventListener('change', () => fetch('/api/iq/keep', {
                method: 'POST', headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ name: r.name, keep: cb.checked }),
            }));
        }
        return tr;
    }

    // --- Replay (2.0.16.024): decode again with owxrx, or listen to the FM audio ---
    const detail = {};          // name -> 'decode' | 'listen' (kept across list refreshes)

    function replayHtml(d) {
        if (d.running) { return '<span class="spinner-border spinner-border-sm"></span> Decoding with owxrx...'; }
        if (d.error) { return `<span class="text-danger">${esc(d.error)}</span>`; }
        if (!d.finished) { return 'Not decoded yet.'; }
        const rows = (d.sondes || []).map(s =>
            `<tr><td><b>${esc(s.serial || '?')}</b></td><td>${esc(s.type || '')}${s.encrypted ? ' (encrypted)' : ''}</td>` +
            `<td>${s.frames} (${s.valid} with position)</td>` +
            `<td>${s.lat != null ? `${s.lat.toFixed(4)}, ${s.lon.toFixed(4)}, ${Math.round(s.alt)} m` : '-'}</td>` +
            `<td>${s.temp != null ? s.temp.toFixed(1) + ' °C' : '-'}</td>` +
            `<td>${s.snr != null ? s.snr.toFixed(1) + ' dB' : '-'}</td></tr>`).join('');
        const ch = (d.channels || []).map(c => `${(c.freq / 1e6).toFixed(3)} MHz ${esc(c.family || '')}: ` +
            `${c.frames || 0} sync frames, ${c.decoded || 0} decoded`).join('; ');
        return `<div><b>Replay result</b> (${utc(d.finished)}, ${d.seconds} s): ${d.frames} decoded frame(s)` +
            `${ch ? ` · channel: ${ch}` : ''}</div>` +
            (rows ? `<table class="table table-sm mb-1"><thead><tr><th>Serial</th><th>Type</th><th>Frames</th>` +
                    `<th>Last position</th><th>Temp</th><th>SNR</th></tr></thead><tbody>${rows}</tbody></table>`
                  : '<div class="text-muted">No sonde decoded from this recording.</div>') +
            `<div class="text-muted" style="font-size:.9em"><code>owxrx ${esc(d.command || '')}</code>` +
            `${(d.messages || []).length ? ' · ' + esc(d.messages.join(' | ')) : ''}</div>` +
            `<button type="button" class="btn btn-sm btn-outline-primary py-0 mt-1 iq-redo">Decode again</button>`;
    }

    async function openDetail(tr, r, what, toggle) {
        let row = tr.nextElementSibling;
        if (row && row.classList.contains('iq-detail')) {
            if (toggle && row.dataset.what === what) { row.remove(); delete detail[r.name]; return; }
            row.remove();
        }
        detail[r.name] = what;
        row = document.createElement('tr');
        row.className = 'iq-detail';
        row.dataset.what = what;
        row.innerHTML = '<td colspan="10" style="background: rgba(102,126,234,.06)"></td>';
        tr.after(row);
        const cell = row.firstChild;
        const n = encodeURIComponent(r.name);
        if (what === 'listen') {
            cell.innerHTML = `<div class="d-flex align-items-center gap-2 flex-wrap"><audio controls preload="none" ` +
                `src="/api/iq/audio/${n}" style="height: 32px; max-width: 100%;"></audio>` +
                `<span class="text-muted">FM-demodulated, 16 kHz (first 10 min). Sondes sound like a hiss/buzz of data, ` +
                `iMet like two whistling tones, a plain carrier is silent. Preparing the audio can take a few seconds.</span>` +
                ` <a href="/api/iq/audio/${n}?download=1">WAV</a></div>`;
            return;
        }
        const poll = async (start) => {
            if (!row.isConnected) { return; }
            let d;
            try {
                d = start ? await fetch(`/api/iq/replay/${n}`, { method: 'POST' }).then(x => x.json())
                          : await fetch(`/api/iq/replay/${n}`).then(x => x.json());
            } catch (e) { cell.textContent = 'Replay failed: ' + e; return; }
            if (start && d.success === false) { cell.innerHTML = `<span class="text-danger">${esc(d.message)}</span>`; return; }
            if (start) { d = { running: true }; }
            cell.innerHTML = replayHtml(d);
            const redo = cell.querySelector('.iq-redo');
            if (redo) { redo.addEventListener('click', () => poll(true)); }
            if (d.running) { setTimeout(() => poll(false), 2000); }
        };
        const st = await fetch(`/api/iq/replay/${n}`).then(x => x.json()).catch(() => ({}));
        if (st.finished || st.running) { cell.innerHTML = replayHtml(st); const b = cell.querySelector('.iq-redo');
            if (b) { b.addEventListener('click', () => poll(true)); } if (st.running) { setTimeout(() => poll(false), 2000); } }
        else { poll(true); }
    }

    async function loadIq() {
        // Do not rebuild the list while a recording is being played.
        if ([...document.querySelectorAll('#iqTable audio')].some(a => !a.paused)) { return; }
        try {
            const d = await fetch('/api/iq/recordings').then(r => r.json());
            $('iqInfo').textContent = !d.enabled ? '- off (detection.unidentified.iq.enabled)'
                : !d.owxrx_ok ? '- owxrx must be rebuilt (install.sh) for IQ recording'
                : `- ${Math.round(d.pre_s)} s kept per channel` +
                  (d.auto_undecoded_s ? `, carriers without a frame recorded after ${d.auto_undecoded_s} s` : '') +
                  `, quota ${d.max_disk_mb} MB`;
            const recs = d.recordings || [];
            const rows = recs.map(iqRow);
            fill($('iqTable'), rows, 10, 'No recordings yet.');
            recs.forEach((r, i) => { if (detail[r.name]) { openDetail(rows[i], r, detail[r.name], false); } });
        } catch (e) {
            $('iqInfo').textContent = '- not available: ' + e;
        }
    }

    $('iqRecord').addEventListener('click', async () => {
        const f = parseFloat($('iqFreq').value);
        if (!(f >= 400 && f <= 406)) { $('iqMsg').textContent = 'Frequency 400-406 MHz'; return; }
        const r = await fetch('/api/iq/record', {
            method: 'POST', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ freq_mhz: f, seconds: Number($('iqSecs').value) }),
        }).then(x => x.json());
        $('iqMsg').textContent = r.success ? 'Recording requested' : (r.message || 'failed');
        setTimeout(loadIq, 1500);
    });
    loadIq();
    setInterval(loadIq, 30000);

    // Signal Intelligence view: a click on a sonde in the band waterfall
    // (band-waterfall.js 'owx-sonde-select') jumps to its flight in the list,
    // widening the list (all flights, longer period) when it is not shown.
    function findRow(serial, t) {
        const rows = [...$('candTable').querySelectorAll('tr')].filter(tr => tr.dataset.serial === serial);
        if (!rows.length) { return null; }
        const dist = tr => (t >= +tr.dataset.first && t <= +tr.dataset.last) ? 0
            : Math.min(Math.abs(t - tr.dataset.first), Math.abs(t - tr.dataset.last));
        return rows.sort((a, b) => dist(a) - dist(b))[0];
    }
    async function jumpTo(ev) {
        const { serial, t } = ev.detail || {};
        if (!serial) { return; }
        let row = findRow(serial, t);
        if (!row) {
            const ageDays = (Date.now() / 1000 - (t || 0)) / 86400;
            const need = ageDays < 1 ? '1' : ageDays < 7 ? '7' : ageDays < 30 ? '30' : '0';
            const order = ['1', '7', '30', '0'];
            const cur = $('candDays').value;
            if (cur !== '0' && order.indexOf(need) > order.indexOf(cur)) { $('candDays').value = need; }
            $('candAll').checked = true;
            await load();
            row = findRow(serial, t);
        }
        if (!row) {
            $('candJob').textContent = `${serial}: no analysed flight yet (a flight is analysed when the sonde ` +
                'goes silent; "Re-analyse logs" checks the log history).';
            $('candTable').scrollIntoView({ behavior: 'smooth', block: 'start' });
            return;
        }
        row.classList.remove('cand-flash');
        void row.offsetWidth;
        row.classList.add('cand-flash');
        row.scrollIntoView({ behavior: 'smooth', block: 'center' });
    }
    window.addEventListener('owx-sonde-select', jumpTo);

    $('candDays').addEventListener('change', load);
    $('candAll').addEventListener('change', load);
    $('candRescan').addEventListener('click', async () => {
        const days = $('candDays').value;
        await fetch('/api/analysis/rescan', {
            method: 'POST', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ days: Number(days) || null }),
        });
        setTimeout(load, 800);
    });
    load();
    setInterval(load, 120000);
})();
