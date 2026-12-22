# Live Detection Debug Script

## Purpose

Interactive debugging tool to test and troubleshoot OpenWXSDR's detection and decoding pipeline. This script bypasses the complex `device_manager.py` logic and tests each step manually with user confirmation.

## Features

1. **RTL-SDR Device Enumeration** - Lists all connected RTL-SDR devices
2. **Spectrum Scanning** - Uses `rtl_power` to scan and detect signals
3. **Signal Analysis** - Calculates noise floor and SNR for each detected peak
4. **DFT Detection** - Tests `dft_detect` sonde type identification
5. **Manual Decoding** - Starts decoders with user-selected parameters
6. **Auto-Scan Mode** - Automated workflow: scan → detect → prompt → decode
7. **Comprehensive Logging** - All events logged to `livedetect.log`

## Usage

### Basic Usage

```bash
cd /path/to/OpenWXSDR
chmod +x scripts/livedetect_debug.sh
./scripts/livedetect_debug.sh
```

### Menu Options

**1. List RTL-SDR devices**
- Enumerates all connected RTL-SDR dongles
- Shows device index and serial numbers

**2. Scan spectrum on a device**
- Captures 10-second spectrum scan using `rtl_power`
- Analyzes noise floor and detects peaks
- Lists all signals above threshold (noise + 10 dB)

**3. Test DFT detection on a frequency**
- Captures FM audio sample at specified frequency
- Runs `dft_detect` to identify sonde type
- Shows correlation scores for RS41/DFM/M10/M20/RS92

**4. Start decoder (manual frequency)**
- Manually specify frequency and sonde type
- Starts `rtl_fm | decoder` pipeline
- Shows live telemetry output

**5. Auto-scan and decode** (Recommended)
- Complete workflow:
  1. Scan spectrum on selected device
  2. Detect all signal peaks
  3. Run DFT detection on each signal
  4. Prompt user to accept/skip each frequency
  5. Start decoders for accepted frequencies
- Best for systematic testing

**6. View logs**
- Shows last 50 lines of `livedetect.log`

**7. Clean temporary files**
- Removes captured IQ files and analysis results

## Troubleshooting Issues

### Issue 1: Wrong Peak Selected (Noise Birdie)

**Symptom:** System decodes noise at 403.998 MHz instead of real signal at 402.500 MHz

**Debug Steps:**
```bash
# 1. Run auto-scan on device
./scripts/livedetect_debug.sh
> Select option: 5
> Device: 0
> Center: 403.2
> Sample rate: 2.4

# 2. Check detected signals list
# Should show BOTH 402.500 MHz (real) and 403.998 MHz (birdie)

# 3. Compare SNR values
# Real signal should have higher SNR than birdie

# 4. Test DFT on both frequencies
# Real signal should correlate, birdie should fail

# 5. Check logs for peak detection algorithm
tail -50 livedetect.log
```

**Expected Output:**
```
Detected 2 signal(s):
  1. 402.5000 MHz - -78.2 dB (SNR: 18.3 dB)  ← REAL SIGNAL
  2. 403.9980 MHz - -82.1 dB (SNR: 14.4 dB)  ← NOISE BIRDIE
```

**Root Cause Candidates:**
- Peak detection threshold too low (catching birdies)
- No bandwidth filtering (birdies are narrow, sondes are wider)
- Frequency blacklist not configured

### Issue 2: DFT Detection Fails

**Symptom:** `dft_detect returned non-zero exit code`

**Debug Steps:**
```bash
# Test DFT on known good signal
./scripts/livedetect_debug.sh
> Select option: 3
> Device: 0
> Frequency: 402.500

# Check error messages:
# - "error: wav header" → rtl_fm capture failed
# - Exit code -11 → SIGSEGV (wrong argument order)
# - Exit code 206 → Corrupted data (USB/PLL issue)
```

**Fixes:**
- Try alternate `dft_detect` argument order (script tests both)
- Increase DFT capture duration (edit `DFT_DURATION=5` in script)
- Check USB power supply if PLL failures persist

### Issue 3: Decoder Produces No Output

**Symptom:** Decoder starts but no JSON frames

**Debug Steps:**
```bash
# Test decoder with known parameters
./scripts/livedetect_debug.sh
> Select option: 4
> Device: 0
> Frequency: 402.500
> Type: DFM

# Watch for:
# - "IF: 48000" → rtl_fm initialized
# - "dec: 1" → decimation factor
# - Frame sync messages
```

**Common Issues:**
- Wrong sonde type (DFM vs RS41)
- Missing decoder flags (--auto for DFM, --dc for M10/M20)
- Frequency offset (signal not centered)

### Issue 4: Import API Cannot Start Decode

**Symptom:** "Manual decode: could not acquire device lock"

**Debug Steps:**
```bash
# Check if scan cycle is blocking
# Run manual decode and watch timing:
./scripts/livedetect_debug.sh
> Select option: 4
> (Should start within 5 seconds)

# If delayed >20s, scan cycle is hung
# Check logs for "test read TIMEOUT"
```

## Log File Analysis

All operations are logged to `livedetect.log`:

```bash
# View recent activity
tail -f livedetect.log

# Search for DFT failures
grep "dft_detect" livedetect.log

# Find all detected signals
grep "Detected.*signal" livedetect.log

# Check decoder errors
grep -E "(ERROR|WARNING)" livedetect.log
```

## Comparison with Production System

| Feature | livedetect_debug.sh | device_manager.py |
|---------|---------------------|-------------------|
| Spectrum scan | rtl_power (10s) | pyrtlsdr FFT (continuous) |
| Peak detection | Python analysis | SpectrumAnalyzer class |
| DFT timeout | None (manual interrupt) | 5s thread-based |
| Decoder start | Immediate | After DFT + delay |
| User control | Manual prompts | Automatic |
| Logging | Verbose console + file | Standard Python logging |

**Use this script to:**
- Verify RTL-SDR hardware works correctly
- Test DFT detection accuracy
- Compare detected frequencies with production system
- Manually test decoder commands
- Identify timing issues in automatic detection

## Known Limitations

1. **No parallel decoding** - Only one decoder at a time
2. **No Web UI integration** - Console output only
3. **No SondeHub upload** - Test tool only
4. **Manual intervention required** - Not autonomous

## Example Session

```bash
$ ./scripts/livedetect_debug.sh

=== OpenWXSDR Live Detection Debug ===
Checking dependencies...
All dependencies found

=== Main Menu ===
1. List RTL-SDR devices
2. Scan spectrum on a device
3. Test DFT detection on a frequency
4. Start decoder (manual frequency)
5. Auto-scan and decode
6. View logs
7. Clean temporary files
8. Exit

Select option: 5
Device index: 0
Center frequency (MHz): 403.2
Sample rate (MHz, default 2.4): 

=== Scanning Spectrum ===
Running rtl_power for 10 seconds...
Analyzing spectrum...
Noise floor: -96.4 dB
Detection threshold: -86.4 dB

Detected 2 signal(s):
  1. 402.5020 MHz - -78.1 dB (SNR: 18.3 dB)
  2. 403.9980 MHz - -82.5 dB (SNR: 13.9 dB)

=== Signal: 402.5020 MHz (SNR: 18.3 dB) ===
Running DFT detection...
Captured 240.0 KB
Running dft_detect...

DFM: 0.82  freq: +1250 Hz
RS41: 0.45
M10: -0.12

Best match: DFM

Start decoder for DFM at 402.5020 MHz? (y/n/q): y

=== Starting Decoder ===
Starting rtl_fm | decoder pipeline...
Press Ctrl+C to stop decoding

[2026-06-30 17:30:15] <DFM17> [S0C:17] lat: 52.6234 lon: 10.2815 alt: 1823.4m
```

## Support

If the debug script reveals issues not present in production, report findings with:
- Console output from auto-scan (option 5)
- Contents of `livedetect.log`
- Spectrum screenshots from Web UI for comparison
