OpenWXSDR for Windows 64-bit - test build (unsigned)
=====================================================

1. SDR driver (once per dongle): RTL-SDR dongles need the WinUSB driver.
   Run Zadig (https://zadig.akeo.ie/), Options > List All Devices, pick
   "Bulk-In, Interface (Interface 0)" / your RTL2832U, driver WinUSB,
   "Replace Driver". Use WinUSB, not libusbK or libusb-win32: a dongle on
   libusbK 3.1.0.0 was linked to a bluescreen (0xB8 ATTEMPTED_SWITCH_FROM_DPC).
   Check in Device Manager: the dongle must be under "Universal Serial Bus
   devices" with driver WinUSB, not under "libusbK devices".
   Airspy R2/Mini normally install WinUSB themselves.
   Check: in a command prompt
     "C:\Program Files\OpenWXSDR\OpenWXSDR.exe" --list
   or "C:\Program Files\OpenWXSDR\_internal\bin\owxrx.exe" --list

2. Start OpenWXSDR from the Start menu. The first start creates
   %ProgramData%\OpenWXSDR\config.yaml from config.yaml.example, with the web UI
   for this PC only (webui.host 127.0.0.1). Set callsign, position, SDR serials
   and the uploads (OpenWX MQTT/HTTP, SondeHub) in the configuration page of the
   UI or in config.yaml (tray > Edit configuration), then tray > Restart receiver.

3. Closing the window keeps the gateway running in the tray (balloon icon).
   Tray menu: Open, Open in browser, Stop/Start receiver, Restart receiver,
   Edit configuration, Open data folder, Quit.

4. LAN access (other PCs, tablets): set webui.host '0.0.0.0' and allow
   OpenWXSDR in the Windows firewall when asked.

Console output (--list, --gateway, errors): use OpenWXSDR-console.exe in the same folder.
Data: %ProgramData%\OpenWXSDR (config.yaml, data\, logs\openwxsdr.log).
SmartScreen warning on install: "More info" > "Run anyway" (unsigned test build).
