; Inno Setup 6 script - OpenWXSDR for Windows 64-bit.
;   iscc /DAppVersion=2.0.18.009 windows\openwxsdr.iss   (build_windows.ps1 does this)
; Program: C:\Program Files\OpenWXSDR   Data: %ProgramData%\OpenWXSDR (kept on uninstall)
; Unsigned test build: SmartScreen shows "More info" -> "Run anyway".

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif

[Setup]
AppId={{6B2E4C1A-0F3D-4C7B-9E51-0A57D2E1F0B8}
AppName=OpenWXSDR
AppVersion={#AppVersion}-win
AppVerName=OpenWXSDR {#AppVersion} (Windows 64-bit)
AppPublisher=DL2MF / OpenWX.de
AppPublisherURL=https://www.openwx.de
DefaultDirName={autopf}\OpenWXSDR
DefaultGroupName=OpenWXSDR
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
PrivilegesRequired=admin
OutputDir=..\dist
OutputBaseFilename=OpenWXSDR-{#AppVersion}-win64-setup
SetupIconFile=..\assets\img\openwxsdr.ico
UninstallDisplayIcon={app}\OpenWXSDR.exe
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
LicenseFile=..\LICENSE
CloseApplications=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked
Name: "autostart"; Description: "Start OpenWXSDR with Windows (tray icon, receiver running)"

[Dirs]
; Data folder writable for the user who runs the gateway
Name: "{commonappdata}\OpenWXSDR"; Permissions: users-modify
Name: "{commonappdata}\OpenWXSDR\data"; Permissions: users-modify
Name: "{commonappdata}\OpenWXSDR\logs"; Permissions: users-modify

[Files]
Source: "..\dist\OpenWXSDR\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "README-windows.txt"; DestDir: "{app}"; Flags: ignoreversion isreadme

[Icons]
Name: "{group}\OpenWXSDR"; Filename: "{app}\OpenWXSDR.exe"
Name: "{group}\OpenWXSDR data folder"; Filename: "{commonappdata}\OpenWXSDR"
Name: "{group}\SDR driver setup (Zadig)"; Filename: "https://zadig.akeo.ie/"
Name: "{group}\Uninstall OpenWXSDR"; Filename: "{uninstallexe}"
Name: "{autodesktop}\OpenWXSDR"; Filename: "{app}\OpenWXSDR.exe"; Tasks: desktopicon
Name: "{commonstartup}\OpenWXSDR"; Filename: "{app}\OpenWXSDR.exe"; Parameters: "--no-window"; Tasks: autostart

[Run]
Filename: "{app}\OpenWXSDR.exe"; Description: "Start OpenWXSDR now"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{cmd}"; Parameters: "/C taskkill /IM OpenWXSDR.exe /F & taskkill /IM owxrx.exe /F"; Flags: runhidden; RunOnceId: "StopOpenWXSDR"
