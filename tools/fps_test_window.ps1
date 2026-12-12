# Test window for measuring real frame rate on the virtual display.
# Default position assumes a 2560-wide main display (secondary starts at x=2560).
# Override for other layouts, e.g. current secondary (1707,0)-(3307,1143):
#   .\tools\fps_test_window.ps1 -Left 1800 -Top 50
#   .\tools\fps_test_window.ps1 -Left 1800 -Top 50 -Width 1000 -Height 600
param(
    [int]$Left = 2700,
    [int]$Top = 100,
    [int]$Width = 1200,
    [int]$Height = 800
)

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

$form = New-Object System.Windows.Forms.Form
$form.Text = 'USS FPS Test'
$form.StartPosition = 'Manual'
$form.Location = New-Object System.Drawing.Point($Left, $Top)
$form.Size = New-Object System.Drawing.Size($Width, $Height)
$form.TopMost = $true
$form.BackColor = [System.Drawing.Color]::Black
$form.FormBorderStyle = 'None'

$script:frame = 0
$script:rnd = New-Object System.Random
$script:sw = [System.Diagnostics.Stopwatch]::StartNew()
$script:lastReport = 0

# Font must be created with [Font]::new(): New-Object System.Drawing.Font('Consolas', 48, ...)
# returns null because PowerShell treats the parenthesised arguments as part of the type
# name, which makes DrawString throw ArgumentNullException and $font.Dispose() throw
# InvokeMethodOnNull on every frame.
try {
    $script:font = [System.Drawing.Font]::new('Consolas', 48, [System.Drawing.FontStyle]::Bold)
} catch {
    $script:font = [System.Drawing.Font]::new([System.Drawing.FontFamily]::GenericMonospace, 48, [System.Drawing.FontStyle]::Bold)
}

$form.Add_Paint({
    param($sender, $e)
    $g = $e.Graphics
    $script:frame++
    $elapsed = $script:sw.Elapsed.TotalSeconds
    $fps = if ($elapsed -gt 0) { $script:frame / $elapsed } else { 0 }

    # 整屏刷新为纯黑 (不刺眼; 黑色填充同样保证 DWM 重新合成)
    $g.Clear([System.Drawing.Color]::Black)

    # 画一个移动的方块 (柔和青色, 避免高亮闪烁)
    $x = [int](($elapsed * 300) % 1000)
    $softBrush = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 80, 160, 160))
    $g.FillRectangle($softBrush, $x, 300, 150, 150)
    $softBrush.Dispose()

    # Draw the fps text (font is created once outside the handler)
    $g.DrawString(("FRAME {0}`n{1:F1} paint/s" -f $script:frame, $fps), $script:font,
        [System.Drawing.Brushes]::Yellow, 50, 50)
})

$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 1
$timer.Add_Tick({
    $form.Invalidate()
})
$timer.Start()

[System.Windows.Forms.Application]::Run($form)
