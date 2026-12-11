; Inno Setup script for the Transmission daemon (Windows x64)
; Build: ISCC.exe dist\inno\TransmissionDaemon.iss

#define AppName        "Transmission Daemon"
#define AppVersion     "4.2.0-dev"
#define AppPublisher   "Transmission Project"
#define AppExe         "transmission-daemon.exe"
#define ServiceName    "Transmission"
#define SrcRoot        "C:\Users\SERGEYBO\Documents\Projects\Transmission"
#define BuildDaemon    SrcRoot + "\build\Release\daemon\Release"
#define BuildUtils     SrcRoot + "\build\Release\utils\Release"
#define WebAssets      SrcRoot + "\web\public_html"

[Setup]
AppId={{6F1B2C43-8D57-4E9A-9C21-3B7A5E0D4F18}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppPublisher}
DefaultDirName={autopf}\Transmission
DefaultGroupName=Transmission
DisableProgramGroupPage=yes
OutputDir={#SrcRoot}\dist\inno\output
OutputBaseFilename=TransmissionDaemon-{#AppVersion}-x64-setup
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
LicenseFile={#SrcRoot}\dist\msi\GPLv2.rtf
UninstallDisplayName={#AppName} {#AppVersion}
UninstallDisplayIcon={app}\transmission.ico
SetupIconFile={#SrcRoot}\icons\transmission.ico
CloseApplications=no
RestartApplications=no
AllowNoIcons=yes
DisableWelcomePage=no

[Files]
Source: "{#SrcRoot}\icons\transmission.ico"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDaemon}\transmission-daemon.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDaemon}\libcrypto-3-x64.dll";      DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDaemon}\libssl-3-x64.dll";         DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDaemon}\libcurl.dll";              DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDaemon}\zlib1.dll";                DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildUtils}\transmission-remote.exe";   DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildUtils}\transmission-show.exe";     DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildUtils}\transmission-create.exe";   DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildUtils}\transmission-edit.exe";     DestDir: "{app}"; Flags: ignoreversion
Source: "{#WebAssets}\*"; DestDir: "{app}\public_html"; Flags: ignoreversion recursesubdirs createallsubdirs

[Code]
const
  DataDir      = 'C:\ProgramData\Transmission';
  LogFile      = 'C:\ProgramData\Transmission\daemon.log';
  FirewallRPC  = 'Transmission RPC';
  FirewallPeer = 'Transmission Peer';

function RunApp(const FileName, Params: String): Integer;
var
  Code: Integer;
begin
  if Exec(FileName, Params, '', SW_HIDE, ewWaitUntilTerminated, Code) then
    Result := Code
  else
    Result := -1;
end;

function ServiceQuery(const Name: String): String;
var
  Tmp: String;
  Raw: AnsiString;
begin
  Result := '';
  Tmp := ExpandConstant('{tmp}\sc-state.txt');
  DeleteFile(Tmp);
  RunApp(ExpandConstant('{cmd}'), '/c sc query ' + Name + ' > "' + Tmp + '" 2>&1');
  if LoadStringFromFile(Tmp, Raw) then
    Result := String(Raw);
  DeleteFile(Tmp);
end;

function ServiceExists(const Name: String): Boolean;
var
  Text: String;
begin
  Text := ServiceQuery(Name);
  Result := (Text <> '') and (Pos('1060', Text) = 0);
end;

procedure StopAndDeleteService(const Name: String);
var
  I: Integer;
  Text: String;
begin
  if not ServiceExists(Name) then
    Exit;

  RunApp('sc.exe', 'stop ' + Name);
  for I := 1 to 60 do
  begin
    Sleep(500);
    Text := ServiceQuery(Name);
    if (Pos('STOPPED', Text) > 0) or (Pos('1060', Text) > 0) then
      Break;
  end;
  RunApp('sc.exe', 'delete ' + Name);
  for I := 1 to 20 do
  begin
    Sleep(250);
    if not ServiceExists(Name) then
      Break;
  end;
end;

procedure AllowFirewall(const RuleName, Protocol, Ports: String);
begin
  RunApp('netsh.exe', 'advfirewall firewall delete rule name="' + RuleName + '"');
  RunApp('netsh.exe',
    'advfirewall firewall add rule name="' + RuleName + '" dir=in action=allow enable=yes profile=any protocol=' +
    Protocol + ' localport=' + Ports);
end;

procedure RemoveFirewall(const RuleName: String);
begin
  RunApp('netsh.exe', 'advfirewall firewall delete rule name="' + RuleName + '"');
end;

procedure InstallService();
var
  Exe: String;
  Params: String;
begin
  Exe := ExpandConstant('{app}\{#AppExe}');

  ForceDirectories(DataDir);
  RunApp('icacls.exe', '"' + DataDir + '" /grant *S-1-5-19:(OI)(CI)M /T /C');

  // binPath must keep quotes around the executable path because of the space
  Params := 'create {#ServiceName} binPath= "\"' + Exe + '\" -e ' + LogFile +
            ' --log-level=debug" start= auto obj= "NT AUTHORITY\LocalService" DisplayName= "{#AppName}"';
  RunApp('sc.exe', Params);

  RunApp('sc.exe', 'description {#ServiceName} "Background BitTorrent service (RPC on port 9091)"');
  RunApp('sc.exe', 'failure {#ServiceName} reset= 86400 actions= restart/5000/restart/5000/none/0');
  RunApp('sc.exe', 'start {#ServiceName}');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssInstall then
    StopAndDeleteService('{#ServiceName}');

  if CurStep = ssPostInstall then
  begin
    InstallService();
    AllowFirewall(FirewallRPC, 'TCP', '9091');
    AllowFirewall(FirewallPeer, 'TCP', '51413');
    AllowFirewall(FirewallPeer, 'UDP', '51413');
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    StopAndDeleteService('{#ServiceName}');
    RemoveFirewall(FirewallRPC);
    RemoveFirewall(FirewallPeer);
  end;
end;
