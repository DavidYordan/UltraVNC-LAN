; Pass /DPayloadDir=<absolute staging path> and /DTargetArch=x64 (or x86).
; The staging directory contains the Release builds, the two zh resource DLLs,
; both ShareMenu DLLs from addon/sharemenu/ShareMenu.vcxproj,
; and the verified Desktop Duplication DLL prepared by Stage-CaptureDll.ps1.
#ifndef PayloadDir
  #error Specify PayloadDir on the compiler command line.
#endif
#ifndef TargetArch
  #error Specify TargetArch (x64 or x86) on the compiler command line.
#endif
#if TargetArch != "x64" && TargetArch != "x86"
  #error TargetArch must be x64 or x86.
#endif
#if TargetArch == "x64"
  #define CaptureDll "ddengine64.dll"
#else
  #define CaptureDll "ddengine.dll"
#endif

#define ProductName "UltraVNC-LAN"
#define ViewerStartupShortcut "UltraVNC-LAN Viewer"
#define ProductVersion GetVersionNumbersString(PayloadDir + "\winvnc.exe")
#if GetVersionNumbersString(PayloadDir + "\vncviewer.exe") != ProductVersion
  #error Viewer and Server version numbers differ.
#endif

[Setup]
AppId=UltraVNC-LAN
AppName={#ProductName}
AppVersion={#ProductVersion}
AppPublisher=UltraVNC-LAN
DefaultDirName={autopf}\{#ProductName}
DefaultGroupName={#ProductName}
UninstallDisplayName={#ProductName}
VersionInfoVersion={#ProductVersion}
VersionInfoProductName={#ProductName}
OutputBaseFilename=UltraVNC-LAN-{#ProductVersion}-{#TargetArch}-Setup
MinVersion=10.0
PrivilegesRequired=admin
AllowUNCPath=no
DisableStartupPrompt=yes
ShowLanguageDialog=yes
LanguageDetectionMethod=uilanguage
LicenseFile=..\LICENSE
Compression=lzma2
SolidCompression=yes
CloseApplicationsFilter=winvnc.exe,vncviewer.exe,vnchooks.dll,vnclang_zh.dll,winvnclang_zh.dll,{#CaptureDll}
CloseApplications=no
RestartApplications=no
ChangesAssociations=yes
#if TargetArch == "x64"
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
#endif
#ifdef SignedBuild
SignTool=signtool
SignedUninstaller=yes
#endif

#include "LanguageMessages.iss"

[Types]
Name: full; Description: "{cm:FullInstall}"
Name: viewer; Description: "{cm:ViewerOnly}"
Name: server; Description: "{cm:ServerOnly}"
Name: custom; Description: "{cm:CustomInstall}"; Flags: iscustom

[Components]
Name: viewer; Description: "{cm:LanViewer}"; Types: full viewer
Name: server; Description: "{cm:LanServer}"; Types: full server

[Tasks]
Name: autostartserver; Description: "{cm:AutoStartServer}"; Components: server
Name: autostartviewer; Description: "{cm:AutoStartViewer}"; Components: viewer

[CustomMessages]
en.LanViewer=UltraVNC-LAN Viewer
en.LanServer=UltraVNC-LAN Server
en.LanServerSettings=UltraVNC-LAN Server Settings
en.ShareCopy=UltraVNC-LAN - Share copy
en.ShareCut=UltraVNC-LAN - Share cut
en.SharePaste=UltraVNC-LAN - Paste shared files here
en.AutoStartServer=Start the Server automatically when Windows starts
en.AutoStartViewer=Show the Viewer in the notification area when I sign in
en.ServiceSetupError=The UltraVNC-LAN service could not be registered.
en.ServiceStartupError=The startup setting for the UltraVNC-LAN service could not be saved.
en.ServiceUpdateRequired=Update the running Server with Update-LanServer.ps1 during a maintenance window.
zh.LanViewer=UltraVNC-LAN 主控端
zh.LanServer=UltraVNC-LAN 被控端
zh.LanServerSettings=UltraVNC-LAN 被控端设置
zh.ShareCopy=UltraVNC-LAN - 共享复制
zh.ShareCut=UltraVNC-LAN - 共享剪切
zh.SharePaste=UltraVNC-LAN - 共享粘贴到此处
zh.AutoStartServer=Windows 启动时自动启动被控端
zh.AutoStartViewer=登录 Windows 后在通知区域启动主控端
zh.ServiceSetupError=无法注册 UltraVNC-LAN 服务。
zh.ServiceStartupError=无法保存 UltraVNC-LAN 被控服务的启动设置。
zh.ServiceUpdateRequired=请在维护时段使用 Update-LanServer.ps1 更新正在运行的被控端。

[Files]
Source: "{#PayloadDir}\vncviewer.exe"; DestDir: "{app}"; Components: viewer; Flags: ignoreversion
Source: "{#PayloadDir}\winvnc.exe"; DestDir: "{app}"; Components: server; Flags: ignoreversion
Source: "{#PayloadDir}\vnchooks.dll"; DestDir: "{app}"; Components: server; Flags: ignoreversion
Source: "{#PayloadDir}\{#CaptureDll}"; DestDir: "{app}"; Components: server; Flags: ignoreversion
Source: "{#PayloadDir}\languages\vnclang_zh.dll"; DestDir: "{app}\languages"; Components: viewer; Flags: ignoreversion
Source: "{#PayloadDir}\languages\winvnclang_zh.dll"; DestDir: "{app}\languages"; Components: server; Flags: ignoreversion
Source: "{#PayloadDir}\UltraVNCShareMenu32.dll"; DestDir: "{app}"; Components: viewer or server; Flags: ignoreversion restartreplace uninsrestartdelete
Source: "{#PayloadDir}\UltraVNCShareMenu64.dll"; DestDir: "{app}"; Components: viewer or server; Check: IsWin64; Flags: ignoreversion restartreplace uninsrestartdelete
Source: "Update-LanServer.ps1"; DestDir: "{app}"; Components: server; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"

[Registry]
Root: HKLM32; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "UltraVNC-LAN Viewer"; Components: viewer; Flags: deletevalue
Root: HKLM64; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "UltraVNC-LAN Viewer"; Components: viewer; Check: IsWin64; Flags: deletevalue
Root: HKLM; Subkey: "Software\Classes\Directory\Background\shell\UltraVNC-LAN.SharePaste"; ValueType: string; ValueName: "MUIVerb"; ValueData: "{cm:SharePaste}"; Components: viewer or server; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\Directory\Background\shell\UltraVNC-LAN.SharePaste\command"; ValueType: string; ValueData: """{app}\winvnc.exe"" -share-paste-here ""%V\."""; Components: server
Root: HKLM; Subkey: "Software\Classes\Directory\Background\shell\UltraVNC-LAN.SharePaste\command"; ValueType: string; ValueData: """{app}\vncviewer.exe"" -share-paste-here ""%V\."""; Components: viewer and not server
Root: HKLM32; Subkey: "Software\Classes\AllFilesystemObjects\shellex\ContextMenuHandlers\UltraVNC-LAN.ShareMenu"; ValueType: string; ValueData: "{{6745D297-BBAC-448B-A7BF-362DB803416F}"; Components: viewer or server; Flags: uninsdeletekey
Root: HKLM64; Subkey: "Software\Classes\AllFilesystemObjects\shellex\ContextMenuHandlers\UltraVNC-LAN.ShareMenu"; ValueType: string; ValueData: "{{6745D297-BBAC-448B-A7BF-362DB803416F}"; Components: viewer or server; Check: IsWin64; Flags: uninsdeletekey
Root: HKLM32; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}"; ValueType: string; ValueData: "UltraVNC-LAN Share Menu"; Components: viewer or server; Flags: uninsdeletekey
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}"; ValueType: string; ValueData: "UltraVNC-LAN Share Menu"; Components: viewer or server; Check: IsWin64; Flags: uninsdeletekey
Root: HKLM32; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}"; ValueType: string; ValueName: "ShareCopyTitle"; ValueData: "{cm:ShareCopy}"; Components: viewer or server
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}"; ValueType: string; ValueName: "ShareCopyTitle"; ValueData: "{cm:ShareCopy}"; Components: viewer or server; Check: IsWin64
Root: HKLM32; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}"; ValueType: string; ValueName: "ShareCutTitle"; ValueData: "{cm:ShareCut}"; Components: viewer or server
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}"; ValueType: string; ValueName: "ShareCutTitle"; ValueData: "{cm:ShareCut}"; Components: viewer or server; Check: IsWin64
Root: HKLM32; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}\InprocServer32"; ValueType: string; ValueData: "{app}\UltraVNCShareMenu32.dll"; Components: viewer or server
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}\InprocServer32"; ValueType: string; ValueData: "{app}\UltraVNCShareMenu64.dll"; Components: viewer or server; Check: IsWin64
Root: HKLM32; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Components: viewer or server
Root: HKLM64; Subkey: "Software\Classes\CLSID\{{6745D297-BBAC-448B-A7BF-362DB803416F}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Components: viewer or server; Check: IsWin64
Root: HKLM32; Subkey: "Software\Classes\AllFilesystemObjects\shell\UltraVNC-LAN.ShareCopy"; ValueType: none; Components: viewer or server; Flags: deletekey
Root: HKLM32; Subkey: "Software\Classes\AllFilesystemObjects\shell\UltraVNC-LAN.ShareCut"; ValueType: none; Components: viewer or server; Flags: deletekey
Root: HKLM64; Subkey: "Software\Classes\AllFilesystemObjects\shell\UltraVNC-LAN.ShareCopy"; ValueType: none; Components: viewer or server; Check: IsWin64; Flags: deletekey
Root: HKLM64; Subkey: "Software\Classes\AllFilesystemObjects\shell\UltraVNC-LAN.ShareCut"; ValueType: none; Components: viewer or server; Check: IsWin64; Flags: deletekey

[InstallDelete]
Type: files; Name: "{commonstartup}\{#ViewerStartupShortcut}.lnk"; Components: viewer; Tasks: not autostartviewer

[Icons]
Name: "{commonstartup}\{#ViewerStartupShortcut}"; Filename: "{app}\vncviewer.exe"; Parameters: "-tray"; WorkingDir: "{app}"; Components: viewer; Tasks: autostartviewer
Name: "{group}\{cm:LanViewer}"; Filename: "{app}\vncviewer.exe"; Parameters: "-workspace"; WorkingDir: "{app}"; Components: viewer
Name: "{group}\{cm:LanServer}"; Filename: "{app}\winvnc.exe"; WorkingDir: "{app}"; Components: server
Name: "{group}\{cm:LanServerSettings}"; Filename: "{app}\winvnc.exe"; WorkingDir: "{app}"; Parameters: "-settings"; Components: server

[UninstallRun]
Filename: "{sys}\sc.exe"; Parameters: "stop UltraVNC-LAN"; RunOnceId: "StopLanServer"; Flags: runhidden; Check: OwnLanService
Filename: "{sys}\sc.exe"; Parameters: "delete UltraVNC-LAN"; RunOnceId: "RemoveLanServer"; Flags: runhidden; Check: OwnLanService

[Code]
const
  LanServiceKey = 'SYSTEM\CurrentControlSet\Services\UltraVNC-LAN';

function OwnLanService(): Boolean;
var
  Path: String;
begin
  Result := RegQueryStringValue(HKLM, LanServiceKey, 'ImagePath', Path) and
    (CompareText(Path, '"' + ExpandConstant('{app}\winvnc.exe') + '" -service') = 0);
end;

type
  TServiceStatus = record
    ServiceType, CurrentState, ControlsAccepted, Win32ExitCode: Cardinal;
    ServiceSpecificExitCode, CheckPoint, WaitHint: Cardinal;
  end;

function OpenSCManager(Machine, Database: LongWord; Access: Cardinal): THandle;
  external 'OpenSCManagerW@advapi32.dll stdcall';
function OpenService(Manager: THandle; Name: String; Access: Cardinal): THandle;
  external 'OpenServiceW@advapi32.dll stdcall';
function QueryServiceStatus(Service: THandle; var Status: TServiceStatus): Boolean;
  external 'QueryServiceStatus@advapi32.dll stdcall';
function CloseServiceHandle(Handle: THandle): Boolean;
  external 'CloseServiceHandle@advapi32.dll stdcall';

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Manager, Service: THandle;
  Status: TServiceStatus;
begin
  Result := '';
  if not WizardIsComponentSelected('server') or not RegKeyExists(HKLM, LanServiceKey) then
    Exit;
  if not OwnLanService() then begin
    Result := CustomMessage('ServiceSetupError');
    Exit;
  end;
  Result := CustomMessage('ServiceUpdateRequired');
  if FileExists(ExpandConstant('{commonappdata}\UltraVNC-LAN-Update\pending.txt')) then
    Exit;
  Manager := OpenSCManager(0, 0, 1);
  if Manager = 0 then
    Exit;
  Service := OpenService(Manager, 'UltraVNC-LAN', 4);
  if Service <> 0 then begin
    if QueryServiceStatus(Service, Status) and (Status.CurrentState = 1) then
      Result := '';
    CloseServiceHandle(Service);
  end;
  CloseServiceHandle(Manager);
end;

procedure ConfigureServer();
var
  Ini, Password, StartMode: String;
  AutoStart: Boolean;
  ExitCode: Integer;
begin
  Ini := ExpandConstant('{commonappdata}\UltraVNC\ultravnc.ini');
  ForceDirectories(ExtractFileDir(Ini));
  SetIniString('admin', 'Language', ActiveLanguage(), Ini);
  SetIniString('admin', 'DisableTrayIcon', '0', Ini);
  AutoStart := WizardIsTaskSelected('autostartserver');
  if not OwnLanService() then begin
    if not AutoStart then
      Exit;
    if RegKeyExists(HKLM, LanServiceKey) or
      (not Exec(ExpandConstant('{app}\winvnc.exe'), '-registerservice', ExpandConstant('{app}'),
        SW_HIDE, ewWaitUntilTerminated, ExitCode)) or (ExitCode <> 0) or (not OwnLanService()) then
      RaiseException(CustomMessage('ServiceSetupError'));
  end;
  if AutoStart then
    StartMode := 'auto'
  else
    StartMode := 'demand';
  if not Exec(ExpandConstant('{sys}\sc.exe'), 'config UltraVNC-LAN start= ' + StartMode,
      '', SW_HIDE, ewWaitUntilTerminated, ExitCode) or (ExitCode <> 0) then
    RaiseException(CustomMessage('ServiceStartupError'));
  if not AutoStart then
    Exit;
  Exec(ExpandConstant('{sys}\sc.exe'), 'failure UltraVNC-LAN reset= 86400 actions= restart/5000/restart/15000/restart/30000',
    '', SW_HIDE, ewWaitUntilTerminated, ExitCode);
  Password := GetIniString('UltraVNC', 'passwd', '', Ini);
  if (GetIniInt('admin', 'AuthRequired', 1, 0, 1, Ini) = 1) and
    ((((Length(Password) = 16) or (Length(Password) = 18)) and (Copy(Password, 1, 16) <> '0000000000000000')) or
      (GetIniInt('admin', 'MSLogonRequired', 0, 0, 1, Ini) = 1)) then
    Exec(ExpandConstant('{sys}\sc.exe'), 'start UltraVNC-LAN', '', SW_HIDE, ewWaitUntilTerminated, ExitCode);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Options, UserOptions: String;
begin
  if CurStep <> ssPostInstall then
    Exit;
  if WizardIsComponentSelected('viewer') then begin
    Options := ExpandConstant('{app}\options.vnc');
    if not FileExists(Options) then begin
      UserOptions := ExpandConstant('{userappdata}\UltraVNC\options.vnc');
      ForceDirectories(ExtractFileDir(UserOptions));
      SetIniString('options', 'language', ActiveLanguage(), UserOptions);
    end;
    SetIniString('options', 'language', ActiveLanguage(), Options);
  end;
  if WizardIsComponentSelected('server') then
    ConfigureServer();
end;
