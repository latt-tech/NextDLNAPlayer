[Setup]
AppId={{BCDBED83-B92B-4CD7-AC0A-B03F9333F76C}
AppName=NextDLNAPlayer
AppVersion=1.0.0
AppVerName=NextDLNAPlayer 1.0.0
DefaultDirName={autopf}\NextDLNAPlayer
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
WizardStyle=modern dark
OutputDir=..\dist\installer
OutputBaseFilename=NextDLNAPlayer-Setup-1.0.0
Compression=lzma2/max
SolidCompression=yes
UninstallDisplayName=NextDLNAPlayer
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Files]
Source: "..\dist\NextDLNAPlayer.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\NextDLNASettings.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\NextDLNAPlayerService.exe"; DestDir: "{app}"; Flags: ignoreversion

[Code]
const
  TcpRuleName = 'NextDLNAPlayer - DLNA HTTP/SOAP';
  UdpRuleName = 'NextDLNAPlayer - SSDP';
  LegacyTcpRuleName = 'MyDLNAPlayer - DLNA HTTP/SOAP';
  LegacyUdpRuleName = 'MyDLNAPlayer - SSDP';

procedure DeleteFirewallRules;
var
  ResultCode: Integer;
begin
  Exec(ExpandConstant('{sys}\netsh.exe'),
       'advfirewall firewall delete rule name="' + TcpRuleName + '"', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\netsh.exe'),
       'advfirewall firewall delete rule name="' + UdpRuleName + '"', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\netsh.exe'),
       'advfirewall firewall delete rule name="' + LegacyTcpRuleName + '"', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\netsh.exe'),
       'advfirewall firewall delete rule name="' + LegacyUdpRuleName + '"', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

procedure AddFirewallRules;
var
  ResultCode: Integer;
  PlayerPath: String;
begin
  PlayerPath := ExpandConstant('{app}\NextDLNAPlayer.exe');
  Exec(ExpandConstant('{sys}\netsh.exe'),
       'advfirewall firewall add rule name="' + TcpRuleName + '" dir=in action=allow program="' +
       PlayerPath + '" protocol=TCP profile=private', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\netsh.exe'),
       'advfirewall firewall add rule name="' + UdpRuleName + '" dir=in action=allow program="' +
       PlayerPath + '" protocol=UDP localport=1900 profile=private', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

procedure KillTrayProcesses;
var
  ResultCode: Integer;
begin
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM NextDLNAPlayer.exe', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM NextDLNASettings.exe', '',
       SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if CurStep = ssPostInstall then
  begin
    Exec(ExpandConstant('{app}\NextDLNAPlayerService.exe'), '--uninstall', '',
         SW_HIDE, ewWaitUntilTerminated, ResultCode);
    DeleteFirewallRules;
    AddFirewallRules;
    if (not Exec(ExpandConstant('{app}\NextDLNAPlayerService.exe'), '--install', '',
                 SW_HIDE, ewWaitUntilTerminated, ResultCode)) or (ResultCode <> 0) then
      MsgBox('服务安装失败，错误代码 ' + IntToStr(ResultCode) + '。' + #13#10 +
             '请以管理员身份手动运行：' + ExpandConstant('{app}\NextDLNAPlayerService.exe') + ' --install',
             mbError, MB_OK);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ResultCode: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    Exec(ExpandConstant('{app}\NextDLNAPlayerService.exe'), '--uninstall', '',
         SW_HIDE, ewWaitUntilTerminated, ResultCode);
    KillTrayProcesses;
    DeleteFirewallRules;
  end;
end;
