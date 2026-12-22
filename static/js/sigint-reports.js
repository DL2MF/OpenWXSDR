/*
 * OpenWXSDR2 Signal Intelligence view: RX reports (2.0.16.019).
 * Data: GET /api/sigint/reports, POST /api/sigint/reports/generate,
 * reports open from /sigint/report/<name>.
 */
(function () {
    'use strict';
    const $ = id => document.getElementById(id);
    if (!$('srTable') || document.body.dataset.sigint !== '1') { return; }

    function esc(s) {
        return String(s == null ? '' : s).replace(/[&<>"']/g,
            c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
    }
    function utc(t) {
        return t ? new Date(t * 1000).toISOString().replace('T', ' ').slice(0, 16) : '';
    }
    let polling = null;

    async function load() {
        let st;
        try {
            st = await (await fetch('/api/sigint/reports')).json();
        } catch (e) {
            $('srTable').innerHTML = '<tr><td colspan="7">Cannot load reports.</td></tr>';
            return;
        }
        let sched = st.enabled
            ? `- automatic ${st.interval}, next ${utc(st.next_due)} UTC`
            : '- automatic reports off (sigint_report: false)';
        if (st.summary_enabled) {
            sched += `; ${st.summary_period}ly summary, next ${utc(st.next_summary_due)} UTC`;
        }
        $('srSchedule').textContent = sched;
        if (!$('srInterval').dataset.set) {
            $('srInterval').value = st.hours === 168 ? 'weekly' : String(st.hours);
            $('srInterval').dataset.set = '1';
        }
        const job = st.job || {};
        if (job.running) {
            $('srMsg').textContent = 'Generating report...';
            $('srGenerate').disabled = true;
            if (!polling) { polling = setInterval(load, 3000); }
        } else {
            $('srGenerate').disabled = false;
            if (polling) {
                clearInterval(polling);
                polling = null;
                $('srMsg').innerHTML = job.error ? `<span class="text-danger">${esc(job.error)}</span>`
                    : (job.file ? `Ready: <a href="/sigint/report/${encodeURIComponent(job.file)}" target="_blank">${esc(job.file)}</a>` : '');
            }
        }
        const rows = (st.reports || []).map(r => {
            const f = encodeURIComponent(r.file);
            const kind = (r.kind === 'summary' ? `<b>${r.period === 'month' ? 'monthly' : 'weekly'} summary</b>`
                : (r.hours === 168 ? 'weekly' : r.hours + ' h')) + (r.manual ? ' (manual)' : '');
            return `<tr><td>${utc(r.start)} - ${utc(r.end)}</td><td>${kind}</td>` +
                `<td><a href="/sigint/report/${f}" target="_blank">${esc(r.headline)}</a></td>` +
                `<td>${r.sondes}</td><td>${r.flagged ? `<span class="badge bg-warning text-dark">${r.flagged}</span>` : 0}</td>` +
                `<td>${r.signals}</td><td><a href="/sigint/report/${f}" target="_blank" title="Open">` +
                `<i class="bi bi-box-arrow-up-right"></i></a> <a href="/sigint/report/${f}?download=1" title="Download">` +
                `<i class="bi bi-download"></i></a></td></tr>`;
        });
        $('srTable').innerHTML = rows.join('') || '<tr><td colspan="7">No reports yet.</td></tr>';
    }

    $('srGenerate').addEventListener('click', async () => {
        $('srGenerate').disabled = true;
        $('srMsg').textContent = 'Generating report...';
        try {
            const r = await (await fetch('/api/sigint/reports/generate', {
                method: 'POST', headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ interval: $('srInterval').value }),
            })).json();
            if (!r.success) { $('srMsg').textContent = r.message || r.error || 'Failed'; }
        } catch (e) {
            $('srMsg').textContent = 'Request failed';
        }
        if (!polling) { polling = setInterval(load, 3000); }
        load();
    });

    load();
    setInterval(() => { if (!polling) { load(); } }, 300000);
})();
