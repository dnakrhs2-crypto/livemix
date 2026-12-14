; LiveMix installer (Inno Setup 6.3+ / 7).  Compile with tools/release.py --app livemix or:
;   ISCC.exe /DAppVersion=0.1.0 /DSourceDir=..\build\vs2022\LiveMix_artefacts\Release installer\LiveMix.iss
; UTF-8 with BOM (Inno Setup 6+): the publisher name is Korean. Other user-facing text comes from the Inno language files.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef SourceDir
  #define SourceDir "..\build\vs2022\LiveMix_artefacts\Release"
#endif
#ifndef OutputDir
  #define OutputDir "output"
#endif
#ifndef GPluginsDir
  #define GPluginsDir "C:\Users\claude\SDKs\gocue_release\gplugins\VST3"
#endif
#if !DirExists(GPluginsDir) || !FileExists(GPluginsDir + "\bundled_plugins.json")
  #error GPluginsDir must contain the default plugins and bundled_plugins.json
#endif

#define AppName "LiveMix"
#define AppExe "LiveMix.exe"
#define AppPublisher "곰튀김"

[Setup]
AppId={{7D2A9C41-3E6B-4F0A-9B7C-2C1F5E8D6A03}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppPublisher}
VersionInfoVersion={#AppVersion}
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
UninstallDisplayIcon={app}\{#AppExe}
OutputDir={#OutputDir}
OutputBaseFilename=LiveMix-Setup-{#AppVersion}
SetupIconFile=..\livemix\assets\LiveMix.ico
; ultra64 (64 MB dictionary): the default plugins share most of their code, so 41.6 MB becomes 32.2 MB (2026-11-11)
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 1607 or later (the exe imports GetDpiForWindow / EnableNonClientDpiScaling)
MinVersion=10.0.14393
; Per-user install by default (no UAC, so WinSparkle can run updates unattended)
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=commandline
ChangesAssociations=yes
CloseApplications=yes
CloseApplicationsFilter={#AppExe}
RestartApplications=no
DisableProgramGroupPage=yes
UsePreviousGroup=no

[Languages]
Name: "korean"; MessagesFile: "compiler:Languages\Korean.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "japanese"; MessagesFile: "compiler:Languages\Japanese.isl"

; localised strings of our own (UTF-8 with BOM); this file itself stays ASCII apart from the publisher
#define LiveMixJapanese
#include "Enqueue.messages.iss"
#include "LiveMix.messages.iss"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"
; Coupang Partners desktop shortcut: an affiliate link, offered with the disclosure and the way to remove it.
; Checked by default; the shortcut file is written by [Code] so a silent auto-update never recreates one the user deleted.
Name: "coupang"; Description: "{cm:CoupangTask}"; GroupDescription: "{cm:CoupangGroup}"
Name: "obsplugin"; Description: "{cm:ObsPluginTask}"; GroupDescription: "{cm:ObsPluginGroup}"
Name: "gplugins"; Description: "{cm:GPluginsTask}"; GroupDescription: "{cm:GPluginsGroup}"

[InstallDelete]
; Also with the task off: the folder follows the checkbox (LiveMix drops the leftover list entries at its next start).
Type: filesandordirs; Name: "{app}\VST3"

[Files]
Source: "{#SourceDir}\{#AppExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\WinSparkle.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "..\third_party\miniupnpc\LICENSE"; DestDir: "{app}\licenses\miniupnpc"; Flags: ignoreversion
Source: "{#SourceDir}\obs-plugin\livemix-obs\livemix-obs.dll"; DestDir: "{app}\obs-plugin\livemix-obs"; Flags: ignoreversion
Source: "{#SourceDir}\obs-plugin\livemix-obs\data\locale\*.ini"; DestDir: "{app}\obs-plugin\livemix-obs\data\locale"; Flags: ignoreversion recursesubdirs
Source: "coupang.ico"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#GPluginsDir}\*"; DestDir: "{app}\VST3"; Flags: ignoreversion recursesubdirs createallsubdirs; Tasks: gplugins

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExe}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; Tasks: desktopicon

[Registry]
; .livemix session files open with LiveMix (HKA = HKCU for per-user installs, HKLM for all-users)
Root: HKA; Subkey: "Software\Classes\.livemix"; ValueType: string; ValueName: ""; ValueData: "LiveMix.Session"; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\LiveMix.Session"; ValueType: string; ValueName: ""; ValueData: "LiveMix Session"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\LiveMix.Session\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\{#AppExe},0"
Root: HKA; Subkey: "Software\Classes\LiveMix.Session\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExe}"" ""%1"""
Root: HKA; Subkey: "Software\Classes\.lmrec"; ValueType: string; ValueName: ""; ValueData: "LiveMix.RecordingSession"; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\.lmrec\OpenWithProgids"; ValueType: string; ValueName: "LiveMix.RecordingSession"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\LiveMix.RecordingSession"; ValueType: string; ValueName: ""; ValueData: "LiveMix Recording Session"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\LiveMix.RecordingSession\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\{#AppExe},0"
Root: HKA; Subkey: "Software\Classes\LiveMix.RecordingSession\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExe}"" ""%1"""

[Run]
Filename: "{app}\{#AppExe}"; Parameters: "--register-bundled-plugins"; Flags: runhidden waituntilterminated; Tasks: gplugins
; Install/update the plugin during silent updates too, independently of /NORUN.
Filename: "{app}\{#AppExe}"; Parameters: "--install-obs-plugin --allow-elevation"; StatusMsg: "{cm:ObsPluginInstalling}"; Flags: runhidden waituntilterminated; Tasks: obsplugin; Check: InteractiveObsInstall
Filename: "{app}\{#AppExe}"; Parameters: "--install-obs-plugin"; StatusMsg: "{cm:ObsPluginInstalling}"; Flags: runhidden waituntilterminated; Tasks: obsplugin; Check: SilentObsInstall
; also after a silent auto-update (WinSparkle runs Setup with /SILENT): the app comes back by itself (after the
; Coupang question window, when it shows).
; Scripted installs pass /NORUN=1 to keep it closed.
Filename: "{app}\{#AppExe}"; Description: "{cm:LaunchProgram,{#StringChange(AppName, '&', '&&')}}"; Flags: nowait postinstall; Check: not NoRunRequested

[UninstallRun]
; the "start with Windows" entry the app may have written
Filename: "reg.exe"; Parameters: "delete HKCU\Software\Microsoft\Windows\CurrentVersion\Run /v LiveMix /f"; Flags: runhidden; RunOnceId: "LiveMixRunKey"

[UninstallDelete]
Type: filesandordirs; Name: "{app}\VST3"
Type: filesandordirs; Name: "{commonappdata}\obs-studio\plugins\livemix-obs"

[Code]
#include "UpdateFinish.iss"

function InteractiveObsInstall: Boolean;
begin
  Result := (not WizardSilent) and (not IsAutoUpdate);
end;

function SilentObsInstall: Boolean;
begin
  Result := WizardSilent or IsAutoUpdate;
end;
