[Setup]
AppName=BluetoothTrayIcon
AppVersion=1.0.0
DefaultDirName={localappdata}\BluetoothTrayIcon
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
OutputBaseFilename=BluetoothTrayIcon-Setup-{#SetupSetting("AppVersion")}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=classic
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
DisableProgramGroupPage=yes
DisableDirPage=auto
UninstallDisplayIcon={app}\BluetoothTrayIcon.exe

[Files]
Source: "build\BluetoothTrayIcon.exe"; DestDir: "{app}"; Flags: ignoreversion

[Tasks]
Name: "autostart"; Description: "Start with Windows"; GroupDescription: "Startup options:"

[Icons]
Name: "{userstartup}\BluetoothTrayIcon"; Filename: "{app}\BluetoothTrayIcon.exe"; \
    Tasks: autostart

[Run]
Filename: "{app}\BluetoothTrayIcon.exe"; Description: "Launch BluetoothTrayIcon"; \
    Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM BluetoothTrayIcon.exe"; \
    Flags: runhidden; RunOnceId: "killproc"
