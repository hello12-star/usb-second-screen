/**
 * PC 端进程托管: 启动/停止 uss_app.exe, 日志重定向, 崩溃检测
 *
 * 启动链 (复刻 start.ps1 顺序, 交接文档 #9「启动链」):
 *   PC 端起监听 (内含 adb reverse) -> 确认隧道 -> 拉平板 App。
 * 平板 App 不会主动先起, 必须按此顺序。
 *
 * 注意 (交接文档 #5): uss_app.exe 由 GUI 启动时 PATH 需含 mingw 运行时?
 * 否 —— 只有 bash 直跑才缺 PATH; start.ps1 / GUI 经 Start-Process 无此问题,
 * 但 uss_app.exe 需要 MinGW 运行时 DLL 与其同目录或在系统 PATH。
 * 发布包应把 libgcc/libstdc++/libwinpthread DLL 放 uss_app.exe 旁边。
 */

using System;
using System.Diagnostics;
using System.IO;
using System.Threading;

namespace Uss.ControlPanel.Core
{
    public class Launcher
    {
        private Process _proc;
        private string _logPath;
        private System.Timers.Timer _watchTimer;
        private StreamWriter _logWriter;   // 日志写入器 (Stop 时释放, 避免二次启动文件占用)

        public bool IsRunning
        {
            get
            {
                try { return _proc != null && !_proc.HasExited; }
                catch { return false; }
            }
        }

        public int ExitCode
        {
            get { try { return _proc != null && _proc.HasExited ? _proc.ExitCode : -1; } catch { return -1; } }
        }

        /// 启动 uss_app.exe。返回 false = 启动失败 (error 给出原因)。
        public bool Start(string exePath, string monitor, int fps, string bitrate,
                          string encoder, bool fillScreen, string serial, out string error)
        {
            error = null;
            if (IsRunning) { Stop(); }
            if (!File.Exists(exePath))
            {
                error = "未找到 PC 端程序: " + exePath;
                return false;
            }

            // 先建日志写入器 (FileShare.Read 允许外部查看; Start 全失败路径都会
            // 走 CleanupLogWriter 释放, 避免 uss_app 孤儿/文件占用)
            var args = "--monitor \"" + monitor + "\" --fps " + fps + " --bitrate " + bitrate;
            if (!string.IsNullOrEmpty(encoder) && encoder != "auto")
                args += " --encoder " + encoder;
            args += " --cursor";  // 光标合成是底层必开行为 (GUI 不再暴露开关)
            // 画面填充: 固定 FILL (铺满)。v0.4.1 默认行为; letterbox (FIT) 仅
            // 调试场景由 --fill-mode fit 手动指定, GUI 不暴露 (真机验证: FIT 模式
            // 下选具体分辨率会让画面缩进 letterbox 区域, 表现为"分辨率没跟上")。
            args += " --fill-mode fill";
            // fillScreen 参数保留 (未来若区分 letterbox 需求再启用), 当前未使用
            if (!string.IsNullOrEmpty(serial)) args += " --serial " + serial;

            // 日志路径降级链: %APPDATA% -> exe 旁 -> 失败则报错。
            // (受限环境如组策略/沙箱可能拒写 APPDATA; 主路径仍是 APPDATA)
            var candidates = new[]
            {
                Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
                    "UssControlPanel"),
                AppDomain.CurrentDomain.BaseDirectory,
            };
            StreamWriter sw = null;
            Exception lastEx = null;
            foreach (var dir in candidates)
            {
                try
                {
                    Directory.CreateDirectory(dir);
                    _logPath = Path.Combine(dir, "uss_app.log");
                    sw = new StreamWriter(_logPath, false) { AutoFlush = false };
                    break;
                }
                catch (Exception ex) { lastEx = ex; sw = null; }
            }
            if (sw == null)
            {
                error = "日志文件打开失败: " + (lastEx != null ? lastEx.Message : "未知");
                return false;
            }
            CleanupLogWriter();
            _logWriter = sw;

            // 启动 PC 端进程
            try
            {
                var psi = new ProcessStartInfo(exePath, args)
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                    CreateNoWindow = true,
                    WorkingDirectory = Path.GetDirectoryName(exePath)
                };
                _proc = Process.Start(psi);
            }
            catch (Exception ex)
            {
                CleanupLogWriter();
                error = "PC 端进程启动失败: " + ex.Message;
                _proc = null;
                return false;
            }

            // 异步收 stdout -> 落盘 (避免缓冲区满阻塞)。
            // 回调里所有异常必须吞掉: 这里跑在线程池线程, 未观察异常会崩掉 GUI 进程。
            var logWriter = _logWriter;
            _proc.OutputDataReceived += (s, e) =>
            {
                if (e.Data == null) return;
                try { lock (logWriter) logWriter.WriteLine(e.Data); } catch { }
            };
            _proc.ErrorDataReceived += (s, e) =>
            {
                if (e.Data == null) return;
                try { lock (logWriter) logWriter.WriteLine(e.Data); } catch { }
            };
            try
            {
                _proc.BeginOutputReadLine();
                _proc.BeginErrorReadLine();
            }
            catch
            {
                // 极端: 进程秒退导致异步读失败。进程退出路径由 watchTimer/Stop 处理。
            }

            // 定期 flush 日志 + 进程退出时兜底 flush
            _watchTimer = new System.Timers.Timer(1000);
            _watchTimer.Elapsed += (s, e) =>
            {
                try { lock (logWriter) logWriter.Flush(); }
                catch
                {
                    try { _watchTimer.Stop(); } catch { }
                }
            };
            _watchTimer.Start();
            return true;
        }

        /// 释放日志写入器 (幂等; Stop 与 Start 失败路径调用, 保证二次启动不文件占用)
        private void CleanupLogWriter()
        {
            try { if (_watchTimer != null) { _watchTimer.Stop(); _watchTimer.Dispose(); } } catch { }
            _watchTimer = null;
            try { if (_logWriter != null) lock (_logWriter) _logWriter.Dispose(); } catch { }
            _logWriter = null;
        }

        public void Stop()
        {
            try
            {
                if (_proc != null && !_proc.HasExited)
                {
                    _proc.Kill();
                    _proc.WaitForExit(5000);
                }
            }
            catch { }
            finally
            {
                _proc = null;
                CleanupLogWriter();
            }
            // 兜底清理孤儿 uss_app (GUI 重启前遗留的实例不受 _proc 管理)。
            // VDD 被活跃采集占用时 ChangeDisplaySettingsExW 返回 -1 (真机实证):
            // 任何分辨率切换/重启投屏前必须保证没有存活的 uss_app。
            KillOrphanUssApp();
        }

        /// 强杀所有 uss_app.exe (孤儿实例兜底; 正常路径 _proc 已杀, 此处无进程可杀零开销)
        public static void KillOrphanUssApp()
        {
            try
            {
                var psi = new ProcessStartInfo("taskkill", "/IM uss_app.exe /F")
                {
                    UseShellExecute = false,
                    CreateNoWindow = true,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true
                };
                using (var p = Process.Start(psi))
                {
                    p.WaitForExit(5000);
                }
            }
            catch { }
            // 等驱动释放 VDD (杀进程到驱动清理 duplication 有延迟, 实测 ~200ms 足够)
            Thread.Sleep(300);
        }

        /// 隧道等待: 轮询 adb reverse --list, 最长 waitSec
        public bool WaitForTunnel(string serial, int waitSec)
        {
            var deadline = Environment.TickCount + waitSec * 1000;
            while (Environment.TickCount < deadline)
            {
                Thread.Sleep(700);
                if (!IsRunning) return false;         // 进程已退出
                if (AdbBridge.TunnelReady(serial)) return true;
            }
            return false;
        }

        public string LogPath { get { return _logPath; } }
    }
}
