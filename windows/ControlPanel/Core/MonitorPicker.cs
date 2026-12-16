/**
 * 显示器枚举与 VDD 分辨率切换 (复刻 tools/start.ps1 的 UssMon/UssMode 逻辑)
 *
 * 关键事实 (交接文档): 设备名随 VDD 重启会变 (\\.\DISPLAY15/16/...),
 * 任何地方都不要硬编码显示器名 —— 每次启动都重新枚举。
 * 主屏的桌面位置恒为 (0,0), 其余即副屏。
 */

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace Uss.ControlPanel.Core
{
    public class MonitorInfo
    {
        public string DeviceName;   // \\.\DISPLAY16
        public bool IsPrimary;      // 主屏 (桌面位置 (0,0))
        public int Left, Top, Right, Bottom;
        public int Width { get { return Right - Left; } }
        public int Height { get { return Bottom - Top; } }
        public string Mode;         // 当前分辨率@刷新率, EnumDisplaySettings 取得
    }

    public static class MonitorPicker
    {
        [StructLayout(LayoutKind.Sequential)]
        private struct RECT { public int Left, Top, Right, Bottom; }

        private delegate bool MonitorEnumProc(IntPtr hMon, IntPtr hdc, ref RECT rc, IntPtr data);

        [DllImport("user32.dll")]
        private static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr clip,
            MonitorEnumProc cb, IntPtr data);

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct DEVMODE
        {
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
            public ushort dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
            public uint dmFields;
            public int dmPositionX, dmPositionY;
            public uint dmDisplayOrientation, dmDisplayFixedOutput;
            public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
            public ushort dmLogPixels;
            public uint dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        }

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern bool EnumDisplaySettingsW(string dev, int mode, ref DEVMODE dm);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern int ChangeDisplaySettingsExW(string dev, ref DEVMODE dm,
            IntPtr hwnd, uint flags, IntPtr param);

        private const uint CDS_TYPE = 0x01;          // CDS_UPDATEREGISTRY
        private const uint DM_BITSPERPEL = 0x40000;  // start.ps1 SetSize 同款
        private const uint DM_PELSWIDTH = 0x80000;
        private const uint DM_PELSHEIGHT = 0x100000;

        public static List<MonitorInfo> Enumerate()
        {
            var list = new List<MonitorInfo>();
            var monitors = new List<RECT>();
            var monitorNames = new List<string>();
            EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero,
                (IntPtr h, IntPtr dc, ref RECT rc, IntPtr d) =>
                {
                    monitors.Add(rc);
                    monitorNames.Add(MonitorDeviceName(h));
                    return true;
                }, IntPtr.Zero);

            // 设备名按 GDI 设备名逐台匹配 (\\.\DISPLAY17)。
            // 不能按顺序对齐: EnumDisplayDevicesW 会列出不占桌面的"活动"适配器
            // (如报错的 GameViewer 虚拟显示器), 导致 DISPLAY17 的矩形被配上
            // DISPLAY18 之名 —— 随后 EnumDisplaySettingsW/"ChangeDisplaySettingsExW
            // 在错误的设备上枚举/切换, 子屏模式对不上即返回 -1。
            var devices = EnumDisplayDeviceNames();
            for (int i = 0; i < monitors.Count; i++)
            {
                var name = monitorNames[i];
                if (string.IsNullOrEmpty(name) || !devices.Contains(name))
                    name = (i < devices.Count && !monitorNames.Contains(devices[i]))
                        ? devices[i] : name;
                if (string.IsNullOrEmpty(name))
                    name = i < devices.Count ? devices[i] : ("#?" + i);
                var m = new MonitorInfo
                {
                    DeviceName = name,
                    Left = monitors[i].Left,
                    Top = monitors[i].Top,
                    Right = monitors[i].Right,
                    Bottom = monitors[i].Bottom,
                };
                m.IsPrimary = m.Left == 0 && m.Top == 0;
                m.Mode = CurrentMode(m.DeviceName);
                list.Add(m);
            }
            return list;
        }

        /// 取监视器句柄对应的 GDI 设备名 (\\.\DISPLAY17); 失败返回空串。
        private static string MonitorDeviceName(IntPtr hMonitor)
        {
            var mi = new MONITORINFOEX();
            mi.cbSize = Marshal.SizeOf(typeof(MONITORINFOEX));
            if (!GetMonitorInfoW(hMonitor, ref mi)) return "";
            return mi.szDevice;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct MONITORINFOEX
        {
            public int cbSize;
            public RECT rcMonitor;
            public RECT rcWork;
            public uint dwFlags;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string szDevice;
        }

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern bool GetMonitorInfoW(IntPtr hMonitor, ref MONITORINFOEX mi);

        private static List<string> EnumDisplayDeviceNames()
        {
            var names = new List<string>();
            for (uint i = 0; ; i++)
            {
                var dd = new DISPLAY_DEVICEW();
                dd.cb = (ushort)Marshal.SizeOf(typeof(DISPLAY_DEVICEW));
                if (!EnumDisplayDevicesW(null, i, ref dd, 0)) break;
                if ((dd.StateFlags & 1) != 0) // DISPLAY_DEVICE_ACTIVE
                    names.Add(dd.DeviceName);
            }
            return names;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct DISPLAY_DEVICEW
        {
            public int cb;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string DeviceName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceString;
            public uint StateFlags;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceID;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceKey;
        }

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern bool EnumDisplayDevicesW(string lpDevice, uint iNum,
            ref DISPLAY_DEVICEW dd, uint flags);

        public static string CurrentMode(string dev)
        {
            try
            {
                var dm = new DEVMODE();
                dm.dmSize = (ushort)Marshal.SizeOf(typeof(DEVMODE));
                if (!EnumDisplaySettingsW(dev, -1 /*ENUM_CURRENT_SETTINGS*/, ref dm))
                    return "unknown";
                return dm.dmPelsWidth + "x" + dm.dmPelsHeight + "@" + dm.dmDisplayFrequency;
            }
            catch { return "unknown"; }
        }

        /// 解析 "2800x2000@60" 中的刷新率; 失败返回 60
        public static int ParseRefreshHz(string mode)
        {
            if (string.IsNullOrEmpty(mode)) return 60;
            var idx = mode.IndexOf('@');
            int hz;
            if (idx >= 0 && int.TryParse(mode.Substring(idx + 1), out hz) && hz > 0)
                return hz;
            return 60;
        }

        /// 枚举显示器注册的所有分辨率 (去重, 不含刷新率; VDD 在驱动里注册 modes)
        public static List<string> EnumerateResolutions(string dev)
        {
            var set = new SortedSet<string>();
            for (int i = 0; ; i++)
            {
                var dm = new DEVMODE();
                dm.dmSize = (ushort)Marshal.SizeOf(typeof(DEVMODE));
                if (!EnumDisplaySettingsW(dev, i, ref dm)) break;
                if (dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480)
                    set.Add(dm.dmPelsWidth + "x" + dm.dmPelsHeight);
            }
            return new List<string>(set);
        }

        /// VDD 分辨率切换: 委托 PowerShell 子进程执行 (UssModeSet.ps1)。
        ///
        /// 【为什么绕道 PowerShell】真机排查 (2026-12-13, Win11 25H2 + VDD 26.12.3):
        /// 字段级 dump 证明 GUI 与探针传参逐字段一致, 但 ChangeDisplaySettingsExW
        /// 在 WPF GUI 进程内恒失败 (-1/183), 在 csc 编译的子 exe 内也失败
        /// (-1/2 或 5, 随系统状态波动), 而在 powershell.exe 宿主内 (Add-Type
        /// 同样的 P/Invoke) 恒成功 —— 与父进程/启动目录/DPI 均无关, 大样本
        /// (10 连发) 验证 10/10。原因在 VDD 驱动的按宿主进程门控, 机制未明;
        /// powershell.exe 是 Win10/11 自带宿主, 与 start.ps1 的成功经验一致。
        public static bool SetResolution(string dev, int width, int height, out string error)
        {
            error = null;
            var script = System.IO.Path.Combine(
                AppDomain.CurrentDomain.BaseDirectory, "UssModeSet.ps1");
            if (!System.IO.File.Exists(script))
            {
                error = "切换脚本缺失: " + script + " (重新解压完整发布包)";
                return false;
            }
            // 真机结论 (2026-12-13): VDD 26.12.3 + Win11 25H2 下, 普通权限进程
            // (GUI 本体 / GUI 子进程) 的模式切换被驱动拒绝 (ACCESS_DENIED,
            // win32=5/183); 提权后成功。因此子进程必须 Verb=runas (弹一次 UAC)。
            // 脚本为 ZERO-FILE-WRITE 版 (P/Invoke 库 base64 内嵌, 纯内存加载):
            // 提权子进程不继承 GUI 可写目录假设, 内嵌方案无任何文件依赖。
            var args = "-NoProfile -ExecutionPolicy Bypass -File \"" + script + "\""
                     + " -Device \"" + dev + "\" -Width " + width + " -Height " + height;
            try
            {
                var psi = new System.Diagnostics.ProcessStartInfo("powershell.exe", args)
                {
                    UseShellExecute = true,   // runas 要求
                    Verb = "runas",           // 提权 (系统弹一次 UAC 确认)
                    WindowStyle = System.Diagnostics.ProcessWindowStyle.Hidden,
                    CreateNoWindow = true
                };
                using (var p = System.Diagnostics.Process.Start(psi))
                {
                    p.WaitForExit(60000);  // 留出用户点 UAC 的时间
                    if (p.HasExited && p.ExitCode == 0) return true;
                    if (!p.HasExited)
                    {
                        error = "切换子进程超时 (60s): 请确认 UAC 弹窗是否未点确认, 或系统繁忙";
                    }
                    else if (p.ExitCode == 3)
                    {
                        error = "所选分辨率 " + width + "x" + height + " 在该虚拟屏未注册 (需先在 vdd_settings.xml 添加并重载驱动)";
                    }
                    else
                    {
                        error = "切换子进程退出码 " + p.ExitCode + " (可能取消了 UAC 确认, 或切换失败)";
                    }
                }
            }
            catch (System.ComponentModel.Win32Exception wex)
            {
                // 1223 = ERROR_CANCELLED: 用户在 UAC 弹窗点了"否"
                error = (wex.NativeErrorCode == 1223)
                    ? "已取消 (未授予管理员权限, 无法切换分辨率; 取消后可继续用当前分辨率投屏)"
                    : "切换进程启动失败: " + wex.Message;
            }
            catch (Exception ex)
            {
                error = "切换失败: " + ex.Message;
            }
            return false;
        }
    }
}
