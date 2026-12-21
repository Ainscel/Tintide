; Tintide Windows 11 System-Wide Installer Script (Inno Setup 6)
; Pass /DMyAppVersion=x.y.z /DMySourceDir=<bin_dir> /O<out_dir> via ISCC.exe

#ifndef MyAppVersion
  #define MyAppVersion "0.1.0"
#endif

#ifndef MySourceDir
  #define MySourceDir "..\build\release\bin"
#endif

#define MyAppName "Tintide"
#define MyAppPublisher "Tintide"
#define MyAppURL "https://github.com/Ainscel/Tintide"
#define MyAppExeName "Tintide.exe"

[Setup]
; Permanent unique AppId for in-place upgrades across all future versions
AppId={{8C3A5E2F-9D41-4B7A-A612-3F8E1C9B4D50}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}/releases
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
PrivilegesRequired=admin
; Graceful exit is orchestrated via Tintide.exe --quit in [Code]; disable Restart Manager popup.
CloseApplications=no
RestartApplications=no
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.22000
SetupIconFile=..\assets\tintide.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName}
OutputDir=..\dist
OutputBaseFilename=Tintide-Setup-v{#MyAppVersion}-win64
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
ShowLanguageDialog=no
LanguageDetectionMethod=uilanguage

[Languages]
Name: "chinesesimplified"; MessagesFile: "Languages\ChineseSimplified.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
chinesesimplified.AutoStartTaskDesc=开机自动启动 Tintide（通过任务计划程序无延迟启动）
english.AutoStartTaskDesc=Start Tintide automatically at Windows logon (zero delay)
chinesesimplified.RemoveUserDataPrompt=是否同时删除 Tintide 的个人配置与日志（%LOCALAPPDATA%\Tintide）？
english.RemoveUserDataPrompt=Do you also want to delete Tintide personal settings and logs (%LOCALAPPDATA%\Tintide)?

[Tasks]
Name: "autostart"; Description: "{cm:AutoStartTaskDesc}"; GroupDescription: "{cm:AutoStartProgramGroupDescription}"

[Files]
Source: "{#MySourceDir}\Tintide.exe"; DestDir: "{app}"; Flags: ignoreversion restartreplace
Source: "{#MySourceDir}\Tintide.TaskbarTap.dll"; DestDir: "{app}"; Flags: ignoreversion restartreplace

[Icons]
Name: "{autoprograms}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"

[Run]
; Interactive install: register zero-delay per-user Task Scheduler logon task as original standard user.
; Silent upgrade skips this so user's Settings UI auto-start preference is preserved.
Filename: "{app}\{#MyAppExeName}"; Parameters: "--enable-startup"; Flags: runasoriginaluser runhidden skipifsilent; Tasks: autostart
; Interactive install finish page checkbox: launch Tintide as original standard user.
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall runasoriginaluser skipifsilent
; Silent upgrade (e.g., future auto-updater): automatically relaunch Tintide as original standard user unless /NORUN was passed.
Filename: "{app}\{#MyAppExeName}"; Flags: nowait runasoriginaluser; Check: ShouldAutoLaunchAfterSilentUpgrade

[Code]
const
  MOVEFILE_DELAY_UNTIL_REBOOT = $00000004;

function MoveFileExW(lpExistingFileName: string; lpNewFileName: LongInt; dwFlags: DWORD): BOOL;
  external 'MoveFileExW@kernel32.dll stdcall';

function HasCmdLineSwitch(const SwitchName: string): Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
  begin
    if CompareText(ParamStr(I), SwitchName) = 0 then
    begin
      Result := True;
      Exit;
    end;
  end;
end;

function ShouldAutoLaunchAfterSilentUpgrade(): Boolean;
begin
  Result := WizardSilent and (not HasCmdLineSwitch('/NORUN'));
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  ExistingExe: string;
  ResultCode: Integer;
begin
  Result := '';
  ExistingExe := ExpandConstant('{app}\{#MyAppExeName}');
  if FileExists(ExistingExe) then
  begin
    Log('Requesting graceful exit of existing Tintide instance before install/upgrade: ' + ExistingExe);
    Exec(ExistingExe, '--quit', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Log('Existing Tintide --quit finished with exit code: ' + IntToStr(ResultCode));
  end;
end;

function InitializeUninstall(): Boolean;
var
  ExePath: string;
  ResultCode: Integer;
begin
  Result := True;
  ExePath := ExpandConstant('{app}\{#MyAppExeName}');
  if FileExists(ExePath) then
  begin
    Log('Requesting graceful exit and TAP shutdown before uninstall: ' + ExePath);
    Exec(ExePath, '--quit --shutdown-tap', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Log('Tintide --quit --shutdown-tap exit code: ' + IntToStr(ResultCode));

    Log('Cleaning up Tintide auto-start tasks and legacy Run entry...');
    Exec(ExePath, '--cleanup-all-startups', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Log('Tintide --cleanup-all-startups exit code: ' + IntToStr(ResultCode));
  end;
end;

procedure CleanupTapRuntimeWithLockTolerance(const TapRuntimeDir: string; var HasLockedFiles: Boolean);
var
  FindRec: TFindRec;
  ItemPath: string;
begin
  HasLockedFiles := False;
  if not DirExists(TapRuntimeDir) then
    Exit;

  if FindFirst(AddBackslash(TapRuntimeDir) + '*', FindRec) then
  begin
    try
      repeat
        if (FindRec.Name <> '.') and (FindRec.Name <> '..') then
        begin
          ItemPath := AddBackslash(TapRuntimeDir) + FindRec.Name;
          if (FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0 then
          begin
            if not DelTree(ItemPath, True, True, True) then
            begin
              HasLockedFiles := True;
              MoveFileExW(ItemPath, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
            end;
          end
          else
          begin
            if not DeleteFile(ItemPath) then
            begin
              HasLockedFiles := True;
              Log('Locked TAP runtime file scheduled for reboot deletion: ' + ItemPath);
              MoveFileExW(ItemPath, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
            end;
          end;
        end;
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;

  if not RemoveDir(TapRuntimeDir) then
  begin
    HasLockedFiles := True;
    MoveFileExW(TapRuntimeDir, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  DataRoot: string;
  UpdatesDir: string;
  TapRuntimeDir: string;
  LogsDir: string;
  HasLockedTapFiles: Boolean;
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;

  DataRoot := ExpandConstant('{localappdata}\Tintide');
  if not DirExists(DataRoot) then
    Exit;

  UpdatesDir := AddBackslash(DataRoot) + 'updates';
  if DirExists(UpdatesDir) then
    DelTree(UpdatesDir, True, True, True);

  TapRuntimeDir := AddBackslash(DataRoot) + 'tap_runtime';
  CleanupTapRuntimeWithLockTolerance(TapRuntimeDir, HasLockedTapFiles);

  if not UninstallSilent then
  begin
    if MsgBox(CustomMessage('RemoveUserDataPrompt'), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
    begin
      DeleteFile(AddBackslash(DataRoot) + 'config.json');
      LogsDir := AddBackslash(DataRoot) + 'logs';
      if DirExists(LogsDir) then
        DelTree(LogsDir, True, True, True);

      if not RemoveDir(DataRoot) then
      begin
        if HasLockedTapFiles then
          MoveFileExW(DataRoot, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
      end;
    end;
  end;
end;
