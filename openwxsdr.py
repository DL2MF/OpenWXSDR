#!/usr/bin/env python3
"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : openwxsdr.py - Main Entry Point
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
#  Main application entry point and top-level orchestrator for OpenWX.
#
#  The OpenWXSDR class initializes, wires together, and manages the lifecycle
#  of all subsystems based on the active SDR backend type configured in
#  config.yaml. Supported backends: rtlsdr, airspy, ka9q.
#
#  Component lifecycle:
#    initialize() -> start() -> _main_loop() -> stop()
#
#  Subsystems managed:
#    SDR backends    : OwxEngineManager (owxrx: RTL-SDR, Airspy), AirspyReceiver
#                      (Airspy legacy), KA9QReceiver
#    Decoder backend : owxrx; rs1729 for KA9Q and Airspy legacy
#    Output plugins  : UDPOutput, MQTTOutput, HttpOutput,
#                      SondeHubOutput / SondeHubQueueOutput
#    Web interface   : WebUI (Flask + Leaflet map)
#
# =============================================================================
"""

import sys
import os
import logging
import yaml
import argparse

# Add src directory to path
sys.path.insert(0, os.path.join(os.path.dirname(__file__), 'src'))

from src.openwxsdr_app import OpenWXSDR
from src import __version__


class _BenignClientDisconnectFilter(logging.Filter):
    """Werkzeug's dev server logs a full 'Error on request' traceback every
    time a client disconnects while a response is still being written —
    a phone/tablet dashboard walking out of WiFi range, a browser tab
    closed mid-load, a monitoring script hitting a network blip. The
    request is already dead by the time this fires; nothing in OpenWXSDR
    itself is affected. Drop only these specific, well-known "client is
    gone" OSErrors to cut log noise — anything else from werkzeug (e.g. a
    real application error) is still logged normally."""
    _BENIGN_ERRNOS = {32, 54, 104, 113}  # EPIPE, ECONNRESET (BSD/mac), ECONNRESET (Linux), EHOSTUNREACH

    def filter(self, record: logging.LogRecord) -> bool:
        if record.exc_info:
            exc = record.exc_info[1]
            if isinstance(exc, OSError) and getattr(exc, 'errno', None) in self._BENIGN_ERRNOS:
                return False
        return True


def setup_logging(config: dict):
    """Setup logging configuration"""
    log_config = config.get('logging', {})
    log_level = getattr(logging, log_config.get('level', 'INFO'))
    log_file = log_config.get('file', 'logs/openwxsdr.log')

    # Create logs directory
    log_dir = os.path.dirname(log_file)
    if log_dir:
        os.makedirs(log_dir, exist_ok=True)

    # Configure logging. Windows: UTF-8, rotating 5 x 10 MB (no logrotate there);
    # no console handler when the gateway runs without one.
    if os.name == 'nt':
        from logging.handlers import RotatingFileHandler
        handlers = [RotatingFileHandler(log_file, maxBytes=10 * 1024 * 1024, backupCount=5, encoding='utf-8')]
        if sys.stdout is not None:
            handlers.append(logging.StreamHandler(sys.stdout))
    else:
        handlers = [logging.FileHandler(log_file), logging.StreamHandler(sys.stdout)]
    logging.basicConfig(
        level=log_level,
        format='%(asctime)s - %(name)s - %(levelname)s - %(message)s',
        handlers=handlers
    )

    # Suppress MQTTOutput DEBUG messages unless debug_mqtt is explicitly enabled.
    # PINGREQ/PINGRESP and other protocol noise is hidden by default.
    if not log_config.get('debug_mqtt', False):
        logging.getLogger('MQTTOutput').setLevel(logging.INFO)

    # Drop benign "client disconnected mid-response" tracebacks from the
    # web server's request log (see _BenignClientDisconnectFilter above).
    logging.getLogger('werkzeug').addFilter(_BenignClientDisconnectFilter())


def load_config(config_path: str = 'config.yaml') -> dict:
    """Load configuration from YAML file"""
    try:
        # Get absolute path to config file
        config_path = os.path.abspath(config_path)
        config_dir = os.path.dirname(config_path)
        
        with open(config_path, 'r', encoding='utf-8') as f:
            config = yaml.safe_load(f)
        
        # Resolve relative paths in config to absolute paths
        # This is critical for systemd services where working directory may differ
        if 'decoders' in config and 'rs1729_path' in config['decoders']:
            rs1729_path = config['decoders']['rs1729_path']
            if not os.path.isabs(rs1729_path):
                # Resolve relative to config directory
                config['decoders']['rs1729_path'] = os.path.abspath(
                    os.path.join(config_dir, rs1729_path)
                )
        
        if 'logging' in config and 'file' in config['logging']:
            log_file = config['logging']['file']
            if not os.path.isabs(log_file):
                config['logging']['file'] = os.path.abspath(
                    os.path.join(config_dir, log_file)
                )
        
        if 'output' in config and 'log' in config['output']:
            if 'path' in config['output']['log']:
                log_path = config['output']['log']['path']
                if not os.path.isabs(log_path):
                    config['output']['log']['path'] = os.path.abspath(
                        os.path.join(config_dir, log_path)
                    )
        
        return config
    except FileNotFoundError:
        print(f"Error: Configuration file '{config_path}' not found!")
        sys.exit(1)
    except UnicodeDecodeError as e:
        # Most common cause: a "smart quote" or em-dash pasted from Word/a
        # Windows editor and saved in a non-UTF-8 encoding (e.g. Windows-1252)
        # instead of the plain ASCII/UTF-8 the rest of the file uses.
        context = ''
        try:
            with open(config_path, 'rb') as raw:
                data = raw.read()
            start = max(0, e.start - 40)
            end = min(len(data), e.end + 40)
            context = data[start:end].decode('utf-8', errors='replace')
        except Exception:
            pass
        print(
            f"Error: '{config_path}' contains invalid UTF-8 at byte offset {e.start} "
            f"({e.reason}). This is usually a curly quote or em-dash pasted from a "
            "word processor and saved in the wrong encoding.\n"
            f"Context around the bad byte: ...{context}...\n"
            "Fix: open the file in a UTF-8-capable editor, replace the offending "
            "character with a plain ASCII one, and re-save as UTF-8."
        )
        sys.exit(1)
    except yaml.YAMLError as e:
        print(f"Error parsing configuration file: {e}")
        sys.exit(1)


def main():
    """Main entry point"""
    parser = argparse.ArgumentParser(
        description='OpenWXSDR - Streamlined Radiosonde Decoder Framework',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  python openwxsdr.py                   # Run with default config.yaml
  python openwxsdr.py -c custom.yaml    # Run with custom config
  python openwxsdr.py --test-sdr        # Test SDR connection
        """
    )
    
    parser.add_argument(
        '-c', '--config',
        default='config.yaml',
        help='Path to configuration file (default: config.yaml)'
    )
    
    parser.add_argument(
        '--test-sdr',
        action='store_true',
        help='Test SDR connection and exit'
    )
    
    parser.add_argument(
        '--version',
        action='version',
        version=f'OpenWXSDR v{__version__}'
    )
    
    args = parser.parse_args()
    
    # Load configuration
    config = load_config(args.config)
    
    # Setup logging
    setup_logging(config)
    logger = logging.getLogger('main')
    
    # Print banner
    print("=" * 60)
    print("  OpenWXSDR - Streamlined Radiosonde Decoder Framework")
    print(f"  Version {__version__}")
    print("=" * 60)
    print()
    
    # Test SDR mode
    if args.test_sdr and os.name == 'nt':
        from src.host_os import list_sdr_devices
        devices = list_sdr_devices((config.get('decoding', {}) or {}).get('owxrx_path'))
        if devices is None:
            logger.error("--test-sdr: owxrx.exe --list failed (bin\\owxrx.exe missing?)")
            sys.exit(1)
        for d in devices:
            print(f"  {d.get('driver')} {d.get('index')}: {d.get('name', '')} SN: {d.get('serial', '')}")
        if devices:
            logger.info(f"SDR connection successful: {len(devices)} device(s)")
            sys.exit(0)
        logger.error("No SDR found. Install the WinUSB driver with Zadig (see the README).")
        sys.exit(1)

    if args.test_sdr:
        import subprocess
        sdr_type = config.get('sdr', {}).get('type', 'rtlsdr')
        cmd = {'rtlsdr': ['rtl_test', '-t'], 'airspy': ['airspy_info']}.get(sdr_type)
        if not cmd:
            logger.error(f"--test-sdr: not available for sdr.type '{sdr_type}'")
            sys.exit(1)
        logger.info(f"Testing SDR connection: {' '.join(cmd)}")
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
            print((r.stdout + r.stderr).strip())
            ok = r.returncode == 0 and 'No supported devices' not in r.stdout + r.stderr
        except (OSError, subprocess.TimeoutExpired) as e:
            logger.error(f"{cmd[0]}: {e}")
            ok = False
        if ok:
            logger.info("✓ SDR connection successful!")
            sys.exit(0)
        logger.error("✗ SDR connection failed!")
        sys.exit(1)
    
    # Create and run application
    try:
        app = OpenWXSDR(config)
        
        if not app.initialize():
            logger.error("Failed to initialize application")
            sys.exit(1)
        
        # Start application
        app.start()
        
    except KeyboardInterrupt:
        logger.info("Interrupted by user")
    except Exception as e:
        logger.error(f"Fatal error: {e}", exc_info=True)
        sys.exit(1)


if __name__ == '__main__':
    main()
