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

    # 画帧率数字
    $font = New-Object System.Drawing.Font('Consolas', 48, [System.Drawing.FontStyle]::Bold)
    $g.DrawString(("FRAME {0}`n{1:F1} paint/s" -f $script:frame, $fps), $font,
        [System.Drawing.Brushes]::Yellow, 50, 50)
    $font.Dispose()
})

$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 1
$timer.Add_Tick({
    $form.Invalidate()
})
$timer.Start()

[System.Windows.Forms.Application]::Run($form)
