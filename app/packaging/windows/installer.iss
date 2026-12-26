; Built by build.bat. Same app as packaging/windows/installer.iss (the Python version): it upgrades that one in place

#define MyAppName "EyeTrackVR"
#define MyAppPublisher "EyeTrackVR"
#define MyAppURL "https://github.com/EyeTrackVR/EyeTrackVR/"
#define MyAppExeName "EyeTrackVR.exe"
#define Repo "..\..\.."
#define Package Repo + "\build\app\windows\EyeTrackVR"
#define VersionFile FileOpen(AddBackslash(SourcePath) + Repo + "\version.txt")
#define MyAppVersion Trim(FileRead(VersionFile))
#expr FileClose(VersionFile)

; CloseApplicationsFilterExcludes (see [Setup]) needs Inno Setup 6.4.2 or newer
#if VER < EncodeVer(6,4,2)
  #error Inno Setup 6.4.2 or newer is required to compile this script
#endif

[Setup]
; NOTE: The value of AppId uniquely identifies this application
AppId={{60B32C3C-819B-4685-AF40-49AB93539405}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={autopf}\{#MyAppName}
DisableProgramGroupPage=yes
; The in-app updater only takes files named like this
OutputBaseFilename=EyeTrackVR-Setup-{#StringChange(MyAppVersion, " ", "-")}
OutputDir={#Repo}\build\app\windows
SetupIconFile={#Repo}\eyetrackapp\assets\images\logo.ico
Compression=lzma/ultra64
SolidCompression=yes
WizardStyle=modern
; The uninstaller removes per-user leftovers under {localappdata} (see [UninstallDelete])
UsedUserAreasWarning=no
; SteamVR and running games must never be closed by this installer. The updater runs it with /SILENT /SUPPRESSMSGBOXES /NORESTART, and with CloseApplications=yes a silent setup "will always close" every process Restart Manager finds using a file it replaces
CloseApplications=yes
CloseApplicationsFilterExcludes=driver_eyetrackvr.dll,XR_APILAYER_EYETRACKVR_eye_gaze.dll

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}";

[InstallDelete]
; The Python version's program files, and models of earlier versions. Settings some old versions kept in {app} stay:
; the app copies them to %LOCALAPPDATA%\EyeTrackVR
Type: filesandordirs; Name: "{app}\_internal"
Type: files; Name: "{app}\eyetrackapp.exe"
Type: filesandordirs; Name: "{app}\assets\models"

[Files]
; Excludes: never ship local user settings that ended up in the folder from test runs
Source: "{#Package}\*"; DestDir: "{app}"; Excludes: "eyetrack_settings.json,eyetrack_settings.backup,logs\*,app.vrmanifest,driver_eyetrackvr.dll,XR_APILAYER_EYETRACKVR_eye_gaze.dll"; Flags: ignoreversion recursesubdirs createallsubdirs
; Loaded by SteamVR and by OpenXR games, which this installer must not close
Source: "{#Package}\steamvr_driver\eyetrackvr\bin\win64\driver_eyetrackvr.dll"; DestDir: "{app}\steamvr_driver\eyetrackvr\bin\win64"; Flags: ignoreversion restartreplace uninsrestartdelete
Source: "{#Package}\openxr_layer\XR_APILAYER_EYETRACKVR_eye_gaze.dll"; DestDir: "{app}\openxr_layer"; Flags: ignoreversion restartreplace uninsrestartdelete

; No [Dirs] Permissions: the app keeps settings, logs, calibration files, recordings and app.vrmanifest in %LOCALAPPDATA%\EyeTrackVR

[UninstallDelete]
; Written at runtime for SteamVR auto-launch; without it SteamVR stops launching the removed app
Type: files; Name: "{app}\app.vrmanifest"
Type: files; Name: "{localappdata}\EyeTrackVR\app.vrmanifest"
; Plaintext eye recordings not yet sealed for upload (contrib/capture_files.hpp)
Type: filesandordirs; Name: "{localappdata}\EyeTrackVR\captures"
; Downloads the app made into its own folder, used by nothing else
Type: filesandordirs; Name: "{localappdata}\EyeTrackVR\updates"
Type: filesandordirs; Name: "{localappdata}\EyeTrackVR\PimaxMagic4All"
Type: filesandordirs; Name: "{localappdata}\EyeTrackVR\openvino"
Type: filesandordirs; Name: "{localappdata}\EyeTrackVR\Quad-Views-Foveated"

[UninstallRun]
; Remove the SteamVR gaze driver registration and the OpenXR eye gaze layer. The id is the Python version's, so that after
; an upgrade its entry, for an exe that is gone, does not run too
Filename: "{app}\{#MyAppExeName}"; Parameters: "--unregister-integrations"; RunOnceId: "UnregisterIntegrations"; Flags: runhidden waituntilterminated

[Icons]
Name: "{autoprograms}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
; Older installers granted Users full control of {app}
Filename: "{sys}\icacls.exe"; Parameters: """{app}"" /reset /T /C /Q"; StatusMsg: "Securing the install folder..."; Flags: runhidden waituntilterminated
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent
; In-app update: start the new version again
Filename: "{app}\{#MyAppExeName}"; Flags: nowait runasoriginaluser; Check: RelaunchRequested

[Code]
const
  RunKey = 'Software\Microsoft\Windows\CurrentVersion\Run';

function RelaunchRequested: Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
    if CompareText(ParamStr(I), '/RELAUNCH') = 0 then
      Result := True;
end;

// The sign-in entry (platform/login_autostart.hpp) and SteamVR's auto-launch manifest name the exe. The app rewrites both when
// it starts, but until then they would start the Python version's exe, which is gone
procedure CurStepChanged(CurStep: TSetupStep);
var
  Entry, Manifest: String;
  Data: AnsiString;
begin
  if CurStep <> ssPostInstall then
    Exit;
  if RegQueryStringValue(HKEY_CURRENT_USER, RunKey, 'EyeTrackVR', Entry) and
     (Pos(Lowercase(ExpandConstant('{app}\eyetrackapp.exe')), Lowercase(Entry)) > 0) then
  begin
    StringChangeEx(Entry, '\eyetrackapp.exe', '\{#MyAppExeName}', True);
    RegWriteStringValue(HKEY_CURRENT_USER, RunKey, 'EyeTrackVR', Entry);
  end;
  // Plain ASCII JSON, both versions escape the rest
  if LoadStringFromFile(ExpandConstant('{localappdata}\EyeTrackVR\app.vrmanifest'), Data) then
  begin
    Manifest := String(Data);
    if StringChangeEx(Manifest, '\\eyetrackapp.exe"', '\\{#MyAppExeName}"', True) > 0 then
      SaveStringToFile(ExpandConstant('{localappdata}\EyeTrackVR\app.vrmanifest'), AnsiString(Manifest), False);
  end;
end;

// Settings and calibration are the user's: offer to remove them, with No as the default, and never in a silent uninstall.
// Only these names are deleted; contributions\ and issue-reports\ hold the receipts needed to withdraw uploaded data and
// are always kept. The folder itself goes only if nothing else is left in it.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  DataDir: String;
begin
  if (CurUninstallStep <> usPostUninstall) or UninstallSilent then
    Exit;
  DataDir := ExpandConstant('{localappdata}\EyeTrackVR');
  if not FileExists(DataDir + '\eyetrack_settings.json') then
    Exit;
  if MsgBox('Also delete your EyeTrackVR settings, calibration and logs?' + #13#10 + DataDir + #13#10#13#10 +
            'Contribution receipts (needed to withdraw data you uploaded) are kept either way.',
            mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then
    Exit;
  DeleteFile(DataDir + '\eyetrack_settings.json');
  DeleteFile(DataDir + '\eyetrack_settings.backup');
  DeleteFile(DataDir + '\window.json');
  DeleteFile(DataDir + '\eyetrackapp.lock');
  DeleteFile(DataDir + '\enable_tracking_log');
  DelTree(DataDir + '\RANSAC_BLINK_*.cfg', False, True, False);
  DelTree(DataDir + '\IBO_*.png', False, True, False);
  DelTree(DataDir + '\EBPD_*.png', False, True, False);
  DelTree(DataDir + '\logs', True, True, True);
  RemoveDir(DataDir);
end;
