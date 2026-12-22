"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : sondehub_output.py
#  Author : M.F. Guenther, DL2MF - DL2MF@darc.de
#  License: GNU General Public License v2.0 (GPL-2.0)
#
#  This program is free software; you can redistribute it and/or modify
#  it under the terms of the GNU General Public License as published by
#  the Free Software Foundation; version 2 of the License.
#
#  This program is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
#  GNU General Public License for more details.
#
#  You should have received a copy of the GNU General Public License
#  along with this program. If not, see <https://www.gnu.org/licenses/>.
#
# -----------------------------------------------------------------------------
#  Description
# -----------------------------------------------------------------------------
#
#  Direct SondeHub v2 telemetry upload plugin for OpenWX.
#
#  Uploads individual decoded radiosonde telemetry frames to the SondeHub
#  amateur radiosonde tracking network. Each frame is dispatched in its own
#  background thread with per-serial rate limiting to avoid overloading the
#  API. For high-volume or unstable-link scenarios use sondehub_queue.py.
#
#  Upload pipeline:
#    send_telemetry() → rate-limit check → daemon thread
#      → gzip-compressed JSON array → PUT api.v2.sondehub.org/sondes/telemetry
#
#  Features: per-serial subtype/satellite continuity, jittered exponential
#  retry with Retry-After support, periodic listener metadata registration,
#  strict serial format validation (RS41, RS92, DFM, M10, iMet, ...).
#
#  Dependency: requests
#  - JSON array payload (gzip compressed)
#  - User-Agent header
#  - RFC7231 Date header
#  - Content-Encoding: gzip header
#
# =============================================================================
"""

import gzip
import importlib
import json
import logging
import threading
import time
from typing import Dict, Optional

from .. import __software_name__, __version__
from ..host_os import PLATFORM_NAME
from ..decoders.models import SondeTelemetry
from .sondehub_queue import SondeHubQueueOutput as _Queue


class SondeHubOutput:
    """Uploads radiosonde telemetry frames to SondeHub v2."""

    DEFAULT_UPLOAD_URL = 'https://api.v2.sondehub.org/sondes/telemetry'
    DEFAULT_LISTENERS_URL = 'https://api.v2.sondehub.org/listeners'

    def __init__(self, config: dict):
        self.config = config
        self.logger = logging.getLogger('SondeHubOutput')

        sh_cfg = config.get('sondehub', {})
        self.enabled = bool(sh_cfg.get('enabled', False))
        self.upload_url = sh_cfg.get('upload_url', self.DEFAULT_UPLOAD_URL)
        self.listeners_url = sh_cfg.get('listeners_url', self.DEFAULT_LISTENERS_URL)
        self.upload_rate_s = max(1, int(sh_cfg.get('upload_rate_s', 15)))
        self.listener_upload_interval_s = max(60, int(sh_cfg.get('listener_upload_interval_s', 900)))

        # Always use internal application identity/version for uploads.
        self.software_name = __software_name__
        # Windows build: same software_name, platform in the version (2.0.17.006-win)
        self.software_version = __version__ + ('-win' if PLATFORM_NAME == 'windows' else '')

        station_cfg = config.get('station', {})
        self.uploader_callsign = (
            sh_cfg.get('uploader_callsign')
            or sh_cfg.get('station_id')
            or station_cfg.get('callsign')
            or 'OPENWXSDR_STATION'
        )
        self.uploader_antenna = sh_cfg.get('uploader_antenna', '')
        self.uploader_radio = sh_cfg.get('uploader_radio', '')
        self.contact_email = sh_cfg.get('contact_email', '')

        self.station_lat = sh_cfg.get('uploader_lat', station_cfg.get('lat'))
        self.station_lon = sh_cfg.get('uploader_lon', station_cfg.get('lon'))
        self.station_alt = sh_cfg.get('uploader_alt', station_cfg.get('alt'))

        self._last_upload_t: Dict[str, float] = {}
        self._lock = threading.Lock()
        self._last_listener_upload_t = 0.0  # Will force upload on first telemetry
        self._session = None

        self.logger.debug(f"[SONDEHUB-INIT] enabled={self.enabled}, callsign={self.uploader_callsign}, upload_url={self.upload_url}")

        if self.enabled:
            try:
                requests_module = importlib.import_module('requests')
                self._session = requests_module.Session()
            except ImportError:
                self.logger.error("requests library not installed; SondeHub upload disabled")
                self.enabled = False
                return
            self.logger.info(
                f"SondeHub upload enabled -> {self.upload_url} "
                f"(callsign={self.uploader_callsign}, rate={self.upload_rate_s}s, "
                f"listener_rate={self.listener_upload_interval_s}s)"
            )
            # Queue immediate listener metadata upload on startup
            timer = threading.Timer(0.5, self._upload_listener_metadata)
            timer.daemon = True
            timer.start()
        else:
            self.logger.debug("SondeHub upload is disabled in configuration")

    def send_telemetry(self, telemetry: SondeTelemetry):
        """Queue a telemetry frame for SondeHub upload (non-blocking)."""
        if not self.enabled:
            self.logger.debug("SondeHub disabled; skipping send_telemetry")
            return

        self.logger.info(
            f"[SONDEHUB] Queue telemetry serial={telemetry.serial} "
            f"frame={telemetry.frame_number} raw_sats={getattr(telemetry, 'satellites', None)}"
        )

        self.logger.debug(
            f"[SONDEHUB] Received telemetry: serial={telemetry.serial}, "
            f"type={telemetry.sonde_type}, frame={telemetry.frame_number}, "
            f"has_position={telemetry.position is not None}"
        )

        # Keep upload volume manageable while preserving fresh updates.
        key = telemetry.serial or 'UNKNOWN'
        now = time.monotonic()
        with self._lock:
            last_t = self._last_upload_t.get(key, 0.0)
            time_since_last = now - last_t
            if time_since_last < self.upload_rate_s:
                self.logger.debug(
                    f"[SONDEHUB] Rate limiting {key}: {time_since_last:.1f}s < {self.upload_rate_s}s, skipping"
                )
                return
            self._last_upload_t[key] = now

        self.logger.debug(f"[SONDEHUB] Queuing upload for {key}")
        t = threading.Thread(
            target=self._upload,
            args=(telemetry,),
            daemon=True,
            name=f"SondeHubUpload-{key}",
        )
        t.start()

    def close(self):
        """No persistent connection currently used."""
        if self._session is not None:
            try:
                self._session.close()
            except Exception:
                pass

    def get_status(self) -> dict:
        """Return SondeHub upload status for health endpoints."""
        if not self.enabled:
            return {'status': 'disabled'}

        with self._lock:
            has_uploaded = bool(self._last_upload_t)

        return {
            'status': 'active' if has_uploaded else 'waiting',
            'upload_rate_s': self.upload_rate_s,
            'callsign': self.uploader_callsign,
        }

    # Payload rules are shared with the queued uploader (sondehub_queue.py),
    # so both modes upload the same fields (incl. Graw PS-15).
    _retry_delay_s = _Queue._retry_delay_s
    _utc_iso = _Queue._utc_iso
    _manufacturer_for = _Queue._manufacturer_for
    _is_ps15 = staticmethod(_Queue._is_ps15)
    _effective_type = _Queue._effective_type
    _effective_subtype = _Queue._effective_subtype
    _normalize_sats = _Queue._normalize_sats
    _effective_sats = _Queue._effective_sats
    _uploader_position = _Queue._uploader_position
    _is_valid_serial = _Queue._is_valid_serial
    _headers = _Queue._headers

    def _build_payload(self, telemetry: SondeTelemetry) -> Optional[dict]:
        # Frame 0 / None = incomplete decode: never uploaded in direct mode.
        if not telemetry.frame_number:
            self.logger.debug(f"[SONDEHUB] No frame number for {telemetry.serial}, skipping upload")
            return None
        return _Queue._build_payload(self, telemetry, strict=True)

    def _upload_listener_metadata(self):
        """Optionally register listener metadata so station can show on map."""
        if not self.enabled:
            return

        now = time.monotonic()
        # Refresh occasionally, not every frame. Throttle by attempt time,
        # so repeated failures do not cause request floods.
        with self._lock:
            if (now - self._last_listener_upload_t) < self.listener_upload_interval_s:
                self.logger.debug(
                    f"Listener metadata upload throttled ({self.listener_upload_interval_s}s rate limit)"
                )
                return
            self._last_listener_upload_t = now

        self.logger.debug("Preparing listener metadata upload")

        listener = {
            'software_name': self.software_name,
            'software_version': self.software_version,
            'uploader_callsign': self.uploader_callsign,
            'mobile': False,
        }
        uploader_position = self._uploader_position()
        if uploader_position is not None:
            listener['uploader_position'] = uploader_position
        if self.uploader_antenna:
            listener['uploader_antenna'] = self.uploader_antenna
        if self.contact_email:
            listener['uploader_contact_email'] = self.contact_email
        
        self.logger.debug(f"[SONDEHUB] Listener object built: callsign={listener.get('uploader_callsign')}, has_position={('uploader_position' in listener)}, antenna={listener.get('uploader_antenna', 'N/A')}")

        try:
            self.logger.debug(f"[SONDEHUB] Listener payload: {listener}")

            # Upload with retries for 500 errors
            retries = 0
            max_retries = 3
            upload_ok = False

            while retries < max_retries:
                try:
                    client = self._session
                    if client is None:
                        client = importlib.import_module('requests')

                    resp = client.put(
                        self.listeners_url,
                        json=listener,
                        headers=self._headers(),
                        timeout=(10, 6.1),
                    )

                    if 200 <= resp.status_code < 300:
                        self.logger.info(
                            f"[SONDEHUB✓] Listener metadata uploaded successfully to {self.listeners_url} "
                            f"for {listener.get('uploader_callsign')} (HTTP {resp.status_code})"
                        )
                        upload_ok = True
                        break
                    elif resp.status_code in (429, 500, 502, 503, 504):
                        retries += 1
                        if retries < max_retries:
                            delay_s = self._retry_delay_s(retries, resp.headers)
                            self.logger.debug(
                                f"[SONDEHUB] Listener upload transient HTTP {resp.status_code}, "
                                f"retrying in {delay_s:.2f}s ({retries}/{max_retries})"
                            )
                            time.sleep(delay_s)
                            continue
                        else:
                            self.logger.warning(
                                f"[SONDEHUB✗] Listener upload failed after {max_retries} retries: HTTP {resp.status_code}"
                            )
                            break
                    else:
                        self.logger.warning(
                            f"[SONDEHUB✗] Listener upload failed: HTTP {resp.status_code} | {resp.text[:200]}"
                        )
                        break
                except Exception as exc:
                    retries += 1
                    if retries < max_retries:
                        delay_s = self._retry_delay_s(retries)
                        self.logger.debug(
                            f"[SONDEHUB] Listener request error: {exc}, retrying in {delay_s:.2f}s "
                            f"({retries}/{max_retries})"
                        )
                        time.sleep(delay_s)
                    else:
                        raise

            if not upload_ok:
                self.logger.debug(f"[SONDEHUB] Listener payload was: {listener}")
        except Exception as exc:
            self.logger.error(
                f"[SONDEHUB✗] Listener upload error: {type(exc).__name__}: {exc} "
                f"| URL: {self.listeners_url} | Callsign: {listener.get('uploader_callsign')}"
            )

    def _upload(self, telemetry: SondeTelemetry):
        self.logger.debug(f"[SONDEHUB] _upload thread starting for {telemetry.serial}")
        try:
            payload = self._build_payload(telemetry)
            if not payload:
                self.logger.debug(f"[SONDEHUB] Failed to build payload for {telemetry.serial}")
                return

            # Endpoint expects an array of telemetry objects.
            self.logger.info(
                f"[SONDEHUB] Uploading telemetry to {self.upload_url} "
                f"for {telemetry.serial} "
                f"(frame={payload.get('frame')}, "
                f"manufacturer={payload.get('manufacturer')}, "
                f"type={payload.get('type')}, "
                f"subtype={payload.get('subtype', 'n/a')}, "
                f"sats={payload.get('sats', 'n/a')})"
            )

            # Compress the JSON payload
            telem_json = json.dumps([payload]).encode('utf-8')
            compressed_payload = gzip.compress(telem_json)
            self.logger.debug(
                f"[SONDEHUB] Payload compression: {len(telem_json)} bytes -> {len(compressed_payload)} bytes "
                f"({100*len(compressed_payload)/len(telem_json):.1f}% ratio)"
            )

            # Upload with retries for 500 errors
            retries = 0
            max_retries = 3
            upload_ok = False

            while retries < max_retries:
                try:
                    client = self._session
                    if client is None:
                        client = importlib.import_module('requests')

                    resp = client.put(
                        self.upload_url,
                        compressed_payload,
                        headers=self._headers(with_gzip=True),
                        timeout=(10, 6.1),
                    )

                    if 200 <= resp.status_code < 300:
                        # 202 means there were warnings/errors in the data, but still accepted
                        try:
                            resp_json = resp.json()
                            for error in resp_json.get('errors', []):
                                msg = error.get('error_message', 'unknown')
                                if 'z-check' not in msg:
                                    self.logger.warning(f"[SONDEHUB] Data error: {msg}")
                                else:
                                    self.logger.debug(f"[SONDEHUB] Data error: {msg}")
                            for warning in resp_json.get('warnings', []):
                                self.logger.debug(f"[SONDEHUB] Data warning: {warning.get('warning_message', 'unknown')}")
                        except Exception:
                            pass
                        self.logger.info(
                            f"[SONDEHUB✓] Upload OK for {telemetry.serial}: HTTP {resp.status_code}"
                        )
                        upload_ok = True
                        break
                    elif resp.status_code in (429, 500, 502, 503, 504):
                        retries += 1
                        if retries < max_retries:
                            delay_s = self._retry_delay_s(retries, resp.headers)
                            self.logger.debug(
                                f"[SONDEHUB] Transient HTTP {resp.status_code}, retrying in {delay_s:.2f}s "
                                f"({retries}/{max_retries})"
                            )
                            time.sleep(delay_s)
                            continue
                        else:
                            self.logger.warning(
                                f"[SONDEHUB✗] Upload failed after {max_retries} retries: HTTP {resp.status_code}"
                            )
                            break
                    else:
                        self.logger.warning(
                            f"[SONDEHUB✗] Upload failed for {telemetry.serial}: "
                            f"HTTP {resp.status_code} | {resp.text[:200]}"
                        )
                        break
                except Exception as exc:
                    retries += 1
                    if retries < max_retries:
                        delay_s = self._retry_delay_s(retries)
                        self.logger.debug(
                            f"[SONDEHUB] Request error: {exc}, retrying in {delay_s:.2f}s "
                            f"({retries}/{max_retries})"
                        )
                        time.sleep(delay_s)
                    else:
                        raise

            if upload_ok:
                self._upload_listener_metadata()
        except Exception as exc:
            self.logger.error(
                f"[SONDEHUB✗] Upload exception for {telemetry.serial}: "
                f"{type(exc).__name__}: {exc}"
            )
