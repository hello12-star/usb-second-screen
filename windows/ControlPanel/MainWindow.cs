/**
 * 主窗口: 状态 + 参数 + 启动/停止 + 日志
 *
 * 布局 (纯代码构建, 无 XAML):
 *   [状态区: VDD / adb / 设备 / 编码器 预检结果]
 *   [参数区: 显示器 | 分辨率 | 编码器 | 帧率 | 码率 | 光标]
 *   [操作区: 启动投屏 | 停止 | 重新预检 | VDD 安装按钮]
 *   [日志区: 滚动文本]
 *
 * 状态机 (DESIGN §3): 检测 VDD ->(缺失引导安装)-> 检测 adb & 设备
 *   ->(未装 App 则自动装)-> 启动 uss_app -> 等隧道 -> 拉平板 App。
 */

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using Uss.ControlPanel.Core;

namespace Uss.ControlPanel
{
    public class MainWindow : Window
    {
        private readonly Settings _settings;
        private readonly Launcher _launcher = new Launcher();

        // ---- 状态区 ----
        private readonly TextBlock _statusVdd = new TextBlock();
        private readonly TextBlock _statusAdb = new TextBlock();
        private readonly TextBlock _statusEncoder = new TextBlock();

        // ---- 参数区 ----
        private readonly ComboBox _cboMonitor = new ComboBox();
        private readonly ComboBox _cboResolution = new ComboBox();
        private readonly ComboBox _cboEncoder = new ComboBox();
        private readonly ComboBox _cboBitrate = new ComboBox();

        // ---- 操作区 ----
        private readonly Button _btnStart = new Button { Content = "启动投屏", Height = 36, FontSize = 14 };
        private readonly Button _btnStop = new Button { Content = "停止", Height = 36, FontSize = 14, IsEnabled = false };
        private readonly Button _btnRecheck = new Button { Content = "重新检测", Height = 28 };

        // ---- 日志 ----
        private readonly TextBox _txtLog = new TextBox
        {
            IsReadOnly = true,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            FontFamily = new FontFamily("Consolas"),
            FontSize = 11
        };

        private List<MonitorInfo> _monitors;

        public MainWindow()
        {
            Title = "USB Second Screen 控制面板";
            Width = 640;
            Height = 720;
            MinWidth = 560;
            MinHeight = 600;
            WindowStartupLocation = WindowStartupLocation.CenterScreen;

            _settings = Settings.Load();
            Log.OnLine += line => Dispatcher.BeginInvoke(new Action(() =>
            {
                _txtLog.AppendText(line + Environment.NewLine);
                _txtLog.ScrollToEnd();
            }));

            BuildUi();
            LoadSettingsToUi();

            Loaded += (s, e) => RunPrecheckAsync();
            Closing += (s, e) =>
            {
                _launcher.Stop();
                _settings.Save();
            };

            _btnStart.Click += OnStartClick;
            _btnStop.Click += OnStopClick;
            _btnRecheck.Click += (s, e) => RunPrecheckAsync();
        }

        // ==================== UI 构建 ====================

        private void BuildUi()
        {
            var root = new Grid { Margin = new Thickness(12) };
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });  // 状态
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });  // 参数
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });  // 操作
            root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) }); // 日志

            // ---- 状态区 ----
            var statusGroup = MakeGroup("环境状态", MakeStatusGrid());
            Grid.SetRow(statusGroup, 0);
            root.Children.Add(statusGroup);

            // ---- 参数区 ----
            var paramGroup = MakeGroup("投屏参数", MakeParamGrid());
            Grid.SetRow(paramGroup, 1);
            root.Children.Add(paramGroup);

            // ---- 操作区 ----
            var opPanel = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 8) };
            _btnStart.MinWidth = 140;
            _btnStop.MinWidth = 90;
            opPanel.Children.Add(_btnStart);
            opPanel.Children.Add(MakeSpacer(8));
            opPanel.Children.Add(_btnStop);
            opPanel.Children.Add(MakeSpacer(16));
            opPanel.Children.Add(_btnRecheck);
            Grid.SetRow(opPanel, 2);
            root.Children.Add(opPanel);

            // ---- 日志区 ----
            var logGroup = MakeGroup("运行日志", _txtLog);
            Grid.SetRow(logGroup, 3);
            root.Children.Add(logGroup);

            Content = root;
        }

        private Grid MakeStatusGrid()
        {
            var g = new Grid();
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            AddStatusRow(g, 0, "虚拟显示器:", _statusVdd);
            AddStatusRow(g, 1, "平板 (adb):", _statusAdb);
            AddStatusRow(g, 2, "编码器:", _statusEncoder);
            return g;
        }

        private void AddStatusRow(Grid g, int row, string label, TextBlock value)
        {
            g.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            var l = new TextBlock { Text = label, Margin = new Thickness(0, 2, 8, 2), Foreground = Brushes.Gray };
            Grid.SetRow(l, row);
            Grid.SetColumn(l, 0);
            Grid.SetRow(value, row);
            Grid.SetColumn(value, 1);
            value.Margin = new Thickness(0, 2, 0, 2);
            g.Children.Add(l);
            g.Children.Add(value);
        }

        private Grid MakeParamGrid()
        {
            var g = new Grid();
            for (int i = 0; i < 4; i++)
                g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            // 两个视觉行: 每行放两组 [标签+下拉框] (StackPanel 纵向排), 四个
            // 参数在两条水平线上对齐。之前 row*2 落在不存在的行上导致布局塌陷
            // (下拉框互相遮挡、看似"无法点击")。
            g.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            g.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            AddCombo(g, 0, 0, "显示器", _cboMonitor);
            AddCombo(g, 1, 0, "分辨率", _cboResolution,
                "选「填充屏幕」= 把虚拟屏分辨率切到平板物理分辨率, 画面无黑边满屏显示;\n"
                + "选具体分辨率 = 按该分辨率设置虚拟屏 (letterbox 基准与画面比例随之变化)。");
            AddCombo(g, 2, 1, "编码器", _cboEncoder);
            AddCombo(g, 3, 1, "码率", _cboBitrate,
                "PC 端会自动逼近目标码率; 若受 USB 链路或平板解码能力限制, 当前生效值可能更低。\n"
                + "码率越高画面越清晰, 但延迟与发热略增。高分辨率屏幕建议 40m 起步。");

            _cboEncoder.Items.Add("自动 (推荐)");
            _cboEncoder.Items.Add("独显 NVIDIA (NVENC)");
            _cboEncoder.Items.Add("核显 Intel");
            _cboEncoder.SelectedIndex = 0;

            foreach (var b in new[] { "10m", "20m", "30m", "40m", "60m", "80m" })
                _cboBitrate.Items.Add(b);
            _cboBitrate.SelectedIndex = 3; // 40m

            // 显示器切换时刷新分辨率候选 (VDD 注册的 modes)
            _cboMonitor.SelectionChanged += (s, e) => RefreshResolutionOptions();
            return g;
        }

        private void AddCombo(Grid g, int col, int row, string label, ComboBox combo, string tooltip = null)
        {
            // 标签与下拉框纵向放在同一个单元格内: 同一行内的两组控件水平对齐。
            // tooltip 非空时渲染为标签旁的「?」小问号 (悬停/点击显示说明文字)。
            var stack = new StackPanel();
            var labelRow = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 0, 0, 2) };
            labelRow.Children.Add(new TextBlock { Text = label, Foreground = Brushes.Gray });
            if (!string.IsNullOrEmpty(tooltip))
            {
                var q = new TextBlock
                {
                    Text = " ?",
                    Foreground = Brushes.DodgerBlue,
                    FontWeight = FontWeights.Bold,
                    Cursor = System.Windows.Input.Cursors.Hand,
                    ToolTip = tooltip,
                    Margin = new Thickness(2, 0, 0, 0)
                };
                // 悬停 ToolTip 之外, 点击也弹出说明 (ToolTip 只响应悬停;
                // 点击时临时 Popup 更可靠, 这里复用 ToolTip 的强制打开)
                q.MouseLeftButtonUp += (s, e) =>
                {
                    var tt = q.ToolTip as ToolTip;
                    if (tt == null)
                    {
                        tt = new ToolTip { Content = tooltip, StaysOpen = true };
                        q.ToolTip = tt;
                    }
                    tt.PlacementTarget = q;
                    tt.Placement = System.Windows.Controls.Primitives.PlacementMode.Bottom;
                    tt.IsOpen = true;
                };
                q.MouseLeave += (s, e) =>
                {
                    var tt = q.ToolTip as ToolTip;
                    if (tt != null && tt.StaysOpen) tt.IsOpen = false;
                };
                labelRow.Children.Add(q);
            }
            stack.Children.Add(labelRow);
            combo.Height = 26;
            stack.Children.Add(combo);
            Grid.SetColumn(stack, col);
            Grid.SetRow(stack, row);
            g.Children.Add(stack);
        }

        private GroupBox MakeGroup(string header, UIElement content)
        {
            return new GroupBox { Header = header, Content = content, Margin = new Thickness(0, 0, 0, 4) };
        }

        private FrameworkElement MakeSpacer(double width)
        {
            return new Border { Width = width };
        }

        // ==================== 设置读写 ====================

        private void LoadSettingsToUi()
        {
            _cboEncoder.SelectedIndex = _settings.Encoder == "nvenc" ? 1
                : _settings.Encoder == "qsv" ? 2 : 0;
            var brIdx = _cboBitrate.Items.IndexOf(_settings.Bitrate);
            if (brIdx >= 0) _cboBitrate.SelectedIndex = brIdx;
        }

        private void SaveUiToSettings()
        {
            _settings.Encoder = _cboEncoder.SelectedIndex == 1 ? "nvenc"
                : _cboEncoder.SelectedIndex == 2 ? "qsv" : "auto";
            _settings.Bitrate = _cboBitrate.SelectedItem as string ?? "40m";
            // 记住当前选中的显示器 (存 DeviceName 部分, 形如 \\.\DISPLAY17)
            var mon = SelectedSecondary();
            if (mon != null) _settings.MonitorName = mon.DeviceName;
            _settings.Save();
        }

        // ==================== 预检 ====================

        private void SetStatus(TextBlock tb, string text, bool ok)
        {
            tb.Text = text;
            tb.Foreground = ok ? Brushes.Green
                : text.Contains("...") ? Brushes.DarkOrange : Brushes.Red;
        }

        private void RunPrecheckAsync()
        {
            Log.Info("环境检测开始");
            SetStatus(_statusVdd, "检测中...", false);
            SetStatus(_statusAdb, "检测中...", false);
            SetStatus(_statusEncoder, "检测中...", false);

            // 保留用户已选的分辨率/编码器/码率: 重新检测只刷新状态与列表,
            // 不重置选择 (否则选好分辨率点重新检测会被推回当前模式, 实测反馈)。
            var prevResolution = _cboResolution.SelectedItem as string;
            var prevEncoderIdx = _cboEncoder.SelectedIndex;
            var prevBitrateIdx = _cboBitrate.SelectedIndex;
            // 记住上次使用的显示器 (跨会话): 首次从 Settings.MonitorName 恢复,
            // 之后以当前下拉框选择为准。显示器名随驱动重载会变, 按名称匹配失败则回退第 0 项。
            var savedMonitor = _cboMonitor.SelectedItem as string ?? _settings.MonitorName;

            Task.Run(() =>
            {
                try
                {
                // 1. 显示器 / VDD (UI 只列副屏: 主屏不是投屏目标, 列出只会误导)
                List<MonitorInfo> monitors;
                var vddOk = VddManager.IsInstalled(out monitors);
                var secondary = monitors.Where(m => !m.IsPrimary).ToList();
                Dispatcher.BeginInvoke(new Action(() =>
                {
                    _monitors = monitors;
                    _cboMonitor.Items.Clear();
                    foreach (var m in secondary)
                        _cboMonitor.Items.Add(m.DeviceName + "  " + m.Mode);
                    // 恢复上次选中的显示器 (名称匹配; 设备名变了则回退第 0 项)
                    var monIdx = 0;
                    if (!string.IsNullOrEmpty(savedMonitor))
                    {
                        for (int i = 0; i < _cboMonitor.Items.Count; i++)
                        {
                            var item = _cboMonitor.Items[i] as string ?? "";
                            if (item.StartsWith(savedMonitor, StringComparison.Ordinal))
                            { monIdx = i; break; }
                        }
                    }
                    if (secondary.Count > 0) _cboMonitor.SelectedIndex = monIdx;
                    // 恢复用户选择 (刷新分辨率候选后, 保持 prevResolution;
                    // 该项已不存在 — 如 VDD 分辨率被外部改掉 — 则回退默认选中)
                    _cboEncoder.SelectedIndex = prevEncoderIdx >= 0 ? prevEncoderIdx : 0;
                    _cboBitrate.SelectedIndex = prevBitrateIdx >= 0 ? prevBitrateIdx : 3;
                    var resIdx = _cboResolution.Items.IndexOf(prevResolution);
                    _cboResolution.SelectedIndex = resIdx >= 0 ? resIdx : 0;

                    if (vddOk)
                    {
                        SetStatus(_statusVdd, "已安装 (" + secondary.Count + " 块副屏)", true);
                        Log.Info("副屏: {0}",
                            secondary.Count > 0
                                ? string.Join("; ", secondary.Select(m => m.DeviceName + " " + m.Mode))
                                : "无");
                    }
                    else
                    {
                        SetStatus(_statusVdd, "未检测到副屏 — 请按《安装与配置指南》安装虚拟显示器 (VDD); 若已装, 到设备管理器 → 显示适配器检查是否被禁用", false);
                        Log.Warn("未检测到副屏, 共 {0} 台显示器", monitors.Count);
                    }
                }));

                // 2. adb / 设备
                var adb = AdbBridge.Resolve(_settings.AdbPath);
                if (adb == null)
                {
                    Dispatcher.BeginInvoke(new Action(() =>
                        SetStatus(_statusAdb, "未找到 adb — 请按《安装与配置指南》下载 platform-tools 并放到本程序旁; 或重新解压完整发布包", false)));
                }
                else
                {
                    var serials = AdbBridge.OnlineSerials();
                    if (serials.Count == 0)
                    {
                        // 诊断: 记录 devices 原始输出, 区分「真无设备」与「adb 调用失败」
                        var raw = AdbBridge.Run(new[] { "devices" }, 30);
                        Log.Warn("adb devices 原始输出: ok={0} timeout={1} out=[{2}]",
                            raw.Ok, raw.Timeout, (raw.Output ?? "").Replace("\r", "").Replace("\n", "|"));
                    }
                    Dispatcher.BeginInvoke(new Action(() =>
                    {
                        if (serials.Count > 0)
                        {
                            SetStatus(_statusAdb, "已连接: " + string.Join(", ", serials), true);
                            Log.Info("adb 设备: {0}", string.Join(", ", serials));
                        }
                        else
                        {
                            SetStatus(_statusAdb, "无已授权设备 — 1) 用 USB 线连接平板(数据线) 2) 设置→开发者选项→打开 USB 调试 3) 平板弹窗勾选「始终允许」并点允许", false);
                            Log.Warn("无已授权 adb 设备");
                        }
                    }));
                }

                // 3. 编码器 (经 uss_app --probe-encoder, 带显示器做深探测)
                // 注意: _cboEncoder 是 UI 对象, 后台线程不能直接读 SelectedIndex
                // (InvalidOperationException); 先在 UI 线程取值再进后台探测。
                // 深探测按目标显示器真实初始化编码器: 跨卡 (双卡机器强制核显)
                // 只有真初始化才暴露 (MFX_ERR_INVALID_HANDLE)。
                var exePath = FindUssApp();
                var uiState = Dispatcher.Invoke(new Func<object[]>(() => new object[]
                {
                    _cboEncoder.SelectedIndex == 1 ? "nvenc"
                        : _cboEncoder.SelectedIndex == 2 ? "qsv" : "auto",
                    SelectedSecondary() != null ? SelectedSecondary().DeviceName : ""
                }));
                var choice = (string)uiState[0];
                var monitor = (string)uiState[1];
                var probe = EncoderProbe.Probe(exePath, choice, monitor);
                Dispatcher.BeginInvoke(new Action(() =>
                {
                    if (probe.Ok && probe.Backend != null)
                    {
                        SetStatus(_statusEncoder,
                            "可用: " + probe.Backend + (choice == "auto" ? " (自动)" : ""), true);
                        Log.Info("编码器预检: {0} 可用 (NVENC={1}, QSV={2}, monitor={3})",
                            probe.Backend, probe.NvencAvailable ? 1 : 0, probe.QsvAvailable ? 1 : 0,
                            string.IsNullOrEmpty(monitor) ? "(未选)" : monitor);
                    }
                    else
                    {
                        SetStatus(_statusEncoder, EncoderProbe.HumanText(probe).Split('\n')[0], false);
                        Log.Warn("编码器预检未通过: category={0} reason={1}",
                            probe.Category, probe.Reason);

                        // 编码器预检未通过: 统一弹一次操作级指引弹窗 (HumanText 已按
                        // category 给出不同建议), 避免用户只看到状态行第一行的裸报错。
                        // 双卡 + NVENC 类失败额外叠加 GPU 环境指引 (更新驱动 / 切集显输出)。
                        var detail = EncoderProbe.HumanText(probe);
                        var gpu = GpuEnvironment.Detect();
                        var extra = "";
                        if (gpu != null)
                        {
                            Log.Info("GPU 环境: {0}; 适配器: {1}",
                                gpu.OutputModeText(),
                                string.Join(" | ", gpu.AdapterNames));
                            var nvencRelated = probe.Category == "nvenc-unavailable"
                                || probe.Category == "auto-unavailable";
                            if (nvencRelated)
                            {
                                var advice = gpu.NvencFailureAdvice();
                                if (advice != null) extra = "\n\n" + advice;
                            }
                        }
                        Dispatcher.BeginInvoke(new Action(() =>
                            MessageBox.Show(this, detail + extra,
                                "编码器预检未通过", MessageBoxButton.OK,
                                MessageBoxImage.Warning)));
                    }
                }));
                }
                catch (Exception ex)
                {
                    Log.Error("环境检测异常: {0}", ex.ToString());
                    Dispatcher.BeginInvoke(new Action(() =>
                    {
                        var brief = ex.Message ?? "未知错误";
                        if (brief.Length > 60) brief = brief.Substring(0, 60) + "…";
                        SetStatus(_statusVdd, "检测异常: " + brief + " (可点「重新检测」)", false);
                        SetStatus(_statusAdb, "检测异常: " + brief + " (可点「重新检测」)", false);
                        SetStatus(_statusEncoder, "检测异常: " + brief + " (可点「重新检测」)", false);
                    }));
                }
            });
        }

        /// 「填充屏幕」特殊项 (分辨率下拉第一位): 切 VDD 分辨率到平板物理
        /// 分辨率, 画面无黑边。平板物理分辨率取握手值 (2800x2000), 未知时用
        /// 当前 VDD 模式兜底。与 --fill-mode 无关 (显示层比例由 CONFIG_VIDEO 下发)。
        private const string kFillScreenItem = "填充屏幕";

        private string _tabletResolution = "";   // 平板物理分辨率 "WxH" (握手上报, 预检暂取 VDD 当前值)

        /// 分辨率候选 = 「填充屏幕」+ 所选显示器注册的 modes; 选中当前实际模式。
        /// 注意: 下拉框只含副屏 (UI 过滤), 不能拿 SelectedIndex 直接索引 _monitors
        /// (全量列表) — 用 DeviceName 匹配。
        private MonitorInfo SelectedSecondary()
        {
            if (_monitors == null) return null;
            var idx = _cboMonitor.SelectedIndex;
            if (idx < 0) return null;
            var secondary = _monitors.Where(m => !m.IsPrimary).ToList();
            return (idx < secondary.Count) ? secondary[idx] : null;
        }

        private void RefreshResolutionOptions()
        {
            var mon = SelectedSecondary();
            if (mon == null) return;

            var current = mon.Mode; // "WxH@Hz"
            var atIdx = current.IndexOf('@');
            if (atIdx > 0) current = current.Substring(0, atIdx);

            _cboResolution.Items.Clear();
            _cboResolution.Items.Add(kFillScreenItem);
            foreach (var r in MonitorPicker.EnumerateResolutions(mon.DeviceName))
                _cboResolution.Items.Add(r);
            var curIdx = _cboResolution.Items.IndexOf(current);
            _cboResolution.SelectedIndex = curIdx >= 0 ? curIdx : 0;
        }

        /// 应用分辨率切换 (仅当选中的分辨率 != 当前模式)。
        /// selResolution 由 UI 线程先取好传入, 本方法在后台任务调用。
        /// 「填充屏幕」特殊项: 切到平板物理分辨率 (未握手上报时退化为当前模式)。
        private bool ApplyResolutionIfNeeded(string selResolution)
        {
            var mon = SelectedSecondary();
            if (mon == null) return true;
            var sel = selResolution;
            if (string.IsNullOrEmpty(sel)) return true;
            if (sel == kFillScreenItem)
            {
                if (!string.IsNullOrEmpty(_tabletResolution)) sel = _tabletResolution;
                else
                {
                    Log.Info("填充屏幕: 平板分辨率未知, 保持当前虚拟屏分辨率");
                    return true;
                }
            }

            var current = mon.Mode;
            var atIdx = current.IndexOf('@');
            if (atIdx > 0) current = current.Substring(0, atIdx);
            if (sel == current) return true;

            var wh = sel.Split('x');
            int w, h;
            if (wh.Length != 2 || !int.TryParse(wh[0], out w) || !int.TryParse(wh[1], out h))
            {
                Log.Warn("分辨率格式非法: {0}", sel);
                return true; // 不阻塞投屏
            }

            string err;
            Log.Info("切换虚拟屏分辨率: {0} -> {1}x{2}", current, w, h);
            if (!MonitorPicker.SetResolution(mon.DeviceName, w, h, out err))
            {
                Log.Error("分辨率切换失败: {0}", err);
                var retry = Dispatcher.Invoke(new Func<bool>(() =>
                {
                    var r = MessageBox.Show(this,
                        "分辨率切换失败: " + err + "\n\n是否继续用当前分辨率启动投屏?",
                        "分辨率切换失败", MessageBoxButton.YesNo, MessageBoxImage.Warning);
                    if (r != MessageBoxResult.Yes) Log.Info("用户取消: 不继续启动投屏");
                    return r == MessageBoxResult.Yes;
                }));
                if (retry) Log.Info("用户选择: 以当前分辨率继续投屏");
                return retry;
            }

            // 切换后等待系统稳定并刷新监视器信息。
            // ChangeDisplaySettingsExW 同步且快; Sleep(800) 等 VDD 重新枚举。
            // 本方法在 OnStartClick 的后台任务中调用 (见下), 不冻结 UI。
            System.Threading.Thread.Sleep(800);
            List<MonitorInfo> monitors;
            VddManager.IsInstalled(out monitors);
            _monitors = monitors;
            Log.Info("分辨率已切换为 {0}x{1}", w, h);
            return true;
        }

        private string FindUssApp()
        {
            // 控制软件与 uss_app.exe 同目录分发 (DESIGN §3)。
            // 候选 2/3 是开发机仓库布局的相对路径 (out/ 相对 windows/ 的位置),
            // 不含绝对路径; 发布包场景候选 1 命中。USS_DEV_USSAPP 可显式覆盖。
            var exeDir = AppDomain.CurrentDomain.BaseDirectory;
            var candidates = new[]
            {
                Path.Combine(exeDir, "uss_app.exe"),                          // 发布包
                Path.Combine(exeDir, "..\\build\\bin\\uss_app.exe"),          // 仓库布局 A
                Path.Combine(exeDir, "..\\..\\build\\bin\\uss_app.exe"),      // 仓库布局 B (out/ 内)
                Environment.GetEnvironmentVariable("USS_DEV_USSAPP") ?? ""    // 显式覆盖
            };
            foreach (var c in candidates)
                if (!string.IsNullOrEmpty(c) && System.IO.File.Exists(c))
                    return System.IO.Path.GetFullPath(c);
            return candidates[0]; // 不存在也返回, Probe 会给出明确错误
        }

        /// 读取 uss_app 日志尾部, 提取最近若干行 ERROR/WARN 等关键行 (最多 6 行),
        /// 用于进程秒退弹窗直接展示原因, 避免「详见日志」让用户不知所措。
        /// 读不到时返回空串 (调用方按无附加信息处理)。
        private static string ReadLogErrorTail(string logPath)
        {
            try
            {
                if (string.IsNullOrEmpty(logPath) || !File.Exists(logPath)) return "";
                // 日志可能被 uss_app 写入 (但此时已退出), 用共享读打开
                string all;
                using (var fs = new FileStream(logPath, FileMode.Open, FileAccess.Read,
                    FileShare.ReadWrite))
                using (var sr = new StreamReader(fs, Encoding.UTF8))
                {
                    all = sr.ReadToEnd();
                }
                var lines = all.Split('\n');
                var picked = new List<string>();
                for (int i = lines.Length - 1; i >= 0 && picked.Count < 6; i--)
                {
                    var t = lines[i].Trim();
                    if (t.Length == 0) continue;
                    if (t.IndexOf("ERROR", StringComparison.OrdinalIgnoreCase) >= 0
                        || t.IndexOf("WARN", StringComparison.OrdinalIgnoreCase) >= 0
                        || t.IndexOf("fatal", StringComparison.OrdinalIgnoreCase) >= 0
                        || t.IndexOf("失败", StringComparison.OrdinalIgnoreCase) >= 0)
                        picked.Add(t);
                }
                picked.Reverse();
                return string.Join(Environment.NewLine, picked);
            }
            catch { return ""; }
        }

        // ==================== 启动/停止 ====================

        private void OnStartClick(object sender, RoutedEventArgs e)
        {
            SaveUiToSettings();

            if (_monitors == null || !_monitors.Any(m => !m.IsPrimary))
            {
                MessageBox.Show(this, "未检测到虚拟显示器 (副屏)。\n\n"
                    + "若尚未安装, 请按《安装与配置指南》安装虚拟显示器 (VDD);\n"
                    + "若已安装, 在设备管理器中检查显示适配器是否被禁用。",
                    "无法启动", MessageBoxButton.OK, MessageBoxImage.Warning);
                return;
            }

            // UI 线程先取齐全部 UI 状态 (后台线程禁止读控件)。
            // 下拉框只含副屏, 用 SelectedSecondary() 按内容取, 勿用裸索引
            var selMon = SelectedSecondary();
            var monitor = selMon != null ? selMon.DeviceName : "";
            var encoder = _cboEncoder.SelectedIndex == 1 ? "nvenc"
                : _cboEncoder.SelectedIndex == 2 ? "qsv" : "auto";
            var bitrate = _cboBitrate.SelectedItem as string ?? "40m";
            var selResolution = _cboResolution.SelectedItem as string;

            _btnStart.IsEnabled = false;
            _btnStart.Content = "正在启动…";
            _btnStop.IsEnabled = false;
            Log.Info("启动投屏: {0} bitrate={1} encoder={2}", monitor, bitrate, encoder);

            // adb 检查 / 分辨率切换等阻塞操作全部放后台 (审查确认的 UI 冻结问题);
            // 全路径必须恢复按钮, 否则异常会吞掉恢复代码导致按钮永久禁用
            Task.Run(() =>
            {
                Exception taskError = null;
                try
                {
                    var serials = AdbBridge.OnlineSerials();
                    if (serials.Count == 0)
                    {
                        Log.Warn("无已授权 adb 设备, 启动中止");
                        Dispatcher.BeginInvoke(new Action(() =>
                        {
                            MessageBox.Show(this, "没有已授权的平板设备。\n\n"
                                + "请: 1) 用 USB 线连接平板  2) 平板开启 USB 调试  3) 弹窗点允许",
                                "无法启动", MessageBoxButton.OK, MessageBoxImage.Warning);
                            _btnStart.IsEnabled = true;
                            _btnStart.Content = "启动投屏";
                        }));
                        return;
                    }
                    var serial = serials[0];

                    // 先停旧投屏实例再切分辨率: VDD 被 uss_app 采集占用时
                    // ChangeDisplaySettingsExW 会 DISP_CHANGE_FAILED (-1)。
                    // Launcher.Start 内部也会 Stop, 但那发生在切换之后 (顺序bug)。
                    _launcher.Stop();

                    // 分辨率切换 (选了非当前模式才触发); 失败可继续或取消。
                    // MessageBox 不能在后台线程弹: 用 Invoke 同步问询。
                    var proceed = Dispatcher.Invoke(new Func<bool>(() =>
                        ApplyResolutionIfNeeded(selResolution)));
                    if (!proceed) return; // 用户取消: 按钮由 finally 路径恢复

                    // 帧率跟随虚拟屏刷新率 (start.ps1 同款逻辑; 分辨率切换后需重查)
                    List<MonitorInfo> monitorsNow;
                    VddManager.IsInstalled(out monitorsNow);
                    var mon = monitorsNow.Find(m => m.DeviceName == monitor)
                              ?? monitorsNow.Find(m => !m.IsPrimary)
                              ?? monitorsNow.FirstOrDefault();
                    var fps = mon != null ? MonitorPicker.ParseRefreshHz(mon.Mode) : 60;
                    Log.Info("目标分辨率模式: {0}, 帧率 {1} fps",
                        mon != null ? mon.Mode : "未知", fps);

                    var exePath = FindUssApp();
                    string err;
                    if (!_launcher.Start(exePath, monitor, fps, bitrate, encoder,
                                         selResolution == kFillScreenItem,
                                         serial, out err))
                    {
                        Log.Error("启动失败: {0}", err);
                        Dispatcher.BeginInvoke(new Action(() =>
                        {
                            MessageBox.Show(this, "PC 端启动失败:\n" + err, "错误",
                                MessageBoxButton.OK, MessageBoxImage.Error);
                        }));
                        return;
                    }
                    Log.Info("PC 端已启动, 等待隧道...");

                    // 等 PC 端建立 adb reverse 隧道, 然后拉平板 App (start.ps1 顺序)
                    var ok = _launcher.WaitForTunnel(serial, 20);
                    if (ok)
                    {
                        Log.Info("隧道已建立, 启动平板 App...");
                        AdbBridge.StartApp(serial);
                        Log.Info("平板 App 已拉起");
                        // 拉起后二次确认 uss_app 存活 (审查确认): uss_app 首帧初始化
                        // 失败会秒退, 此处不发现则 GUI 显示假成功、停止按钮恒禁用。
                        Thread.Sleep(1500);
                        if (!_launcher.IsRunning)
                        {
                            Log.Error("uss_app 在平板 App 拉起后退出 (exit={0}), 请查看日志",
                                _launcher.ExitCode);
                            var tail = ReadLogErrorTail(_launcher.LogPath);
                            Dispatcher.BeginInvoke(new Action(() =>
                                MessageBox.Show(this,
                                    "PC 端进程已退出 (退出码 " + _launcher.ExitCode + ")。\n"
                                    + "常见原因: 编码器初始化失败 / 虚拟显示器被占用。\n"
                                    + (string.IsNullOrEmpty(tail) ? "" : "\n日志错误片段:\n" + tail + "\n")
                                    + "完整日志: " + (_launcher.LogPath ?? "(未知)"),
                                    "启动未完成", MessageBoxButton.OK, MessageBoxImage.Warning)));
                        }
                    }
                    else
                    {
                        // 隧道超时 (审查确认): 半启动状态必须可停止、可复盘。
                        // 平板 App 未拉起 (与旧版一致); GUI 不主动杀 uss_app —
                        // 用户可点「停止」清理, 进程存活时停止按钮保持可用。
                        Log.Warn("隧道 20s 未就绪 (进程存活={0}), 请查看日志或点停止重试",
                            _launcher.IsRunning);
                        Dispatcher.BeginInvoke(new Action(() =>
                            MessageBox.Show(this,
                                "隧道建立超时, 投屏未开始。\n\n"
                                + (_launcher.IsRunning
                                    ? "PC 端仍在运行, 可点「停止」清理后重试。"
                                    : "PC 端进程已退出, 请查看运行日志排查原因。")
                                + "\n\n排查步骤:\n"
                                + "1) 在命令行执行 adb reverse --list, 确认含 tcp:27183 与 tcp:27184;\n"
                                + "2) 确认平板未开启省电杀后台;\n"
                                + "3) 确认 USB 线支持数据传输。",
                                "启动未完成", MessageBoxButton.OK, MessageBoxImage.Warning)));
                    }
                }
                catch (Exception ex)
                {
                    taskError = ex;
                    Log.Error("启动链异常: {0}", ex.ToString());
                }
                Dispatcher.BeginInvoke(new Action(() =>
                {
                    _btnStart.IsEnabled = true;
                    _btnStart.Content = "启动投屏";
                    _btnStop.IsEnabled = _launcher.IsRunning;
                    if (taskError != null)
                    {
                        MessageBox.Show(this, "启动过程出错:\n" + taskError.Message,
                            "错误", MessageBoxButton.OK, MessageBoxImage.Warning);
                    }
                }));
            });
        }

        private void OnStopClick(object sender, RoutedEventArgs e)
        {
            _btnStop.IsEnabled = false;
            _btnStart.IsEnabled = false;
            Task.Run(() =>
            {
                try
                {
                    var serials = AdbBridge.OnlineSerials(10);
                    if (serials.Count > 0) AdbBridge.StopApp(serials[0]);
                }
                catch { }
                _launcher.Stop();
                Log.Info("投屏已停止");
                Dispatcher.BeginInvoke(new Action(() =>
                {
                    _btnStart.IsEnabled = true;
                    _btnStart.Content = "启动投屏";
                    _btnStop.IsEnabled = false;
                }));
            });
        }
    }
}
