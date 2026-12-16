# USB Second Screen 控制软件构建脚本 (v0.4 阶段二)
#
# 用本机 .NET Framework 4.8 自带的 csc.exe 直接编译 WPF 程序集引用。
# 为什么不用 MSBuild 工程: 本机无 VS 安装 (无 .NET 4.x Reference
# Assemblies 与 WPF targets), 只有运行时 GAC; csc 直引 GAC DLL 即可,
# 在任何 Win10/11 机器上零依赖可复现。
#
# 用法: powershell -ExecutionPolicy RemoteSigned -File build.ps1
# 注意: 本脚本注释全为 ASCII, 兼容 PowerShell 5.1 GBK 解析 (见项目交接文档 #5)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $PSScriptRoot   # windows/
$Repo = Split-Path -Parent $Root           # repo root
$OutDir = Join-Path $PSScriptRoot 'out'
$Csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'

if (-not (Test-Path $Csc)) {
    Write-Host "[ERROR] csc.exe not found: $Csc" -ForegroundColor Red
    exit 1
}
if (-not (Test-Path $Csc)) { throw "csc.exe missing" }

# GAC assembly paths (4.8 runtime ships these on Win10/11)
$gac = "$env:WINDIR\Microsoft.NET\assembly"
$refs = @(
    "$gac\GAC_64\PresentationCore\v4.0_4.0.0.0__31bf3856ad364e35\PresentationCore.dll",
    "$gac\GAC_MSIL\PresentationFramework\v4.0_4.0.0.0__31bf3856ad364e35\PresentationFramework.dll",
    "$gac\GAC_MSIL\WindowsBase\v4.0_4.0.0.0__31bf3856ad364e35\WindowsBase.dll",
    "$gac\GAC_MSIL\System.Xaml\v4.0_4.0.0.0__b77a5c561934e089\System.Xaml.dll"
)
foreach ($r in $refs) {
    if (-not (Test-Path $r)) {
        Write-Host "[ERROR] missing GAC assembly: $r" -ForegroundColor Red
        exit 1
    }
}

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }

# Collect all .cs under the project EXCEPT tools/ (standalone helper exes)
$sources = Get-ChildItem -Path $PSScriptRoot -Filter '*.cs' -Recurse |
    Where-Object { $_.DirectoryName -notmatch '\\tools($|\\)' } |
    ForEach-Object { $_.FullName }

Write-Host "=== Building UssControlPanel ==="
Write-Host "  sources: $($sources.Count) files"

$args = @(
    '-nologo', '-noconfig',
    '-target:winexe', '-platform:anycpu', '-optimize+', '-warn:4'
    '-out:' + (Join-Path $OutDir 'UssControlPanel.exe')
    '-win32icon:' # none for now; add later
) + ($refs | ForEach-Object { '-r:' + $_ }) + @('-r:System.dll', '-r:System.Core.dll', '-r:System.Xml.dll', '-r:System.Net.Http.dll') + $sources

# drop empty icon flag
$args = $args | Where-Object { $_ -ne '-win32icon:' }

& $Csc @args
if ($LASTEXITCODE -ne 0) {
    Write-Host "[ERROR] build failed (exit $LASTEXITCODE)" -ForegroundColor Red
    exit $LASTEXITCODE
}

# Build precompiled P/Invoke lib + copy PS helper (no runtime Add-Type)
$libSrc = Join-Path $PSScriptRoot 'tools\UssModeLib.cs'
$libOut = Join-Path $OutDir 'UssModeLib.dll'
& $Csc -nologo -optimize -t:library "-out:$libOut" "$libSrc"
if ($LASTEXITCODE -ne 0) { Write-Host "[ERROR] lib build failed" -ForegroundColor Red; exit $LASTEXITCODE }
$psSrc = Join-Path $OutDir 'UssModeSet.ps1'
if (Test-Path (Join-Path $PSScriptRoot 'UssModeSet.ps1')) {
    Copy-Item (Join-Path $PSScriptRoot 'UssModeSet.ps1') $psSrc -Force
    # Auto re-embed the freshly built UssModeLib.dll as base64 into the shipped
    # UssModeSet.ps1 (single source of truth = tools/UssModeLib.cs; previously
    # the base64 was hand-pasted and could drift from the source silently).
    # Only the output copy is rewritten; the repo source keeps its own blob.
    $b64 = [Convert]::ToBase64String([IO.File]::ReadAllBytes($libOut))
    $psText = [IO.File]::ReadAllText($psSrc)
    $re = [regex]'(?s)(\$LibB64\s*=\s*@")(.*?)("@)'
    $m = $re.Match($psText)
    if ($m.Success) {
        $b64 = $b64 -replace '(.{100})', "`$1`r`n"
        $psText = $psText.Replace($m.Value, $m.Groups[1].Value + "`r`n" + $b64 + "`r`n" + $m.Groups[3].Value)
        [IO.File]::WriteAllText($psSrc, $psText)
        Write-Host "  UssModeSet.ps1: embedded UssModeLib base64 ($($b64.Length) chars)"
    } else {
        Write-Host "[WARN] <LIBB64> block not found in UssModeSet.ps1; base64 not re-embedded" -ForegroundColor Yellow
    }
}
# strip MOTW on shipped binaries (Zone.Identifier blocks assembly load in restricted dirs)
Unblock-File $libOut -ErrorAction SilentlyContinue

Write-Host "=== OK: $($OutDir)\UssControlPanel.exe ===" -ForegroundColor Green
