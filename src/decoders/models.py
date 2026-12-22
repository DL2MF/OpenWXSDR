"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : models.py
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
#  Shared data model definitions for OpenWX radiosonde telemetry.
#
#  Defines the canonical Python dataclasses used across the entire OpenWX
#  pipeline - from decoder output parsing through output plugins to the
#  web UI - ensuring a consistent, type-safe telemetry representation.
#
#  Dataclasses:
#    SondePosition    : GPS fix (latitude, longitude, altitude MSL, datetime)
#    SondeVelocity    : Horizontal speed (m/s), vertical speed (m/s), heading
#    SondeEnvironment : Optional PTU sensor data (temp C, humidity %, pressure hPa)
#    SondeTelemetry   : Full frame container aggregating all of the above,
#                       plus identity (type, serial, subtype), RF reception
#                       metrics (frequency, SNR, RSSI, satellite count), and
#                       decoder metadata; includes to_dict() for JSON output.
#
# =============================================================================
"""

from dataclasses import dataclass, field
from typing import Optional
import re
from datetime import datetime, timedelta, timezone


_ISO_RE = re.compile(r'^(\d{4})-(\d{2})-(\d{2})[T ](\d{2}):(\d{2}):(\d{2})(?:[.,](\d+))?\s*(Z|[+-]\d{2}:?\d{2})?$')


def parse_iso_utc(text) -> Optional[datetime]:
    """2.0.18.009: an ISO 8601 time as naive UTC, keeping any fraction of a
    second (1 to 9 digits). datetime.fromisoformat on Python 3.10 only takes
    3 or 6 digits, so '...10.99Z' failed there. None when not parseable."""
    m = _ISO_RE.match(str(text or '').strip())
    if not m:
        return None
    y, mo, d, h, mi, s, frac, tz = m.groups()
    us = int((frac or '0')[:6].ljust(6, '0'))
    try:
        dt = datetime(int(y), int(mo), int(d), int(h), int(mi), int(s), us)
    except ValueError:
        return None
    if tz and tz != 'Z':
        sign = 1 if tz[0] == '+' else -1
        hh, mm = int(tz[1:3]), int(tz[-2:])
        dt -= sign * timedelta(hours=hh, minutes=mm)
    return dt


def iso_ms(dt: datetime) -> str:
    """2.0.18.009: naive UTC datetime as ISO 8601 with milliseconds and Z
    (2026-12-04T01:03:10.997Z), the precision SondeHub asks for. isoformat()
    gave 6 digits, or none at all on a whole second."""
    if dt.tzinfo is not None:
        dt = dt.astimezone(timezone.utc).replace(tzinfo=None)
    return dt.isoformat(timespec='milliseconds') + 'Z'


@dataclass
class SondePosition:
    """GPS position data"""
    latitude: float
    longitude: float
    altitude: float  # meters above MSL
    datetime: datetime
    
    
@dataclass
class SondeVelocity:
    """Velocity data"""
    horizontal_speed: float  # m/s
    vertical_speed: float    # m/s
    heading: float          # degrees (0-360)


@dataclass
class SondeEnvironment:
    """Environmental sensor data"""
    temperature: Optional[float] = None  # Celsius
    humidity: Optional[float] = None     # %
    pressure: Optional[float] = None     # hPa


@dataclass
class SondeTelemetry:
    """Complete radiosonde telemetry frame"""
    # Identity
    sonde_type: str
    serial: str
    frame_number: int
    satellites: Optional[int] = None  # GPS SVs used for position fix
    subtype: Optional[str] = None  # Subtype like "DFM17", "RS41-SGP", etc.
    dfmcode: Optional[str] = None  # DFM-specific type code (e.g., "0xC" for DFM17)
    
    # Position & velocity
    position: Optional[SondePosition] = None
    velocity: Optional[SondeVelocity] = None
    
    # Environment
    environment: Optional[SondeEnvironment] = None
    
    # Reception info
    frequency: float = 0.0  # Hz
    snr: float = 0.0        # dB
    rssi: float = 0.0       # dBm
    battery: Optional[float] = None  # Battery voltage
    receiver_device: Optional[str] = None  # Receiver device ID
    
    # RS41-specific fields
    burst_timer: Optional[int] = None  # RS41 burst timer (seconds)
    rs41_mainboard: Optional[str] = None  # RS41 mainboard type (e.g., "RSM424")
    rs41_mainboard_fw: Optional[int] = None  # RS41 mainboard firmware version
    ref_datetime: Optional[str] = None  # RS41 datetime reference (e.g., "GPS")
    ref_position: Optional[str] = None  # RS41 position reference (e.g., "GPS")
    tx_frequency: Optional[int] = None  # Transmit frequency in Hz (from decoder)
    # 2.0.18.007: False when position.datetime is the receiver clock, not the
    # time the sonde sent (SondeHub must never get that).
    sonde_time: bool = True
    # 2.0.18.008: frame from another receiver (input.udp_payload_summary);
    # not uploaded to SondeHub/MQTT/HTTP/UDP unless the input's forward says so.
    external: bool = False
    external_source: Optional[str] = None   # 'station@ip' of the sender
    
    # Metadata
    timestamp: datetime = field(default_factory=datetime.utcnow)
    decoder_name: str = ""
    decoder_version: str = ""
    
    def to_dict(self) -> dict:
        """Convert to dictionary for JSON serialization"""
        data = {
            'type': self.sonde_type,
            'id': self.serial,
            'frame': self.frame_number,
            'frequency': self.frequency / 1e6,  # Convert to MHz
            'snr': self.snr,
            'rssi': self.rssi,
            'timestamp': self.timestamp.isoformat() + 'Z'
        }
        
        if self.subtype:
            data['subtype'] = self.subtype
        if self.dfmcode:
            data['dfmcode'] = self.dfmcode
        if self.satellites is not None:
            data['sats'] = self.satellites
        if self.battery is not None:
            data['batt'] = self.battery
        
        if self.position:
            data.update({
                'lat': self.position.latitude,
                'lon': self.position.longitude,
                'alt': self.position.altitude,
                'datetime': iso_ms(self.position.datetime)
            })
        
        if self.velocity:
            data.update({
                'vel_h': self.velocity.horizontal_speed,
                'vel_v': self.velocity.vertical_speed,
                'heading': self.velocity.heading
            })
        
        if self.environment:
            if self.environment.temperature is not None:
                data['temp'] = self.environment.temperature
            if self.environment.humidity is not None:
                data['humidity'] = self.environment.humidity
            if self.environment.pressure is not None:
                data['pressure'] = self.environment.pressure
        
        # RS41-specific fields
        if self.burst_timer is not None:
            data['burst_timer'] = self.burst_timer
        if self.rs41_mainboard is not None:
            data['rs41_mainboard'] = self.rs41_mainboard
        if self.rs41_mainboard_fw is not None:
            data['rs41_mainboard_fw'] = self.rs41_mainboard_fw
        if self.ref_datetime is not None:
            data['ref_datetime'] = self.ref_datetime
        if self.ref_position is not None:
            data['ref_position'] = self.ref_position
        if self.tx_frequency is not None:
            data['tx_frequency'] = self.tx_frequency / 1e6  # Convert Hz to MHz
        
        return data


@dataclass
class DetectedSignal:
    """A detected radiosonde carrier (Airspy legacy scan, KA9Q)."""
    frequency: float
    strength: float  # SNR in dB (peak power above noise floor)
    bandwidth: float
    timestamp: float
    # Absolute peak power at the signal bin (dBFS) and the scan's noise floor;
    # strength == power_dbfs - noise_floor_dbfs (real RSSI shown apart from SNR).
    power_dbfs: float = 0.0
    noise_floor_dbfs: float = 0.0


@dataclass
class ActiveDecoder:
    """Snapshot of a running decoder, compatible with web_server.py expectations."""
    decoder: object        # RS1729Decoder  (.running, .sonde_type)
    signal: object         # DetectedSignal (.frequency)
    start_time: float
    last_update: float
    audio_pipeline: object  # AirspyPipeline
    device_serial: str
