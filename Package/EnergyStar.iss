#ifndef AppArch
  #error AppArch must be provided by the build workflow.
#endif
#ifndef PayloadDir
  #error PayloadDir must be provided by the build workflow.
#endif
#ifndef OutputDir
  #error OutputDir must be provided by the build workflow.
#endif
#ifndef AppVersion
  #define AppVersion "2.0.0"
#endif

[Setup]
AppId={{D45C1B91-22A8-4F2C-8B74-63F3EDC09D0E}
AppName=EnergyStar
AppVersion={#AppVersion}
AppPublisher=EnergyStar Community
DefaultDirName={autopf}\EnergyStar
UninstallDisplayIcon={app}\EnergyStar.exe
SetupIconFile=..\Assets\EnergyStar.ico
OutputDir={#OutputDir}
OutputBaseFilename=EnergyStar-Setup-win-{#AppArch}
Compression=lzma2
SolidCompression=no
PrivilegesRequired=admin
#if AppArch == "ARM64"
ArchitecturesAllowed=arm64
ArchitecturesInstallIn64BitMode=arm64
#else
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
#endif
WizardStyle=modern
CloseApplications=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "{#PayloadDir}\EnergyStar.exe"; DestDir: "{app}"; Flags: ignoreversion

[InstallDelete]
Type: files; Name: "{app}\EnergyStar.installed"

[Icons]
Name: "{autoprograms}\EnergyStar"; Filename: "{app}\EnergyStar.exe"
Name: "{autodesktop}\EnergyStar"; Filename: "{app}\EnergyStar.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\EnergyStar.exe"; Parameters: "--install"; Flags: runhidden waituntilterminated
Filename: "{app}\EnergyStar.exe"; Description: "Launch EnergyStar"; Flags: nowait postinstall skipifsilent runasoriginaluser

[UninstallRun]
Filename: "{app}\EnergyStar.exe"; Parameters: "--stop"; Flags: runhidden waituntilterminated; RunOnceId: "StopEnergyStarService"
Filename: "{app}\EnergyStar.exe"; Parameters: "--uninstall"; Flags: runhidden waituntilterminated; RunOnceId: "RemoveEnergyStarService"

[UninstallDelete]
Type: files; Name: "{app}\EnergyStar.Service.exe"
Type: files; Name: "{app}\EnergyStar.Agent.exe"
Type: files; Name: "{app}\EnergyStar.installed"

[Code]
procedure StopEnergyStarServiceGracefully();
var
  ExePath: String;
  ResultCode: Integer;
begin
  // Ask the installed binary to stop the service cleanly so EcoQoS and priorities are restored
  // without spawning cmd.exe or taskkill.exe.
  ExePath := ExpandConstant('{app}\EnergyStar.exe');
  if FileExists(ExePath) then
  begin
    Exec(ExePath, '--stop', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(500);
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssInstall then
    StopEnergyStarServiceGracefully();
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
    StopEnergyStarServiceGracefully();
end;
