; Companion Surface for eMotion LV1 - Windows installer
; Build: ISCC.exe installer.iss  -> out\CompanionSurface-Setup.exe

#define AppVersion "0.1.33"

[Setup]
AppId={{6C0E5E3A-6B39-4C71-9A7B-2F1D3C0B5A11}
AppName=Companion Surface for eMotion LV1
AppVersion={#AppVersion}
AppPublisher=Companion Surface
VersionInfoVersion={#AppVersion}
DefaultDirName={commonpf32}\Waves\eMotion LV1\Modules
DisableDirPage=auto
DirExistsWarning=no
DisableProgramGroupPage=yes
DisableReadyPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes
RestartApplications=no
OutputDir=out
OutputBaseFilename=CompanionSurface-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=Companion Surface for eMotion LV1
UninstallFilesDir={commonappdata}\Companion Surface

[Dirs]
; eMotion runs without admin rights: the settings window saves here.
Name: "{commonappdata}\Companion Surface"; Permissions: users-modify
Name: "{commonappdata}\Companion Surface\Lock Images"; Permissions: users-modify

[Files]
Source: "CompanionSurface_Control.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "CompanionSurface.ini"; DestDir: "{commonappdata}\Companion Surface"; Flags: onlyifdoesntexist uninsneveruninstall

[Messages]
FinishedLabel=Companion Surface is installed.%n%nStart eMotion LV1 again: the new driver loads with it.%n%nFirst installation: in eMotion open the Controls panel, add the "Companion Surface" control and save. Companion can then connect to this computer on TCP port 9460.

[Code]
function InitializeSetup(): Boolean;
begin
  Result := True;
  if not FileExists(ExpandConstant('{commonpf32}\Waves\eMotion LV1\eMotion LV1.exe')) then
    Result := MsgBox('eMotion LV1 was not found in "' + ExpandConstant('{commonpf32}\Waves\eMotion LV1') + '".' + #13#10 + #13#10 +
      'Continue anyway and choose the eMotion LV1 Modules folder yourself?', mbConfirmation, MB_YESNO) = IDYES;
end;
