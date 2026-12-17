# unblock-files.ps1
#
# Remove the Mark of the Web (Zone.Identifier) from the shipped files.
#
# Why: files extracted from a downloaded zip inherit a "downloaded from the
# internet" mark, which makes Windows SmartScreen show "Windows protected your
# PC" when UssControlPanel.exe is started. Unblock-File removes that mark
# (identical to right-click -> Properties -> Unblock).
#
# NOTE: this only removes the download mark. SmartScreen may still warn for an
# unsigned exe with no reputation. If it does, click "More info" -> "Run anyway"
# and verify the SHA-256 listed in the release notes.
#
# Usage: right-click this file -> "Run with PowerShell", or in a terminal:
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\unblock-files.ps1

$ErrorActionPreference = 'Stop'

# Directory of this script = the extracted package root
$Root = $PSScriptRoot
$exts = @('*.exe', '*.ps1', '*.dll', '*.apk', '*.txt', '*.md')

$count = 0
foreach ($pat in $exts) {
    Get-ChildItem -Path $Root -Filter $pat -File -ErrorAction SilentlyContinue | ForEach-Object {
        try {
            Unblock-File -Path $_.FullName -ErrorAction Stop
            $count++
        } catch { }
    }
}

Write-Host ("Unblocked {0} file(s) in {1}" -f $count, $Root) -ForegroundColor Green
Write-Host "Now double-click UssControlPanel.exe. If SmartScreen still appears, click 'More info' -> 'Run anyway'." -ForegroundColor Cyan
