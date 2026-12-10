Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

# 在虚拟屏上创建一个持续高频重绘的窗口, 用于测试真实帧率上限
# 虚拟屏矩形: (2560,0)-(5120,1440)
$form = New-Object System.Windows.Forms.Form
$form.Text = 'USS FPS Test'
$form.StartPosition = 'Manual'
$form.Location = New-Object System.Drawing.Point(2700, 100)
$form.Size = New-Object System.Drawing.Size(1200, 800)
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

    # 每帧整屏刷新一次纯色, 保证 DWM 必须重新合成
    $c = [System.Drawing.Color]::FromArgb(
        $script:rnd.Next(0,256), $script:rnd.Next(0,256), $script:rnd.Next(0,256))
    $g.Clear($c)

    # 画一个移动的方块
    $x = [int](($elapsed * 300) % 1000)
    $g.FillRectangle([System.Drawing.Brushes]::White, $x, 300, 150, 150)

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
