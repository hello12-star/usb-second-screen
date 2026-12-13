/**
 * USB Second Screen 控制软件 - 入口 (v0.4 阶段二)
 *
 * 纯 C# 构建 WPF UI (不编译 XAML): 本机无 VS MSBuild / .NET 4.x
 * Reference Assemblies, 用运行时自带 csc.exe 直编 + GAC 引用。
 * XAML 若未来需要, 可经 XamlReader.Load 动态加载。
 */

using System;
using System.Runtime.InteropServices;
using System.Windows;

namespace Uss.ControlPanel
{
    public class App : Application
    {
        [DllImport("user32.dll")]
        private static extern bool SetProcessDpiAwarenessContext(IntPtr value);

        [STAThread]
        public static void Main(string[] args)
        {
            // --debug-exit: 写一条日志后退出 (诊断构建产物 / 日志路径用)
            if (args.Length > 0 && args[0] == "--debug-exit")
            {
                Core.Log.Info("debug-exit: APPDATA={0} log={1}",
                    Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
                    Core.Log.FilePath());
                return;
            }
            // DPI 感知: 保持 WPF 默认 (system-aware)。
            // 【真机结论】显式声明 PMv2 后 ChangeDisplaySettingsExW 对 VDD 恒
            // 失败 (-1/win32=183), DPI-unaware/system-aware 进程恒成功 ——
            // 所有失败样本均为 PMv2 进程, 所有成功样本均为非 PMv2, 逐项排除
            // 后唯一相关变量。分辨率切换期间 GUI 不做 DPI 相关坐标运算, 无需 PMv2。
            Core.Log.Info("控制面板启动");
            // 双实例保护: 第二个实例启动会在 Launcher.Start 独占打开 uss_app.log
            // 时报「日志文件打开失败」(真机复现), 且两个实例同时托管 uss_app 会
            // 互相 KillOrphanUssApp。现有实例时激活其窗口后退出 (单实例语义)。
            if (!AcquireSingleInstanceMutex())
            {
                Core.Log.Info("已有实例在运行, 激活现有窗口后退出");
                ActivateExistingWindow();
                return;
            }
            var app = new App();
            var window = new MainWindow();
            app.Run(window);
            Core.Log.Info("控制面板退出");
            ReleaseSingleInstanceMutex();
        }

        // ==================== 单实例保护 ====================

        private static System.Threading.Mutex _instanceMutex;

        private static bool AcquireSingleInstanceMutex()
        {
            bool createdNew;
            _instanceMutex = new System.Threading.Mutex(true,
                "Local\\UssControlPanel.SingleInstance", out createdNew);
            return createdNew;
        }

        private static void ReleaseSingleInstanceMutex()
        {
            if (_instanceMutex != null)
            {
                try { _instanceMutex.ReleaseMutex(); } catch { }
                try { _instanceMutex.Dispose(); } catch { }
            }
            _instanceMutex = null;
        }

        /// 找到已运行实例的主窗口并前置激活 (用户感知: 重复双击 = 带回已有窗口)
        private static void ActivateExistingWindow()
        {
            try
            {
                foreach (System.Diagnostics.Process p in
                         System.Diagnostics.Process.GetProcessesByName("UssControlPanel"))
                {
                    if (p.Id == System.Diagnostics.Process.GetCurrentProcess().Id) continue;
                    IntPtr h = p.MainWindowHandle;
                    if (h != IntPtr.Zero)
                    {
                        if (!IsWindowVisible(h)) ShowWindowAsync(h, 9 /*SW_RESTORE*/);
                        SetForegroundWindow(h);
                    }
                }
            }
            catch { /* 激活失败无碍, 第二实例仍退出 */ }
        }

        [DllImport("user32.dll")]
        private static extern bool SetForegroundWindow(IntPtr hWnd);

        [DllImport("user32.dll")]
        private static extern bool ShowWindowAsync(IntPtr hWnd, int nCmdShow);

        [DllImport("user32.dll")]
        private static extern bool IsWindowVisible(IntPtr hWnd);
    }
}
