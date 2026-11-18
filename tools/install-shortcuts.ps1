# 创建桌面快捷方式
#
# 在桌面生成两个快捷方式:
#   - "USB Second Screen"  双击启动副屏
#   - "停止 USB 副屏"      双击停止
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
        [string]$ScriptPath,
        [string]$Description
    )
    $lnkPath = Join-Path $Desktop "$Name.lnk"
    $lnk = $shell.CreateShortcut($lnkPath)
    # 用 powershell.exe 执行脚本, 并保持窗口 (启动过程能看到进度)
    $lnk.TargetPath = 'powershell.exe'
    $lnk.Arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$ScriptPath`""
    $lnk.WorkingDirectory = $Root
    $lnk.Description = $Description
    $lnk.IconLocation = 'powershell.exe,0'
    $lnk.Save()
    Write-Host "  已创建: $lnkPath" -ForegroundColor Green
}

Write-Host "=== 创建桌面快捷方式 ===" -ForegroundColor Cyan
New-Shortcut -Name 'USB Second Screen' `
    -ScriptPath (Join-Path $PSScriptRoot 'start.ps1') `
    -Description '启动 USB 副屏'

New-Shortcut -Name '停止 USB 副屏' `
    -ScriptPath (Join-Path $PSScriptRoot 'stop.ps1') `
    -Description '停止 USB 副屏'

Write-Host ""
Write-Host "完成。之后可直接从桌面双击启动。" -ForegroundColor Green
