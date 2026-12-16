# 创建桌面快捷方式
#
# 在桌面生成两个快捷方式:
#   - "USB Second Screen"  双击启动副屏 (优先指向图形控制面板 UssControlPanel.exe;
#                          找不到时退回到 start.ps1 命令行入口)
#   - "停止 USB 副屏"      双击停止 (stop.ps1)
#
# 只需运行一次, 之后从桌面双击即可。

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $PSScriptRoot
$Desktop = [Environment]::GetFolderPath('Desktop')

if (-not $Desktop -or -not (Test-Path $Desktop)) {
    Write-Host "[错误] 找不到桌面目录" -ForegroundColor Red
    exit 1
}

$shell = New-Object -ComObject WScript.Shell

function New-Shortcut {
    param(
        [string]$Name,
        [string]$TargetPath,
        [string]$Arguments,
        [string]$IconLocation,
        [string]$Description
    )
    $lnkPath = Join-Path $Desktop "$Name.lnk"
    $lnk = $shell.CreateShortcut($lnkPath)
    $lnk.TargetPath = $TargetPath
    if ($Arguments) { $lnk.Arguments = $Arguments }
    $lnk.WorkingDirectory = $Root
    $lnk.Description = $Description
    if ($IconLocation) { $lnk.IconLocation = $IconLocation }
    $lnk.Save()
    Write-Host "  已创建: $lnkPath" -ForegroundColor Green
}

Write-Host "=== 创建桌面快捷方式 ===" -ForegroundColor Cyan

# 主入口优先用图形控制面板 (GUI 会拉起 uss_app)
$gui = Join-Path $Root 'UssControlPanel.exe'
if (Test-Path $gui) {
    New-Shortcut -Name 'USB Second Screen' -TargetPath $gui `
        -Description 'USB Second Screen 控制面板'
} else {
    New-Shortcut -Name 'USB Second Screen' -TargetPath 'powershell.exe' `
        -Arguments "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $PSScriptRoot 'start.ps1')`"" `
        -IconLocation 'powershell.exe,0' -Description '启动 USB 副屏'
}

New-Shortcut -Name '停止 USB 副屏' -TargetPath 'powershell.exe' `
    -Arguments "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $PSScriptRoot 'stop.ps1')`"" `
    -IconLocation 'powershell.exe,0' -Description '停止 USB 副屏'

Write-Host ""
Write-Host "完成。之后可直接从桌面双击启动。" -ForegroundColor Green
