#Requires -RunAsAdministrator
[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
$serviceName = "NextDLNAPlayerService"
$target = Join-Path $env:ProgramFiles "NextDLNAPlayer"
$service = Join-Path $PSScriptRoot "NextDLNAPlayerService.exe"

if (Test-Path $service) {
    & $service --uninstall
} elseif (Get-Service -Name $serviceName -ErrorAction SilentlyContinue) {
    Stop-Service -Name $serviceName -Force -ErrorAction SilentlyContinue
    sc.exe delete $serviceName | Out-Null
}

Remove-NetFirewallRule -DisplayName "NextDLNAPlayer - DLNA HTTP/SOAP" -ErrorAction SilentlyContinue
Remove-NetFirewallRule -DisplayName "NextDLNAPlayer - SSDP" -ErrorAction SilentlyContinue

if ($PSScriptRoot.TrimEnd('\') -eq $target.TrimEnd('\')) {
    Set-Location $env:TEMP
    Remove-Item -LiteralPath $target -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "NextDLNAPlayer 已卸载。用户注册表配置保留，便于以后重新安装。"
