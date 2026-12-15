#Requires -RunAsAdministrator
[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
$source = $PSScriptRoot
$target = Join-Path $env:ProgramFiles "NextDLNAPlayer"
$serviceName = "NextDLNAPlayerService"
$required = @("NextDLNAPlayer.exe", "NextDLNASettings.exe", "NextDLNAPlayerService.exe")
foreach ($name in $required) {
    if (-not (Test-Path (Join-Path $source $name))) { throw "缺少文件：$name" }
}

$existingTargetService = Join-Path $target "NextDLNAPlayerService.exe"
if ((Get-Service -Name $serviceName -ErrorAction SilentlyContinue) -and (Test-Path $existingTargetService)) {
    & $existingTargetService --uninstall
    Start-Sleep -Seconds 1
}

New-Item -ItemType Directory -Path $target -Force | Out-Null
$sourcePath = [IO.Path]::GetFullPath($source).TrimEnd('\')
$targetPath = [IO.Path]::GetFullPath($target).TrimEnd('\')
if ($sourcePath -ne $targetPath) {
    Copy-Item -Path (Join-Path $source "*.exe") -Destination $target -Force
    Copy-Item -Path (Join-Path $source "install.ps1") -Destination $target -Force -ErrorAction SilentlyContinue
    Copy-Item -Path (Join-Path $source "uninstall.ps1") -Destination $target -Force -ErrorAction SilentlyContinue
}

$player = Join-Path $target "NextDLNAPlayer.exe"
$service = Join-Path $target "NextDLNAPlayerService.exe"
$tcpRule = "NextDLNAPlayer - DLNA HTTP/SOAP"
$udpRule = "NextDLNAPlayer - SSDP"
Remove-NetFirewallRule -DisplayName $tcpRule -ErrorAction SilentlyContinue
Remove-NetFirewallRule -DisplayName $udpRule -ErrorAction SilentlyContinue
Remove-NetFirewallRule -DisplayName "MyDLNAPlayer - DLNA HTTP/SOAP" -ErrorAction SilentlyContinue
Remove-NetFirewallRule -DisplayName "MyDLNAPlayer - SSDP" -ErrorAction SilentlyContinue
New-NetFirewallRule -DisplayName $tcpRule -Direction Inbound -Action Allow -Program $player -Protocol TCP -Profile Private | Out-Null
New-NetFirewallRule -DisplayName $udpRule -Direction Inbound -Action Allow -Program $player -Protocol UDP -LocalPort 1900 -Profile Private | Out-Null

& $service --install
if ($LASTEXITCODE -ne 0) { throw "服务安装失败，错误代码 $LASTEXITCODE" }

Write-Host "安装完成。服务已设为自动启动，并在活动用户会话中守护播放器和设置托盘。"
Write-Host "设置位置：$target"
