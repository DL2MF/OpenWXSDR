/*
 * OpenWXSDR2 Sondeview sidebar + sonde popup 2.0.18.003
 * 2.0.18.003: battery 0 % at 1.7 V (2.0.18.002: 1.8 V, before: 2.0 V), 100 % at 3.0 V
 * 2.0.17.005: start, burst and last position popups of all tracks in the map.openwx.de card design
 *   (startPopup / burstPopup / endPopup, LATEST section, Track / GPX / Statistics), burst marker as
 *   red ring (burstIcon, burstPoint: highest point once 300 m below it), trackMarkers for logfile tracks.
 * 2.0.17.004: Statistics opens the modal for every sonde (in-memory history, else its newest
 *   logfile, index.html openSondeStatistics); logfile sondes always get the button.
 * Port of the OpenWX.de Sondeview sidebar (assets/js/sonde-sidebar.js 1.3.3) and live sonde
 * popup (assets/js/live-ui.js 1.5.0), plain JS for Bootstrap 5 / Bootstrap Icons (no jQuery).
 *
 * Left sliding sidebar: one compact row per sonde (serial, type label, altitude and a small
 * flight profile). A click on a row centres the map on the sonde and opens its details
 * (OpenWX.de order) with action buttons. Live sondes come from /api/sondes (index.html
 * updateData -> updateSondesList -> owxSondeSidebar.update), sondes loaded from logfiles
 * from the inactive list (updateInactiveSondesList -> owxSondeSidebar.setInactive).
 * Flight profile: /api/sondes 'profile' = [[epoch_s, alt_m], ...] (max. 60 points).
 *
 * Settings (index.html, from config.yaml webui.left_sidebar): window.OWX_SIDEBAR = {left, callsign, zoom}
 * Copyright (C) 2026 by Meinhard F. Guenther, DL2MF - OpenWX.de, GPL v2+
 */
(function () {
    'use strict';

    const CFG = window.OWX_SIDEBAR || {};
    const ZOOM = CFG.zoom || 12;
    const QUIET_MS = 60000;              // live sonde without a frame for 60 s = grey
    const TYPE_COLORS = {RS41: '#3f84dd', RS92: '#4DA6FF', DFM: '#4facfe', M10: '#43e97b', M20: '#fa709a',
                         iMet: '#feca57', LMS6: '#ff6b6b', MRZ: '#4ecdc4'};

    const api = {version: '2.0.18.003', selected: '', items: []};
    window.owxSondeSidebar = api;

    let live = [];          // latest /api/sondes list
    let inactive = [];      // sondes loaded from logfiles
    let rowsKey = '';
    let highlight = null;
    let sortMode = 'list';
    try { if (localStorage.getItem('owxSondeSort') === 'recent') sortMode = 'recent'; } catch (e) { /* private mode */ }

    // ---------- helpers ----------
    function esc(v) {
        return String(v === undefined || v === null ? '' : v).replace(/[&<>"']/g, c =>
            ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#039;'}[c]));
    }
    function jsq(v) { return String(v == null ? '' : v).replace(/\\/g, '\\\\').replace(/'/g, "\\'"); }
    function num(v) { const n = parseFloat(v); return isFinite(n) ? n : null; }
    function pad(n) { return (n < 10 ? '0' : '') + n; }
    function base(t) {
        const s = String(t || '').toUpperCase();
        if (s.startsWith('RS41')) return 'RS41';
        if (s.startsWith('RS92')) return 'RS92';
        if (/^(DFM|PS-?15)/.test(s)) return 'DFM';
        if (s.startsWith('M20')) return 'M20';
        if (s.startsWith('M10')) return 'M10';
        if (s.startsWith('IMET')) return 'iMet';
        if (s.startsWith('LMS')) return 'LMS6';
        if (/^(MRZ|ME)/.test(s)) return 'MRZ';
        return s;
    }
    function typeLabel(s) {
        let l = (s && s.subtype) ? String(s.subtype) : String((s && s.type) || '');
        if (l.indexOf(':') >= 0) l = l.split(':').pop();
        return l || 'unknown';
    }
    function typeColor(s) {
        return TYPE_COLORS[base(s && s.type)] || TYPE_COLORS[base(typeLabel(s))] || '#6c757d';
    }
    function badge(s, big) {
        return '<span class="owx-sb-badge' + (big ? ' owx-sb-badge-big' : '') + '" style="background:' + typeColor(s) + '">' +
               esc(typeLabel(s)) + '</span>';
    }
    function displayId(id) {
        id = String(id || '');
        if (id.indexOf('IMS100-') === 0) return id.substring(7);
        if (/^(M10|M20)-/.test(id)) return id.substring(4);
        return id;
    }
    function recvMs(s) {
        const t = Date.parse(s.reception_time || s.timestamp || s.lastUpdate || '');
        return isNaN(t) ? 0 : t;
    }
    function localTime(ms) {
        const d = new Date(ms);
        return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' +
               pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
    }
    function utcTime(iso) {
        const t = Date.parse(iso || '');
        return isNaN(t) ? '' : new Date(t).toISOString().slice(0, 19).replace('T', ' ') + 'Z';
    }
    function agoS(ms) { return ms ? Math.max(0, Math.round((Date.now() - ms) / 1000)) : null; }
    function ageText(s) {
        if (s === null) return '-';
        if (s < 120) return s + ' s';
        if (s < 7200) return Math.round(s / 60) + ' min';
        return Math.round(s / 3600) + ' h';
    }
    function ageClass(s) { return s === null ? 'old' : (s < 10 ? 'live' : (s < 30 ? 'recent' : (s < 120 ? 'delayed' : 'old'))); }
    function hms(sec) {
        sec = Math.max(0, Math.round(sec));
        return Math.floor(sec / 3600) + ':' + pad(Math.floor(sec % 3600 / 60)) + ':' + pad(sec % 60);
    }
    function cardinal(deg) {
        const d = ['N', 'NNE', 'NE', 'ENE', 'E', 'ESE', 'SE', 'SSE', 'S', 'SSW', 'SW', 'WSW', 'W', 'WNW', 'NW', 'NNW'];
        return d[Math.round(((deg % 360) + 360) % 360 / 22.5) % 16];
    }
    function burstText(bt) {
        if (bt === undefined || bt === null || !isFinite(bt) || bt < 0 || bt >= 65535) return null;
        return hms(bt);
    }
    function look(s) { return typeof computeLook === 'function' ? computeLook(s) : null; }
    function flightTime(s) {
        const a = Date.parse((s.first_frame && s.first_frame.timestamp) || ''), b = Date.parse(s.timestamp || '');
        if (!isNaN(a) && !isNaN(b) && b > a) return hms((b - a) / 1000);
        const p = s.profile;
        if (p && p.length > 1) return hms(p[p.length - 1][0] - p[0][0]);
        return null;
    }
    function hasMap() { return typeof map !== 'undefined' && map && map.setView; }

    // profile [[epoch_s, alt]] from logfile frames (timestamp, alt), max. 60 points
    api.profileFromFrames = function (frames) {
        const pts = (frames || []).map(f => [Math.round(Date.parse(f.timestamp || f.time || '') / 1000), num(f.alt)])
            .filter(p => isFinite(p[0]) && p[1] !== null);
        if (pts.length <= 60) return pts;
        const out = [], step = (pts.length - 1) / 59;
        for (let i = 0; i < 60; i++) out.push(pts[Math.round(i * step)]);
        return out;
    };

    // ---------- items ----------
    function collect() {
        const now = Date.now(), seen = {};
        let list = live.map(s => {
            seen[s.serial] = true;
            const t = recvMs(s);
            return {id: String(s.serial), s: s, state: t && now - t > QUIET_MS ? 'quiet' : 'live', t: t};
        });
        if (sortMode === 'recent') list.sort((a, b) => b.t - a.t);
        const old = inactive.filter(s => s && s.serial && !seen[s.serial]).map(s => {
            const ll = s.lastPosition || {};
            const x = Object.assign({}, s);
            if (x.lat == null && ll.lat != null) { x.lat = ll.lat; x.lon = ll.lon; }
            if (!x.timestamp && s.lastUpdate) x.timestamp = s.lastUpdate;
            return {id: String(s.serial), s: x, state: 'landed', t: recvMs(x)};
        });
        return list.concat(old);
    }
    function filtered(list) {
        const q = String((document.getElementById('owxSbFilter') || {}).value || '').trim().toLowerCase();
        if (!q) return list;
        return list.filter(it => it.id === api.selected ||
            (it.id + ' ' + displayId(it.id) + ' ' + typeLabel(it.s) + ' ' + (it.s.frequency || '')).toLowerCase().indexOf(q) >= 0);
    }
    function itemById(id) { return collect().find(it => it.id === id) || null; }

    // ---------- flight profile ----------
    function series(it) {
        const p = (it.s.profile || []).filter(q => q && q.length > 1 && q[1] !== null);
        return p;
    }
    function maxAlt(it) {
        let m = null;
        series(it).forEach(q => { if (m === null || q[1] > m) m = q[1]; });
        return m;
    }
    function sparkSvg(it) {
        const W = 84, H = 28, pts = series(it);
        if (pts.length < 2) {
            return '<svg class="owx-sb-spark" width="' + W + '" height="' + H + '" viewBox="0 0 ' + W + ' ' + H + '">' +
                   '<line x1="0" y1="' + (H - 1) + '" x2="' + W + '" y2="' + (H - 1) + '" class="owx-sb-spark-none"/></svg>';
        }
        const t0 = pts[0][0], t1 = pts[pts.length - 1][0];
        let aMax = 0;
        pts.forEach(q => { if (q[1] > aMax) aMax = q[1]; });
        const dt = Math.max(1, t1 - t0), da = Math.max(1000, aMax);
        const line = pts.map(q => ((q[0] - t0) / dt * W).toFixed(1) + ',' + (H - 1 - Math.max(0, q[1]) / da * (H - 3)).toFixed(1));
        return '<svg class="owx-sb-spark owx-sb-spark-' + it.state + '" width="' + W + '" height="' + H + '" viewBox="0 0 ' + W + ' ' + H +
               '" preserveAspectRatio="none"><polygon points="0,' + H + ' ' + line.join(' ') + ' ' + W + ',' + H + '"/>' +
               '<polyline points="' + line.join(' ') + '"/></svg>';
    }

    // ---------- detail tiles ----------
    function satBars(n) {
        const cls = n >= 7 ? 'good' : (n >= 4 ? 'fair' : 'poor');
        let h = '';
        for (let i = 1; i <= 12; i++) h += '<i class="' + (i <= n ? 'on' : '') + '" style="height:' + (4 + i) + 'px"></i>';
        return '<span class="owx-sb-sats owx-sb-' + cls + '">' + h + '</span> <span class="owx-sb-num">' + n + '</span>';
    }
    // 3 V batteries (RS41 2xAA, DFM, M10/M20): 1.7 V empty (2 lithium cells in
    // series; long flights still transmit at 1.8-1.9 V), 3.0 V and more full
    function battery(v) {
        const pct = Math.max(0, Math.min(100, Math.round((v - 1.7) / 1.3 * 100)));
        const cls = pct >= 50 ? 'good' : (pct >= 20 ? 'fair' : 'poor');
        return '<span class="owx-sb-batt owx-sb-' + cls + '" title="' + v.toFixed(2) + ' V (3 V battery)"><span style="width:' + pct +
               '%"></span></span> <span class="owx-sb-num">' + pct + ' %</span>';
    }
    function field(val, label, icon, wide) {
        return '<div class="owx-sb-f' + (wide ? ' owx-sb-wide' : '') + '"><div class="owx-sb-l">' +
               (icon ? '<i class="bi bi-' + icon + '"></i> ' : '') + esc(label) + '</div><div class="owx-sb-v">' + val + '</div></div>';
    }

    function detailHtml(it) {
        const s = it.s;
        let h = '';
        // 1. datetime, 2. coordinates
        if (it.t) h += field(localTime(it.t) + ' <small>' + ageText(agoS(it.t)) + ' ago</small>', 'Datetime (local)', 'clock', true);
        if (s.lat != null && s.lon != null) {
            h += field('<a href="#" class="owx-sb-center" title="Center map">' + Number(s.lat).toFixed(5) + ', ' +
                       Number(s.lon).toFixed(5) + ' <i class="bi bi-crosshair"></i></a>', 'Coordinates', 'geo-alt', true);
        }
        // 3. altitude, 4. rate V | H
        const alt = num(s.alt), mx = maxAlt(it);
        if (alt !== null) {
            h += field(Math.round(alt) + ' m' + (mx !== null && mx > alt + 1 ? '<small class="owx-sb-2nd">max ' + Math.round(mx) + ' m</small>' : ''),
                       'Altitude', 'arrows-vertical');
        }
        const vv = num(s.vel_v), vh = num(s.vel_h);
        if (vv !== null || vh !== null) {
            h += field((vv !== null ? vv.toFixed(1) + ' m/s' : '-') + '<small class="owx-sb-2nd">' +
                       (vh !== null ? (vh * 3.6).toFixed(1) + ' km/h' : '-') + '</small>', 'Rate V | H', 'speedometer2');
        }
        // 5. sonde type, 6. distance / elevation from this station
        h += field(badge(s, true), 'Sonde type', 'tag');
        const lk = look(s);
        if (lk && lk.distKm != null) {
            h += field(lk.distKm.toFixed(1) + ' km<small class="owx-sb-2nd">elev ' + lk.elevDeg.toFixed(2) + '&deg; az ' +
                       Math.round(lk.azDeg) + '&deg;</small>', 'Distance', 'rulers');
        }
        // 7. frequency, 8. battery indicator
        const freq = num(s.frequency);
        if (freq) h += field(freq.toFixed(3) + ' MHz', 'Frequency', 'broadcast');
        const volt = num(s.battery);
        if (volt) h += field(battery(volt), 'Battery', 'battery-half');
        // 9. pressure, 10. temperature, 11. humidity
        const pres = num(s.pressure);
        if (pres) h += field(pres.toFixed(1) + ' hPa', 'Pressure', 'arrows-collapse');
        const temp = num(s.temp);
        if (temp !== null) h += field(temp.toFixed(1) + ' &deg;C', 'Temperature', 'thermometer-half');
        const hum = num(s.humidity);
        if (hum !== null) h += field(hum.toFixed(1) + ' %', 'Humidity', 'droplet');
        // 12. battery voltage, 13. frame, 14. GNSS, 15. flight time, 16. burst timer
        if (volt) h += field(volt.toFixed(2) + ' V', 'Batt voltage', 'lightning-charge');
        if (s.frame !== undefined && s.frame !== null && s.frame !== 0) h += field(esc(s.frame), 'Frame', 'hash');
        const sat = num(s.sats);
        if (sat) h += field(satBars(Math.round(sat)), 'GNSS used', 'globe');
        const ft = flightTime(s);
        if (ft) h += field(ft, 'Flight time', 'hourglass-split');
        const bt = burstText(s.burst_timer);
        if (bt) h += field(bt, 'Burst timer', 'power');
        if (it.state === 'landed') h += field('Loaded from logfile', 'Status', 'flag', true);
        else if (it.state === 'quiet') h += field('No frame for ' + ageText(agoS(it.t)), 'Status', 'exclamation-triangle', true);

        // 17. received via (this station)
        let rx = '';
        if (it.state !== 'landed') {
            const rssi = num(s.rssi), snr = num(s.snr);
            rx = '<div class="owx-sb-rxhead"><i class="bi bi-reception-4"></i> Received via (1)</div>' +
                 '<table class="owx-sb-rx"><thead><tr><th>Gateway</th><th>dB</th><th>MHz</th><th>Age</th></tr></thead><tbody><tr>' +
                 '<td><b>' + esc(CFG.callsign || 'this station') + '</b></td>' +
                 '<td>' + (snr !== null ? snr.toFixed(0) + ' <small>SNR</small>' : (rssi !== null ? rssi.toFixed(0) : '-')) + '</td>' +
                 '<td>' + (freq ? freq.toFixed(4) : '-') + '</td><td>' + ageText(agoS(it.t)) + '</td></tr></tbody></table>';
        }
        return '<div class="owx-sb-fields">' + h + '</div>' + rx;
    }

    function buttonsHtml(it) {
        const id = jsq(it.id), s = it.s;
        let b = '';
        if (it.state !== 'landed') {
            b += '<button type="button" class="btn owx-sb-act" data-act="popup">Popup</button>';
            b += '<button type="button" class="btn owx-sb-act" data-act="stats" title="Sonde statistics">Statistics</button>';
            if (s.lat != null && typeof getPrediction === 'function') b += '<button type="button" class="btn owx-sb-act" data-act="predict" title="Landing prediction">Predict</button>';
        } else {
            b += '<button type="button" class="btn owx-sb-act" data-act="logstats" title="Statistics from the logfile">Statistics</button>';
        }
        if (typeof openExternalUrl === 'function') b += '<button type="button" class="btn owx-sb-act" data-act="external" title="Open on the external map">External</button>';
        if (it.state === 'landed') b += '<button type="button" class="btn owx-sb-act owx-sb-close" data-act="close" title="Remove from the list and map">Close</button>';
        return '<div class="owx-sb-btns" data-id="' + esc(id) + '">' + b + '</div>';
    }

    // ---------- rendering ----------
    function stateIcon(it) {
        const vv = num(it.s.vel_v);
        if (it.state === 'landed') return '<i class="bi bi-flag" title="From logfile"></i>';
        if (vv !== null && vv > 0.5) return '<i class="bi bi-caret-up-fill" title="Ascending"></i>';
        if (vv !== null && vv < -0.5) return '<i class="bi bi-caret-down-fill" title="Descending"></i>';
        return '<i class="bi bi-circle" title="Level"></i>';
    }
    function rowSub(it) {
        const alt = num(it.s.alt);
        return badge(it.s) + (alt !== null ? '<span class="owx-sb-alt">' + Math.round(alt) + ' m</span>' : '');
    }
    function rowClass(it) {
        const dec = it.state === 'live' && it.t && Date.now() - it.t < 10000;
        return 'owx-sb-row owx-sb-' + it.state + (dec ? ' owx-sb-decoding' : '') + (it.id === api.selected ? ' owx-sb-open' : '');
    }
    function rowHtml(it) {
        const open = it.id === api.selected;
        return '<div class="' + rowClass(it) + '" data-id="' + esc(it.id) + '">' +
            '<div class="owx-sb-head">' +
              '<div class="owx-sb-name"><div class="owx-sb-id">' + esc(displayId(it.id)) + '</div>' +
              '<div class="owx-sb-sub">' + rowSub(it) + '</div></div>' +
              '<div class="owx-sb-sparkbox">' + sparkSvg(it) + '</div>' +
              '<div class="owx-sb-state">' + stateIcon(it) + '</div>' +
            '</div>' +
            (open ? '<div class="owx-sb-detail">' + buttonsHtml(it) + '<div class="owx-sb-dbody">' + detailHtml(it) + '</div></div>' : '') +
            '</div>';
    }

    function render() {
        const box = document.getElementById('owxSbList');
        if (!box) return;
        const all = collect();
        if (api.selected && !all.some(it => it.id === api.selected)) { api.selected = ''; clearHighlight(); }
        const list = filtered(all);
        api.items = list;
        const n = all.filter(it => it.state !== 'landed').length;
        const cnt = document.getElementById('owxSbCount');
        if (cnt) { cnt.textContent = list.length; cnt.title = n + ' received, ' + (all.length - n) + ' from logfiles'; }

        const key = list.map(it => it.id + ':' + it.state).join('|') + '#' + api.selected + '#' + sortMode;
        if (key !== rowsKey) {
            rowsKey = key;
            let html = '', grp = '';
            list.forEach(it => {
                const g = it.state === 'landed' ? 'Inactive (logfiles)' : '';
                if (g && g !== grp) { html += '<div class="owx-sb-group">' + g + '</div>'; grp = g; }
                html += rowHtml(it);
            });
            box.innerHTML = list.length ? html :
                '<div class="owx-sb-empty"><i class="bi bi-search"></i>No active radiosondes detected<br><small>Scanning frequencies...</small></div>';
        } else {
            // same rows: refresh values in place (keeps scroll position, hover and focus)
            list.forEach(it => {
                const r = box.querySelector('.owx-sb-row[data-id="' + cssEsc(it.id) + '"]');
                if (!r) return;
                r.className = rowClass(it);
                r.querySelector('.owx-sb-sub').innerHTML = rowSub(it);
                r.querySelector('.owx-sb-sparkbox').innerHTML = sparkSvg(it);
                r.querySelector('.owx-sb-state').innerHTML = stateIcon(it);
                const d = r.querySelector('.owx-sb-dbody');
                if (d) d.innerHTML = detailHtml(it);
            });
        }
        if (api.selected) {
            const sel = list.find(it => it.id === api.selected);
            if (sel) setHighlight(sel);
        }
    }
    function cssEsc(s) { return (window.CSS && CSS.escape) ? CSS.escape(s) : String(s).replace(/(["\\])/g, '\\$1'); }

    function setHighlight(it) {
        if (!hasMap() || it.s.lat == null || it.s.lon == null) return;
        const ll = [it.s.lat, it.s.lon];
        if (!highlight) {
            highlight = L.circleMarker(ll, {radius: 18, color: '#00a0c6', weight: 2, fillColor: '#00a0c6', fillOpacity: 0.15,
                                            interactive: false}).addTo(map);
        } else {
            highlight.setLatLng(ll);
            if (!map.hasLayer(highlight)) highlight.addTo(map);
        }
    }
    function clearHighlight() { if (highlight && hasMap()) map.removeLayer(highlight); }

    // ---------- actions ----------
    function center(it) {
        if (!hasMap() || !it || it.s.lat == null || it.s.lon == null) return;
        map._userPanned = true;          // keep the auto-fit from zooming out again
        map.setView([it.s.lat, it.s.lon], Math.max(map.getZoom(), ZOOM));
    }
    function select(id, opts) {
        opts = opts || {};
        if (api.selected === id && !opts.keep) {         // second click closes the details
            api.selected = '';
            clearHighlight();
            rowsKey = '';
            render();
            return;
        }
        const it = itemById(id);
        if (!it) return;
        api.selected = id;
        rowsKey = '';
        if (!opts.noZoom) center(it);
        render();
        const row = document.querySelector('#owxSbList .owx-sb-row[data-id="' + cssEsc(id) + '"]');
        if (row && row.scrollIntoView) row.scrollIntoView({block: 'nearest'});
    }
    function action(act, id) {
        const it = itemById(id);
        if (!it) return;
        if (act === 'popup') {
            if (typeof sondeMarkers !== 'undefined' && sondeMarkers[id]) { center(it); sondeMarkers[id].openPopup(); }
        } else if (act === 'stats') {
            if (typeof openSondeStatistics === 'function') openSondeStatistics(id);
            else if (typeof showSondeStatistics === 'function') { contextMenuSondeSerial = id; showSondeStatistics(); }
        } else if (act === 'predict') {
            const s = it.s;
            getPrediction(id, s.lat, s.lon, s.alt || 0, s.vel_v || 0, s.type || 'Unknown',
                          s.frequency ? Number(s.frequency).toFixed(3) : '---', s.launchsite || '');
        } else if (act === 'logstats') {
            if (typeof openSondeStatistics === 'function') openSondeStatistics(id, it.s.filename || null);
        } else if (act === 'external') {
            openExternalUrl(id);
        } else if (act === 'close') {
            if (api.selected === id) { api.selected = ''; clearHighlight(); }
            if (typeof removeInactiveSonde === 'function') removeInactiveSonde(id);
        }
    }

    // ---------- show / hide (sliding) ----------
    function sidebarEl() { return document.getElementById('owxSondeSidebar'); }
    api.isVisible = function () { const el = sidebarEl(); return !!el && !el.classList.contains('owx-sb-hidden'); };
    api.toggle = function (show) {
        const el = sidebarEl();
        if (!el) return;
        if (show === undefined) show = el.classList.contains('owx-sb-hidden');
        el.classList.toggle('owx-sb-hidden', !show);
        const btn = document.getElementById('sondeviewBtn');
        if (btn) btn.classList.toggle('active', !!show);
        if (show) { rowsKey = ''; render(); }
        // Leaflet must learn the new map size during and after the slide
        if (hasMap()) { map.invalidateSize(); setTimeout(() => map.invalidateSize(), 380); }
    };

    // ---------- data in ----------
    api.update = function (sondes) { live = sondes || []; if (api.isVisible()) render(); else rowsKey = ''; };
    api.setInactive = function (list) { inactive = list || []; rowsKey = ''; if (api.isVisible()) render(); };
    api.select = function (id) { if (!api.isVisible()) api.toggle(true); select(id, {keep: true}); };
    api.render = render;
    api.sortMode = function () { return sortMode; };
    api.toggleSort = function () {
        sortMode = sortMode === 'recent' ? 'list' : 'recent';
        try { localStorage.setItem('owxSondeSort', sortMode); } catch (e) { /* private mode */ }
        updateSortBtn();
        rowsKey = '';
        render();
    };
    function updateSortBtn() {
        const b = document.getElementById('owxSbSort');
        if (!b) return;
        b.classList.toggle('active', sortMode === 'recent');
        b.title = sortMode === 'recent' ? 'Sort: most recent first (click for list order)' : 'Sort: list order (click for most recent first)';
    }

    // ================= sonde popup (OpenWX.de live popup style) =================
    function ppField(label, value, icon, wide) {
        return '<div class="owx-pp-f' + (wide ? ' owx-pp-wide' : '') + '"><div class="owx-pp-l">' +
               (icon ? '<i class="bi bi-' + icon + '"></i> ' : '') + esc(label) + '</div><div class="owx-pp-v">' + value + '</div></div>';
    }
    function climbHtml(c) {
        if (c === null) return '-';
        const cls = c > 0.5 ? 'up' : (c < -0.5 ? 'down' : 'flat');
        return '<span class="owx-pp-' + cls + '">' + (c > 0 ? '&#9650; ' : (c < 0 ? '&#9660; ' : '')) + c.toFixed(1) + ' m/s</span>';
    }
    function ppHead(s, tag) {
        return '<div class="owx-pp-head" style="border-color:' + typeColor(s) + '">' + badge(s) +
               ' <span class="owx-pp-id">' + esc(displayId(s.serial)) + '</span>' + (tag ? '<span class="owx-pp-tag">' + esc(tag) + '</span>' : '') + '</div>';
    }
    // Live sonde popup. 2.0.16.028 order kept: Frequency first, Position, Altitude, Speed H/V,
    // Heading/Elev, RSSI, SNR, Pressure, Temperature, Humidity, burst timer last.
    api.popup = function (serial, type, data) {
        const s = Object.assign({serial: serial, type: type}, data || {});
        const t = recvMs(s), a = agoS(t);
        const lk = look(s);
        const vv = num(s.vel_v), vh = num(s.vel_h), hd = num(s.heading);
        const rssi = num(s.rssi), snr = num(s.snr), pres = num(s.pressure), temp = num(s.temp), hum = num(s.humidity);
        const freq = num(s.frequency), alt = num(s.alt);
        let f = '';
        f += ppField('Frequency', freq ? freq.toFixed(3) + ' MHz' : '-', 'broadcast');
        f += ppField('Altitude', alt !== null ? '<b>' + Math.round(alt) + ' m</b>' : '-', 'arrows-vertical');
        f += ppField('Position', s.lat != null ? Number(s.lat).toFixed(5) + ' / ' + Number(s.lon).toFixed(5) : '-', 'geo-alt', true);
        f += ppField('Climb', climbHtml(vv), 'graph-up');
        f += ppField('Speed', vh !== null ? (vh * 3.6).toFixed(1) + ' km/h' + (hd !== null ? ' <small>' + cardinal(hd) + '</small>' : '') : '-', 'speedometer2');
        f += ppField('Heading / Elev', (hd !== null ? Math.round(hd) + '&deg;' : '-') + ' / ' + (lk && lk.elevDeg != null ? lk.elevDeg.toFixed(2) + '&deg;' : '-'), 'compass');
        f += ppField('Distance', lk && lk.distKm != null ? lk.distKm.toFixed(1) + ' km' : '-', 'rulers');
        f += ppField('RSSI', rssi !== null ? rssi.toFixed(1) + ' dBm' : '-', 'reception-4');
        f += ppField('SNR', snr !== null ? snr.toFixed(1) + ' dB' : '-', 'soundwave');
        if (pres !== null) f += ppField('Pressure', pres.toFixed(1) + ' hPa', 'arrows-collapse');
        if (temp !== null || hum !== null) {
            f += ppField('Temp / Hum', (temp !== null ? temp.toFixed(1) + ' &deg;C' : '-') + (hum !== null ? ' <small>' + hum.toFixed(1) + ' %</small>' : ''), 'thermometer-half');
        }
        const volt = num(s.battery);
        if (volt) f += ppField('Battery', volt.toFixed(2) + ' V', 'battery-half');
        if (s.frame) f += ppField('Frame', esc(s.frame), 'hash');
        const ft = flightTime(s), bt = burstText(s.burst_timer);
        let f2 = '';
        if (ft) f2 += ppField('Flight time', ft, 'hourglass-split');
        if (bt) f2 += ppField('Burst timer', bt, 'power');
        const id = jsq(serial);
        const btns = '<div class="owx-pp-btns">' +
            '<button type="button" class="btn btn-info btn-sm" onclick="owxSondeSidebar.select(\'' + id + '\')"><i class="bi bi-layout-sidebar-inset"></i> Details</button>' +
            (typeof showSondeStatistics === 'function' ? '<button type="button" class="btn btn-light btn-sm" onclick="owxSondeSidebar.act(\'stats\', \'' + id + '\')"><i class="bi bi-graph-up"></i> Statistics</button>' : '') +
            (typeof getPrediction === 'function' && s.lat != null ? '<button type="button" class="btn btn-light btn-sm" onclick="owxSondeSidebar.act(\'predict\', \'' + id + '\')"><i class="bi bi-pin-map"></i> Predict</button>' : '') +
            (typeof openExternalUrl === 'function' ? '<button type="button" class="btn btn-light btn-sm" onclick="openExternalUrl(\'' + id + '\')"><i class="bi bi-box-arrow-up-right"></i></button>' : '') +
            '</div>';
        return '<div class="owx-pp">' + ppHead(s) +
            '<div class="owx-pp-time"><i class="bi bi-clock"></i> ' + esc(utcTime(s.timestamp || s.reception_time)) +
            ' <span class="owx-pp-age owx-pp-age-' + ageClass(a) + '">' + ageText(a) + '</span></div>' +
            '<div class="owx-pp-grid">' + f + '</div>' +
            (f2 ? '<div class="owx-pp-grid" style="margin-top:4px">' + f2 + '</div>' : '') +
            '<div class="owx-pp-row"><i class="bi bi-broadcast-pin"></i> ' + esc(CFG.callsign || '') + '</div>' +
            btns + '</div>';
    };
    // Small popups (first frame, burst, landing, logfile track end) in the same card style.
    // rows: [[label, value-html, icon, wide], ...]
    api.smallPopup = function (s, tag, time, rows, note) {
        let f = '';
        (rows || []).forEach(r => { f += ppField(r[0], r[1], r[2], r[3]); });
        return '<div class="owx-pp owx-pp-small">' + ppHead(s, tag) +
            (time ? '<div class="owx-pp-time"><i class="bi bi-clock"></i> ' + esc(time) + '</div>' : '') +
            '<div class="owx-pp-grid">' + f + '</div>' +
            (note ? '<div class="owx-pp-row"><i class="bi bi-info-circle"></i> ' + note + '</div>' : '') + '</div>';
    };

    // ================= 2.0.17.005 track popups: start, burst, last position =================
    // Same card design as map.openwx.de (live-ui.js launchPopup / burstPopup / endPopup):
    // tag in the header, 2-column tiles, LATEST section (last altitude + climb, last heard), buttons.
    const BURST_DROP = 300;              // m below the highest point = burst (as map.openwx.de)
    const tracks = {};                   // serial -> {pts: [{lat, lon, alt, time}], s: latest sonde, filename}
    api.setTrack = function (serial, t) {
        const k = String(serial);
        tracks[k] = Object.assign(tracks[k] || {}, t || {});
        return tracks[k];
    };
    api.getTrack = function (serial) { return tracks[String(serial)] || null; };
    // Highest positioned point once the track is BURST_DROP below it, else null.
    api.burstPoint = function (pts) {
        let max = null;
        for (const p of (pts || [])) {
            const a = num(p && p.alt), la = num(p && p.lat), lo = num(p && p.lon);
            if (a === null || la === null || lo === null || !la || !lo || a < -500 || a > 50000) continue;
            if (max === null || a > max.alt) max = {lat: la, lon: lo, alt: a, time: p.time || p.timestamp || '', frame: p.frame};
            else if (a <= max.alt - BURST_DROP) return max;
        }
        return null;
    };
    // Red ring like map.openwx.de (#d9534f, 2 px, 30 % fill)
    api.burstIcon = function () {
        return L.divIcon({className: 'owx-burst-icon', iconSize: [15, 15], iconAnchor: [7.5, 7.5], popupAnchor: [0, -8],
                          html: '<div class="owx-burst-ring"></div>'});
    };
    function tagHtml(kind) {
        if (kind === 'start') return '<span class="owx-pp-tag owx-pp-tag-start"><i class="bi bi-flag-fill"></i> Start</span>';
        if (kind === 'burst') return '<span class="owx-pp-tag owx-pp-tag-burst"><i class="bi bi-asterisk"></i> Burst</span>';
        return '';
    }
    function headHtml(s, kind) {
        return '<div class="owx-pp-head" style="border-color:' + typeColor(s) + '">' + badge(s) +
               ' <span class="owx-pp-id">' + esc(displayId(s.serial)) + '</span>' + tagHtml(kind) + '</div>';
    }
    function posText(lat, lon) {
        return lat != null && lon != null ? Number(lat).toFixed(5) + ' <small>/</small> ' + Number(lon).toFixed(5) : '-';
    }
    function freqText(f) { f = num(f); return f ? f.toFixed(2) + ' MHz' : '-'; }
    function msOf(t) { const v = Date.parse(t || ''); return isNaN(v) ? 0 : v; }
    function agoText(ms) { const a = agoS(ms); return a === null ? '' : ageText(a) + ' ago'; }
    function rx() { return CFG.callsign || ''; }
    function latestHtml(s) {
        const la = num(s.alt), vv = num(s.vel_v), t = recvMs(s), a = agoS(t);
        let f = '';
        if (la !== null) f += ppField('Last altitude', Math.round(la) + ' m' + (vv !== null ? ' ' + climbHtml(vv) : ''), 'arrows-vertical');
        if (t || rx()) f += ppField('Last heard', esc(rx() || '-') + (t ? ' <span class="owx-pp-age owx-pp-age-' + ageClass(a) + '">' + ageText(a) + '</span>' : ''), 'clock');
        return f ? '<div class="owx-pp-sub">Latest</div><div class="owx-pp-grid">' + f + '</div>' : '';
    }
    function trackBtns(s, withDetails) {
        const id = jsq(s.serial);
        const known = itemById(String(s.serial));
        return '<div class="owx-pp-btns">' +
            (withDetails && known ? '<button type="button" class="btn btn-info btn-sm" onclick="owxSondeSidebar.select(\'' + id + '\')"><i class="bi bi-layout-sidebar-inset"></i> Details</button>' : '') +
            '<button type="button" class="btn btn-light btn-sm" onclick="owxSondeSidebar.fitTrack(\'' + id + '\')"><i class="bi bi-map"></i> Track</button>' +
            '<button type="button" class="btn btn-light btn-sm" onclick="owxSondeSidebar.gpx(\'' + id + '\')"><i class="bi bi-download"></i> GPX</button>' +
            '<button type="button" class="btn btn-light btn-sm" onclick="owxSondeSidebar.trackStats(\'' + id + '\')"><i class="bi bi-bar-chart-line"></i> Statistics</button>' +
            '</div>';
    }
    function sondeOf(serial, s) {
        const t = tracks[String(serial)] || {};
        return Object.assign({serial: serial}, t.s || {}, s || {});
    }
    // Start (first positioned frame) popup. ff = {lat, lon, alt, time, frame, frequency}
    api.startPopup = function (serial, ff, sIn) {
        const s = sondeOf(serial, sIn); ff = ff || {};
        const t0 = ff.time || (s.first_frame && s.first_frame.timestamp) || '';
        let f = '';
        f += ppField('First altitude', num(ff.alt) !== null ? '<b>' + Math.round(num(ff.alt)) + ' m</b>' : '-', 'flag');
        f += ppField('First frame', ff.frame != null && ff.frame !== '' ? esc(ff.frame) : '-', 'hash');
        f += ppField('First RX', esc(rx() || '-'), 'broadcast-pin');
        f += ppField('Frequency', freqText(ff.frequency || s.frequency), 'reception-4');
        f += ppField('Position', posText(ff.lat, ff.lon), 'geo-alt');
        const ft = flightTime(Object.assign({}, s, {first_frame: {timestamp: t0}}));
        if (ft) f += ppField('Flight time', ft, 'hourglass-split');
        return '<div class="owx-pp owx-pp-track owx-pp-start">' + headHtml(s, 'start') +
            '<div class="owx-pp-time"><i class="bi bi-rocket-takeoff"></i> ' + esc(utcText(t0) || '-') +
            (msOf(t0) ? ' <span class="owx-pp-age owx-pp-age-old">' + agoText(msOf(t0)) + '</span>' : '') + '</div>' +
            '<div class="owx-pp-grid">' + f + '</div>' + latestHtml(s) + trackBtns(s, false) + '</div>';
    };
    // Burst popup. b = {lat, lon, alt, time}
    api.burstPopup = function (serial, b, sIn) {
        const s = sondeOf(serial, sIn); b = b || {};
        const t0 = msOf((s.first_frame && s.first_frame.timestamp) || ''), tb = msOf(b.time);
        const ba = num(b.alt);
        let f = '';
        f += ppField('Burst altitude', ba !== null ? '<b>' + Math.round(ba).toLocaleString('en-US') + ' m</b>' : '-', 'arrow-up');
        if (t0 && tb > t0) f += ppField('Ascent time', hms((tb - t0) / 1000), 'hourglass-split');
        f += ppField('Frequency', freqText(b.frequency || s.frequency), 'reception-4');
        f += ppField('Position', posText(b.lat, b.lon), 'geo-alt');
        return '<div class="owx-pp owx-pp-track owx-pp-burst">' + headHtml(s, 'burst') +
            '<div class="owx-pp-time"><i class="bi bi-asterisk"></i> ' + esc(utcText(b.time) || '-') +
            (tb ? ' <span class="owx-pp-age owx-pp-age-old">' + agoText(tb) + '</span>' : '') + '</div>' +
            '<div class="owx-pp-grid">' + f + '</div>' + latestHtml(s) + trackBtns(s, false) + '</div>';
    };
    // Last position popup of a track loaded from a logfile (live sondes keep api.popup)
    api.endPopup = function (serial, sIn) {
        const s = sondeOf(serial, sIn);
        const t = recvMs(s), a = agoS(t), flying = a !== null && a < 900;
        const alt = num(s.alt), vv = num(s.vel_v), vh = num(s.vel_h), hd = num(s.heading);
        const temp = num(s.temp), hum = num(s.humidity), pres = num(s.pressure), volt = num(s.battery), sats = parseInt(s.sats, 10);
        let f = '';
        f += ppField('Altitude', alt !== null ? '<b>' + Math.round(alt) + ' m</b>' : '-', 'arrows-vertical');
        f += ppField('Climb', climbHtml(vv), 'graph-up');
        if (vh !== null) f += ppField('Speed', (vh * 3.6).toFixed(1) + ' km/h' + (hd !== null ? ' <small>' + cardinal(hd) + '</small>' : ''), 'speedometer2');
        f += ppField('Frequency', freqText(s.frequency), 'reception-4');
        if ((temp !== null && temp !== 0) || (hum !== null && hum !== 0)) f += ppField('Temp / Hum', (temp !== null ? temp.toFixed(1) + ' &deg;C' : '-') + (hum !== null ? ' <small>' + Math.round(hum) + ' %</small>' : ''), 'thermometer-half');
        if (pres !== null && pres > 0) f += ppField('Pressure', pres.toFixed(1) + ' hPa', 'arrows-collapse');
        if (volt !== null && volt > 0) f += ppField('Battery', volt.toFixed(2) + ' V', 'battery-half');
        if (!isNaN(sats) && sats > 0) f += ppField('GNSS', sats + ' sats', 'crosshair');
        if (s.frame) f += ppField('Frame', esc(s.frame), 'hash');
        f += ppField('Position', posText(s.lat, s.lon), 'geo-alt');
        const ft = flightTime(s);
        if (ft) f += ppField('Flight time', ft, 'hourglass-split');
        return '<div class="owx-pp owx-pp-track owx-pp-end">' + headHtml(s, '') +
            '<div class="owx-pp-time"><i class="bi bi-clock"></i> ' + esc(utcText(s.timestamp || s.reception_time) || '-') +
            (flying ? ' <span class="owx-pp-age owx-pp-age-' + ageClass(a) + '">' + ageText(a) + '</span>' : ' <span class="owx-pp-age owx-pp-age-old">last position</span>') + '</div>' +
            '<div class="owx-pp-grid">' + f + '</div>' +
            (rx() ? '<div class="owx-pp-row"><i class="bi bi-broadcast-pin"></i> ' + esc(rx()) + '</div>' : '') +
            trackBtns(s, true) + '</div>';
    };
    function utcText(t) { const u = utcTime(t); return u ? u.replace(/Z$/, ' UTC') : ''; }
    // Track: fit the map to the track
    api.fitTrack = function (serial) {
        if (!hasMap()) return;
        const t = tracks[String(serial)];
        const ll = t && t.pts ? t.pts.filter(p => p.lat != null && p.lon != null).map(p => [p.lat, p.lon]) : [];
        if (!ll.length) return;
        map.closePopup();
        map._userPanned = true;
        map.fitBounds(L.latLngBounds(ll).pad(0.1));
    };
    // Statistics: live data or the track's logfile
    api.trackStats = function (serial) {
        const t = tracks[String(serial)] || {};
        if (hasMap()) map.closePopup();
        if (typeof openSondeStatistics === 'function') openSondeStatistics(String(serial), t.filename || null);
    };
    // GPX of the track (live sondes: full telemetry from /api/sonde/<serial>)
    api.gpx = async function (serial) {
        const t = tracks[String(serial)] || {};
        let pts = (t.pts || []).filter(p => p.lat != null && p.lon != null);
        if (!t.filename) {
            try {
                const r = await fetch('/api/sonde/' + encodeURIComponent(serial));
                if (r.ok) {
                    const d = await r.json();
                    const tp = (d.telemetry || []).filter(p => p.lat && p.lon)
                        .map(p => ({lat: p.lat, lon: p.lon, alt: p.alt, time: p.timestamp}));
                    if (tp.length) pts = tp;
                }
            } catch (e) { /* use the points on the map */ }
        }
        if (!pts.length) { alert('No track points for ' + serial); return; }
        const xe = v => String(v).replace(/[<>&"]/g, c => ({'<': '&lt;', '>': '&gt;', '&': '&amp;', '"': '&quot;'}[c]));
        const seg = pts.map(p => '      <trkpt lat="' + p.lat + '" lon="' + p.lon + '">' +
            (num(p.alt) !== null ? '<ele>' + num(p.alt) + '</ele>' : '') + (p.time ? '<time>' + xe(p.time) + '</time>' : '') + '</trkpt>').join('\n');
        const gpx = '<?xml version="1.0" encoding="UTF-8"?>\n<gpx version="1.1" creator="OpenWXSDR" xmlns="http://www.topografix.com/GPX/1/1">\n' +
            '  <trk>\n    <name>' + xe(serial) + '</name>\n    <trkseg>\n' + seg + '\n    </trkseg>\n  </trk>\n</gpx>\n';
        const url = URL.createObjectURL(new Blob([gpx], {type: 'application/gpx+xml'}));
        const a = document.createElement('a');
        a.href = url;
        a.download = (t.filename ? String(t.filename).replace(/\.log$/, '') : String(serial)) + '.gpx';
        document.body.appendChild(a);
        a.click();
        document.body.removeChild(a);
        setTimeout(() => URL.revokeObjectURL(url), 1000);
    };
    // Sonde logfile text -> positioned frames with all logged values (2.0.17.005, for the track popups)
    api.parseLog = function (text) {
        const out = [];
        let cur = null;
        const flush = () => {
            if (cur && cur.lat != null && cur.lon != null && (cur.alt == null || (cur.alt >= -500 && cur.alt <= 50000))) out.push(cur);
        };
        const val = (line, re) => { const m = line.match(re); return m ? parseFloat(m[1]) : null; };
        String(text || '').split('\n').forEach(line => {
            const fm = line.match(/^Frame\s+(\d+)\s+-\s+(\S+)/);
            if (fm) { flush(); cur = {frame: parseInt(fm[1], 10), time: fm[2]}; return; }
            if (!cur) return;
            let m;
            if ((m = line.match(/^\s+Type:\s*(\S+)/))) cur.type = m[1];
            else if ((m = line.match(/Position:\s*(-?[\d.]+),\s*(-?[\d.]+)/))) { cur.lat = parseFloat(m[1]); cur.lon = parseFloat(m[2]); }
            else if ((m = line.match(/Altitude:\s*(-?[\d.]+)\s*m/))) cur.alt = parseFloat(m[1]);
            else if ((m = line.match(/Velocity H\/V:\s*(-?[\d.]+)\/(-?[\d.]+|N\/A)/))) {
                cur.vel_h = parseFloat(m[1]); cur.vel_v = m[2] === 'N/A' ? null : parseFloat(m[2]);
            }
            else if (/Heading:/.test(line)) cur.heading = val(line, /Heading:\s*(-?[\d.]+)/);
            else if (/Frequency:/.test(line)) cur.frequency = val(line, /Frequency:\s*([\d.]+)/);
            else if (/RSSI:/.test(line)) cur.rssi = val(line, /RSSI:\s*(-?[\d.]+)/);
            else if (/SNR:/.test(line)) cur.snr = val(line, /SNR:\s*(-?[\d.]+)/);
            else if (/Satellites:/.test(line)) cur.sats = val(line, /Satellites:\s*(\d+)/);
            else if (/Battery:/.test(line)) cur.battery = val(line, /Battery:\s*([\d.]+)/);
            else if (/Temperature:/.test(line)) cur.temp = val(line, /Temperature:\s*(-?[\d.]+)/);
            else if (/Humidity:/.test(line)) cur.humidity = val(line, /Humidity:\s*(-?[\d.]+)/);
            else if (/Pressure:/.test(line)) cur.pressure = val(line, /Pressure:\s*(-?[\d.]+)/);
        });
        flush();
        return out;
    };
    // Last logged values as a sonde record (latest non-empty value of each field, like /api/sondes)
    api.lastRecord = function (serial, pts) {
        const s = {serial: serial};
        const keys = ['type', 'lat', 'lon', 'alt', 'vel_h', 'vel_v', 'heading', 'frequency', 'rssi', 'snr', 'sats',
                      'battery', 'temp', 'humidity', 'pressure'];
        const tail = (pts || []).slice(-600);
        keys.forEach(k => { for (let i = tail.length - 1; i >= 0; i--) { const v = tail[i][k]; if (v !== undefined && v !== null) { s[k] = v; break; } } });
        const last = tail[tail.length - 1], first = (pts || [])[0];
        if (last) { s.lat = last.lat; s.lon = last.lon; s.alt = last.alt; s.timestamp = last.time; s.frame = last.frame; }
        if (first) s.first_frame = {timestamp: first.time};
        return s;
    };
    // Start, burst and last position markers for a track loaded from a logfile.
    // pts [{lat, lon, alt, time, ...}], s = last record (sonde fields), opts.startIcon / endIcon / filename / layer
    // Returns {start, burst, end} markers (burst null while no burst is in the track).
    api.trackMarkers = function (serial, pts, s, opts) {
        opts = opts || {};
        pts = (pts || []).filter(p => p && p.lat != null && p.lon != null);
        if (!pts.length || !hasMap()) return {start: null, burst: null, end: null};
        const first = pts[0], last = pts[pts.length - 1];
        const sonde = Object.assign(api.lastRecord(serial, pts), s || {});
        api.setTrack(serial, {pts: pts, s: sonde, filename: opts.filename || null});
        const ff = {lat: first.lat, lon: first.lon, alt: first.alt, time: first.time, frame: first.frame, frequency: first.frequency};
        const out = {}, layer = opts.layer || map;
        out.start = L.marker([first.lat, first.lon], opts.startIcon ? {icon: opts.startIcon} : {}).addTo(layer)
            .bindPopup(() => api.startPopup(serial, ff), api.popupOptions);
        const b = api.burstPoint(pts);
        out.burst = b ? L.marker([b.lat, b.lon], {icon: api.burstIcon(), zIndexOffset: 500,
                                                 title: displayId(serial) + ' - Burst ' + Math.round(b.alt) + ' m'}).addTo(layer)
            .bindPopup(() => api.burstPopup(serial, b), api.popupOptions) : null;
        out.end = L.marker([last.lat, last.lon], opts.endIcon ? {icon: opts.endIcon} : {}).addTo(layer)
            .bindPopup(() => api.endPopup(serial), api.popupOptions);
        return out;
    };
    api.popupOptions = {className: 'owx-pp-popup', maxWidth: 320, minWidth: 200};
    api.act = function (act, id) { action(act, id); };
    api.utcTime = utcTime;

    // ---------- init ----------
    function init() {
        const el = sidebarEl();
        if (!el) return;
        updateSortBtn();
        const listEl = document.getElementById('owxSbList');
        listEl.addEventListener('click', e => {
            const a = e.target.closest('.owx-sb-act');
            if (a) { e.stopPropagation(); action(a.getAttribute('data-act'), a.closest('.owx-sb-btns').getAttribute('data-id')); return; }
            const c = e.target.closest('.owx-sb-center');
            if (c) { e.preventDefault(); center(itemById(api.selected)); return; }
            const h = e.target.closest('.owx-sb-head');
            if (h) select(h.closest('.owx-sb-row').getAttribute('data-id'));
        });
        listEl.addEventListener('mouseover', e => {
            if (api.selected) return;
            const r = e.target.closest('.owx-sb-row');
            const it = r && itemById(r.getAttribute('data-id'));
            if (it) setHighlight(it);
        });
        listEl.addEventListener('mouseleave', () => { if (!api.selected) clearHighlight(); });
        const flt = document.getElementById('owxSbFilter');
        if (flt) flt.addEventListener('input', () => { rowsKey = ''; render(); });
        // phones start with the sidebar closed (it covers the map there)
        const show = CFG.left !== false && window.innerWidth > 767;
        api.toggle(show);
        // relative times, ages and the decoding marker once per second while open
        setInterval(() => { if (api.isVisible()) render(); }, 1000);
    }
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init);
    else init();
})();
