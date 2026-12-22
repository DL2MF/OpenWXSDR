/*
 * OpenWXSDR2 dashboard: spectrum popup of one signal (2.0.16.015).
 * Opened from a frequency in "Unexplained signals" or "IQ recordings":
 *   window.owxSignalSpectrum.open({freq_hz, first, last, recording})
 * Data: /api/analysis/signal_spectrum (band waterfall excerpt, live zoom,
 * matching IQ recordings) and /api/iq/spectrum/<name> (spectrum,
 * spectrogram and FM discriminator spectrum of a recording).
 */
(function () {
    'use strict';
    const $ = id => document.getElementById(id);

    const STOPS = [[0, 0, 0, 0], [0.25, 0, 0, 160], [0.5, 0, 200, 220], [0.72, 255, 230, 0],
                   [0.9, 255, 40, 0], [1, 255, 255, 255]];
    function color(x) {
        x = Math.max(0, Math.min(1, x));
        let k = 0;
        while (k < STOPS.length - 2 && x > STOPS[k + 1][0]) k++;
        const a = STOPS[k], b = STOPS[k + 1];
        const f = (x - a[0]) / (b[0] - a[0]);
        return [1, 2, 3].map(c => Math.round(a[c] + f * (b[c] - a[c])));
    }
    // Known modulation hints from the discriminator tones.
    const TONE_HINTS = [
        { tones: [1200, 2200], text: 'Bell-202 AFSK 1200/2200 Hz: iMet-1 / iMet-4' },
    ];

    let state = { req: null, live: null, timer: null, charts: {} };

    function esc(s) {
        return String(s == null ? '' : s).replace(/[&<>"']/g,
            c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
    }
    function utc(t) { return t ? new Date(t * 1000).toISOString().replace('T', ' ').slice(0, 16) : ''; }
    function hhmm(t) { return new Date(t * 1000).toISOString().slice(11, 16); }

    function chart(id, cfg) {
        if (state.charts[id]) { state.charts[id].destroy(); }
        if (!window.Chart) { return null; }
        state.charts[id] = new Chart($(id), cfg);
        return state.charts[id];
    }
    function lineCfg(xTitle, yTitle, datasets, extra, xMin, xMax) {
        return {
            type: 'line',
            data: { datasets },
            options: Object.assign({
                animation: false, responsive: true, maintainAspectRatio: false, parsing: false,
                elements: { point: { radius: 0 }, line: { borderWidth: 1.2 } },
                interaction: { mode: 'nearest', intersect: false, axis: 'x' },
                scales: {
                    x: { type: 'linear', min: xMin, max: xMax, title: { display: true, text: xTitle } },
                    y: { title: { display: true, text: yTitle } },
                },
                plugins: { legend: { display: datasets.length > 1, labels: { boxWidth: 12 } } },
            }, extra || {}),
        };
    }

    // Heatmap: rows (newest on top), values in dB; lo..hi mapped on the palette.
    function heatmap(canvas, rows, lo, hi) {
        const h = rows.length, w = rows.length ? rows[0].length : 0;
        canvas.width = Math.max(1, w);
        canvas.height = Math.max(1, h);
        if (!w || !h) { return; }
        const ctx = canvas.getContext('2d');
        const img = ctx.createImageData(w, h);
        for (let y = 0; y < h; y++) {
            const row = rows[h - 1 - y];
            for (let x = 0; x < w; x++) {
                const v = row[x];
                const i = (y * w + x) * 4;
                if (v === null || v === undefined) {
                    img.data[i] = 40; img.data[i + 1] = 40; img.data[i + 2] = 40;
                } else {
                    const c = color((v - lo) / Math.max(1e-6, hi - lo));
                    img.data[i] = c[0]; img.data[i + 1] = c[1]; img.data[i + 2] = c[2];
                }
                img.data[i + 3] = 255;
            }
        }
        ctx.putImageData(img, 0, 0);
    }
    function range(rows, pLo, pHi) {
        const v = [];
        rows.forEach(r => r.forEach(x => { if (x !== null && x !== undefined) v.push(x); }));
        if (!v.length) { return [0, 1]; }
        v.sort((a, b) => a - b);
        return [v[Math.floor((v.length - 1) * pLo)], Math.max(v[Math.floor((v.length - 1) * pHi)], v[0] + 1)];
    }

    // --- band waterfall excerpt ---
    function showHistory(h, freq) {
        const box = $('ssHistory');
        if (!h || !h.cells || !h.cells.length) {
            box.innerHTML = '<div class="text-muted">The band waterfall has no minutes for this time ' +
                '(off, or older than its archive days).</div>';
            return;
        }
        const f0 = h.f0_hz / 1e6, step = h.step_hz / 1e6;
        const fMin = f0, fMax = f0 + h.columns * step;
        box.innerHTML =
            `<div class="text-muted mb-1">Band waterfall ${fMin.toFixed(3)}-${fMax.toFixed(3)} MHz, ` +
            `${utc(h.times[0])} to ${hhmm(h.times[h.times.length - 1])} UTC, ` +
            `${h.minutes_per_line > 1 ? h.minutes_per_line + ' minutes' : 'one minute'} per line, ` +
            `${Math.round(h.step_hz / 1000)} kHz columns, dB above noise. Newest on top; ` +
            `the signal's time is marked on the right, the frequency by the dashed line.</div>` +
            `<div style="position:relative;">` +
            `<canvas id="ssHistCanvas" style="width:100%;height:220px;image-rendering:pixelated;background:#222;"></canvas>` +
            `<canvas id="ssHistOverlay" style="position:absolute;left:0;top:0;width:100%;height:220px;"></canvas></div>` +
            `<div class="d-flex justify-content-between text-muted" style="font-size:0.8em;">` +
            `<span>${fMin.toFixed(3)}</span><span>${(freq / 1e6).toFixed(3)} MHz</span><span>${fMax.toFixed(3)}</span></div>` +
            `<div style="height:170px;" class="mt-2"><canvas id="ssProfile"></canvas></div>`;
        const [lo, hi] = range(h.cells, 0.05, 0.995);
        heatmap($('ssHistCanvas'), h.cells, Math.min(lo, 0), Math.max(hi, 6));
        // Overlay: frequency line, signal time bar, sonde markers.
        const ov = $('ssHistOverlay');
        const W = ov.clientWidth || 600, H = ov.clientHeight || 220;
        ov.width = W; ov.height = H;
        const ctx = ov.getContext('2d');
        const n = h.times.length;
        const tTop = h.times[n - 1], tBot = h.times[0];
        const yOf = t => n <= 1 ? H / 2 : H * (tTop - t) / Math.max(1, tTop - tBot) ;
        const xOf = fhz => W * (fhz - h.f0_hz) / (h.columns * h.step_hz);
        ctx.setLineDash([4, 4]); ctx.strokeStyle = 'rgba(255,255,255,0.7)';
        ctx.beginPath(); ctx.moveTo(xOf(freq), 0); ctx.lineTo(xOf(freq), H); ctx.stroke();
        ctx.setLineDash([]);
        ctx.fillStyle = 'rgba(255,43,214,0.9)';
        const y1 = yOf(Math.min(h.signal_t1, tTop)), y0 = yOf(Math.max(h.signal_t0, tBot));
        ctx.fillRect(W - 5, Math.min(y0, y1), 5, Math.max(2, Math.abs(y0 - y1)));
        ctx.font = '11px sans-serif';
        const seen = {};
        (h.markers || []).forEach(m => {
            const key = m.serial;
            ctx.fillStyle = 'rgba(255,43,214,0.8)';
            ctx.fillRect(xOf(m.freq_hz) - 1, yOf(m.t), 3, 3);
            if (!seen[key]) {
                seen[key] = 1;
                ctx.fillText(`${m.type} ${m.serial}`, Math.min(W - 120, xOf(m.freq_hz) + 4), Math.max(10, yOf(m.t)));
            }
        });
        const xs = h.profile.map((_, i) => (h.f0_hz + (i + 0.5) * h.step_hz) / 1e6);
        chart('ssProfile', lineCfg('MHz', 'dB above noise', [
            { label: 'mean while on', data: xs.map((x, i) => ({ x, y: h.profile[i] })), borderColor: '#0d6efd', spanGaps: true },
            { label: 'peak', data: xs.map((x, i) => ({ x, y: h.peak[i] })), borderColor: '#dc3545', spanGaps: true },
        ], null, fMin, fMax));
    }

    // --- live ---
    function showLive(list, freq) {
        const box = $('ssLive');
        if (!list || !list.length) {
            box.innerHTML = '<div class="text-muted">No SDR has this frequency in view right now ' +
                '(band sweep: another segment is being scanned).</div>';
            if (state.charts.ssLiveChart) { state.charts.ssLiveChart.destroy(); delete state.charts.ssLiveChart; }
            return;
        }
        if (!$('ssLiveChart')) {
            box.innerHTML = '<div class="text-muted mb-1" id="ssLiveInfo"></div>' +
                '<div style="height:200px;"><canvas id="ssLiveChart"></canvas></div>';
        }
        const colors = ['#198754', '#6f42c1', '#fd7e14', '#0dcaf0'];
        const ds = list.map((l, k) => ({
            label: l.receiver, borderColor: colors[k % colors.length],
            data: l.freqs_mhz.map((x, i) => ({ x, y: l.power_db[i] })),
        }));
        const l0 = list[0];
        if (l0.noise_floor != null) {
            const xs = l0.freqs_mhz;
            ds.push({ label: 'noise floor', borderColor: '#adb5bd', borderDash: [4, 4],
                      data: [{ x: xs[0], y: l0.noise_floor }, { x: xs[xs.length - 1], y: l0.noise_floor }] });
            if (l0.threshold_db != null) {
                ds.push({ label: 'scan threshold', borderColor: '#ffc107', borderDash: [2, 3],
                          data: [{ x: xs[0], y: l0.noise_floor + l0.threshold_db },
                                 { x: xs[xs.length - 1], y: l0.noise_floor + l0.threshold_db }] });
            }
        }
        const chans = list.flatMap(l => (l.channels || []).map(c => `${c.freq_mhz.toFixed(3)} (SNR ${c.snr_db.toFixed(1)} dB)`));
        $('ssLiveInfo').textContent = `Live owxrx spectrum, ±100 kHz, ~${Math.round((l0.freqs_mhz[1] - l0.freqs_mhz[0]) * 1e6) || '?'} Hz bins, ` +
            `refreshed every 2 s. ` + (chans.length ? `Open channels: ${chans.join(', ')}` : 'No owxrx channel open here.');
        const c = state.charts.ssLiveChart;
        if (c) {
            c.data.datasets = ds;
            c.update('none');
        } else {
            chart('ssLiveChart', lineCfg('MHz', 'dB', ds, {
                plugins: { legend: { display: true, labels: { boxWidth: 12 } } },
            }, (freq - 100000) / 1e6, (freq + 100000) / 1e6));
        }
    }

    async function pollLive() {
        const r = state.req;
        if (!r) { return; }
        try {
            const d = await fetch(`/api/analysis/signal_spectrum?freq_hz=${r.freq_hz}&first=${r.first}&last=${r.last}`)
                .then(x => x.json());
            if (state.req === r) { showLive(d.live, r.freq_hz); }
        } catch (e) { /* keep the last one */ }
    }

    // --- IQ recording ---
    function showRecList(recs, freq, liveNow, preferred) {
        const box = $('ssIqPick');
        if (!recs.length) {
            box.innerHTML = '<span class="text-muted">No IQ recording of this signal.</span>' +
                (liveNow ? ' <button class="btn btn-sm btn-outline-danger ms-2" id="ssRecNow">' +
                    '<i class="bi bi-record-fill"></i> Record 15 min now</button><span id="ssRecMsg" class="ms-2 text-muted"></span>' : '');
            $('ssIq').innerHTML = '';
            const b = $('ssRecNow');
            if (b) {
                b.addEventListener('click', async () => {
                    const x = await fetch('/api/iq/record', {
                        method: 'POST', headers: { 'Content-Type': 'application/json' },
                        body: JSON.stringify({ freq_mhz: freq / 1e6, seconds: 900 }),
                    }).then(y => y.json());
                    $('ssRecMsg').textContent = x.success ? 'Recording; it appears under IQ recordings when it ends.'
                        : (x.message || 'failed');
                });
            }
            return;
        }
        box.innerHTML = '<select class="form-select form-select-sm" id="ssIqSel" style="width:auto;display:inline-block;">' +
            recs.map(r => `<option value="${esc(r.name)}">${utc(r.start)} UTC, ${(r.freq_hz / 1e6).toFixed(3)} MHz, ` +
                `${Math.round(r.duration_s || 0)} s, ${esc(r.device || '')}, ${esc(r.reason || '')}</option>`).join('') +
            '</select>';
        const sel = $('ssIqSel');
        if (preferred && recs.some(r => r.name === preferred)) { sel.value = preferred; }
        sel.addEventListener('change', () => loadIq(sel.value));
        loadIq(sel.value);
    }

    async function loadIq(name) {
        const box = $('ssIq');
        box.innerHTML = '<div class="text-muted">Working out the spectrum of the recording...</div>';
        let d;
        try {
            d = await fetch(`/api/iq/spectrum/${encodeURIComponent(name)}`).then(x => x.json());
        } catch (e) {
            box.innerHTML = `<div class="text-danger">Failed: ${esc(e)}</div>`;
            return;
        }
        if (d.error) { box.innerHTML = `<div class="text-danger">${esc(d.error)}</div>`; return; }
        const tones = d.audio_tones_hz || [];
        const hints = TONE_HINTS.filter(h => h.tones.every(t => tones.some(x => Math.abs(x - t) <= 150))).map(h => h.text);
        box.innerHTML =
            `<div class="mb-1">Strongest line ${(d.peak_offset_hz / 1000).toFixed(1)} kHz from the channel centre, ` +
            `occupied bandwidth (99 %) ${d.occupied_hz != null ? (d.occupied_hz / 1000).toFixed(1) + ' kHz' : '-'}, ` +
            `${d.duration_s} s at ${Math.round(d.rate / 1000)} kS/s, ${d.bin_hz.toFixed(0)} Hz bins.</div>` +
            `<div style="height:200px;"><canvas id="ssPsd"></canvas></div>` +
            `<div class="text-muted mt-2 mb-1">Spectrogram of the whole recording (${d.seconds_per_line} s per line, newest on top)</div>` +
            `<canvas id="ssSpecgram" style="width:100%;height:200px;image-rendering:pixelated;background:#222;"></canvas>` +
            `<div class="d-flex justify-content-between text-muted" style="font-size:0.8em;">` +
            `<span>${(d.freqs_hz[0] / 1000).toFixed(0)} kHz</span><span>0</span>` +
            `<span>+${(-d.freqs_hz[0] / 1000).toFixed(0)} kHz</span></div>` +
            `<div class="text-muted mt-2 mb-1">FM discriminator output (the modulation)` +
            `${tones.length ? `: tones at ${tones.join(', ')} Hz` : ''}` +
            `${hints.length ? ` <span class="badge bg-info text-dark">${esc(hints.join('; '))}</span>` : ''}</div>` +
            `<div style="height:180px;"><canvas id="ssAudio"></canvas></div>`;
        chart('ssPsd', lineCfg('kHz from channel centre', 'dB (SDR full scale)', [
            { label: 'average spectrum', borderColor: '#0d6efd',
              data: d.freqs_hz.map((f, i) => ({ x: f / 1000, y: d.psd_db[i] })) },
        ], null, d.freqs_hz[0] / 1000, -d.freqs_hz[0] / 1000));
        const [lo, hi] = range(d.spectrogram, 0.2, 0.999);
        heatmap($('ssSpecgram'), d.spectrogram, lo, hi);
        if (d.audio_freqs_hz) {
            chart('ssAudio', lineCfg('Hz', 'dB', [
                { label: 'discriminator spectrum', borderColor: '#198754',
                  data: d.audio_freqs_hz.map((f, i) => ({ x: f, y: d.audio_db[i] })) },
            ], null, 0, d.audio_freqs_hz[d.audio_freqs_hz.length - 1]));
        }
    }

    async function open(opts) {
        const now = Date.now() / 1000;
        const req = {
            freq_hz: Math.round(opts.freq_hz),
            last: Math.round(opts.last || now),
            first: Math.round(opts.first || (opts.last || now) - 3600),
        };
        state.req = req;
        $('ssTitle').textContent = `Signal ${(req.freq_hz / 1e6).toFixed(3)} MHz`;
        $('ssSub').textContent = `${utc(req.first)} to ${utc(req.last)} UTC`;
        $('ssHistory').innerHTML = $('ssLive').innerHTML = '<div class="text-muted">Loading...</div>';
        $('ssIqPick').innerHTML = ''; $('ssIq').innerHTML = '';
        bootstrap.Modal.getOrCreateInstance($('signalSpectrumModal')).show();
        let d;
        try {
            d = await fetch(`/api/analysis/signal_spectrum?freq_hz=${req.freq_hz}&first=${req.first}&last=${req.last}`)
                .then(x => x.json());
        } catch (e) {
            $('ssHistory').innerHTML = `<div class="text-danger">Not available: ${esc(e)}</div>`;
            return;
        }
        if (state.req !== req) { return; }
        if (d.error) { $('ssHistory').innerHTML = `<div class="text-danger">${esc(d.error)}</div>`; return; }
        showLive(d.live, req.freq_hz);
        showHistory(d.history, req.freq_hz);
        let recs = d.recordings || [];
        if (opts.recording && !recs.some(r => r.name === opts.recording.name)) { recs = [opts.recording].concat(recs); }
        showRecList(recs, req.freq_hz, (d.live || []).length > 0, opts.recording && opts.recording.name);
        clearInterval(state.timer);
        state.timer = setInterval(pollLive, 2000);
    }

    function init() {
        const m = $('signalSpectrumModal');
        if (!m) { return; }
        m.addEventListener('hidden.bs.modal', () => {
            clearInterval(state.timer);
            state.timer = null;
            state.req = null;
            Object.values(state.charts).forEach(c => c.destroy());
            state.charts = {};
        });
    }
    init();
    window.owxSignalSpectrum = { open };
})();
