#!/bin/bash
#
# OpenWXSDR Live Detection Debug Script
# Interactive tool to test RTL-SDR scanning, signal detection, and decoding
# Usage: ./scripts/livedetect_debug.sh
#

set -e

# Configuration
LOGFILE="livedetect.log"
TEMP_DIR="/tmp/openwxsdr_debug"
SCAN_DURATION=10  # seconds for spectrum capture
SAMPLE_RATE=48000
DFT_DURATION=5    # seconds for dft_detect sample
SERVICE_WAS_STOPPED=false  # Track if we stopped the service

# Decoder paths
RS41_DECODER="decoders/rs1729/rs41mod"
DFM_DECODER="decoders/rs1729/dfm09mod"
M10_DECODER="decoders/rs1729/m10mod"
M20_DECODER="decoders/rs1729/m20mod"
RS92_DECODER="decoders/rs1729/rs92mod"
DFT_DETECT="decoders/rs1729/dft_detect"

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

# Cleanup function
cleanup() {
    echo ""
    log "Cleaning up..."
    
    # Restart service if we stopped it
    if [ "$SERVICE_WAS_STOPPED" = true ]; then
        echo -e "${YELLOW}Restarting openwxsdr.service...${NC}"
        sudo systemctl start openwxsdr.service
        if systemctl is-active --quiet openwxsdr.service 2>/dev/null; then
            echo -e "${GREEN}Service restarted successfully${NC}"
        else
            echo -e "${RED}Failed to restart service. Run manually: sudo systemctl start openwxsdr.service${NC}"
        fi
    fi
    
    log "Debug session ended"
}

# Set trap to call cleanup on exit
trap cleanup EXIT INT TERM

# Initialize
mkdir -p "$TEMP_DIR"
echo "=== OpenWXSDR Live Detection Debug ===" | tee -a "$LOGFILE"
echo "$(date '+%Y-%m-%d %H:%M:%S') - Starting interactive debug session" | tee -a "$LOGFILE"
echo "" | tee -a "$LOGFILE"

# Function: Log message
log() {
    echo "$(date '+%Y-%m-%d %H:%M:%S') - $1" | tee -a "$LOGFILE"
}

# Function: Check if command exists
check_command() {
    if ! command -v "$1" &> /dev/null; then
        echo -e "${RED}ERROR: $1 not found${NC}"
        return 1
    fi
    return 0
}

# Function: List available RTL-SDR devices
list_devices() {
    log "Checking available RTL-SDR devices..."
    echo -e "${BLUE}=== Available RTL-SDR Devices ===${NC}"
    
    # Use rtl_test - most reliable method
    if ! check_command rtl_test; then
        echo -e "${RED}rtl_test not found - cannot enumerate devices${NC}"
        return 1
    fi
    
    echo "Scanning for RTL-SDR devices (this may take a few seconds)..."
    
    # Run rtl_test and capture full output
    RTL_OUTPUT=$(timeout 10s rtl_test 2>&1 || true)
    
    # Check for USB claim error (device busy)
    if echo "$RTL_OUTPUT" | grep -q "usb_claim_interface error"; then
        echo -e "${RED}Devices are busy (claimed by another process)${NC}"
        echo ""
        echo "The openwxsdr service is likely running."
        echo "This script can stop it for you (will auto-restart on exit)."
        echo ""
        return 1
    fi
    
    # Extract device list (lines starting with "  <digit>:")
    DEVICE_LIST=$(echo "$RTL_OUTPUT" | grep -E "^  [0-9]+:")
    DEVICE_COUNT=$(echo "$DEVICE_LIST" | grep -c "^" 2>/dev/null || echo "0")
    # Extract device list (lines starting with "  <digit>:")
    DEVICE_LIST=$(echo "$RTL_OUTPUT" | grep -E "^  [0-9]+:")
    DEVICE_COUNT=$(echo "$DEVICE_LIST" | grep -c "^" 2>/dev/null || echo "0")
    
    if [ -z "$DEVICE_LIST" ] || [ "$DEVICE_COUNT" -eq 0 ]; then
        echo -e "${RED}No RTL-SDR devices found${NC}"
        echo ""
        echo "Troubleshooting:"
        echo "  1. Check USB: lsusb | grep -i RTL"
        echo "  2. Check service: sudo systemctl status openwxsdr"
        echo "  3. Try stopping service first"
        echo ""
        echo "USB devices visible to system:"
        lsusb | grep -i "RTL\|Realtek\|2838" || echo "  No RTL devices found"
        echo ""
        return 1
    fi
    
    echo "$DEVICE_LIST"
    echo ""
    echo -e "${GREEN}Found $DEVICE_COUNT device(s)${NC}"
    echo ""
}

# Function: Scan spectrum on a device
scan_spectrum() {
    local DEVICE=$1
    local CENTER_FREQ=$2  # Hz
    local SAMPLE_RATE=$3  # Hz
    
    log "Scanning device $DEVICE at ${CENTER_FREQ} Hz (±${SAMPLE_RATE} Hz)"
    echo -e "${BLUE}=== Scanning Spectrum ===${NC}"
    echo "Device: $DEVICE"
    echo "Center: $(echo "scale=3; $CENTER_FREQ / 1000000" | bc) MHz"
    echo "Bandwidth: $(echo "scale=3; $SAMPLE_RATE / 1000000" | bc) MHz"
    echo ""
    
    # Use rtl_power for quick spectrum scan
    local POWER_FILE="$TEMP_DIR/spectrum_dev${DEVICE}.csv"
    
    echo "Running rtl_power for $SCAN_DURATION seconds..."
    # Add error handling for rtl_power
    RTL_POWER_OUTPUT=$(timeout $((SCAN_DURATION + 5))s rtl_power -d "$DEVICE" -f "${CENTER_FREQ}:$(($CENTER_FREQ + $SAMPLE_RATE)):1000" \
        -i 1 -1 "$POWER_FILE" 2>&1 || true)
    
    # Check for specific errors
    if echo "$RTL_POWER_OUTPUT" | grep -q "usb_claim_interface error"; then
        echo -e "${RED}USB device busy (claimed by another process)${NC}"
        echo "Try: sudo systemctl stop openwxsdr.service"
        return 1
    elif echo "$RTL_POWER_OUTPUT" | grep -q "Failed to open"; then
        echo -e "${RED}Failed to open RTL-SDR device #${DEVICE}${NC}"
        echo "Check device index with option 1 (List devices)"
        return 1
    fi
    
    if [ ! -f "$POWER_FILE" ]; then
        echo -e "${RED}Spectrum scan failed - no output file${NC}"
        echo ""
        echo "Common causes:"
        echo "  1. Device is busy (check: lsof | grep rtl)"
        echo "  2. USB permission issue (check: ls -l /dev/bus/usb/*/*)"
        echo "  3. Device not responding (try: rtl_test -d $DEVICE)"
        echo ""
        return 1
    fi
    
    # Parse and display detected signals (peaks above noise floor + 10 dB)
    echo -e "${GREEN}Analyzing spectrum...${NC}"
    python3 - <<EOF
import sys
import numpy as np

try:
    # Read rtl_power CSV output
    data = []
    with open('$POWER_FILE', 'r') as f:
        for line in f:
            if line.startswith('#'):
                continue
            parts = line.strip().split(',')
            if len(parts) < 6:
                continue
            # Format: date, time, freq_start, freq_end, step, samples, power_values...
            freq_start = float(parts[2])
            freq_end = float(parts[3])
            powers = [float(x) for x in parts[6:]]
            data.append((freq_start, freq_end, powers))
    
    if not data:
        print("No spectrum data found")
        sys.exit(1)
    
    # Combine all power measurements
    all_freqs = []
    all_powers = []
    for freq_start, freq_end, powers in data:
        step = (freq_end - freq_start) / len(powers)
        freqs = [freq_start + i * step for i in range(len(powers))]
        all_freqs.extend(freqs)
        all_powers.extend(powers)
    
    # Calculate noise floor (20th percentile)
    noise_floor = np.percentile(all_powers, 20)
    threshold = noise_floor + 10.0  # 10 dB above noise
    
    print(f"Noise floor: {noise_floor:.1f} dB")
    print(f"Detection threshold: {threshold:.1f} dB (noise + 10 dB)")
    print("")
    
    # Find peaks above threshold
    peaks = []
    for i in range(1, len(all_powers) - 1):
        if all_powers[i] > threshold:
            # Simple peak detection: higher than neighbors
            if all_powers[i] > all_powers[i-1] and all_powers[i] > all_powers[i+1]:
                snr = all_powers[i] - noise_floor
                peaks.append((all_freqs[i], all_powers[i], snr))
    
    # Sort by SNR descending
    peaks.sort(key=lambda x: x[2], reverse=True)
    
    if not peaks:
        print("No signals detected above threshold")
    else:
        print(f"Detected {len(peaks)} signal(s):")
        print("")
        for i, (freq, power, snr) in enumerate(peaks[:10], 1):  # Show top 10
            freq_mhz = freq / 1e6
            print(f"  {i}. {freq_mhz:.4f} MHz - {power:.1f} dB (SNR: {snr:.1f} dB)")
        
        # Write to file for later use
        with open('$TEMP_DIR/detected_signals_dev${DEVICE}.txt', 'w') as f:
            for freq, power, snr in peaks:
                f.write(f"{freq} {power} {snr}\n")
    
except Exception as e:
    print(f"Error analyzing spectrum: {e}")
    sys.exit(1)
EOF
    
    echo ""
    return 0
}

# Function: Run dft_detect on a frequency
detect_sonde_type() {
    local DEVICE=$1
    local FREQUENCY=$2  # Hz
    
    log "Running DFT detection on device $DEVICE at ${FREQUENCY} Hz"
    echo -e "${BLUE}=== DFT Sonde Type Detection ===${NC}"
    echo "Device: $DEVICE"
    echo "Frequency: $(echo "scale=4; $FREQUENCY / 1000000" | bc) MHz"
    echo ""
    
    # Capture FM-demodulated audio for dft_detect
    local IQ_FILE="$TEMP_DIR/dft_capture_dev${DEVICE}_${FREQUENCY}.raw"
    
    echo "Capturing ${DFT_DURATION}s FM audio sample..."
    timeout ${DFT_DURATION}s rtl_fm -d "$DEVICE" -M fm -s 48k -f "$FREQUENCY" - 2>/dev/null > "$IQ_FILE" || true
    
    if [ ! -f "$IQ_FILE" ] || [ ! -s "$IQ_FILE" ]; then
        echo -e "${RED}Failed to capture audio sample${NC}"
        return 1
    fi
    
    local FILE_SIZE=$(stat -f%z "$IQ_FILE" 2>/dev/null || stat -c%s "$IQ_FILE" 2>/dev/null)
    echo "Captured $(echo "scale=1; $FILE_SIZE / 1024" | bc) KB"
    echo ""
    
    # Run dft_detect
    echo "Running dft_detect..."
    if [ ! -f "$DFT_DETECT" ]; then
        echo -e "${YELLOW}WARNING: dft_detect not found at $DFT_DETECT${NC}"
        echo "Skipping DFT detection"
        return 1
    fi
    
    # Try both argument orders (different dft_detect builds)
    local DFT_OUTPUT=""
    
    # Order 1: <file> <rate> 16 --iq 0.0 --dc (older builds)
    DFT_OUTPUT=$("$DFT_DETECT" "$IQ_FILE" 48000 16 --iq 0.0 --dc 2>&1 || true)
    
    if echo "$DFT_OUTPUT" | grep -q "error"; then
        # Order 2: --dc --iq - <rate> 16 <file> (newer builds)
        echo "Trying alternate dft_detect argument order..."
        DFT_OUTPUT=$("$DFT_DETECT" --dc --iq - 48000 16 "$IQ_FILE" 2>&1 || true)
    fi
    
    echo "$DFT_OUTPUT" | tee -a "$LOGFILE"
    echo ""
    
    # Parse results
    if echo "$DFT_OUTPUT" | grep -qE "(RS41|RS92|DFM|M10|M20)"; then
        echo -e "${GREEN}DFT detection results:${NC}"
        echo "$DFT_OUTPUT" | grep -E "(RS41|RS92|DFM|M10|M20)" | while read line; do
            echo "  $line"
        done
        echo ""
        
        # Extract best match
        BEST_MATCH=$(echo "$DFT_OUTPUT" | grep -E "(RS41|RS92|DFM|M10|M20)" | head -1 | awk '{print $1}')
        echo "Best match: $BEST_MATCH"
        echo "$BEST_MATCH" > "$TEMP_DIR/dft_result_dev${DEVICE}_${FREQUENCY}.txt"
        return 0
    else
        echo -e "${YELLOW}No confident sonde type detected${NC}"
        return 1
    fi
}

# Function: Start decoder
start_decoder() {
    local DEVICE=$1
    local FREQUENCY=$2  # Hz
    local SONDE_TYPE=$3
    
    log "Starting decoder: device=$DEVICE freq=${FREQUENCY} type=$SONDE_TYPE"
    echo -e "${BLUE}=== Starting Decoder ===${NC}"
    echo "Device: $DEVICE"
    echo "Frequency: $(echo "scale=4; $FREQUENCY / 1000000" | bc) MHz"
    echo "Sonde Type: $SONDE_TYPE"
    echo ""
    
    # Select decoder binary
    local DECODER=""
    case "$SONDE_TYPE" in
        RS41) DECODER="$RS41_DECODER" ;;
        DFM|DFM06|DFM09|DFM17) DECODER="$DFM_DECODER" ;;
        M10) DECODER="$M10_DECODER" ;;
        M20) DECODER="$M20_DECODER" ;;
        RS92) DECODER="$RS92_DECODER" ;;
        *)
            echo -e "${RED}Unknown sonde type: $SONDE_TYPE${NC}"
            return 1
            ;;
    esac
    
    if [ ! -f "$DECODER" ]; then
        echo -e "${RED}Decoder not found: $DECODER${NC}"
        return 1
    fi
    
    # Start rtl_fm + decoder pipeline
    local DECODER_LOG="$TEMP_DIR/decoder_dev${DEVICE}_${FREQUENCY}.log"
    
    echo "Starting rtl_fm | decoder pipeline..."
    echo "Press Ctrl+C to stop decoding"
    echo ""
    
    # Build decoder command based on type
    local DECODER_CMD=""
    case "$SONDE_TYPE" in
        RS41)
            DECODER_CMD="$DECODER -vv --ptu2 --sat --json --IQ 0.0 - 48000 16"
            ;;
        DFM*)
            DECODER_CMD="$DECODER --auto -vv --IQ 0.0 --ecc --json --dist --ptu - 48000 16"
            ;;
        M10)
            DECODER_CMD="$DECODER -v --dc --ptu --json --IQ 0.0 --lpIQ - 48000 16"
            ;;
        M20)
            DECODER_CMD="$DECODER -v --dc --ptu --json --IQ 0.0 --lpIQ - 48000 16"
            ;;
        RS92)
            DECODER_CMD="$DECODER -v --IQ 0.0 - 48000 16"
            ;;
    esac
    
    log "Command: rtl_fm -d $DEVICE -M raw -s 48k -f $FREQUENCY -g 40 - | $DECODER_CMD"
    
    # Run pipeline (will block until Ctrl+C)
    rtl_fm -d "$DEVICE" -M raw -s 48k -f "$FREQUENCY" -g 40 - 2>&1 | \
        stdbuf -oL -eL $DECODER_CMD 2>&1 | \
        tee -a "$DECODER_LOG" | \
        grep --line-buffered -E "(frame|lat|lon|alt|freq|JSON)" || true
    
    echo ""
    log "Decoder stopped"
    return 0
}

# Main menu
main_menu() {
    while true; do
        echo ""
        echo -e "${GREEN}=== Main Menu ===${NC}"
        echo "1. List RTL-SDR devices"
        echo "2. Scan spectrum on a device"
        echo "3. Test DFT detection on a frequency"
        echo "4. Start decoder (manual frequency)"
        echo "5. Auto-scan and decode"
        echo "6. View logs"
        echo "7. Clean temporary files"
        echo "8. Exit"
        echo ""
        read -p "Select option: " choice
        
        case $choice in
            1)
                list_devices
                ;;
            2)
                read -p "Device index: " dev_idx
                read -p "Center frequency (MHz): " freq_mhz
                read -p "Sample rate (MHz, default 2.4): " sr_mhz
                sr_mhz=${sr_mhz:-2.4}
                
                freq_hz=$(echo "$freq_mhz * 1000000" | bc | cut -d. -f1)
                sr_hz=$(echo "$sr_mhz * 1000000" | bc | cut -d. -f1)
                
                scan_spectrum "$dev_idx" "$freq_hz" "$sr_hz"
                ;;
            3)
                read -p "Device index: " dev_idx
                read -p "Frequency (MHz): " freq_mhz
                freq_hz=$(echo "$freq_mhz * 1000000" | bc | cut -d. -f1)
                
                detect_sonde_type "$dev_idx" "$freq_hz"
                ;;
            4)
                read -p "Device index: " dev_idx
                read -p "Frequency (MHz): " freq_mhz
                read -p "Sonde type (RS41/DFM/M10/M20/RS92): " sonde_type
                freq_hz=$(echo "$freq_mhz * 1000000" | bc | cut -d. -f1)
                
                start_decoder "$dev_idx" "$freq_hz" "$sonde_type"
                ;;
            5)
                auto_scan_decode
                ;;
            6)
                echo ""
                tail -50 "$LOGFILE"
                ;;
            7)
                rm -rf "$TEMP_DIR"
                mkdir -p "$TEMP_DIR"
                echo "Temporary files cleaned"
                ;;
            8)
                echo ""
                log "User requested exit"
                echo "Exiting..."
                exit 0
                ;;
            *)
                echo -e "${RED}Invalid option${NC}"
                ;;
        esac
    done
}

# Auto-scan and decode workflow
auto_scan_decode() {
    log "Starting auto-scan and decode workflow"
    echo -e "${GREEN}=== Auto-Scan and Decode ===${NC}"
    echo ""
    
    # List devices
    if ! list_devices; then
        return 1
    fi
    
    # Get device index
    read -p "Select device index: " dev_idx
    read -p "Center frequency (MHz): " freq_mhz
    read -p "Sample rate (MHz, default 2.4): " sr_mhz
    sr_mhz=${sr_mhz:-2.4}
    
    freq_hz=$(echo "$freq_mhz * 1000000" | bc | cut -d. -f1)
    sr_hz=$(echo "$sr_mhz * 1000000" | bc | cut -d. -f1)
    
    # Scan spectrum
    echo ""
    if ! scan_spectrum "$dev_idx" "$freq_hz" "$sr_hz"; then
        echo -e "${RED}Spectrum scan failed${NC}"
        return 1
    fi
    
    # Load detected signals
    local SIGNALS_FILE="$TEMP_DIR/detected_signals_dev${dev_idx}.txt"
    if [ ! -f "$SIGNALS_FILE" ]; then
        echo -e "${RED}No signals detected${NC}"
        return 1
    fi
    
    # Process each detected signal
    while IFS=' ' read -r signal_freq signal_power signal_snr; do
        signal_freq_mhz=$(echo "scale=4; $signal_freq / 1000000" | bc)
        
        echo ""
        echo -e "${YELLOW}=== Signal: ${signal_freq_mhz} MHz (SNR: ${signal_snr} dB) ===${NC}"
        
        # Run DFT detection
        if detect_sonde_type "$dev_idx" "$signal_freq"; then
            # Get DFT result
            local DFT_RESULT_FILE="$TEMP_DIR/dft_result_dev${dev_idx}_${signal_freq}.txt"
            if [ -f "$DFT_RESULT_FILE" ]; then
                sonde_type=$(cat "$DFT_RESULT_FILE")
                
                # Prompt user
                read -p "Start decoder for $sonde_type at ${signal_freq_mhz} MHz? (y/n/q): " answer
                case $answer in
                    y|Y)
                        start_decoder "$dev_idx" "$signal_freq" "$sonde_type"
                        ;;
                    q|Q)
                        echo "Exiting auto-scan"
                        return 0
                        ;;
                    *)
                        echo "Skipping..."
                        ;;
                esac
            fi
        else
            # No DFT match - prompt for manual type
            read -p "Enter sonde type manually (RS41/DFM/M10/M20/RS92) or skip (s): " answer
            if [ "$answer" != "s" ] && [ "$answer" != "S" ]; then
                start_decoder "$dev_idx" "$signal_freq" "$answer"
            fi
        fi
    done < "$SIGNALS_FILE"
    
    echo ""
    echo -e "${GREEN}Auto-scan complete${NC}"
}

# Check dependencies
echo "Checking dependencies..."
for cmd in rtl_test rtl_fm rtl_power python3 bc; do
    if ! check_command "$cmd"; then
        echo -e "${RED}Missing required command: $cmd${NC}"
        exit 1
    fi
done
echo -e "${GREEN}All dependencies found${NC}"
echo ""

# Check if OpenWXSDR service is running
echo "Checking for running OpenWXSDR service..."
if systemctl is-active --quiet openwxsdr.service 2>/dev/null; then
    echo -e "${YELLOW}WARNING: openwxsdr.service is running${NC}"
    echo "This debug script requires exclusive access to RTL-SDR devices."
    echo "The service must be stopped temporarily."
    echo ""
    read -p "Stop openwxsdr.service now? (y/n): " answer
    if [ "$answer" = "y" ] || [ "$answer" = "Y" ]; then
        echo "Stopping openwxsdr.service..."
        sudo systemctl stop openwxsdr.service
        if systemctl is-active --quiet openwxsdr.service 2>/dev/null; then
            echo -e "${RED}Failed to stop service. Run manually: sudo systemctl stop openwxsdr.service${NC}"
            exit 1
        fi
        SERVICE_WAS_STOPPED=true
        echo -e "${GREEN}Service stopped${NC}"
        echo ""
        echo -e "${YELLOW}NOTE: Service will be automatically restarted when script exits${NC}"
        echo ""
        echo "Waiting 3 seconds for USB devices to settle..."
        sleep 3
        echo -e "${GREEN}Ready${NC}"
        echo ""
    else
        echo -e "${RED}Cannot proceed with service running${NC}"
        echo "Please stop the service manually:"
        echo "  sudo systemctl stop openwxsdr.service"
        echo ""
        echo "Then run this script again."
        exit 1
    fi
elif pgrep -f "openwxsdr.py" > /dev/null 2>&1; then
    echo -e "${YELLOW}WARNING: OpenWXSDR Python process detected${NC}"
    echo "Please stop OpenWXSDR before running this debug script:"
    echo "  pkill -f openwxsdr.py"
    echo ""
    read -p "Continue anyway? (y/n): " answer
    if [ "$answer" != "y" ] && [ "$answer" != "Y" ]; then
        exit 1
    fi
else
    echo -e "${GREEN}No conflicting processes detected${NC}"
fi
echo ""

# Start main menu
main_menu
