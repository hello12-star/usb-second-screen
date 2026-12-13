/**
 * adb 桥: 探测 adb / 设备在线 / APK 安装 / 隧道检查
 *
 * 定位决策 (D13): adb 保持调试用途, 控制软件负责检测 + 下载指引,
 * 不捆绑 adb 二进制 (许可条款未核对)。
 * 自愈流程复刻 start.ps1 / 交接文档 #5: 僵死时 taskkill + 删 adb.log + 重启。
 */

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;

namespace Uss.ControlPanel.Core
{
    public class AdbResult
    {
        public bool Ok;
        public string Output;
        public bool Timeout;
    }

    public static class AdbBridge
    {
        private static string _adbPath;

        public static string AdbPath
        {
            get { return _adbPath; }
        }

        /// 探测 adb: 显式指定 > PATH > 常见位置
        public static string Resolve(string hint)
        {
            if (!string.IsNullOrEmpty(hint) && File.Exists(hint))
                return (_adbPath = hint);
            if (_adbPath != null && File.Exists(_adbPath)) return _adbPath;

            foreach (var c in new[]
            {
                Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                    "Android\\Sdk\\platform-tools\\adb.exe"),
                "C:\\Android\\platform-tools\\adb.exe",
                "D:\\Android\\platform-tools\\adb.exe",
            })
            {
                if (File.Exists(c)) return (_adbPath = c);
            }

            // PATH 查找
            try
            {
                var psi = new ProcessStartInfo("where.exe", "adb")
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    CreateNoWindow = true
                };
                using (var p = Process.Start(psi))
                {
                    var first = p.StandardOutput.ReadLine();
                    p.WaitForExit(5000);
                    if (!string.IsNullOrEmpty(first) && File.Exists(first.Trim()))
                        return (_adbPath = first.Trim());
                }
            }
            catch { }
            return null;
        }

        /// 带超时的 adb 调用 (防僵死挂起 GUI)
        public static AdbResult Run(string[] adbArgs, int timeoutSec = 15, string serial = null)
        {
            if (_adbPath == null) return new AdbResult { Ok = false, Output = "adb 不可用" };
            var all = new List<string>(adbArgs);
            if (!string.IsNullOrEmpty(serial)) { all.Insert(0, serial); all.Insert(0, "-s"); }

            // 输出直接走管道 (ReadToEndAsync 防死锁), 不经临时文件:
            // 受限环境 (沙箱/组策略) 下 TEMP 写入可能被拒, 之前经临时文件
            // 中转的设计导致 adb 全部失败 (诊断: 无法创建临时文件)。
            try
            {
                var psi = new ProcessStartInfo(_adbPath, ToArgLine(all))
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                    CreateNoWindow = true
                };
                using (var p = Process.Start(psi))
                {
                    var outTask = p.StandardOutput.ReadToEndAsync();
                    var errTask = p.StandardError.ReadToEndAsync();
                    if (!p.WaitForExit(timeoutSec * 1000))
                    {
                        try { p.Kill(); } catch { }
                        return new AdbResult { Ok = false, Timeout = true };
                    }
                    return new AdbResult
                    {
                        Ok = p.ExitCode == 0,
                        Output = outTask.Result + errTask.Result
                    };
                }
            }
            catch (Exception ex)
            {
                return new AdbResult { Ok = false, Output = ex.Message };
            }
        }

        private static string ToArgLine(List<string> args)
        {
            var sb = new StringBuilder();
            foreach (var a in args)
            {
                if (sb.Length > 0) sb.Append(' ');
                if (a.IndexOf(' ') >= 0) sb.Append('"').Append(a).Append('"');
                else sb.Append(a);
            }
            return sb.ToString();
        }

        /// 设备自愈 (交接文档 #5 流程): kill server 不够时 taskkill + 删日志 + 重启
        public static void Heal()
        {
            try
            {
                var psi = new ProcessStartInfo("taskkill", "/IM adb.exe /F")
                { UseShellExecute = false, CreateNoWindow = true };
                using (Process.Start(psi)) { }
            }
            catch { }
            try { File.Delete(Path.Combine(Path.GetTempPath(), "adb.log")); } catch { }
            Run(new[] { "start-server" }, 40);
        }

        /// 在线且已授权的设备序列号列表
        public static List<string> OnlineSerials(int timeoutSec = 30)
        {
            var r = Run(new[] { "devices" }, timeoutSec);
            var serials = new List<string>();
            if (!r.Ok && r.Timeout) return serials;
            foreach (var line in (r.Output ?? "").Split('\n'))
            {
                var t = line.Trim();
                if (t.EndsWith("\tdevice") || t.EndsWith(" device"))
                {
                    // adb devices 的分隔符是 tab 或空格 (旧版/新版输出不一),
                    // 只按空格切会在 tab 行上取不到序列号 (实测踩过)
                    var idx = t.IndexOf('\t');
                    if (idx < 0) idx = t.IndexOf(' ');
                    if (idx > 0) serials.Add(t.Substring(0, idx));
                }
            }
            return serials;
        }

        public static bool IsPackageInstalled(string serial, string package)
        {
            var r = Run(new[] { "shell", "pm", "list", "packages", package }, 15, serial);
            return (r.Output ?? "").Contains(package);
        }

        public static bool InstallApk(string serial, string apkPath, out string error)
        {
            error = null;
            var r = Run(new[] { "install", "-r", apkPath }, 120, serial);
            if (r.Ok && (r.Output ?? "").IndexOf("Success", StringComparison.OrdinalIgnoreCase) >= 0)
                return true;
            error = string.IsNullOrEmpty(r.Output) ? "adb install 超时或无输出" : r.Output.Trim();
            return false;
        }

        public static void StartApp(string serial)
        {
            Run(new[] { "shell", "am", "start", "-n", "com.usbsecondscreen/.MainActivity" },
                20, serial);
        }

        public static void StopApp(string serial)
        {
            Run(new[] { "shell", "am", "force-stop", "com.usbsecondscreen" }, 15, serial);
        }

        public static void ResetReverse(string serial)
        {
            Run(new[] { "reverse", "--remove-all" }, 10, serial);
        }

        /// 隧道是否就绪 (27183/27184 都在 reverse 列表)
        public static bool TunnelReady(string serial)
        {
            var r = Run(new[] { "reverse", "--list" }, 8, serial);
            return (r.Output ?? "").Contains("27183") && (r.Output ?? "").Contains("27184");
        }
    }
}
