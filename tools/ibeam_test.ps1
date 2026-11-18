Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

# 在虚拟屏上创建一个带文本框的窗口, 用于把鼠标变成 I-beam (文本输入光标)
# 虚拟屏 DISPLAY18: 逻辑原点 (1707,0), 逻辑尺寸 1707x960
$form = New-Object System.Windows.Forms.Form
$form.Text = 'IBeam Test'
$form.StartPosition = 'Manual'
$form.Location = New-Object System.Drawing.Point(1750, 150)
$form.Size = New-Object System.Drawing.Size(760, 620)
$form.BackColor = [System.Drawing.Color]::White

$tb = New-Object System.Windows.Forms.TextBox
$tb.Location = New-Object System.Drawing.Point(40, 40)
$tb.Size = New-Object System.Drawing.Size(660, 480)
$tb.Multiline = $true
$tb.Font = New-Object System.Drawing.Font('Consolas', 20)
$tb.Text = "把鼠标移到这里会变成 I-beam 文本光标`r`nMove mouse here to get I-beam cursor"
$form.Controls.Add($tb)

[System.Windows.Forms.Application]::Run($form)
