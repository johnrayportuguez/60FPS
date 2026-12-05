; Inno Setup 6.3+ script for the 60FPS Windows installer.
;   ISCC.exe /DAppVersion=0.1.0 /DSourceDir=<deployed app folder> /DOutDir=<output folder> 60FPS.iss
; Built by .github/workflows/windows.yml.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef SourceDir
  #define SourceDir "..\..\dist\60FPS"
#endif
#ifndef OutDir
  #define OutDir "..\..\dist"
#endif

[Setup]
AppId={{6F30FF87-CC59-4474-A856-DD3ED3530BB7}
AppName=60FPS
AppVersion={#AppVersion}
AppVerName=60FPS {#AppVersion}
AppPublisher=60FPS
DefaultDirName={autopf}\60FPS
DefaultGroupName=60FPS
DisableProgramGroupPage=yes
; Per-user install by default (no admin prompt); the user can choose "all users" instead.
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 version 1903: Windows.Graphics.Capture window capture.
MinVersion=10.0.18362
OutputDir={#OutDir}
OutputBaseFilename=60FPS-{#AppVersion}-Setup
SetupIconFile=..\..\assets\icon\60FPS.ico
UninstallDisplayIcon={app}\60FPS.exe
UninstallDisplayName=60FPS
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "autostart"; Description: "Start 60FPS when I sign in"; Flags: unchecked
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\60FPS"; Filename: "{app}\60FPS.exe"
Name: "{autodesktop}\60FPS"; Filename: "{app}\60FPS.exe"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "60FPS"; \
    ValueData: """{app}\60FPS.exe"""; Flags: uninsdeletevalue; Tasks: autostart

[Run]
Filename: "{app}\60FPS.exe"; Description: "{cm:LaunchProgram,60FPS}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/IM 60FPS.exe /F"; Flags: runhidden; RunOnceId: "Kill60FPS"
