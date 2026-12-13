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
            var app = new App();
            var window = new MainWindow();
            app.Run(window);
            Core.Log.Info("控制面板退出");
        }
    }
}
