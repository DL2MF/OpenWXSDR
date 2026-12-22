#!/bin/bash
# OpenWXSDR Configuration Script
# Interactive configuration tool for config.yaml using whiptail
# Similar to raspi-config interface

set -e

# Colors for terminal output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

# Script directory and config path
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
CONFIG_FILE="$PROJECT_ROOT/config.yaml"
BACKUP_DIR="$PROJECT_ROOT/data/config_backups"

# Whiptail dimensions
WT_HEIGHT=20
WT_WIDTH=78
WT_MENU_HEIGHT=12

# Check if running as root (for some system operations)
# NOT_ROOT=0
# if [ "$EUID" -ne 0 ]; then
#   NOT_ROOT=1
# fi

#==============================================================================
# Utility Functions
#==============================================================================

check_dependencies() {
    local missing_deps=0
    
    if ! command -v whiptail &> /dev/null; then
        echo -e "${RED}Error: whiptail is not installed${NC}"
        echo "Install with: sudo apt-get install whiptail"
        missing_deps=1
    fi
    
    if ! command -v yq &> /dev/null; then
        echo -e "${YELLOW}Warning: yq is not installed. Using fallback sed/awk parsing.${NC}"
        echo "For better YAML handling, install yq: sudo wget -qO /usr/bin/yq https://github.com/mikefarah/yq/releases/latest/download/yq_linux_amd64 && sudo chmod +x /usr/bin/yq"
    fi
    
    if [ $missing_deps -eq 1 ]; then
        exit 1
    fi
}

backup_config() {
    mkdir -p "$BACKUP_DIR"
    local backup_file="$BACKUP_DIR/config.yaml.$(date +%Y%m%d_%H%M%S)"
    cp "$CONFIG_FILE" "$backup_file"
    echo -e "${GREEN}Backup created: $backup_file${NC}"
}

# Read value from YAML using yq or fallback
get_yaml_value() {
    local key="$1"
    
    if command -v yq &> /dev/null; then
        yq eval ".$key" "$CONFIG_FILE" 2>/dev/null || echo ""
    else
        # Fallback to grep/sed for simple keys
        grep -A 1 "^${key}:" "$CONFIG_FILE" | tail -n 1 | sed 's/^[[:space:]]*//' | sed "s/'//g" || echo ""
    fi
}

# Set value in YAML using yq or fallback
set_yaml_value() {
    local key="$1"
    local value="$2"
    
    if command -v yq &> /dev/null; then
        # Use yq for precise YAML editing
        yq eval ".$key = \"$value\"" -i "$CONFIG_FILE"
    else
        # Fallback to sed (less reliable but works for simple cases)
        # This is a simplified approach - may need adjustment for nested values
        sed -i "s|^\([[:space:]]*${key}:[[:space:]]*\).*|\1$value|" "$CONFIG_FILE"
    fi
}

show_message() {
    whiptail --title "$1" --msgbox "$2" $WT_HEIGHT $WT_WIDTH
}

show_error() {
    whiptail --title "Error" --msgbox "$1" $WT_HEIGHT $WT_WIDTH
}

#==============================================================================
# Station Configuration
#==============================================================================

configure_station() {
    while true; do
        CHOICE=$(whiptail --title "Station Configuration" --menu "Configure station identity and location" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Callsign" \
            "2" "Set Position (Lat/Lon/Alt)" \
            "3" "Set APRS Passcode" \
            "4" "Upload Position (Enable/Disable)" \
            "5" "Set Gateway Symbol" \
            "6" "Set Receiver & Antenna Info" \
            "7" "Set Upload Interval" \
            "8" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "station.callsign")
                NEW_VALUE=$(whiptail --inputbox "Enter station callsign (e.g., DL2MF-12):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Callsign" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "station.callsign" "$NEW_VALUE"
                    show_message "Success" "Callsign updated to: $NEW_VALUE"
                fi
                ;;
            2)
                CURRENT_LAT=$(get_yaml_value "station.lat")
                CURRENT_LON=$(get_yaml_value "station.lon")
                CURRENT_ALT=$(get_yaml_value "station.alt")
                
                NEW_LAT=$(whiptail --inputbox "Enter latitude (decimal degrees, N positive):" $WT_HEIGHT $WT_WIDTH "$CURRENT_LAT" --title "Latitude" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_LAT" ]; then
                    NEW_LON=$(whiptail --inputbox "Enter longitude (decimal degrees, E positive):" $WT_HEIGHT $WT_WIDTH "$CURRENT_LON" --title "Longitude" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_LON" ]; then
                        NEW_ALT=$(whiptail --inputbox "Enter altitude (metres ASL):" $WT_HEIGHT $WT_WIDTH "$CURRENT_ALT" --title "Altitude" 3>&1 1>&2 2>&3)
                        if [ $? -eq 0 ] && [ -n "$NEW_ALT" ]; then
                            set_yaml_value "station.lat" "$NEW_LAT"
                            set_yaml_value "station.lon" "$NEW_LON"
                            set_yaml_value "station.alt" "$NEW_ALT"
                            show_message "Success" "Position updated:\nLat: $NEW_LAT\nLon: $NEW_LON\nAlt: $NEW_ALT m"
                        fi
                    fi
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "station.aprs_passcode")
                NEW_VALUE=$(whiptail --inputbox "Enter APRS passcode:\n(Generate at https://apps.magicbug.co.uk/passcode/)" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "APRS Passcode" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "station.aprs_passcode" "$NEW_VALUE"
                    show_message "Success" "APRS passcode updated"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "station.upload_position")
                if whiptail --title "Upload Position" --yesno "Upload your listener position to networks?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "station.upload_position" "true"
                    show_message "Success" "Position upload enabled"
                else
                    set_yaml_value "station.upload_position" "false"
                    show_message "Success" "Position upload disabled"
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "station.gateway_symbol")
                NEW_VALUE=$(whiptail --inputbox "Enter APRS gateway symbol (e.g., /r for receiver, R0 for gateway):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Gateway Symbol" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "station.gateway_symbol" "$NEW_VALUE"
                    show_message "Success" "Gateway symbol updated to: $NEW_VALUE"
                fi
                ;;
            6)
                CURRENT_RX=$(get_yaml_value "station.receiver")
                CURRENT_ANT=$(get_yaml_value "station.antenna")
                
                NEW_RX=$(whiptail --inputbox "Enter receiver hardware description:" $WT_HEIGHT $WT_WIDTH "$CURRENT_RX" --title "Receiver" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_RX" ]; then
                    NEW_ANT=$(whiptail --inputbox "Enter antenna type:" $WT_HEIGHT $WT_WIDTH "$CURRENT_ANT" --title "Antenna" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_ANT" ]; then
                        set_yaml_value "station.receiver" "$NEW_RX"
                        set_yaml_value "station.antenna" "$NEW_ANT"
                        show_message "Success" "Receiver/Antenna info updated"
                    fi
                fi
                ;;
            7)
                CURRENT=$(get_yaml_value "station.upload_interval")
                NEW_VALUE=$(whiptail --inputbox "Enter gateway status upload interval (minutes, 15-720):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Upload Interval" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    if [ "$NEW_VALUE" -ge 15 ] && [ "$NEW_VALUE" -le 720 ]; then
                        set_yaml_value "station.upload_interval" "$NEW_VALUE"
                        show_message "Success" "Upload interval updated to: $NEW_VALUE minutes"
                    else
                        show_error "Invalid value. Must be between 15 and 720."
                    fi
                fi
                ;;
            8)
                CALLSIGN=$(get_yaml_value "station.callsign")
                LAT=$(get_yaml_value "station.lat")
                LON=$(get_yaml_value "station.lon")
                ALT=$(get_yaml_value "station.alt")
                UPLOAD_POS=$(get_yaml_value "station.upload_position")
                SYMBOL=$(get_yaml_value "station.gateway_symbol")
                RECEIVER=$(get_yaml_value "station.receiver")
                ANTENNA=$(get_yaml_value "station.antenna")
                
                show_message "Current Station Settings" "Callsign: $CALLSIGN\nLatitude: $LAT\nLongitude: $LON\nAltitude: $ALT m\nUpload Position: $UPLOAD_POS\nGateway Symbol: $SYMBOL\nReceiver: $RECEIVER\nAntenna: $ANTENNA"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# SDR Configuration
#==============================================================================

configure_sdr() {
    while true; do
        CURRENT_TYPE=$(get_yaml_value "sdr.type")
        
        CHOICE=$(whiptail --title "SDR Configuration" --menu "Configure SDR type and settings\nCurrent Type: $CURRENT_TYPE" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Select SDR Type" \
            "2" "Configure RTL-SDR" \
            "3" "Configure KA9Q Radio" \
            "4" "Configure Flux242" \
            "5" "Configure Airspy" \
            "6" "Enable/Disable Airspy Support" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                TYPE=$(whiptail --title "Select SDR Type" --radiolist "Choose SDR type:" $WT_HEIGHT $WT_WIDTH 4 \
                    "rtlsdr" "RTL-SDR USB Dongle" $([ "$CURRENT_TYPE" = "rtlsdr" ] && echo "ON" || echo "OFF") \
                    "ka9q" "KA9Q Radio" $([ "$CURRENT_TYPE" = "ka9q" ] && echo "ON" || echo "OFF") \
                    "flux242" "Flux242 Receiver" $([ "$CURRENT_TYPE" = "flux242" ] && echo "ON" || echo "OFF") \
                    "airspy" "Airspy Mini/R2" $([ "$CURRENT_TYPE" = "airspy" ] && echo "ON" || echo "OFF") \
                    3>&1 1>&2 2>&3)
                
                if [ $? -eq 0 ] && [ -n "$TYPE" ]; then
                    set_yaml_value "sdr.type" "$TYPE"
                    show_message "Success" "SDR type set to: $TYPE"
                fi
                ;;
            2)
                configure_rtlsdr
                ;;
            3)
                configure_ka9q
                ;;
            4)
                configure_flux242
                ;;
            5)
                configure_airspy
                ;;
            6)
                CURRENT=$(get_yaml_value "sdr.airspy_support")
                if whiptail --title "Airspy Support" --yesno "Enable Airspy support?\n(Requires installation via install.sh)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "sdr.airspy_support" "true"
                    show_message "Success" "Airspy support enabled"
                else
                    set_yaml_value "sdr.airspy_support" "false"
                    show_message "Success" "Airspy support disabled"
                fi
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_rtlsdr() {
    while true; do
        CHOICE=$(whiptail --title "RTL-SDR Configuration" --menu "Configure RTL-SDR devices" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Configure Device 1 (Primary Scanner)" \
            "2" "Configure Device 2" \
            "3" "Configure Device 3" \
            "4" "Configure Device 4" \
            "5" "View All Devices" \
            "B" "Back to SDR Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1|2|3|4)
                IDX=$((CHOICE - 1))
                configure_rtlsdr_device $IDX
                ;;
            5)
                show_rtlsdr_devices
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_rtlsdr_device() {
    local idx=$1
    
    while true; do
        CHOICE=$(whiptail --title "RTL-SDR Device $((idx + 1))" --menu "Configure device settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Serial Number" \
            "2" "Set Center Frequency" \
            "3" "Set Sample Rate" \
            "4" "Set Gain" \
            "5" "Set PPM Error" \
            "6" "Set Decoder Mode" \
            "7" "Set Max Channels (Channelizer)" \
            "8" "View Current Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].serial")
                NEW_VALUE=$(whiptail --inputbox "Enter serial number (e.g., NESDR001):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Serial Number" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].serial" "$NEW_VALUE"
                    show_message "Success" "Serial number updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].center_freq")
                NEW_VALUE=$(whiptail --inputbox "Enter center frequency in Hz (e.g., 404600000):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Center Frequency" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].center_freq" "$NEW_VALUE"
                    show_message "Success" "Center frequency updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].sample_rate")
                NEW_VALUE=$(whiptail --inputbox "Enter sample rate in Hz (e.g., 2400000):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Sample Rate" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].sample_rate" "$NEW_VALUE"
                    show_message "Success" "Sample rate updated"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].gain")
                NEW_VALUE=$(whiptail --inputbox "Enter gain (0 = auto, or 0-50):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Gain" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].gain" "$NEW_VALUE"
                    show_message "Success" "Gain updated"
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].ppm_error")
                NEW_VALUE=$(whiptail --inputbox "Enter PPM error correction:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "PPM Error" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].ppm_error" "$NEW_VALUE"
                    show_message "Success" "PPM error updated"
                fi
                ;;
            6)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].decoder_mode")
                MODE=$(whiptail --title "Decoder Mode" --radiolist "Choose decoder mode:" $WT_HEIGHT $WT_WIDTH 2 \
                    "legacy" "Legacy (rtl_fm + rs1729)" $([ "$CURRENT" = "legacy" ] && echo "ON" || echo "OFF") \
                    "channelizer" "Channelizer (experimental)" $([ "$CURRENT" = "channelizer" ] && echo "ON" || echo "OFF") \
                    3>&1 1>&2 2>&3)
                
                if [ $? -eq 0 ] && [ -n "$MODE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].decoder_mode" "$MODE"
                    show_message "Success" "Decoder mode set to: $MODE"
                fi
                ;;
            7)
                CURRENT=$(get_yaml_value "sdr.rtlsdr.devices[$idx].max_channels")
                NEW_VALUE=$(whiptail --inputbox "Enter max channels (1-4 for RTL-SDR):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Max Channels" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.rtlsdr.devices[$idx].max_channels" "$NEW_VALUE"
                    show_message "Success" "Max channels updated"
                fi
                ;;
            8)
                SERIAL=$(get_yaml_value "sdr.rtlsdr.devices[$idx].serial")
                FREQ=$(get_yaml_value "sdr.rtlsdr.devices[$idx].center_freq")
                RATE=$(get_yaml_value "sdr.rtlsdr.devices[$idx].sample_rate")
                GAIN=$(get_yaml_value "sdr.rtlsdr.devices[$idx].gain")
                PPM=$(get_yaml_value "sdr.rtlsdr.devices[$idx].ppm_error")
                MODE=$(get_yaml_value "sdr.rtlsdr.devices[$idx].decoder_mode")
                
                show_message "Device $((idx + 1)) Settings" "Serial: $SERIAL\nFreq: $FREQ Hz\nSample Rate: $RATE Hz\nGain: $GAIN\nPPM: $PPM\nDecoder: $MODE"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

show_rtlsdr_devices() {
    local info=""
    for i in {0..3}; do
        SERIAL=$(get_yaml_value "sdr.rtlsdr.devices[$i].serial")
        FREQ=$(get_yaml_value "sdr.rtlsdr.devices[$i].center_freq")
        if [ -n "$SERIAL" ]; then
            info="$info\nDevice $((i+1)): $SERIAL @ ${FREQ}Hz"
        fi
    done
    
    if [ -n "$info" ]; then
        show_message "RTL-SDR Devices" "$info"
    else
        show_message "RTL-SDR Devices" "No devices configured"
    fi
}

configure_ka9q() {
    while true; do
        CHOICE=$(whiptail --title "KA9Q Radio Configuration" --menu "Configure KA9Q Radio settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Multicast Group" \
            "2" "Set Port" \
            "3" "Set Network Interface" \
            "4" "Enable/Disable Dynamic Channels" \
            "5" "Set Radio Hostname" \
            "6" "Set Max Channels" \
            "7" "Configure Scanning Mode" \
            "8" "Set RTP Byte Swap" \
            "9" "View Current Settings" \
            "B" "Back to SDR Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "sdr.ka9q.multicast_group")
                NEW_VALUE=$(whiptail --inputbox "Enter multicast group address:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Multicast Group" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.ka9q.multicast_group" "$NEW_VALUE"
                    show_message "Success" "Multicast group updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "sdr.ka9q.port")
                NEW_VALUE=$(whiptail --inputbox "Enter RTP multicast port:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Port" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.ka9q.port" "$NEW_VALUE"
                    show_message "Success" "Port updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "sdr.ka9q.interface")
                NEW_VALUE=$(whiptail --inputbox "Enter network interface (e.g., eth0, wlan0):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Network Interface" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.ka9q.interface" "$NEW_VALUE"
                    show_message "Success" "Network interface updated"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "sdr.ka9q.enable_dynamic_channels")
                if whiptail --title "Dynamic Channels" --yesno "Enable dynamic channel management?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "sdr.ka9q.enable_dynamic_channels" "true"
                    show_message "Success" "Dynamic channels enabled"
                else
                    set_yaml_value "sdr.ka9q.enable_dynamic_channels" "false"
                    show_message "Success" "Dynamic channels disabled"
                fi
                ;;
            5)
                CURRENT_RADIO=$(get_yaml_value "sdr.ka9q.radio_hostname")
                CURRENT_PCM=$(get_yaml_value "sdr.ka9q.pcm_hostname")
                
                NEW_RADIO=$(whiptail --inputbox "Enter radio hostname:" $WT_HEIGHT $WT_WIDTH "$CURRENT_RADIO" --title "Radio Hostname" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_RADIO" ]; then
                    NEW_PCM=$(whiptail --inputbox "Enter PCM hostname:" $WT_HEIGHT $WT_WIDTH "$CURRENT_PCM" --title "PCM Hostname" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_PCM" ]; then
                        set_yaml_value "sdr.ka9q.radio_hostname" "$NEW_RADIO"
                        set_yaml_value "sdr.ka9q.pcm_hostname" "$NEW_PCM"
                        show_message "Success" "Hostnames updated"
                    fi
                fi
                ;;
            6)
                CURRENT=$(get_yaml_value "sdr.ka9q.max_channels")
                NEW_VALUE=$(whiptail --inputbox "Enter max concurrent channels (1-10):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Max Channels" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    if [ "$NEW_VALUE" -ge 1 ] && [ "$NEW_VALUE" -le 10 ]; then
                        set_yaml_value "sdr.ka9q.max_channels" "$NEW_VALUE"
                        show_message "Success" "Max channels updated"
                    else
                        show_error "Invalid value. Must be between 1 and 10."
                    fi
                fi
                ;;
            7)
                configure_ka9q_scanning
                ;;
            8)
                CURRENT=$(get_yaml_value "sdr.ka9q.rtp_byte_swap")
                if whiptail --title "RTP Byte Swap" --yesno "Enable RTP byte swapping?\n(Required for little-endian hosts)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "sdr.ka9q.rtp_byte_swap" "true"
                    show_message "Success" "RTP byte swap enabled"
                else
                    set_yaml_value "sdr.ka9q.rtp_byte_swap" "false"
                    show_message "Success" "RTP byte swap disabled"
                fi
                ;;
            9)
                MCAST=$(get_yaml_value "sdr.ka9q.multicast_group")
                PORT=$(get_yaml_value "sdr.ka9q.port")
                IFACE=$(get_yaml_value "sdr.ka9q.interface")
                DYN=$(get_yaml_value "sdr.ka9q.enable_dynamic_channels")
                RADIO=$(get_yaml_value "sdr.ka9q.radio_hostname")
                MAX=$(get_yaml_value "sdr.ka9q.max_channels")
                
                show_message "KA9Q Settings" "Multicast: $MCAST:$PORT\nInterface: $IFACE\nDynamic Channels: $DYN\nRadio Host: $RADIO\nMax Channels: $MAX"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_ka9q_scanning() {
    while true; do
        CHOICE=$(whiptail --title "KA9Q Scanning Mode" --menu "Configure spectrum scanning" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable Scanning" \
            "2" "Set Scan Interval" \
            "3" "Set Frequency Range" \
            "4" "Set Detection Threshold" \
            "5" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "sdr.ka9q.scanning_mode")
                if whiptail --title "Scanning Mode" --yesno "Enable DFT spectrum scanning?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "sdr.ka9q.scanning_mode" "true"
                    show_message "Success" "Scanning mode enabled"
                else
                    set_yaml_value "sdr.ka9q.scanning_mode" "false"
                    show_message "Success" "Scanning mode disabled"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "sdr.ka9q.scan_interval")
                NEW_VALUE=$(whiptail --inputbox "Enter scan interval (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Scan Interval" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.ka9q.scan_interval" "$NEW_VALUE"
                    show_message "Success" "Scan interval updated"
                fi
                ;;
            3)
                CURRENT_MIN=$(get_yaml_value "sdr.ka9q.scan_frequency_min")
                CURRENT_MAX=$(get_yaml_value "sdr.ka9q.scan_frequency_max")
                
                NEW_MIN=$(whiptail --inputbox "Enter minimum frequency (Hz):" $WT_HEIGHT $WT_WIDTH "$CURRENT_MIN" --title "Min Frequency" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_MIN" ]; then
                    NEW_MAX=$(whiptail --inputbox "Enter maximum frequency (Hz):" $WT_HEIGHT $WT_WIDTH "$CURRENT_MAX" --title "Max Frequency" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_MAX" ]; then
                        set_yaml_value "sdr.ka9q.scan_frequency_min" "$NEW_MIN"
                        set_yaml_value "sdr.ka9q.scan_frequency_max" "$NEW_MAX"
                        show_message "Success" "Frequency range updated"
                    fi
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "sdr.ka9q.detection_threshold")
                NEW_VALUE=$(whiptail --inputbox "Enter detection threshold (dB):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Detection Threshold" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.ka9q.detection_threshold" "$NEW_VALUE"
                    show_message "Success" "Detection threshold updated"
                fi
                ;;
            5)
                ENABLED=$(get_yaml_value "sdr.ka9q.scanning_mode")
                INTERVAL=$(get_yaml_value "sdr.ka9q.scan_interval")
                MIN=$(get_yaml_value "sdr.ka9q.scan_frequency_min")
                MAX=$(get_yaml_value "sdr.ka9q.scan_frequency_max")
                THRESH=$(get_yaml_value "sdr.ka9q.detection_threshold")
                
                show_message "Scanning Settings" "Enabled: $ENABLED\nInterval: $INTERVAL s\nRange: $MIN - $MAX Hz\nThreshold: $THRESH dB"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_flux242() {
    while true; do
        CHOICE=$(whiptail --title "Flux242 Configuration" --menu "Configure Flux242 receiver settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Center Frequency" \
            "2" "Set Sample Rate" \
            "3" "Set Gain" \
            "4" "Set PPM Error" \
            "5" "Set Detection Threshold" \
            "6" "Set UDP Ports" \
            "7" "Set Script Path" \
            "8" "View Current Settings" \
            "B" "Back to SDR Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "sdr.flux242.center_freq")
                NEW_VALUE=$(whiptail --inputbox "Enter center frequency in Hz:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Center Frequency" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.flux242.center_freq" "$NEW_VALUE"
                    show_message "Success" "Center frequency updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "sdr.flux242.sample_rate")
                NEW_VALUE=$(whiptail --inputbox "Enter sample rate in Hz (2400000 recommended):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Sample Rate" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.flux242.sample_rate" "$NEW_VALUE"
                    show_message "Success" "Sample rate updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "sdr.flux242.gain")
                NEW_VALUE=$(whiptail --inputbox "Enter gain (0 = auto, or 0-50):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Gain" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.flux242.gain" "$NEW_VALUE"
                    show_message "Success" "Gain updated"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "sdr.flux242.ppm_error")
                NEW_VALUE=$(whiptail --inputbox "Enter PPM error correction:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "PPM Error" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.flux242.ppm_error" "$NEW_VALUE"
                    show_message "Success" "PPM error updated"
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "sdr.flux242.threshold")
                NEW_VALUE=$(whiptail --inputbox "Enter detection threshold in dB (4-5 recommended):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Detection Threshold" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.flux242.threshold" "$NEW_VALUE"
                    show_message "Success" "Detection threshold updated"
                fi
                ;;
            6)
                UDP_PORT=$(get_yaml_value "sdr.flux242.udp_port")
                POWER_PORT=$(get_yaml_value "sdr.flux242.power_port")
                DEBUG_PORT=$(get_yaml_value "sdr.flux242.debug_port")
                
                NEW_UDP=$(whiptail --inputbox "Enter UDP port for decoded JSON:" $WT_HEIGHT $WT_WIDTH "$UDP_PORT" --title "UDP Port" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_UDP" ]; then
                    set_yaml_value "sdr.flux242.udp_port" "$NEW_UDP"
                    show_message "Success" "UDP ports can be configured in config.yaml"
                fi
                ;;
            7)
                CURRENT=$(get_yaml_value "sdr.flux242.script_path")
                NEW_VALUE=$(whiptail --inputbox "Enter ABSOLUTE path to receivemultisonde.sh:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Script Path" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.flux242.script_path" "$NEW_VALUE"
                    show_message "Success" "Script path updated"
                fi
                ;;
            8)
                FREQ=$(get_yaml_value "sdr.flux242.center_freq")
                RATE=$(get_yaml_value "sdr.flux242.sample_rate")
                GAIN=$(get_yaml_value "sdr.flux242.gain")
                THRESH=$(get_yaml_value "sdr.flux242.threshold")
                SCRIPT=$(get_yaml_value "sdr.flux242.script_path")
                
                show_message "Flux242 Settings" "Center Freq: $FREQ Hz\nSample Rate: $RATE Hz\nGain: $GAIN\nThreshold: $THRESH dB\nScript: $SCRIPT"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_airspy() {
    while true; do
        CHOICE=$(whiptail --title "Airspy Configuration" --menu "Configure Airspy Mini/R2 settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Serial Number" \
            "2" "Set Center Frequency" \
            "3" "Set Sample Rate" \
            "4" "Set Decode Mode" \
            "5" "Set Gain Settings" \
            "6" "Set Max Channels" \
            "7" "Set Detection Threshold" \
            "8" "Set PPM Correction" \
            "9" "View Current Settings" \
            "B" "Back to SDR Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "sdr.airspy.serial")
                NEW_VALUE=$(whiptail --inputbox "Enter serial number (leave empty for first device):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Serial Number" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ]; then
                    set_yaml_value "sdr.airspy.serial" "$NEW_VALUE"
                    show_message "Success" "Serial number updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "sdr.airspy.center_freq")
                NEW_VALUE=$(whiptail --inputbox "Enter center frequency in Hz:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Center Frequency" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.airspy.center_freq" "$NEW_VALUE"
                    show_message "Success" "Center frequency updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "sdr.airspy.sample_rate")
                RATE=$(whiptail --title "Sample Rate" --radiolist "Choose sample rate:" $WT_HEIGHT $WT_WIDTH 4 \
                    "3000000" "3 MHz (Airspy Mini)" $([ "$CURRENT" = "3000000" ] && echo "ON" || echo "OFF") \
                    "6000000" "6 MHz (Airspy Mini)" $([ "$CURRENT" = "6000000" ] && echo "ON" || echo "OFF") \
                    "2500000" "2.5 MHz (Airspy R2)" $([ "$CURRENT" = "2500000" ] && echo "ON" || echo "OFF") \
                    "10000000" "10 MHz (Airspy R2)" $([ "$CURRENT" = "10000000" ] && echo "ON" || echo "OFF") \
                    3>&1 1>&2 2>&3)
                
                if [ $? -eq 0 ] && [ -n "$RATE" ]; then
                    set_yaml_value "sdr.airspy.sample_rate" "$RATE"
                    show_message "Success" "Sample rate set to: $RATE Hz"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "sdr.airspy.decode_mode")
                MODE=$(whiptail --title "Decode Mode" --radiolist "Choose decode mode:" $WT_HEIGHT $WT_WIDTH 2 \
                    "legacy" "Legacy (reliable airspy_rx path)" $([ "$CURRENT" = "legacy" ] && echo "ON" || echo "OFF") \
                    "channelizer" "Channelizer (experimental)" $([ "$CURRENT" = "channelizer" ] && echo "ON" || echo "OFF") \
                    3>&1 1>&2 2>&3)
                
                if [ $? -eq 0 ] && [ -n "$MODE" ]; then
                    set_yaml_value "sdr.airspy.decode_mode" "$MODE"
                    show_message "Success" "Decode mode set to: $MODE"
                fi
                ;;
            5)
                CURRENT_GAIN=$(get_yaml_value "sdr.airspy.gain")
                CURRENT_SCAN=$(get_yaml_value "sdr.airspy.scan_gain")
                CURRENT_FALLBACK=$(get_yaml_value "sdr.airspy.scan_gain_fallback")
                
                NEW_GAIN=$(whiptail --inputbox "Enter decode gain (0-14):" $WT_HEIGHT $WT_WIDTH "$CURRENT_GAIN" --title "Decode Gain" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_GAIN" ]; then
                    NEW_SCAN=$(whiptail --inputbox "Enter scan gain (0-14):" $WT_HEIGHT $WT_WIDTH "$CURRENT_SCAN" --title "Scan Gain" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_SCAN" ]; then
                        NEW_FALLBACK=$(whiptail --inputbox "Enter fallback scan gain (0-14):" $WT_HEIGHT $WT_WIDTH "$CURRENT_FALLBACK" --title "Fallback Gain" 3>&1 1>&2 2>&3)
                        if [ $? -eq 0 ] && [ -n "$NEW_FALLBACK" ]; then
                            set_yaml_value "sdr.airspy.gain" "$NEW_GAIN"
                            set_yaml_value "sdr.airspy.scan_gain" "$NEW_SCAN"
                            set_yaml_value "sdr.airspy.scan_gain_fallback" "$NEW_FALLBACK"
                            show_message "Success" "Gain settings updated"
                        fi
                    fi
                fi
                ;;
            6)
                CURRENT=$(get_yaml_value "sdr.airspy.max_channels")
                NEW_VALUE=$(whiptail --inputbox "Enter max channels (1-8 for Airspy):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Max Channels" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.airspy.max_channels" "$NEW_VALUE"
                    show_message "Success" "Max channels updated"
                fi
                ;;
            7)
                CURRENT=$(get_yaml_value "sdr.airspy.detection_threshold")
                NEW_VALUE=$(whiptail --inputbox "Enter detection threshold (dB):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Detection Threshold" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.airspy.detection_threshold" "$NEW_VALUE"
                    show_message "Success" "Detection threshold updated"
                fi
                ;;
            8)
                CURRENT=$(get_yaml_value "sdr.airspy.ppm_correction")
                NEW_VALUE=$(whiptail --inputbox "Enter PPM correction:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "PPM Correction" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sdr.airspy.ppm_correction" "$NEW_VALUE"
                    show_message "Success" "PPM correction updated"
                fi
                ;;
            9)
                FREQ=$(get_yaml_value "sdr.airspy.center_freq")
                RATE=$(get_yaml_value "sdr.airspy.sample_rate")
                MODE=$(get_yaml_value "sdr.airspy.decode_mode")
                GAIN=$(get_yaml_value "sdr.airspy.gain")
                MAX=$(get_yaml_value "sdr.airspy.max_channels")
                
                show_message "Airspy Settings" "Center Freq: $FREQ Hz\nSample Rate: $RATE Hz\nMode: $MODE\nGain: $GAIN\nMax Channels: $MAX"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# Detection & Receivers Configuration
#==============================================================================

configure_detection() {
    while true; do
        CHOICE=$(whiptail --title "Detection & Receivers" --menu "Configure signal detection and receiver settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Frequency Ranges" \
            "2" "Set Frequency Blacklist" \
            "3" "Configure Priority Frequency" \
            "4" "Set Detection Thresholds" \
            "5" "Configure DFT Detection" \
            "6" "Set Max Concurrent Decoders" \
            "7" "Set Receiver Bandwidth" \
            "8" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                show_message "Frequency Ranges" "Edit frequency ranges directly in config.yaml\nunder detection.freq_ranges\n\nExample:\nfreq_ranges:\n  - [400000000, 406000000]"
                ;;
            2)
                CURRENT=$(get_yaml_value "detection.frequency_blacklist")
                show_message "Frequency Blacklist" "Current blacklist: $CURRENT\n\nEdit directly in config.yaml under:\ndetection.frequency_blacklist\n\nExample (MHz):\nfrequency_blacklist: [401.90, 403.20]"
                ;;
            3)
                configure_priority_freq
                ;;
            4)
                configure_thresholds
                ;;
            5)
                configure_dft_detection
                ;;
            6)
                CURRENT=$(get_yaml_value "receivers.max_concurrent")
                NEW_VALUE=$(whiptail --inputbox "Enter max concurrent decoders per device (1 recommended):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Max Concurrent" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "receivers.max_concurrent" "$NEW_VALUE"
                    show_message "Success" "Max concurrent decoders updated"
                fi
                ;;
            7)
                CURRENT=$(get_yaml_value "receivers.bandwidth")
                NEW_VALUE=$(whiptail --inputbox "Enter receiver bandwidth (Hz):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Bandwidth" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "receivers.bandwidth" "$NEW_VALUE"
                    show_message "Success" "Receiver bandwidth updated"
                fi
                ;;
            8)
                THRESH=$(get_yaml_value "detection.detection_threshold")
                SCAN_THRESH=$(get_yaml_value "detection.scan_threshold")
                MAX_CONC=$(get_yaml_value "receivers.max_concurrent")
                BW=$(get_yaml_value "receivers.bandwidth")
                DFT=$(get_yaml_value "detection.use_dft_detect")
                
                show_message "Detection Settings" "Detection Threshold: $THRESH dB\nScan Threshold: $SCAN_THRESH dB\nMax Concurrent: $MAX_CONC\nBandwidth: $BW Hz\nDFT Detection: $DFT"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_priority_freq() {
    while true; do
        CHOICE=$(whiptail --title "Priority Frequency" --menu "Configure priority frequency checking" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Priority Frequency" \
            "2" "Set Expected Sonde Type" \
            "3" "Set Check Timeout" \
            "4" "Disable Priority Check" \
            "5" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "detection.priority_frequency")
                NEW_VALUE=$(whiptail --inputbox "Enter priority frequency in MHz (e.g., 403.09):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Priority Frequency" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.priority_frequency" "$NEW_VALUE"
                    show_message "Success" "Priority frequency updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "detection.priority_sonde_type")
                TYPE=$(whiptail --title "Sonde Type" --radiolist "Choose expected sonde type:" $WT_HEIGHT $WT_WIDTH 7 \
                    "RS41" "Vaisala RS41" $([ "$CURRENT" = "RS41" ] && echo "ON" || echo "OFF") \
                    "RS92" "Vaisala RS92" $([ "$CURRENT" = "RS92" ] && echo "ON" || echo "OFF") \
                    "DFM" "Graw DFM" $([ "$CURRENT" = "DFM" ] && echo "ON" || echo "OFF") \
                    "M10" "Meteomodem M10" $([ "$CURRENT" = "M10" ] && echo "ON" || echo "OFF") \
                    "M20" "Meteomodem M20" $([ "$CURRENT" = "M20" ] && echo "ON" || echo "OFF") \
                    "iMet" "InterMet iMet" $([ "$CURRENT" = "iMet" ] && echo "ON" || echo "OFF") \
                    "null" "Auto-detect" $([ "$CURRENT" = "null" ] && echo "ON" || echo "OFF") \
                    3>&1 1>&2 2>&3)
                
                if [ $? -eq 0 ] && [ -n "$TYPE" ]; then
                    set_yaml_value "detection.priority_sonde_type" "$TYPE"
                    show_message "Success" "Expected sonde type set to: $TYPE"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "detection.priority_check_timeout")
                NEW_VALUE=$(whiptail --inputbox "Enter check timeout (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Check Timeout" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.priority_check_timeout" "$NEW_VALUE"
                    show_message "Success" "Check timeout updated"
                fi
                ;;
            4)
                set_yaml_value "detection.priority_frequency" "null"
                show_message "Success" "Priority frequency check disabled"
                ;;
            5)
                FREQ=$(get_yaml_value "detection.priority_frequency")
                TYPE=$(get_yaml_value "detection.priority_sonde_type")
                TIMEOUT=$(get_yaml_value "detection.priority_check_timeout")
                
                show_message "Priority Settings" "Frequency: $FREQ MHz\nType: $TYPE\nTimeout: $TIMEOUT s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_thresholds() {
    while true; do
        CHOICE=$(whiptail --title "Detection Thresholds" --menu "Configure signal detection thresholds" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set FFT Size" \
            "2" "Set Detection Threshold (RTL-SDR)" \
            "3" "Set Scan Threshold (Airspy)" \
            "4" "Set Scan Check Time" \
            "5" "Set DC Notch Width" \
            "6" "Set Failed Decode Cooldown" \
            "7" "RS41 Fast-Path Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "detection.fft_size")
                NEW_VALUE=$(whiptail --inputbox "Enter FFT size (power of 2, e.g., 2048):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "FFT Size" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.fft_size" "$NEW_VALUE"
                    show_message "Success" "FFT size updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "detection.detection_threshold")
                NEW_VALUE=$(whiptail --inputbox "Enter detection threshold (dB above noise):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Detection Threshold" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.detection_threshold" "$NEW_VALUE"
                    show_message "Success" "Detection threshold updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "detection.scan_threshold")
                NEW_VALUE=$(whiptail --inputbox "Enter scan threshold for Airspy (dB):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Scan Threshold" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.scan_threshold" "$NEW_VALUE"
                    show_message "Success" "Scan threshold updated"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "detection.scan_check_time")
                NEW_VALUE=$(whiptail --inputbox "Enter scan check time (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Scan Check Time" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.scan_check_time" "$NEW_VALUE"
                    show_message "Success" "Scan check time updated"
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "detection.dc_notch_hz")
                NEW_VALUE=$(whiptail --inputbox "Enter DC notch width (Hz):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "DC Notch" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.dc_notch_hz" "$NEW_VALUE"
                    show_message "Success" "DC notch width updated"
                fi
                ;;
            6)
                CURRENT=$(get_yaml_value "detection.failed_decode_cooldown_s")
                NEW_VALUE=$(whiptail --inputbox "Enter failed decode cooldown (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Cooldown" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.failed_decode_cooldown_s" "$NEW_VALUE"
                    show_message "Success" "Cooldown updated"
                fi
                ;;
            7)
                configure_rs41_fastpath
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_rs41_fastpath() {
    CURRENT=$(get_yaml_value "detection.rs41_fastpath")
    if whiptail --title "RS41 Fast-Path" --yesno "Enable RS41 fast-path detection?\n(Skip DFT for signals matching RS41 bandwidth)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
        set_yaml_value "detection.rs41_fastpath" "true"
        show_message "Success" "RS41 fast-path enabled"
    else
        set_yaml_value "detection.rs41_fastpath" "false"
        show_message "Success" "RS41 fast-path disabled"
    fi
}

configure_dft_detection() {
    while true; do
        CHOICE=$(whiptail --title "DFT Detection" --menu "Configure DFT-based sonde type detection" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable DFT Detection" \
            "2" "Set DFT Binary Path" \
            "3" "Set Sample Duration" \
            "4" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "detection.use_dft_detect")
                if whiptail --title "DFT Detection" --yesno "Enable DFT correlation detection?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "detection.use_dft_detect" "true"
                    show_message "Success" "DFT detection enabled"
                else
                    set_yaml_value "detection.use_dft_detect" "false"
                    show_message "Success" "DFT detection disabled"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "detection.dft_detect_path")
                NEW_VALUE=$(whiptail --inputbox "Enter path to dft_detect binary:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "DFT Binary Path" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.dft_detect_path" "$NEW_VALUE"
                    show_message "Success" "DFT binary path updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "detection.dft_sample_duration")
                NEW_VALUE=$(whiptail --inputbox "Enter IQ sample duration for analysis (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Sample Duration" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "detection.dft_sample_duration" "$NEW_VALUE"
                    show_message "Success" "Sample duration updated"
                fi
                ;;
            4)
                ENABLED=$(get_yaml_value "detection.use_dft_detect")
                PATH=$(get_yaml_value "detection.dft_detect_path")
                DURATION=$(get_yaml_value "detection.dft_sample_duration")
                
                show_message "DFT Settings" "Enabled: $ENABLED\nBinary Path: $PATH\nSample Duration: $DURATION s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# Decoders Configuration
#==============================================================================

configure_decoders() {
    while true; do
        CHOICE=$(whiptail --title "Decoders Configuration" --menu "Configure decoder settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set RS1729 Decoder Path" \
            "2" "Enable/Disable Soft Decoding" \
            "3" "Enable/Disable Live Signal Metrics" \
            "4" "Set Startup Timeout" \
            "5" "Set Max Idle Time" \
            "6" "Set Manual Idle Time" \
            "7" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "decoders.rs1729_path")
                NEW_VALUE=$(whiptail --inputbox "Enter path to rs1729 decoders:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "RS1729 Path" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "decoders.rs1729_path" "$NEW_VALUE"
                    show_message "Success" "RS1729 path updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "decoders.soft_decode")
                if whiptail --title "Soft Decoding" --yesno "Enable soft-decision decoding?\n(~2 dB more sensitive)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "decoders.soft_decode" "true"
                    show_message "Success" "Soft decoding enabled"
                else
                    set_yaml_value "decoders.soft_decode" "false"
                    show_message "Success" "Soft decoding disabled"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "decoders.live_signal_metrics")
                if whiptail --title "Live Signal Metrics" --yesno "Enable live RSSI/SNR metrics?\n(May cause stalls under CPU load)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "decoders.live_signal_metrics" "true"
                    show_message "Success" "Live signal metrics enabled"
                else
                    set_yaml_value "decoders.live_signal_metrics" "false"
                    show_message "Success" "Live signal metrics disabled"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "decoders.startup_timeout")
                NEW_VALUE=$(whiptail --inputbox "Enter startup timeout (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Startup Timeout" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "decoders.startup_timeout" "$NEW_VALUE"
                    show_message "Success" "Startup timeout updated"
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "decoders.max_idle_time")
                NEW_VALUE=$(whiptail --inputbox "Enter max idle time before stopping (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Max Idle Time" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "decoders.max_idle_time" "$NEW_VALUE"
                    show_message "Success" "Max idle time updated"
                fi
                ;;
            6)
                CURRENT=$(get_yaml_value "decoders.manual_idle_time")
                NEW_VALUE=$(whiptail --inputbox "Enter manual decoder idle time (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Manual Idle Time" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "decoders.manual_idle_time" "$NEW_VALUE"
                    show_message "Success" "Manual idle time updated"
                fi
                ;;
            7)
                PATH=$(get_yaml_value "decoders.rs1729_path")
                SOFT=$(get_yaml_value "decoders.soft_decode")
                LIVE=$(get_yaml_value "decoders.live_signal_metrics")
                STARTUP=$(get_yaml_value "decoders.startup_timeout")
                IDLE=$(get_yaml_value "decoders.max_idle_time")
                
                show_message "Decoder Settings" "RS1729 Path: $PATH\nSoft Decode: $SOFT\nLive Metrics: $LIVE\nStartup Timeout: $STARTUP s\nMax Idle: $IDLE s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# Web UI Configuration
#==============================================================================

configure_webui() {
    while true; do
        CHOICE=$(whiptail --title "Web UI Configuration" --menu "Configure web interface settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable Web UI" \
            "2" "Set Host & Port" \
            "3" "Enable/Disable Debug Mode" \
            "4" "Configure Map Settings" \
            "5" "Set Sonde Retention Time" \
            "6" "Set External URL Provider" \
            "7" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "webui.enabled")
                if whiptail --title "Web UI" --yesno "Enable web user interface?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "webui.enabled" "true"
                    show_message "Success" "Web UI enabled"
                else
                    set_yaml_value "webui.enabled" "false"
                    show_message "Success" "Web UI disabled"
                fi
                ;;
            2)
                CURRENT_HOST=$(get_yaml_value "webui.host")
                CURRENT_PORT=$(get_yaml_value "webui.port")
                
                NEW_HOST=$(whiptail --inputbox "Enter host (0.0.0.0 for all interfaces):" $WT_HEIGHT $WT_WIDTH "$CURRENT_HOST" --title "Host" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_HOST" ]; then
                    NEW_PORT=$(whiptail --inputbox "Enter port:" $WT_HEIGHT $WT_WIDTH "$CURRENT_PORT" --title "Port" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_PORT" ]; then
                        set_yaml_value "webui.host" "$NEW_HOST"
                        set_yaml_value "webui.port" "$NEW_PORT"
                        show_message "Success" "Host and port updated"
                    fi
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "webui.debug")
                if whiptail --title "Debug Mode" --yesno "Enable web UI debug mode?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "webui.debug" "true"
                    show_message "Success" "Debug mode enabled"
                else
                    set_yaml_value "webui.debug" "false"
                    show_message "Success" "Debug mode disabled"
                fi
                ;;
            4)
                configure_map
                ;;
            5)
                CURRENT=$(get_yaml_value "webui.sonde_retention_time")
                NEW_VALUE=$(whiptail --inputbox "Enter sonde retention time (seconds, 0 = immediate removal):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Retention Time" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "webui.sonde_retention_time" "$NEW_VALUE"
                    show_message "Success" "Sonde retention time updated"
                fi
                ;;
            6)
                configure_external_url
                ;;
            7)
                ENABLED=$(get_yaml_value "webui.enabled")
                HOST=$(get_yaml_value "webui.host")
                PORT=$(get_yaml_value "webui.port")
                DEBUG=$(get_yaml_value "webui.debug")
                RETENTION=$(get_yaml_value "webui.sonde_retention_time")
                
                show_message "Web UI Settings" "Enabled: $ENABLED\nHost: $HOST\nPort: $PORT\nDebug: $DEBUG\nRetention: $RETENTION s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_map() {
    while true; do
        CHOICE=$(whiptail --title "Map Configuration" --menu "Configure map settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Default Position" \
            "2" "Set Default Zoom" \
            "3" "Set Tile Server" \
            "4" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT_LAT=$(get_yaml_value "webui.map.default_lat")
                CURRENT_LON=$(get_yaml_value "webui.map.default_lon")
                
                NEW_LAT=$(whiptail --inputbox "Enter default map latitude:" $WT_HEIGHT $WT_WIDTH "$CURRENT_LAT" --title "Latitude" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_LAT" ]; then
                    NEW_LON=$(whiptail --inputbox "Enter default map longitude:" $WT_HEIGHT $WT_WIDTH "$CURRENT_LON" --title "Longitude" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_LON" ]; then
                        set_yaml_value "webui.map.default_lat" "$NEW_LAT"
                        set_yaml_value "webui.map.default_lon" "$NEW_LON"
                        show_message "Success" "Map position updated"
                    fi
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "webui.map.default_zoom")
                NEW_VALUE=$(whiptail --inputbox "Enter default zoom level (1-18):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Zoom Level" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "webui.map.default_zoom" "$NEW_VALUE"
                    show_message "Success" "Zoom level updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "webui.map.tile_server")
                NEW_VALUE=$(whiptail --inputbox "Enter tile server URL:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Tile Server" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "webui.map.tile_server" "$NEW_VALUE"
                    show_message "Success" "Tile server updated"
                fi
                ;;
            4)
                LAT=$(get_yaml_value "webui.map.default_lat")
                LON=$(get_yaml_value "webui.map.default_lon")
                ZOOM=$(get_yaml_value "webui.map.default_zoom")
                TILES=$(get_yaml_value "webui.map.tile_server")
                
                show_message "Map Settings" "Default Position: $LAT, $LON\nZoom: $ZOOM\nTile Server: $TILES"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_external_url() {
    CURRENT=$(get_yaml_value "webui.external_url_provider")
    PROVIDER=$(whiptail --title "External URL Provider" --radiolist "Choose external URL provider:" $WT_HEIGHT $WT_WIDTH 3 \
        "openwx" "OpenWX" $([ "$CURRENT" = "openwx" ] && echo "ON" || echo "OFF") \
        "sondehub" "SondeHub" $([ "$CURRENT" = "sondehub" ] && echo "ON" || echo "OFF") \
        "custom" "Custom URL" $([ "$CURRENT" = "custom" ] && echo "ON" || echo "OFF") \
        3>&1 1>&2 2>&3)
    
    if [ $? -eq 0 ] && [ -n "$PROVIDER" ]; then
        set_yaml_value "webui.external_url_provider" "$PROVIDER"
        
        if [ "$PROVIDER" = "custom" ]; then
            CURRENT_CUSTOM=$(get_yaml_value "webui.external_url_custom")
            NEW_CUSTOM=$(whiptail --inputbox "Enter custom URL template (use <sondeid> placeholder):" $WT_HEIGHT $WT_WIDTH "$CURRENT_CUSTOM" --title "Custom URL" 3>&1 1>&2 2>&3)
            if [ $? -eq 0 ] && [ -n "$NEW_CUSTOM" ]; then
                set_yaml_value "webui.external_url_custom" "$NEW_CUSTOM"
            fi
        fi
        
        show_message "Success" "External URL provider set to: $PROVIDER"
    fi
}

#==============================================================================
# Output Configuration
#==============================================================================

configure_output() {
    while true; do
        CHOICE=$(whiptail --title "Output Configuration" --menu "Configure data output settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Configure UDP Output" \
            "2" "Configure Channelizer Status" \
            "3" "Set Update Interval" \
            "4" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                configure_udp_output
                ;;
            2)
                configure_channelizer_status
                ;;
            3)
                CURRENT=$(get_yaml_value "output.update_interval")
                NEW_VALUE=$(whiptail --inputbox "Enter telemetry update interval (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Update Interval" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "output.update_interval" "$NEW_VALUE"
                    show_message "Success" "Update interval updated"
                fi
                ;;
            4)
                UDP_ENABLED=$(get_yaml_value "output.udp.enabled")
                UDP_PORT=$(get_yaml_value "output.udp.port")
                CHAN_ENABLED=$(get_yaml_value "output.channelizer_status.enabled")
                UPDATE=$(get_yaml_value "output.update_interval")
                
                show_message "Output Settings" "UDP Enabled: $UDP_ENABLED\nUDP Port: $UDP_PORT\nChannelizer Status: $CHAN_ENABLED\nUpdate Interval: $UPDATE s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_udp_output() {
    while true; do
        CHOICE=$(whiptail --title "UDP Output" --menu "Configure UDP JSON output" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable UDP Output" \
            "2" "Set Host" \
            "3" "Set Port" \
            "4" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "output.udp.enabled")
                if whiptail --title "UDP Output" --yesno "Enable UDP JSON output?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "output.udp.enabled" "true"
                    show_message "Success" "UDP output enabled"
                else
                    set_yaml_value "output.udp.enabled" "false"
                    show_message "Success" "UDP output disabled"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "output.udp.host")
                NEW_VALUE=$(whiptail --inputbox "Enter UDP host:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "UDP Host" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "output.udp.host" "$NEW_VALUE"
                    show_message "Success" "UDP host updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "output.udp.port")
                NEW_VALUE=$(whiptail --inputbox "Enter UDP port:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "UDP Port" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "output.udp.port" "$NEW_VALUE"
                    show_message "Success" "UDP port updated"
                fi
                ;;
            4)
                ENABLED=$(get_yaml_value "output.udp.enabled")
                HOST=$(get_yaml_value "output.udp.host")
                PORT=$(get_yaml_value "output.udp.port")
                
                show_message "UDP Settings" "Enabled: $ENABLED\nHost: $HOST\nPort: $PORT"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_channelizer_status() {
    while true; do
        CHOICE=$(whiptail --title "Channelizer Status" --menu "Configure channelizer status output" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable Status Output" \
            "2" "Set Host" \
            "3" "Set Port" \
            "4" "Set Update Interval" \
            "5" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "output.channelizer_status.enabled")
                if whiptail --title "Channelizer Status" --yesno "Enable channelizer status output?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "output.channelizer_status.enabled" "true"
                    show_message "Success" "Channelizer status enabled"
                else
                    set_yaml_value "output.channelizer_status.enabled" "false"
                    show_message "Success" "Channelizer status disabled"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "output.channelizer_status.host")
                NEW_VALUE=$(whiptail --inputbox "Enter status output host:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Host" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "output.channelizer_status.host" "$NEW_VALUE"
                    show_message "Success" "Host updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "output.channelizer_status.port")
                NEW_VALUE=$(whiptail --inputbox "Enter status output port:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Port" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "output.channelizer_status.port" "$NEW_VALUE"
                    show_message "Success" "Port updated"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "output.channelizer_status.update_interval")
                NEW_VALUE=$(whiptail --inputbox "Enter status update interval (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Update Interval" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "output.channelizer_status.update_interval" "$NEW_VALUE"
                    show_message "Success" "Update interval updated"
                fi
                ;;
            5)
                ENABLED=$(get_yaml_value "output.channelizer_status.enabled")
                HOST=$(get_yaml_value "output.channelizer_status.host")
                PORT=$(get_yaml_value "output.channelizer_status.port")
                INTERVAL=$(get_yaml_value "output.channelizer_status.update_interval")
                
                show_message "Channelizer Status" "Enabled: $ENABLED\nHost: $HOST\nPort: $PORT\nInterval: $INTERVAL s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# Upload & Import Configuration
#==============================================================================

configure_upload() {
    while true; do
        CHOICE=$(whiptail --title "Upload & Import" --menu "Configure upload and import settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Configure OpenWX Upload" \
            "2" "Configure SondeHub Upload" \
            "3" "Configure Import API" \
            "4" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                configure_openwx
                ;;
            2)
                configure_sondehub
                ;;
            3)
                configure_import_api
                ;;
            4)
                OPENWX_MQTT=$(get_yaml_value "openwx.mqtt.enabled")
                SONDEHUB=$(get_yaml_value "sondehub.enabled")
                IMPORT=$(get_yaml_value "import_api.enabled")
                
                show_message "Upload/Import Status" "OpenWX MQTT: $OPENWX_MQTT\nSondeHub: $SONDEHUB\nImport API: $IMPORT"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_openwx() {
    while true; do
        CHOICE=$(whiptail --title "OpenWX Upload" --menu "Configure OpenWX upload settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Configure MQTT Upload" \
            "2" "Configure HTTP Upload" \
            "3" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                configure_openwx_mqtt
                ;;
            2)
                configure_openwx_http
                ;;
            3)
                MQTT_ENABLED=$(get_yaml_value "openwx.mqtt.enabled")
                MQTT_SERVER=$(get_yaml_value "openwx.mqtt.server")
                HTTP_ENABLED=$(get_yaml_value "openwx.http.enabled")
                
                show_message "OpenWX Settings" "MQTT Enabled: $MQTT_ENABLED\nMQTT Server: $MQTT_SERVER\nHTTP Enabled: $HTTP_ENABLED"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_openwx_mqtt() {
    while true; do
        CHOICE=$(whiptail --title "OpenWX MQTT" --menu "Configure OpenWX MQTT upload" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable MQTT" \
            "2" "Set Server & Port" \
            "3" "Set Credentials" \
            "4" "Set Topic Prefix & Client ID" \
            "5" "Configure TLS" \
            "6" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "openwx.mqtt.enabled")
                if whiptail --title "OpenWX MQTT" --yesno "Enable OpenWX MQTT upload?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "openwx.mqtt.enabled" "true"
                    show_message "Success" "OpenWX MQTT enabled"
                else
                    set_yaml_value "openwx.mqtt.enabled" "false"
                    show_message "Success" "OpenWX MQTT disabled"
                fi
                ;;
            2)
                CURRENT_SERVER=$(get_yaml_value "openwx.mqtt.server")
                CURRENT_PORT=$(get_yaml_value "openwx.mqtt.port")
                
                NEW_SERVER=$(whiptail --inputbox "Enter MQTT broker hostname or IP:" $WT_HEIGHT $WT_WIDTH "$CURRENT_SERVER" --title "MQTT Server" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_SERVER" ]; then
                    NEW_PORT=$(whiptail --inputbox "Enter MQTT broker port (1883 = plain, 8883 = TLS):" $WT_HEIGHT $WT_WIDTH "$CURRENT_PORT" --title "MQTT Port" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_PORT" ]; then
                        set_yaml_value "openwx.mqtt.server" "$NEW_SERVER"
                        set_yaml_value "openwx.mqtt.port" "$NEW_PORT"
                        show_message "Success" "MQTT server/port updated"
                    fi
                fi
                ;;
            3)
                CURRENT_USER=$(get_yaml_value "openwx.mqtt.username")
                CURRENT_PASS=$(get_yaml_value "openwx.mqtt.password")
                
                NEW_USER=$(whiptail --inputbox "Enter MQTT username:" $WT_HEIGHT $WT_WIDTH "$CURRENT_USER" --title "Username" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ]; then
                    NEW_PASS=$(whiptail --passwordbox "Enter MQTT password:" $WT_HEIGHT $WT_WIDTH "$CURRENT_PASS" --title "Password" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ]; then
                        set_yaml_value "openwx.mqtt.username" "$NEW_USER"
                        set_yaml_value "openwx.mqtt.password" "$NEW_PASS"
                        show_message "Success" "MQTT credentials updated"
                    fi
                fi
                ;;
            4)
                CURRENT_TOPIC=$(get_yaml_value "openwx.mqtt.topic_prefix")
                CURRENT_CLIENT=$(get_yaml_value "openwx.mqtt.client_id")
                
                NEW_TOPIC=$(whiptail --inputbox "Enter MQTT topic prefix:" $WT_HEIGHT $WT_WIDTH "$CURRENT_TOPIC" --title "Topic Prefix" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_TOPIC" ]; then
                    NEW_CLIENT=$(whiptail --inputbox "Enter MQTT client ID:" $WT_HEIGHT $WT_WIDTH "$CURRENT_CLIENT" --title "Client ID" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_CLIENT" ]; then
                        set_yaml_value "openwx.mqtt.topic_prefix" "$NEW_TOPIC"
                        set_yaml_value "openwx.mqtt.client_id" "$NEW_CLIENT"
                        show_message "Success" "MQTT topic/client updated"
                    fi
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "openwx.mqtt.tls_enabled")
                if whiptail --title "TLS" --yesno "Enable TLS encryption?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "openwx.mqtt.tls_enabled" "true"
                    show_message "Success" "TLS enabled"
                else
                    set_yaml_value "openwx.mqtt.tls_enabled" "false"
                    show_message "Success" "TLS disabled"
                fi
                ;;
            6)
                ENABLED=$(get_yaml_value "openwx.mqtt.enabled")
                SERVER=$(get_yaml_value "openwx.mqtt.server")
                PORT=$(get_yaml_value "openwx.mqtt.port")
                USER=$(get_yaml_value "openwx.mqtt.username")
                TLS=$(get_yaml_value "openwx.mqtt.tls_enabled")
                
                show_message "OpenWX MQTT Settings" "Enabled: $ENABLED\nServer: $SERVER:$PORT\nUsername: $USER\nTLS: $TLS"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_openwx_http() {
    while true; do
        CHOICE=$(whiptail --title "OpenWX HTTP" --menu "Configure OpenWX HTTP upload" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable HTTP" \
            "2" "Set URL" \
            "3" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "openwx.http.enabled")
                if whiptail --title "OpenWX HTTP" --yesno "Enable OpenWX HTTP upload?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "openwx.http.enabled" "true"
                    show_message "Success" "OpenWX HTTP enabled"
                else
                    set_yaml_value "openwx.http.enabled" "false"
                    show_message "Success" "OpenWX HTTP disabled"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "openwx.http.url")
                NEW_VALUE=$(whiptail --inputbox "Enter OpenWX HTTP upload URL:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Upload URL" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "openwx.http.url" "$NEW_VALUE"
                    show_message "Success" "Upload URL updated"
                fi
                ;;
            3)
                ENABLED=$(get_yaml_value "openwx.http.enabled")
                URL=$(get_yaml_value "openwx.http.url")
                
                show_message "OpenWX HTTP Settings" "Enabled: $ENABLED\nURL: $URL"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_sondehub() {
    while true; do
        CHOICE=$(whiptail --title "SondeHub Upload" --menu "Configure SondeHub upload settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable SondeHub" \
            "2" "Set Station ID & Callsign" \
            "3" "Set Station Details" \
            "4" "Configure Queue Mode" \
            "5" "Set Upload Rate" \
            "6" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "sondehub.enabled")
                if whiptail --title "SondeHub" --yesno "Enable SondeHub upload?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "sondehub.enabled" "true"
                    show_message "Success" "SondeHub enabled"
                else
                    set_yaml_value "sondehub.enabled" "false"
                    show_message "Success" "SondeHub disabled"
                fi
                ;;
            2)
                CURRENT_ID=$(get_yaml_value "sondehub.station_id")
                CURRENT_CALL=$(get_yaml_value "sondehub.uploader_callsign")
                
                NEW_ID=$(whiptail --inputbox "Enter station ID:" $WT_HEIGHT $WT_WIDTH "$CURRENT_ID" --title "Station ID" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_ID" ]; then
                    NEW_CALL=$(whiptail --inputbox "Enter uploader callsign:" $WT_HEIGHT $WT_WIDTH "$CURRENT_CALL" --title "Callsign" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_CALL" ]; then
                        set_yaml_value "sondehub.station_id" "$NEW_ID"
                        set_yaml_value "sondehub.uploader_callsign" "$NEW_CALL"
                        show_message "Success" "Station ID/callsign updated"
                    fi
                fi
                ;;
            3)
                CURRENT_ANT=$(get_yaml_value "sondehub.uploader_antenna")
                CURRENT_RADIO=$(get_yaml_value "sondehub.uploader_radio")
                CURRENT_EMAIL=$(get_yaml_value "sondehub.contact_email")
                
                NEW_ANT=$(whiptail --inputbox "Enter antenna description:" $WT_HEIGHT $WT_WIDTH "$CURRENT_ANT" --title "Antenna" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_ANT" ]; then
                    NEW_RADIO=$(whiptail --inputbox "Enter radio/receiver description:" $WT_HEIGHT $WT_WIDTH "$CURRENT_RADIO" --title "Radio" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_RADIO" ]; then
                        NEW_EMAIL=$(whiptail --inputbox "Enter contact email (optional):" $WT_HEIGHT $WT_WIDTH "$CURRENT_EMAIL" --title "Email" 3>&1 1>&2 2>&3)
                        if [ $? -eq 0 ]; then
                            set_yaml_value "sondehub.uploader_antenna" "$NEW_ANT"
                            set_yaml_value "sondehub.uploader_radio" "$NEW_RADIO"
                            set_yaml_value "sondehub.contact_email" "$NEW_EMAIL"
                            show_message "Success" "Station details updated"
                        fi
                    fi
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "sondehub.queue_mode")
                if whiptail --title "Queue Mode" --yesno "Enable queued batch upload mode?\n(false = direct upload)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "sondehub.queue_mode" "true"
                    show_message "Success" "Queue mode enabled"
                else
                    set_yaml_value "sondehub.queue_mode" "false"
                    show_message "Success" "Queue mode disabled (direct upload)"
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "sondehub.upload_rate_s")
                NEW_VALUE=$(whiptail --inputbox "Enter upload rate (seconds, 1-10 recommended):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Upload Rate" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "sondehub.upload_rate_s" "$NEW_VALUE"
                    show_message "Success" "Upload rate updated"
                fi
                ;;
            6)
                ENABLED=$(get_yaml_value "sondehub.enabled")
                STATION=$(get_yaml_value "sondehub.station_id")
                CALL=$(get_yaml_value "sondehub.uploader_callsign")
                QUEUE=$(get_yaml_value "sondehub.queue_mode")
                RATE=$(get_yaml_value "sondehub.upload_rate_s")
                
                show_message "SondeHub Settings" "Enabled: $ENABLED\nStation: $STATION\nCallsign: $CALL\nQueue Mode: $QUEUE\nUpload Rate: $RATE s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_import_api() {
    while true; do
        CHOICE=$(whiptail --title "Import API" --menu "Configure Import API settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Enable/Disable Import API" \
            "2" "Set API URL" \
            "3" "Set Check Interval" \
            "4" "Set Search Parameters" \
            "5" "Set Max Sondes" \
            "6" "Configure Cooldowns" \
            "7" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "import_api.enabled")
                if whiptail --title "Import API" --yesno "Enable Import API for automatic sonde detection?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "import_api.enabled" "true"
                    show_message "Success" "Import API enabled"
                else
                    set_yaml_value "import_api.enabled" "false"
                    show_message "Success" "Import API disabled"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "import_api.url")
                NEW_VALUE=$(whiptail --inputbox "Enter Import API URL:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "API URL" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "import_api.url" "$NEW_VALUE"
                    show_message "Success" "API URL updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "import_api.check_interval_s")
                NEW_VALUE=$(whiptail --inputbox "Enter check interval (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Check Interval" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "import_api.check_interval_s" "$NEW_VALUE"
                    show_message "Success" "Check interval updated"
                fi
                ;;
            4)
                CURRENT_DIST=$(get_yaml_value "import_api.distance_km")
                CURRENT_TIME=$(get_yaml_value "import_api.time_range_minutes")
                
                NEW_DIST=$(whiptail --inputbox "Enter search distance (km):" $WT_HEIGHT $WT_WIDTH "$CURRENT_DIST" --title "Distance" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_DIST" ]; then
                    NEW_TIME=$(whiptail --inputbox "Enter time range (minutes):" $WT_HEIGHT $WT_WIDTH "$CURRENT_TIME" --title "Time Range" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_TIME" ]; then
                        set_yaml_value "import_api.distance_km" "$NEW_DIST"
                        set_yaml_value "import_api.time_range_minutes" "$NEW_TIME"
                        show_message "Success" "Search parameters updated"
                    fi
                fi
                ;;
            5)
                CURRENT=$(get_yaml_value "import_api.max_sondes")
                NEW_VALUE=$(whiptail --inputbox "Enter max sondes to import:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Max Sondes" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "import_api.max_sondes" "$NEW_VALUE"
                    show_message "Success" "Max sondes updated"
                fi
                ;;
            6)
                configure_import_cooldowns
                ;;
            7)
                ENABLED=$(get_yaml_value "import_api.enabled")
                URL=$(get_yaml_value "import_api.url")
                INTERVAL=$(get_yaml_value "import_api.check_interval_s")
                DIST=$(get_yaml_value "import_api.distance_km")
                MAX=$(get_yaml_value "import_api.max_sondes")
                
                show_message "Import API Settings" "Enabled: $ENABLED\nURL: $URL\nInterval: $INTERVAL s\nDistance: $DIST km\nMax Sondes: $MAX"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

configure_import_cooldowns() {
    while true; do
        CHOICE=$(whiptail --title "Import Cooldowns" --menu "Configure import cooldown settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Re-assign Cooldown" \
            "2" "Set Landed Altitude Threshold" \
            "3" "Set Landed Cooldown" \
            "4" "View Settings" \
            "B" "Back" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "import_api.reassign_cooldown_s")
                NEW_VALUE=$(whiptail --inputbox "Enter re-assign cooldown (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Re-assign Cooldown" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "import_api.reassign_cooldown_s" "$NEW_VALUE"
                    show_message "Success" "Re-assign cooldown updated"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "import_api.landed_alt_m")
                NEW_VALUE=$(whiptail --inputbox "Enter landed altitude threshold (metres):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Landed Altitude" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "import_api.landed_alt_m" "$NEW_VALUE"
                    show_message "Success" "Landed altitude threshold updated"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "import_api.landed_cooldown_s")
                NEW_VALUE=$(whiptail --inputbox "Enter landed sonde cooldown (seconds):" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Landed Cooldown" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "import_api.landed_cooldown_s" "$NEW_VALUE"
                    show_message "Success" "Landed cooldown updated"
                fi
                ;;
            4)
                REASSIGN=$(get_yaml_value "import_api.reassign_cooldown_s")
                ALT=$(get_yaml_value "import_api.landed_alt_m")
                LANDED=$(get_yaml_value "import_api.landed_cooldown_s")
                
                show_message "Cooldown Settings" "Re-assign: $REASSIGN s\nLanded Altitude: $ALT m\nLanded Cooldown: $LANDED s"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# Logging Configuration
#==============================================================================

configure_logging() {
    while true; do
        CHOICE=$(whiptail --title "Logging Configuration" --menu "Configure logging settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Set Log Level" \
            "2" "Enable/Disable Debug Mode" \
            "3" "Enable/Disable MQTT Debug" \
            "4" "Set Log File Path" \
            "5" "Set Log Rotation" \
            "6" "View Current Settings" \
            "B" "Back to Main Menu" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                CURRENT=$(get_yaml_value "logging.log_level")
                LEVEL=$(whiptail --title "Log Level" --radiolist "Choose log level:" $WT_HEIGHT $WT_WIDTH 4 \
                    "DEBUG" "Detailed debug information" $([ "$CURRENT" = "DEBUG" ] && echo "ON" || echo "OFF") \
                    "INFO" "General information" $([ "$CURRENT" = "INFO" ] && echo "ON" || echo "OFF") \
                    "WARNING" "Warning messages" $([ "$CURRENT" = "WARNING" ] && echo "ON" || echo "OFF") \
                    "ERROR" "Error messages only" $([ "$CURRENT" = "ERROR" ] && echo "ON" || echo "OFF") \
                    3>&1 1>&2 2>&3)
                
                if [ $? -eq 0 ] && [ -n "$LEVEL" ]; then
                    set_yaml_value "logging.log_level" "$LEVEL"
                    show_message "Success" "Log level set to: $LEVEL"
                fi
                ;;
            2)
                CURRENT=$(get_yaml_value "logging.debug_mode")
                if whiptail --title "Debug Mode" --yesno "Enable debug mode?\n(Show verbose scanner messages)\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "logging.debug_mode" "true"
                    show_message "Success" "Debug mode enabled"
                else
                    set_yaml_value "logging.debug_mode" "false"
                    show_message "Success" "Debug mode disabled"
                fi
                ;;
            3)
                CURRENT=$(get_yaml_value "logging.debug_mqtt")
                if whiptail --title "MQTT Debug" --yesno "Enable MQTT debug logging?\n\nCurrent: $CURRENT" $WT_HEIGHT $WT_WIDTH; then
                    set_yaml_value "logging.debug_mqtt" "true"
                    show_message "Success" "MQTT debug enabled"
                else
                    set_yaml_value "logging.debug_mqtt" "false"
                    show_message "Success" "MQTT debug disabled"
                fi
                ;;
            4)
                CURRENT=$(get_yaml_value "logging.file")
                NEW_VALUE=$(whiptail --inputbox "Enter log file path:" $WT_HEIGHT $WT_WIDTH "$CURRENT" --title "Log File" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_VALUE" ]; then
                    set_yaml_value "logging.file" "$NEW_VALUE"
                    show_message "Success" "Log file path updated"
                fi
                ;;
            5)
                CURRENT_SIZE=$(get_yaml_value "logging.max_size")
                CURRENT_COUNT=$(get_yaml_value "logging.backup_count")
                
                NEW_SIZE=$(whiptail --inputbox "Enter max log file size (bytes):" $WT_HEIGHT $WT_WIDTH "$CURRENT_SIZE" --title "Max Size" 3>&1 1>&2 2>&3)
                if [ $? -eq 0 ] && [ -n "$NEW_SIZE" ]; then
                    NEW_COUNT=$(whiptail --inputbox "Enter backup file count:" $WT_HEIGHT $WT_WIDTH "$CURRENT_COUNT" --title "Backup Count" 3>&1 1>&2 2>&3)
                    if [ $? -eq 0 ] && [ -n "$NEW_COUNT" ]; then
                        set_yaml_value "logging.max_size" "$NEW_SIZE"
                        set_yaml_value "logging.backup_count" "$NEW_COUNT"
                        show_message "Success" "Log rotation settings updated"
                    fi
                fi
                ;;
            6)
                LEVEL=$(get_yaml_value "logging.log_level")
                DEBUG=$(get_yaml_value "logging.debug_mode")
                FILE=$(get_yaml_value "logging.file")
                SIZE=$(get_yaml_value "logging.max_size")
                COUNT=$(get_yaml_value "logging.backup_count")
                
                show_message "Logging Settings" "Log Level: $LEVEL\nDebug Mode: $DEBUG\nLog File: $FILE\nMax Size: $SIZE bytes\nBackups: $COUNT"
                ;;
            B|*)
                break
                ;;
        esac
    done
}

#==============================================================================
# Main Menu
#==============================================================================

main_menu() {
    while true; do
        CHOICE=$(whiptail --title "OpenWXSDR Configuration" --menu "Configure OpenWXSDR settings" $WT_HEIGHT $WT_WIDTH $WT_MENU_HEIGHT \
            "1" "Station Configuration" \
            "2" "SDR Configuration" \
            "3" "Detection & Receivers" \
            "4" "Decoders Configuration" \
            "5" "Web UI & Logging" \
            "6" "Output Configuration" \
            "7" "Upload & Import" \
            "8" "Logging Configuration" \
            "9" "Backup Configuration" \
            "0" "Exit" \
            3>&1 1>&2 2>&3)
        
        case $CHOICE in
            1)
                configure_station
                ;;
            2)
                configure_sdr
                ;;
            3)
                configure_detection
                ;;
            4)
                configure_decoders
                ;;
            5)
                configure_webui
                ;;
            6)
                configure_output
                ;;
            7)
                configure_upload
                ;;
            8)
                configure_logging
                ;;
            9)
                backup_config
                ;;
            0|*)
                exit 0
                ;;
        esac
    done
}

#==============================================================================
# Main Execution
#==============================================================================

# Check dependencies
check_dependencies

# Check if config file exists
if [ ! -f "$CONFIG_FILE" ]; then
    whiptail --title "Error" --msgbox "Config file not found:\n$CONFIG_FILE\n\nPlease create config.yaml from config.yaml.example" $WT_HEIGHT $WT_WIDTH
    exit 1
fi

# Show welcome message
if whiptail --title "OpenWXSDR Configuration Tool" --yesno "Welcome to the OpenWXSDR configuration tool!\n\nThis tool provides an interactive interface to configure all aspects of OpenWXSDR.\n\nConfig file: $CONFIG_FILE\n\nA backup will be created before any changes.\n\nContinue?" $WT_HEIGHT $WT_WIDTH; then
    # Create initial backup
    backup_config
    
    # Show main menu
    main_menu
else
    exit 0
fi
