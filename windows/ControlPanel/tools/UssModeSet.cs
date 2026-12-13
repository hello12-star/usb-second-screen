/**
 * UssModeSet - 独立分辨率切换工具 (GUI 经此进程切换 VDD 分辨率)
 *
 * 真机结论 (2026-12-13, Win11 25H2 + VDD 26.12.3): 同一份 P/Invoke 代码,
 * 本工具进程恒成功 (rc=0), WPF GUI 进程恒失败 (-1/win32=183) —— 与线程模型、
 * DPI 感知、cwd、调用参数均无关 (字段级 dump 逐项排除), 仅与进程本身相关。
 * 原因未查明 (VDD 驱动对特定进程状态的模式切换拒绝), 工程解法: 切换委托给
 * 独立小进程, 等价于 QRes/SetRes 这类工具的通用做法。
 *
 * 用法: UssModeSet.exe <\\.\DISPLAYxx> <width> <height>
 * 退出码: 0=成功, 3=模式未注册, 4=切换失败 (stderr 有 rc/win32)
 */
using System;
using System.Runtime.InteropServices;

class UssModeSet
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct DEVMODE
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
    static extern bool EnumDisplaySettingsW(string dev, int mode, ref DEVMODE dm);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern int ChangeDisplaySettingsExW(string dev, ref DEVMODE dm,
        IntPtr hwnd, uint flags, IntPtr param);

    static int Main(string[] args)
    {
        if (args.Length < 3)
        {
            Console.Error.WriteLine("usage: UssModeSet <device> <width> <height>");
            return 4;
        }
        // 关键: 本进程必须从中性目录启动 (GUI 调用时设 WorkingDirectory=%TEMP%)。
        // 真机 A/B 实验: 同一 exe 从 Temp 启动 rc=0, 从 ControlPanel/out 启动
        // rc=-1/win32=2 —— CDS_UPDATEREGISTRY 对 VDD 的配置文件访问受启动
        // 目录影响 (机制不明, 现象 100% 可复现)。
        var dev = args[0];
        int w = int.Parse(args[1]), h = int.Parse(args[2]);

        for (int i = 0; ; i++)
        {
            var dm = new DEVMODE();
            dm.dmSize = (ushort)Marshal.SizeOf(typeof(DEVMODE));
            if (!EnumDisplaySettingsW(dev, i, ref dm)) break;
            if (dm.dmPelsWidth == w && dm.dmPelsHeight == h)
            {
                dm.dmFields |= 0x40000u | 0x80000u | 0x100000u;  // BITSPERPEL|PELSWIDTH|PELSHEIGHT
                var rc = ChangeDisplaySettingsExW(dev, ref dm, IntPtr.Zero, 1, IntPtr.Zero);
                if (rc == 0)
                {
                    Console.WriteLine("OK");
                    return 0;
                }
                Console.Error.WriteLine("rc=" + rc + " win32=" + Marshal.GetLastWin32Error());
                return 4;
            }
        }
        Console.Error.WriteLine("mode " + w + "x" + h + " not registered on " + dev);
        return 3;
    }
}
