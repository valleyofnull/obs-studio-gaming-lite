; OBS Lite Windows 64-bit Installer (Inno Setup 6)
; Supports both AVX2 and Universal-SSE2 editions, interactive install and silent auto-updates.

#ifndef MyAppVersion
  #define MyAppVersion "33.1.0"
#endif
#ifndef MyEdition
  #define MyEdition "AVX2"
#endif
#ifndef MySourceDir
  #define MySourceDir "..\build_x64\rundir\Release"
#endif
#ifndef MyOutputDir
  #define MyOutputDir "..\build_x64\installer_out"
#endif
#ifndef MyIconPath
  #define MyIconPath "..\frontend\cmake\windows\obs.ico"
#endif

#define MyAppName "OBS Lite"
#define MyAppPublisher "valleyofnull"
#define MyAppURL "https://github.com/valleyofnull/obs-studio-gaming-lite"
#define MyAppExeName "bin\64bit\obs64.exe"

[Setup]
AppId={{8F4A2C91-5E3B-4B7A-9D62-3A71E0C4B812}
AppName={#MyAppName}
AppVersion={#MyAppVersion} ({#MyEdition})
AppVerName={#MyAppName} {#MyAppVersion} ({#MyEdition})
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}/issues
AppUpdatesURL={#MyAppURL}/releases/latest
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
AllowNoIcons=yes
LicenseFile=..\COPYING
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog commandline
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#MyOutputDir}
OutputBaseFilename=OBS-Lite-{#MyAppVersion}-Windows-x64-{#MyEdition}-Setup
SetupIconFile={#MyIconPath}
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName} {#MyAppVersion} ({#MyEdition})
Compression=lzma2/normal
SolidCompression=yes
WizardStyle=modern
DisableProgramGroupPage=yes
CloseApplications=yes
CloseApplicationsFilter=obs64.exe,obs-browser-page.exe,obs-ffmpeg-mux.exe
RestartApplications=no
MinVersion=10.0

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "french"; MessagesFile: "compiler:Languages\French.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#MySourceDir}\*"; DestDir: "{app}"; Excludes: "*.pdb,config\*"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{app}\bin\64bit"
Name: "{group}\{cm:UninstallProgram,{#MyAppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{app}\bin\64bit"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; WorkingDir: "{app}\bin\64bit"; Flags: nowait postinstall runasoriginaluser skipifsilent
Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{app}\bin\64bit"; Flags: nowait postinstall runasoriginaluser skipifnotsilent; Check: ShouldRelaunchAfterSilent

[Code]
function ShouldRelaunchAfterSilent: Boolean;
begin
  Result := ExpandConstant('{param:relaunch|0}') = '1';
end;
