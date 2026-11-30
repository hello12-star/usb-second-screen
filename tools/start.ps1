# USB Second Screen - 一键启动脚本
#
# 自动完成整个启动链条:
#   1. 检测虚拟显示器 (VDD) 是否存在且已启用
#   2. 校正虚拟屏分辨率
#   3. 清理残留进程与端口
#   4. 启动 PC 端 (自动建立 adb reverse 隧道并监听)
#   5. 拉起平板 App
#
# 用法:
#   .\tools\start.ps1                      # 默认参数
#   .\tools\start.ps1 -Bitrate 30m -Fps 60
#   .\tools\start.ps1 -NoCursor            # 不合成鼠标指针
#   .\tools\start.ps1 -MonitorName DISPLAY18
#   .\tools\start.ps1 -Width 2800 -Height 2000  # 指定虚拟屏分辨率
#   .\tools\start.ps1 -ApkPath .\app-debug.apk  # 未安装时自动安装 APK

[CmdletBinding()]
param(
    # 0 = 自动跟随虚拟屏当前刷新率 (推荐); 显式传值则强制使用该帧率
    [uint32]$Fps = 0,
    [string]$Bitrate = '40m',
    [switch]$NoCursor,
    [string]$MonitorName = '',
    [string]$AdbPath = '',
    [int]$Width = 0,
    [int]$Height = 0,
    [string]$ApkPath = '',
    [string]$Serial = ''
)

$ErrorActionPreference = 'Stop'

# 强制控制台输出编码为 UTF-8。
# 为什么必须: 从桌面快捷方式双击启动时, PowerShell 的默认代码页不是 UTF-8,
# 导致我们读取 uss_app.exe 的中文输出(显示器列表里的"是/否")时得到乱码,
# 判定逻辑失效 -> 误报"未找到虚拟显示器" (实测)。
try {
    [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
    $OutputEncoding = [System.Text.UTF8Encoding]::new($false)
    # 同时切换代码页, 保证子进程输出也按 UTF-8 解码
    & chcp.com 65001 > $null 2>&1
} catch { }

# ---------------------------------------------------------------- 路径解析
$Root = Split-Path -Parent $PSScriptRoot
$Exe = Join-Path $Root 'windows\build\bin\uss_app.exe'

if (-not (Test-Path $Exe)) {
    Write-Host "[错误] 找不到 PC 端程序: $Exe" -ForegroundColor Red
    Write-Host "       请先编译: cd windows; cmake --build build" -ForegroundColor Yellow
    exit 1
}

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

$Adb = Resolve-Adb -Hint $AdbPath
if (-not $Adb) {
    Write-Host "[错误] 找不到 adb.exe" -ForegroundColor Red
    Write-Host "       请安装 Android Platform Tools, 或用 -AdbPath 指定" -ForegroundColor Yellow
    exit 1
}

# adb 调用统一入口: 带超时, 避免 adb 无响应时脚本挂死。
# 返回 @{ Ok = 是否正常退出; Out = 标准输出 }
function Invoke-Adb {
    param(
        [string[]]$AdbArgs,
        [int]$TimeoutSec = 15
    )
    $tmp = [System.IO.Path]::GetTempFileName()
    $tmpErr = "$tmp.err"
    try {
        $p = Start-Process -FilePath $Adb -ArgumentList $AdbArgs -PassThru `
            -NoNewWindow -RedirectStandardOutput $tmp -RedirectStandardError $tmpErr
        $finished = $p.WaitForExit($TimeoutSec * 1000)
        if (-not $finished) {
            try { $p.Kill() } catch { }
            return @{ Ok = $false; Out = ''; Timeout = $true }
        }
        $out = ''
        if (Test-Path $tmp) { $out = [System.IO.File]::ReadAllText($tmp) }
        return @{ Ok = ($p.ExitCode -eq 0); Out = $out; Timeout = $false }
    } catch {
        return @{ Ok = $false; Out = ''; Timeout = $false }
    } finally {
        Remove-Item $tmp, $tmpErr -Force -ErrorAction SilentlyContinue
    }
}

# 设备级 adb 命令包装: 指定 -Serial 时自动注入 -s <Serial>
function Invoke-DeviceAdb {
    param(
        [string[]]$AdbArgs,
        [int]$TimeoutSec = 15
    )
    if ($Serial) {
        return Invoke-Adb -AdbArgs (@('-s', $Serial) + $AdbArgs) -TimeoutSec $TimeoutSec
    }
    return Invoke-Adb -AdbArgs $AdbArgs -TimeoutSec $TimeoutSec
}

Write-Host "=== USB Second Screen 启动中 ===" -ForegroundColor Cyan
Write-Host "  PC 端 : $Exe"
Write-Host "  adb   : $Adb"

# ---------------------------------------------------- 1. 检测虚拟显示器
Write-Host ""
Write-Host "[1/5] 检测虚拟显示器..."

# 用 Windows API 直接枚举显示器并取得桌面位置, 不解析程序输出的文本。
# 为什么: 从桌面快捷方式启动时 PowerShell 代码页可能不是 UTF-8,
# uss_app.exe 输出的中文(是/否)会变成乱码, 依赖中文匹配必然失败。
# 主屏的桌面位置恒为 (0,0), 其余即是副屏。
$enumCode = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class UssMon {
  [StructLayout(LayoutKind.Sequential)]
  public struct RECT { public int Left, Top, Right, Bottom; }
  public delegate bool MonitorEnumProc(IntPtr hMon, IntPtr hdc, ref RECT rc, IntPtr data);
  [DllImport("user32.dll")]
  public static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr clip, MonitorEnumProc cb, IntPtr data);
  public static List<int[]> GetRects() {
    var list = new List<int[]>();
    MonitorEnumProc proc = (IntPtr h, IntPtr dc, ref RECT rc, IntPtr d) => {
      list.Add(new int[] { rc.Left, rc.Top, rc.Right, rc.Bottom });
      return true;
    };
    EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, proc, IntPtr.Zero);
    return list;
  }
  // 返回所有非主屏的桌面矩形 (主屏 = Left==0 && Top==0)
  public static List<int[]> GetSecondaryRects() {
    var res = new List<int[]>();
    foreach (var r in GetRects()) {
      if (r[0] != 0 || r[1] != 0) res.Add(r);
    }
    return res;
  }
}
'@

$secondaryRects = @()
try {
    Add-Type -TypeDefinition $enumCode -Language CSharp -ErrorAction Stop
    $secondaryRects = [UssMon]::GetSecondaryRects()
} catch {
    Write-Host "      API 枚举失败: $($_.Exception.Message)" -ForegroundColor Yellow
}

# 同时保留文本解析作为兜底 (命令行环境下正常工作)
$monitorOutput = & $Exe --list-monitors 2>&1 | Out-String
$devPattern = [regex]::Escape('\\.\') + '(DISPLAY\d+)'
$foundDevices = @()
foreach ($ln in ($monitorOutput -split "`r?`n")) {
    $m = [regex]::Match($ln, $devPattern)
    if ($m.Success) { $foundDevices += ('\\.\' + $m.Groups[1].Value) }
}

$chosen = ''
if ($MonitorName) {
    $want = $MonitorName
    if ($want -notmatch '^\\\\') { $want = '\\.\' + $want }
    if ($monitorOutput -match [regex]::Escape($want)) {
        $chosen = $want
    } elseif ($foundDevices.Count -ge 2) {
        $chosen = $foundDevices[1]
    }
} elseif ($secondaryRects.Count -gt 0) {
    # API 确认存在副屏: 选第二台设备名 (第一台是主屏)
    Write-Host "      API 检测到 $($secondaryRects.Count) 块副屏"
    if ($foundDevices.Count -ge 2) {
        $chosen = $foundDevices[1]
    } elseif ($foundDevices.Count -eq 1) {
        $chosen = $foundDevices[0]
    }
    if ($chosen) {
        $r = $secondaryRects[0]
        Write-Host "      副屏桌面位置: ($($r[0]),$($r[1]))-($($r[2]),$($r[3]))"
    }
} elseif ($foundDevices.Count -ge 2) {
    # 兜底: 文本解析出多台设备
    $chosen = $foundDevices[1]
}

if (-not $chosen) {
    Write-Host "[错误] 未找到虚拟显示器 (副屏)" -ForegroundColor Red
    Write-Host ""
    Write-Host "  当前检测到的显示器:" -ForegroundColor Yellow
    $monitorOutput.Trim() -split "`r?`n" | ForEach-Object { Write-Host "    $_" }
    Write-Host ""
    Write-Host "  可能原因与解决办法:" -ForegroundColor Yellow
    Write-Host "    1) 虚拟显示器驱动被禁用 -> 打开设备管理器 > 显示适配器 >"
    Write-Host "       找到 Virtual Display Driver, 右键选择启用设备"
    Write-Host "    2) 驱动未安装 -> 请从官方仓库下载并安装 Virtual Display Driver (VDD):"
    Write-Host "       https://github.com/VirtualDrivers/Virtual-Display-Driver"
    Write-Host "    3) 电脑刚重启, 驱动还没加载 -> 等几秒后重试"
    Write-Host ""
    Write-Host "  也可用 -MonitorName 显式指定, 例如: -MonitorName DISPLAY18"
    exit 1
}
Write-Host "      虚拟屏: $chosen" -ForegroundColor Green

# ------------------------------------------------------ 2. 校正分辨率
Write-Host ""
if ($Width -gt 0 -and $Height -gt 0) {
    Write-Host "[2/5] 校正虚拟屏分辨率 (目标 ${Width}x${Height})..."
} else {
    Write-Host "[2/5] 检查虚拟屏分辨率..."
}

$modeCode = @'
using System;
using System.Runtime.InteropServices;
public class UssMode {
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
  public struct DEVMODE {
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst=32)] public string dmDeviceName;
    public ushort dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
    public uint dmFields;
    public int dmPositionX, dmPositionY;
    public uint dmDisplayOrientation, dmDisplayFixedOutput;
    public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst=32)] public string dmFormName;
    public ushort dmLogPixels;
    public uint dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
  }
  [DllImport("user32.dll", CharSet=CharSet.Unicode)]
  public static extern bool EnumDisplaySettingsW(string dev, int mode, ref DEVMODE dm);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)]
  public static extern int ChangeDisplaySettingsExW(string dev, ref DEVMODE dm, IntPtr hwnd, uint flags, IntPtr param);
  public static string Current(string dev) {
    var dm = new DEVMODE(); dm.dmSize = (ushort)Marshal.SizeOf(typeof(DEVMODE));
    if (!EnumDisplaySettingsW(dev, -1, ref dm)) return "unknown";
    return dm.dmPelsWidth + "x" + dm.dmPelsHeight + "@" + dm.dmDisplayFrequency;
  }
  public static int SetSize(string dev, int w, int h) {
    for (int i = 0; ; i++) {
      var dm = new DEVMODE(); dm.dmSize = (ushort)Marshal.SizeOf(typeof(DEVMODE));
      if (!EnumDisplaySettingsW(dev, i, ref dm)) break;
      if (dm.dmPelsWidth == w && dm.dmPelsHeight == h) {
        dm.dmFields |= 0x40000u | 0x80000u;
        return ChangeDisplaySettingsExW(dev, ref dm, IntPtr.Zero, 0x01, IntPtr.Zero);
      }
    }
    return -1;
  }
}
'@
try {
    Add-Type -TypeDefinition $modeCode -Language CSharp -ErrorAction Stop
    $before = [UssMode]::Current($chosen)
    Write-Host "      当前: $before"
    # 帧率默认跟随虚拟屏实际刷新率 (如 2800x2000@60 -> 60)。
    # 目标帧率高于屏刷新率没有意义, 还会让编码器按更高帧率分配码率。
    if ($Fps -eq 0) {
        $m = [regex]::Match($before, '@(\d+)')
        if ($m.Success) {
            $Fps = [uint32]$m.Groups[1].Value
            Write-Host "      帧率跟随虚拟屏: $Fps Hz (可用 -Fps 覆盖)" -ForegroundColor Green
        } else {
            $Fps = 60
            Write-Host "      无法解析刷新率, 帧率回退为 60 Hz" -ForegroundColor Yellow
        }
    }
    if ($Width -gt 0 -and $Height -gt 0) {
        if ($before -notmatch "^${Width}x${Height}") {
            $rc = [UssMode]::SetSize($chosen, $Width, $Height)
            if ($rc -eq 0) {
                Start-Sleep -Milliseconds 800
                Write-Host "      已切换为: $([UssMode]::Current($chosen))" -ForegroundColor Green
            } else {
                Write-Host "      切换失败 (rc=$rc), 将沿用当前分辨率" -ForegroundColor Yellow
            }
        } else {
            Write-Host "      分辨率已正确, 无需调整" -ForegroundColor Green
        }
    } else {
        Write-Host "      保持当前分辨率 (未指定 -Width/-Height)" -ForegroundColor Green
    }
} catch {
    Write-Host "      分辨率校正跳过: $($_.Exception.Message)" -ForegroundColor Yellow
}

# 兜底: 分辨率探测整体失败时 $Fps 仍为 0, 必须给出有效值 (uss_app 要求 1..480)
if ($Fps -eq 0) {
    $Fps = 60
    Write-Host "      帧率回退为 60 Hz" -ForegroundColor Yellow
}

# ------------------------------------------------- 3. 清理进程与端口
Write-Host ""
Write-Host "[3/5] 清理残留状态..."

Get-Process -Name 'uss_app' -ErrorAction SilentlyContinue | ForEach-Object {
    Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue
    Write-Host "      已结束残留 PC 端 (PID=$($_.Id))"
}

$busy = Get-NetTCPConnection -LocalPort 27183, 27184 -State Listen -ErrorAction SilentlyContinue
if ($busy) {
    Write-Host "      端口 27183/27184 仍被占用, 等待释放..."
    Start-Sleep -Seconds 3
}

# 重置 adb: 清掉残留 reverse, 避免半开连接导致连不上
$null = Invoke-Adb -AdbArgs @('kill-server') -TimeoutSec 15
Start-Sleep -Milliseconds 1200
$null = Invoke-Adb -AdbArgs @('start-server') -TimeoutSec 40
Start-Sleep -Seconds 2

# devices 查询: 部分环境下 adb 首次响应较慢, 最多重试 3 次
$dev = $null
for ($try = 1; $try -le 3; $try++) {
    $dev = Invoke-Adb -AdbArgs @('devices') -TimeoutSec 30
    if (-not $dev.Timeout -and $dev.Out -match 'device\s*$') { break }
    if ($try -lt 3) {
        Write-Host "      adb 未就绪, 第 $try 次重试..."
        $null = Invoke-Adb -AdbArgs @('start-server') -TimeoutSec 40
        Start-Sleep -Seconds 2
    }
}

if ($dev.Timeout) {
    Write-Host "      adb 无响应, 尝试自动清理并重启 adb daemon..." -ForegroundColor Yellow
    & taskkill /IM adb.exe /F > $null 2>&1
    $adbLog = Join-Path $env:TEMP 'adb.log'
    if (Test-Path $adbLog) { Remove-Item $adbLog -Force -ErrorAction SilentlyContinue }
    Start-Sleep -Milliseconds 800
    $null = Invoke-Adb -AdbArgs @('start-server') -TimeoutSec 40
    Start-Sleep -Seconds 2
    $dev = Invoke-Adb -AdbArgs @('devices') -TimeoutSec 30
}

if ($dev.Timeout) {
    Write-Host "[错误] adb 无响应 (自动重启后仍超时)" -ForegroundColor Red
    Write-Host "       请拔插 USB 线后重试; 若持续无响应, 手动执行:" -ForegroundColor Yellow
    Write-Host "       taskkill /IM adb.exe /F ; del `$env:TEMP\adb.log ; adb start-server"
    exit 1
}
if ($dev.Out -notmatch 'device\s*$') {
    Write-Host "[错误] 没有已授权的 Android 设备" -ForegroundColor Red
    Write-Host ""
    Write-Host "  adb devices 输出:" -ForegroundColor Yellow
    ($dev.Out.Trim() -split "`r?`n") | ForEach-Object { Write-Host "    $_" }
    Write-Host ""
    Write-Host "  请: 1) 用 USB 线连接平板"
    Write-Host "      2) 在平板上开启 USB 调试"
    Write-Host "      3) 若显示 unauthorized, 在平板上点允许"
    exit 1
}

$onlineSerials = @()
foreach ($ln in ($dev.Out -split "`r?`n")) {
    if ($ln -match '^\s*(\S+)\s+device\s*$') {
        $onlineSerials += $Matches[1]
    }
}
if ($Serial) {
    if ($onlineSerials -notcontains $Serial) {
        Write-Host "[错误] 找不到指定的设备序列号: $Serial" -ForegroundColor Red
        Write-Host "       当前在线设备: $($onlineSerials -join ', ')" -ForegroundColor Yellow
        exit 1
    }
    Write-Host "      已选定目标设备: $Serial" -ForegroundColor Green
} elseif ($onlineSerials.Count -gt 1) {
    $Serial = $onlineSerials[0]
    Write-Host "      检测到多台设备 ($($onlineSerials -join ', ')), 默认使用: $Serial (可用 -Serial 指定)" -ForegroundColor Yellow
}

$pkgCheck = Invoke-DeviceAdb -AdbArgs @('shell', 'pm', 'list', 'packages', 'com.usbsecondscreen') -TimeoutSec 15
if ($pkgCheck.Out -notmatch 'com\.usbsecondscreen') {
    if ($ApkPath -and (Test-Path $ApkPath)) {
        Write-Host "      平板未安装 App, 正在安装: $ApkPath" -ForegroundColor Yellow
        $inst = Invoke-DeviceAdb -AdbArgs @('install', '-r', $ApkPath) -TimeoutSec 60
        if (-not $inst.Ok) {
            Write-Host "[错误] APK 安装失败" -ForegroundColor Red
            exit 1
        }
        Write-Host "      APK 安装成功" -ForegroundColor Green
    } else {
        Write-Host "[错误] 平板未安装 USB Second Screen App (com.usbsecondscreen)" -ForegroundColor Red
        Write-Host "       请先安装 APK, 或传入 -ApkPath 参数自动安装:" -ForegroundColor Yellow
        Write-Host "       .\tools\start.ps1 -ApkPath android\app\build\outputs\apk\debug\app-debug.apk"
        exit 1
    }
}

$null = Invoke-DeviceAdb -AdbArgs @('shell', 'am', 'force-stop', 'com.usbsecondscreen') -TimeoutSec 15
$null = Invoke-DeviceAdb -AdbArgs @('reverse', '--remove-all') -TimeoutSec 10
Write-Host "      设备已连接, 状态已重置" -ForegroundColor Green

# ------------------------------------------------------- 4. 启动 PC 端
Write-Host ""
Write-Host "[4/5] 启动 PC 端..."

$argList = @('--monitor', $chosen, '--fps', $Fps, '--bitrate', $Bitrate)
if (-not $NoCursor) { $argList += '--cursor' }
if ($Serial) { $argList += @('--serial', $Serial) }

$logDir = Join-Path $Root 'dist'
if (-not (Test-Path $logDir)) { New-Item -ItemType Directory -Path $logDir | Out-Null }
$logFile = Join-Path $logDir 'uss_app.log'

$proc = Start-Process -FilePath $Exe -ArgumentList $argList `
    -RedirectStandardOutput $logFile -RedirectStandardError "$logFile.err" `
    -PassThru -WindowStyle Hidden

Write-Host "      PID=$($proc.Id)  参数: $($argList -join ' ')"
Write-Host "      日志: $logFile"

# 等待 PC 端建立 adb reverse 隧道
$tunnelReady = $false
for ($i = 0; $i -lt 20; $i++) {
    Start-Sleep -Milliseconds 700
    $rev = Invoke-DeviceAdb -AdbArgs @('reverse', '--list') -TimeoutSec 8
    if ($rev.Out -match '27183' -and $rev.Out -match '27184') {
        $tunnelReady = $true
        break
    }
    if (-not (Get-Process -Id $proc.Id -ErrorAction SilentlyContinue)) { break }
}
if ($tunnelReady) {
    Write-Host "      隧道已建立 (27183/27184)" -ForegroundColor Green
} else {
    Write-Host "      隧道未建立, 请查看日志" -ForegroundColor Yellow
}

# -------------------------------------------------------- 5. 拉起 App
Write-Host ""
Write-Host "[5/5] 启动平板 App..."

$null = Invoke-DeviceAdb -AdbArgs @('shell', 'am', 'start', '-n', 'com.usbsecondscreen/.MainActivity') -TimeoutSec 20

# 注意: PC 端的 stdout 被 Start-Process 重定向后文件是独占的, 脚本无法读取,
# 因此这里用"进程存活 + reverse 隧道仍在"判断启动是否成功, 不解析日志。
# 详细日志可在停止后查看 dist/uss_app.log。
$connected = $false
for ($i = 0; $i -lt 20; $i++) {
    Start-Sleep -Milliseconds 800
    if (-not (Get-Process -Id $proc.Id -ErrorAction SilentlyContinue)) { break }
    $rev = Invoke-DeviceAdb -AdbArgs @('reverse', '--list') -TimeoutSec 8
    if ($rev.Out -match '27183' -and $rev.Out -match '27184') {
        # 隧道在且进程存活: 再等一小段时间让握手完成
        if ($i -ge 8) { $connected = $true; break }
    }
}

Write-Host ""
if ($connected) {
    Write-Host "=== 启动成功 ===" -ForegroundColor Green
    Write-Host "  虚拟屏: $chosen"
    Write-Host "  参数  : fps=$Fps bitrate=$Bitrate cursor=$(if($NoCursor){'off'}else{'on'})"
    Write-Host ""
    Write-Host "  平板已开始显示副屏, 可直接使用。" -ForegroundColor Green
    Write-Host "  停止服务: .\tools\stop.ps1"
    Write-Host "  运行日志: $logFile (停止后可查看)"
} else {
    Write-Host "=== 启动未完成 ===" -ForegroundColor Red
    Write-Host ""
    if (-not (Get-Process -Id $proc.Id -ErrorAction SilentlyContinue)) {
        Write-Host "  PC 端进程已退出。停止后可查看日志: $logFile" -ForegroundColor Yellow
    } else {
        Write-Host "  PC 端在运行, 但未确认握手成功。" -ForegroundColor Yellow
    }
    Write-Host ""
    Write-Host "  常见原因:" -ForegroundColor Yellow
    Write-Host "    - 平板上 App 未启动或崩溃 -> 手动打开 USB 副屏 App"
    Write-Host "    - USB 调试断开 -> 重新插拔 USB 线"
    Write-Host "    - 虚拟屏被占用 -> 重启电脑后重试"
    Write-Host ""
    Write-Host "  排查: .\tools\stop.ps1 后直接运行 PC 端查看完整输出:" -ForegroundColor Yellow
    Write-Host "    $Exe --monitor $chosen --fps $Fps --bitrate $Bitrate"
}
