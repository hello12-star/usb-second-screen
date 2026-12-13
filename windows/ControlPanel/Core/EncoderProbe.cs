/**
 * 编码器场景预检 (DESIGN-v0.4.md §3 末尾需求)
 *
 * 通过 uss_app.exe 的 --probe-encoder 子命令 (需在 PC 端新增) 探测:
 *   - 输出结构化文本: BACKEND=<auto|nvenc|qsv> / AVAILABLE=<0|1> / REASON=<...>
 *   - 三类失败区分: 无 Intel 核显 / VPL 不可用 / 跨卡 (采集设备与后端不同适配器)
 *
 * GUI 在启动前调用, 失败原因显示在界面而非启动后日志。
 * uss_app.exe 不存在时返回 "未找到 PC 端程序" 类错误。
 */

using System;
using System.Diagnostics;
using System.IO;
using System.Text;

namespace Uss.ControlPanel.Core
{
    public class EncoderProbeResult
    {
        public bool Ok;                 // exe 可运行且探测完成
        public string Backend;          // 实际可用后端 (auto 模式下为选中的)
        public bool NvencAvailable;
        public bool QsvAvailable;
        public string Reason;           // 失败原因 (人读)
        public string Category;         // ok | cross-gpu | no-intel-gpu | vpl-unavailable | nvenc-unavailable | auto-unavailable | monitor-not-found | device-failed | exe-missing
        public string Selected;         // 深探测成功时: 实际选中的后端名
    }

    public static class EncoderProbe
    {
        /// 探测编码器可用性。
        /// exePath: uss_app.exe 路径; encoderChoice: auto|nvenc|qsv
        /// monitor: 目标显示器名 (非空时做深探测: 真实初始化编码器,
        ///          可精确探出跨卡 MFX_ERR_INVALID_HANDLE 等真初始化才暴露的问题)
        public static EncoderProbeResult Probe(string exePath, string encoderChoice, string monitor)
        {
            var result = new EncoderProbeResult();
            if (!File.Exists(exePath))
            {
                result.Category = "exe-missing";
                result.Reason = "未找到 PC 端程序: " + exePath;
                return result;
            }

            try
            {
                var probeArgs = "--probe-encoder --encoder " + encoderChoice;
                if (!string.IsNullOrEmpty(monitor))
                    probeArgs += " --monitor \"" + monitor + "\"";
                var psi = new ProcessStartInfo(exePath, probeArgs)
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                    CreateNoWindow = true,
                    StandardOutputEncoding = Encoding.UTF8
                };
                using (var p = Process.Start(psi))
                {
                    var outText = p.StandardOutput.ReadToEnd();
                    p.WaitForExit(15000);
                    result.Ok = (p.ExitCode == 0);
                    foreach (var line in (outText ?? "").Split('\n'))
                    {
                        var t = line.Trim();
                        if (t.StartsWith("BACKEND=")) result.Backend = t.Substring(8);
                        else if (t.StartsWith("NVENC=")) result.NvencAvailable = t.Substring(6) == "1";
                        else if (t.StartsWith("QSV=")) result.QsvAvailable = t.Substring(4) == "1";
                        else if (t.StartsWith("REASON=")) result.Reason = t.Substring(7);
                        else if (t.StartsWith("CATEGORY=")) result.Category = t.Substring(9);
                        else if (t.StartsWith("SELECTED=")) result.Selected = t.Substring(9);
                    }
                    return result;
                }
            }
            catch (Exception ex)
            {
                result.Ok = false;
                result.Reason = "探测进程启动失败: " + ex.Message;
                return result;
            }
        }

        /// 把探测结果转成用户可读的多行文案 (按 DESIGN §3 三类区分)
        public static string HumanText(EncoderProbeResult r)
        {
            if (r.Category == "exe-missing")
                return "未找到 PC 端主程序 (uss_app.exe)。\n请确认控制软件与 uss_app.exe 在同一目录, 或重新解压完整发布包。";
            if (r.Ok && !string.IsNullOrEmpty(r.Selected))
                return (r.Selected == "QSV" ? "编码器: Intel 核显 (oneVPL)\n状态: 可用"
                                            : "编码器: NVIDIA NVENC (独显)\n状态: 可用");
            if (r.Ok && r.Backend == "QSV")
                return "编码器: Intel 核显\n状态: 可用";
            if (r.Ok && r.Backend == "NVENC")
                return "编码器: NVIDIA NVENC (独显)\n状态: 可用";
            if (r.Category == "monitor-not-found")
                return "预检失败: 未找到所选显示器 (" + NullSafe(r.Reason) + ")。\n显示器名随虚拟屏驱动重载会变化, 请点「重新检测」。";
            if (r.Category == "device-failed")
                return "预检失败: 无法在所选显示器上创建图形设备 (" + NullSafe(r.Reason) + ")。";

            switch (r.Category)
            {
                case "cross-gpu":
                    return "核显编码不可用: 画面在 NVIDIA 显卡上采集, 核显无法直接编码 (跨显卡拷贝延迟过高, 已知限制)。\n\n"
                         + "建议:\n  1) 编码器选择「自动」— 双显卡机器会自动用 NVENC;\n"
                         + "  2) 或在 BIOS/厂商控制中心把显示输出切到「集显输出」模式 (需重启), 切换后核显编码可用。";
                case "no-intel-gpu":
                    return "本机没有检测到 Intel 核显, 无法使用核显编码。\n\n"
                         + "建议: 编码器选择「自动」或「独显 (NVENC)」。若本机也没有 NVIDIA 显卡, 则暂无可用编码器 (AMD 不支持)。";
                case "vpl-unavailable":
                    return "Intel 核显编码组件不可用 (" + NullSafe(r.Reason) + ")。\n\n"
                         + "建议:\n  1) 更新 Intel 核显驱动到最新版;\n  2) Windows 10 需 21H2 或更高 (libvpl.dll 为系统组件);\n"
                         + "  3) 笔记本若有双显卡且输出走独显, 编码器请选「自动」。";
                default:
                    return "NVENC 不可用 (" + NullSafe(r.Reason) + ")。\n\n"
                         + "建议: 更新 NVIDIA 显卡驱动; 若无 NVIDIA 显卡请选「核显」(需 Intel 处理器)。";
            }
        }

        private static string NullSafe(string s)
        {
            return string.IsNullOrEmpty(s) ? "未知原因" : s;
        }
    }
}
