# USB Second Screen - 停止脚本
#
# 结束 PC 端进程并清理 adb reverse 隧道与平板 App。
# 再次使用请直接运行 start.ps1。

[CmdletBinding()]
param(
    [string]$AdbPath = '',
    [string]$Serial = ''
)

$ErrorActionPreference = 'Continue'

function Resolve-Adb {
    param([string]$Hint)
    if ($Hint -and (Test-Path $Hint)) { return $Hint }
    $cmd = Get-Command adb -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($c in @(
        "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe",
        "C:\Android\platform-tools\adb.exe",
        "D:\Android\platform-tools\adb.exe")) {
        if (Test-Path $c) { return $c }
    }
    return $null
}

# adb 调用带超时, 避免无响应时挂死
function Invoke-Adb {
    param([string]$AdbExe, [string[]]$AdbArgs, [int]$TimeoutSec = 10)
    $tmp = [System.IO.Path]::GetTempFileName()
    $tmpErr = "$tmp.err"
    try {
        $p = Start-Process -FilePath $AdbExe -ArgumentList $AdbArgs -PassThru `
            -NoNewWindow -RedirectStandardOutput $tmp -RedirectStandardError $tmpErr
        if (-not $p.WaitForExit($TimeoutSec * 1000)) {
            try { $p.Kill() } catch { }
            return $false
        }
        return ($p.ExitCode -eq 0)
    } catch {
        return $false
    } finally {
        Remove-Item $tmp, $tmpErr -Force -ErrorAction SilentlyContinue
    }
}

Write-Host "=== 停止 USB Second Screen ===" -ForegroundColor Cyan

$stopped = 0
Get-Process -Name 'uss_app' -ErrorAction SilentlyContinue | ForEach-Object {
    Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue
    Write-Host "  已结束 PC 端 (PID=$($_.Id))"
    $stopped++
}
if ($stopped -eq 0) {
    Write-Host "  PC 端未在运行"
}

$Adb = Resolve-Adb -Hint $AdbPath
if ($Adb) {
    $revArgs = if ($Serial) { @('-s', $Serial, 'reverse', '--remove-all') } else { @('reverse', '--remove-all') }
    $stopArgs = if ($Serial) { @('-s', $Serial, 'shell', 'am', 'force-stop', 'com.usbsecondscreen') } else { @('shell', 'am', 'force-stop', 'com.usbsecondscreen') }
    $null = Invoke-Adb -AdbExe $Adb -AdbArgs $revArgs -TimeoutSec 8
    $null = Invoke-Adb -AdbExe $Adb -AdbArgs $stopArgs -TimeoutSec 10
    Write-Host "  已清理 adb 隧道并停止平板 App"
} else {
    Write-Host "  未找到 adb, 跳过隧道清理" -ForegroundColor Yellow
}

Write-Host ""
Write-Host "已停止。" -ForegroundColor Green
