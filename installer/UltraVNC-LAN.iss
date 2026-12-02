; Pass /DPayloadDir=<absolute staging path> and /DTargetArch=x64 (or x86).
; The staging directory contains the Release builds and the two zh resource DLLs.
#ifndef PayloadDir
  #error Specify PayloadDir on the compiler command line.
#endif
#ifndef TargetArch
  #error Specify TargetArch (x64 or x86) on the compiler command line.
#endif
#if TargetArch != "x64" && TargetArch != "x86"
  #error TargetArch must be x64 or x86.
#endif

#define ProductName "UltraVNC-LAN"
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
CloseApplicationsFilter=winvnc.exe,vncviewer.exe,vnchooks.dll,vnclang_zh.dll,winvnclang_zh.dll
RestartApplications=no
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

[CustomMessages]
en.LanViewer=UltraVNC-LAN Viewer
en.LanServer=UltraVNC-LAN Server
en.LanServerSettings=UltraVNC-LAN Server Settings
zh.LanViewer=UltraVNC-LAN 主控端
zh.LanServer=UltraVNC-LAN 被控端
zh.LanServerSettings=UltraVNC-LAN 被控端设置

[Files]
Source: "{#PayloadDir}\vncviewer.exe"; DestDir: "{app}"; Components: viewer; Flags: ignoreversion
Source: "{#PayloadDir}\winvnc.exe"; DestDir: "{app}"; Components: server; Flags: ignoreversion
Source: "{#PayloadDir}\vnchooks.dll"; DestDir: "{app}"; Components: server; Flags: ignoreversion
Source: "{#PayloadDir}\languages\vnclang_zh.dll"; DestDir: "{app}\languages"; Components: viewer; Flags: ignoreversion
Source: "{#PayloadDir}\languages\winvnclang_zh.dll"; DestDir: "{app}\languages"; Components: server; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"

[Icons]
Name: "{group}\{cm:LanViewer}"; Filename: "{app}\vncviewer.exe"; WorkingDir: "{app}"; Components: viewer
Name: "{group}\{cm:LanServer}"; Filename: "{app}\winvnc.exe"; WorkingDir: "{app}"; Components: server
Name: "{group}\{cm:LanServerSettings}"; Filename: "{app}\winvnc.exe"; WorkingDir: "{app}"; Parameters: "-settings"; Components: server
