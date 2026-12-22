; Tintide Windows 11 System-Wide Installer Script (Inno Setup 6)
; Pass /DMyAppVersion=x.y.z /DMySourceDir=<bin_dir> /O<out_dir> via ISCC.exe

#ifndef MyAppVersion
  #define MyAppVersion "1.1.1"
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
DisableDirPage=no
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
chinesesimplified.OverwriteInstallNotice=已检测到本地安装路径，将覆盖安装（保留个人配置）
english.OverwriteInstallNotice=Existing local installation detected. Setup will overwrite it in place (settings preserved).
chinesesimplified.OverwriteInstallNoticeWithVer=已检测到本地安装路径（当前版本 v%1），将覆盖安装（保留个人配置）
english.OverwriteInstallNoticeWithVer=Existing local installation detected (v%1). Setup will overwrite it in place (settings preserved).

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
  UNINSTALL_REG_SUBKEY = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{8C3A5E2F-9D41-4B7A-A612-3F8E1C9B4D50}_is1';

var
  DetectedInstallDir: string;
  DetectedInstallVersion: string;
  OverwriteNoticeLabel: TNewStaticText;
  PrevDirEditChange: TNotifyEvent;

function MoveFileExW(lpExistingFileName: string; lpNewFileName: LongInt; dwFlags: DWORD): BOOL;
  external 'MoveFileExW@kernel32.dll stdcall';

function NormalizeDirPath(const DirPath: string): string;
begin
  Result := Trim(DirPath);
  while (Length(Result) > 3) and (Result[Length(Result)] = '\') do
    Delete(Result, Length(Result), 1);
end;

function IsDirectoryEmpty(const DirPath: string): Boolean;
var
  FindRec: TFindRec;
begin
  Result := True;
  if not DirExists(DirPath) then
    Exit;

  if FindFirst(AddBackslash(DirPath) + '*', FindRec) then
  begin
    try
      repeat
        if (FindRec.Name <> '.') and (FindRec.Name <> '..') then
        begin
          Result := False;
          Exit;
        end;
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;
end;

procedure DetectExistingInstallation();
var
  InstallLoc: string;
  DisplayVer: string;
begin
  DetectedInstallDir := '';
  DetectedInstallVersion := '';

  if RegQueryStringValue(HKLM, UNINSTALL_REG_SUBKEY, 'InstallLocation', InstallLoc) or
     RegQueryStringValue(HKCU, UNINSTALL_REG_SUBKEY, 'InstallLocation', InstallLoc) then
  begin
    InstallLoc := NormalizeDirPath(InstallLoc);
    if (InstallLoc <> '') and DirExists(InstallLoc) then
    begin
      DetectedInstallDir := InstallLoc;
      if RegQueryStringValue(HKLM, UNINSTALL_REG_SUBKEY, 'DisplayVersion', DisplayVer) or
         RegQueryStringValue(HKCU, UNINSTALL_REG_SUBKEY, 'DisplayVersion', DisplayVer) then
      begin
        DetectedInstallVersion := Trim(DisplayVer);
      end;
    end;
  end;
end;

procedure UpdateOverwriteNotice();
var
  CurrentDir: string;
  IsOverwrite: Boolean;
begin
  if OverwriteNoticeLabel = nil then
    Exit;

  CurrentDir := NormalizeDirPath(WizardForm.DirEdit.Text);
  IsOverwrite := False;

  if (DetectedInstallDir <> '') and (CompareText(CurrentDir, DetectedInstallDir) = 0) then
  begin
    IsOverwrite := True;
  end
  else if (CurrentDir <> '') and FileExists(AddBackslash(CurrentDir) + '{#MyAppExeName}') then
  begin
    IsOverwrite := True;
  end;

  if IsOverwrite then
  begin
    if (DetectedInstallDir <> '') and (CompareText(CurrentDir, DetectedInstallDir) = 0) and (DetectedInstallVersion <> '') then
      OverwriteNoticeLabel.Caption := FmtMessage(CustomMessage('OverwriteInstallNoticeWithVer'), [DetectedInstallVersion])
    else
      OverwriteNoticeLabel.Caption := CustomMessage('OverwriteInstallNotice');
    OverwriteNoticeLabel.Visible := True;
  end
  else
  begin
    OverwriteNoticeLabel.Visible := False;
  end;
end;

procedure OnDirEditChange(Sender: TObject);
begin
  if PrevDirEditChange <> nil then
    PrevDirEditChange(Sender);
  UpdateOverwriteNotice();
end;

procedure OnCustomDirBrowseClick(Sender: TObject);
var
  SelectedDir: string;
  LeafName: string;
begin
  SelectedDir := NormalizeDirPath(WizardForm.DirEdit.Text);
  if not DirExists(SelectedDir) then
    SelectedDir := ExtractFileDir(SelectedDir);

  if BrowseForFolder(SetupMessage(msgSelectDirectoryLabel), SelectedDir, True) then
  begin
    SelectedDir := NormalizeDirPath(SelectedDir);
    LeafName := ExtractFileName(SelectedDir);

    // Preserve exact folder if user picked an empty/newly-created folder,
    // a folder already named Tintide, or an existing Tintide installation.
    if (CompareText(LeafName, '{#MyAppName}') <> 0) and
       (not FileExists(AddBackslash(SelectedDir) + '{#MyAppExeName}')) and
       (not IsDirectoryEmpty(SelectedDir)) then
    begin
      SelectedDir := AddBackslash(SelectedDir) + '{#MyAppName}';
    end;

    WizardForm.DirEdit.Text := SelectedDir;
    UpdateOverwriteNotice();
  end;
end;

procedure InitializeWizard();
begin
  DetectExistingInstallation();

  // Enable native "Make New Folder" button in the directory browser dialog.
  WizardForm.DirBrowseButton.OnClick := @OnCustomDirBrowseClick;
  PrevDirEditChange := WizardForm.DirEdit.OnChange;
  WizardForm.DirEdit.OnChange := @OnDirEditChange;

  OverwriteNoticeLabel := TNewStaticText.Create(WizardForm.SelectDirPage);
  OverwriteNoticeLabel.Parent := WizardForm.SelectDirPage;
  OverwriteNoticeLabel.Left := WizardForm.DirEdit.Left;
  OverwriteNoticeLabel.Top := WizardForm.DirEdit.Top + WizardForm.DirEdit.Height + ScaleY(10);
  OverwriteNoticeLabel.Width := WizardForm.DirBrowseButton.Left + WizardForm.DirBrowseButton.Width - WizardForm.DirEdit.Left;
  OverwriteNoticeLabel.Height := ScaleY(36);
  OverwriteNoticeLabel.AutoSize := False;
  OverwriteNoticeLabel.WordWrap := True;
  OverwriteNoticeLabel.Font.Style := [fsBold];
  OverwriteNoticeLabel.Font.Color := $00D46400; // Accent blue (BGR)
  OverwriteNoticeLabel.Visible := False;

  UpdateOverwriteNotice();
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if CurPageID = wpSelectDir then
    UpdateOverwriteNotice();
end;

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

procedure DeleteFileWithLockTolerance(const FilePath: string);
begin
  if not FileExists(FilePath) then
    Exit;
  if not DeleteFile(FilePath) then
  begin
    Log('Locked file scheduled for reboot deletion: ' + FilePath);
    MoveFileExW(FilePath, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  DataRoot: string;
  UpdatesDir: string;
  TapRuntimeDir: string;
  LogsDir: string;
  TempDir: string;
  HasLockedTapFiles: Boolean;
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;

  // Clean up TAP temporary logs in %TEMP%
  TempDir := GetEnv('TEMP');
  if TempDir <> '' then
  begin
    DeleteFileWithLockTolerance(AddBackslash(TempDir) + 'tintide_tap.log');
    DeleteFileWithLockTolerance(AddBackslash(TempDir) + 'tintide_tap.prev.log');
  end;

  DataRoot := ExpandConstant('{localappdata}\Tintide');
  if not DirExists(DataRoot) then
    Exit;

  UpdatesDir := AddBackslash(DataRoot) + 'updates';
  if DirExists(UpdatesDir) then
    DelTree(UpdatesDir, True, True, True);

  TapRuntimeDir := AddBackslash(DataRoot) + 'tap_runtime';
  CleanupTapRuntimeWithLockTolerance(TapRuntimeDir, HasLockedTapFiles);

  DeleteFileWithLockTolerance(AddBackslash(DataRoot) + 'config.json');
  LogsDir := AddBackslash(DataRoot) + 'logs';
  if DirExists(LogsDir) then
    DelTree(LogsDir, True, True, True);

  if not RemoveDir(DataRoot) then
  begin
    if HasLockedTapFiles then
      MoveFileExW(DataRoot, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
  end;
end;
