"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : channel_status.py
#  Author : M.F. Guenther, DL2MF - DL2MF@darc.de
#  License: GNU General Public License v2.0 (GPL-2.0)
#
# -----------------------------------------------------------------------------
#  Description
# -----------------------------------------------------------------------------
#
#  UDP status of the sondes owxrx is decoding, like receivemultisonde's
#  status output (config output.channel_status; the pre-2.0.16 key
#  output.channelizer_status is still read). Listen with:
#
#    nc -luk 5675
#
#  Format:
#    YYYYMMDD-HHMMSS ----------------------------------------
#    active slots:
#    RTL00001: 405.700 MHz RS41 V1010940 SNR 15.2 dB
#
# =============================================================================
"""

import logging
import socket
import time
from datetime import datetime
from typing import Dict, List, Optional


class ChannelStatusOutput:
    """Periodic UDP list of the active decoder channels of every SDR."""

    def __init__(self, config: dict):
        out = config.get('output', {}) or {}
        cfg = out.get('channel_status') or out.get('channelizer_status') or {}
        self.logger = logging.getLogger('ChannelStatus')
        self.enabled = bool(cfg.get('enabled', False))
        self.host = cfg.get('host', '127.0.0.1')
        self.port = int(cfg.get('port', 5675))
        self.update_interval = float(cfg.get('update_interval', 30))
        self.sock: Optional[socket.socket] = None
        self._last_update = 0.0
        if not self.enabled:
            self.logger.info('Channel status output disabled')
            return
        try:
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.logger.info(f'Channel status output: {self.host}:{self.port} every {self.update_interval:g} s')
        except OSError as e:
            self.logger.error(f'Channel status output: no UDP socket: {e}')
            self.enabled = False

    def close(self):
        if self.sock:
            self.sock.close()
            self.sock = None

    def should_send_update(self) -> bool:
        if not self.enabled or not self.sock:
            return False
        now = time.time()
        if now - self._last_update >= self.update_interval:
            self._last_update = now
            return True
        return False

    def send_status(self, channels_by_device: Dict[str, List[dict]]):
        """channels_by_device: SDR serial -> [{frequency (Hz), sonde_type, sonde_serial, snr}]."""
        if not self.enabled or not self.sock:
            return
        lines = [f"{datetime.utcnow().strftime('%Y%m%d-%H%M%S')} ----------------------------------------",
                 'active slots:']
        for serial, channels in channels_by_device.items():
            for ch in channels or []:
                lines.append(f"{serial}: {ch.get('frequency', 0) / 1e6:.3f} MHz {ch.get('sonde_type') or 'UNKNOWN'} "
                             f"{ch.get('sonde_serial') or 'N/A'} SNR {float(ch.get('snr') or 0):.1f} dB")
        if len(lines) == 2:
            lines.append('(no active channels)')
        try:
            self.sock.sendto(('\n'.join(lines) + '\n').encode('utf-8'), (self.host, self.port))
        except OSError as e:
            self.logger.warning(f'Channel status output: send failed: {e}')
