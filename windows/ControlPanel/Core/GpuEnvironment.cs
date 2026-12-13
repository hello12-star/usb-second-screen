/**
 * GPU 环境检测 (DESIGN-v0.4.md §3 需求 1 + 需求 3)
 *
 * 纯 EnumDisplayDevicesW 实现 (不引 System.Management/WMI):
 *   - 枚举活动适配器 (DeviceString: "Intel..." / "NVIDIA...")
 *   - 枚举每个活动显示输出归属的适配器 → 判定显示输出模式
 *
 * 需求 1 (双卡 + N 卡异常): 双卡机器 NVENC 探测失败时, 需要区分
 *   「无 N 卡」与「N 卡在但驱动异常/过旧」, 给操作级指引。
 *   EnumDisplayDevicesW 不报驱动版本; N 卡"在但不工作"时其输出往往
 *   仍枚举得到, 我们只报「检测到 NVIDIA 适配器但 NVENC 不可用」+
 *   指引 (更新驱动 / 切集显输出), 精确版本判定交给用户在设备管理器看。
 *
 * 需求 3 (显示输出模式检测): 「纯核显输出」= 所有活动显示输出都挂在
 *   Intel 适配器上 → 核显编码可用性高; 「混合输出」= N 卡驱动着至少
 *   一个输出 (典型双卡笔记本出厂默认, VDD 也常挂在 N 卡) → 核显编码
 *   会踩跨卡 MFX_ERR_INVALID_HANDLE。
 */

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace Uss.ControlPanel.Core
{
    public class GpuEnvironment
    {
        public List<string> AdapterNames = new List<string>();   // 活动适配器描述 (DeviceString)
        public bool HasNvidia;
        public bool HasIntel;
        // 活动显示输出归属: key = "\\.\DISPLAY1", value = 驱动它的适配器描述
        public Dictionary<string, string> OutputOwners = new Dictionary<string, string>();

        /// true = 所有活动显示输出都由 Intel 核显驱动 (无任何 N 卡输出)
        public bool PureIntelOutput
        {
            get
            {
                if (!HasIntel || OutputOwners.Count == 0) return false;
                foreach (var owner in OutputOwners.Values)
                    if (IsNvidiaName(owner)) return false;
                return true;
            }
        }

        /// true = 双卡机器 (同时检测到 NVIDIA 与 Intel 适配器)
        public bool DualGpu { get { return HasNvidia && HasIntel; } }

        /// true = 至少一个活动显示输出由 N 卡驱动 (混合输出模式)
        public bool NvidiaDrivesOutput
        {
            get
            {
                foreach (var owner in OutputOwners.Values)
                    if (IsNvidiaName(owner)) return true;
                return false;
            }
        }

        public static bool IsNvidiaName(string s)
        {
            return s != null && s.IndexOf("NVIDIA", StringComparison.OrdinalIgnoreCase) >= 0;
        }

        public static bool IsIntelName(string s)
        {
            return s != null && s.IndexOf("Intel", StringComparison.OrdinalIgnoreCase) >= 0
                && s.IndexOf("Display Audio", StringComparison.OrdinalIgnoreCase) < 0;
        }

        public string OutputModeText()
        {
            if (OutputOwners.Count == 0) return "未知 (无活动显示输出)";
            if (PureIntelOutput) return "纯核显输出";
            if (DualGpu) return NvidiaDrivesOutput ? "混合输出 (N 卡驱动显示输出)" : "混合输出";
            return HasNvidia ? "独显输出 (NVIDIA)" : "正常输出";
        }

        /// 枚举活动适配器与显示输出归属; 失败返回 null (调用方按未知处理)
        public static GpuEnvironment Detect()
        {
            try
            {
                var env = new GpuEnvironment();

                // 1. 活动适配器
                for (uint i = 0; ; i++)
                {
                    var dd = NewDev();
                    if (!EnumDisplayDevicesW(null, i, ref dd, 0)) break;
                    if ((dd.StateFlags & 1) == 0) continue;   // DISPLAY_DEVICE_ACTIVE
                    // DISPLAY_DEVICE_TYPE: 0 = 适配器; 适配器条目 DeviceString 即驱动名
                    env.AdapterNames.Add(dd.DeviceString);
                    if (IsNvidiaName(dd.DeviceString)) env.HasNvidia = true;
                    if (IsIntelName(dd.DeviceString)) env.HasIntel = true;
                }

                // 2. 每个活动显示输出归属的适配器:
                //    lpDevice 传 "\\.\DISPLAY1" 再枚举, 得到该输出的 Monitor 信息;
                //    这里反向用: 主枚举中活跃的 DISPLAYn, 其 DeviceString(适配器枚举
                //    中的同名项) 已在步骤 1 拿到。输出的归属按桌面输出枚举顺序对齐
                //    不可靠, 改用官方语义: EnumDisplayDevicesW(显示设备名, 0, ...)
                //    返回该显示设备对应的适配器信息 (DeviceString = 驱动适配器)。
                for (uint i = 0; ; i++)
                {
                    var dd = NewDev();
                    if (!EnumDisplayDevicesW(null, i, ref dd, 0)) break;
                    if ((dd.StateFlags & 1) == 0) continue;   // 只看活动输出
                    var mon = NewDev();
                    // lpDevice = "\\.\DISPLAYn": 首个子枚举项即归属适配器视图
                    if (EnumDisplayDevicesW(dd.DeviceName, 0, ref mon, 0))
                        env.OutputOwners[dd.DeviceName] = mon.DeviceString;
                    else
                        env.OutputOwners[dd.DeviceName] = dd.DeviceString;  // 适配器枚举项本身
                }
                return env;
            }
            catch
            {
                return null;   // 检测失败按未知处理, 不阻塞预检
            }
        }

        /// 需求 1: 双卡 + NVENC 不可用时的操作级指引 (无 N 卡时不适用)
        public string NvencFailureAdvice()
        {
            if (!DualGpu) return null;
            return "本机检测到双显卡 (NVIDIA + Intel), 但 NVENC 编码不可用。\n\n"
                 + "可能原因与处理 (按优先级):\n"
                 + "  1) NVIDIA 驱动缺失或过旧 — 请到 GeForce/官网更新到最新驱动后重试;\n"
                 + "  2) 若驱动已是最新仍失败, 可把显示输出切到「集显输出」模式\n"
                 + "     (厂商控制中心或 BIOS 里切换, 需重启), 切换后:\n"
                 + "     - 画面采集走 Intel 核显, 编码器选「核显 Intel」即可;\n"
                 + "     - NVENC 仍需 NVIDIA 驱动正常才可用。";
        }

        private static DISPLAY_DEVICEW NewDev()
        {
            var dd = new DISPLAY_DEVICEW();
            dd.cb = (ushort)Marshal.SizeOf(typeof(DISPLAY_DEVICEW));
            return dd;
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
    }
}
