/**
 * 简单日志: UI 状态条 + 文件 (%APPDATA%\UssControlPanel\log.txt)
 *
 * 控制软件是普通用户入口, 日志主要用途: 出问题时让用户复制反馈。
 * 邮箱 3155662422@qq.com (用户已同意公开)。
 */

using System;
using System.IO;
using System.Linq;

namespace Uss.ControlPanel.Core
{
    public static class Log
    {
        private static readonly object Gate = new object();
        public static event Action<string> OnLine;

        public static string FilePath()
        {
            var dir = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
                "UssControlPanel");
            return Path.Combine(dir, "log.txt");
        }

        public static void Info(string fmt, params object[] args)
        {
            Write("INFO", args.Length == 0 ? fmt : string.Format(fmt, args));
        }

        public static void Warn(string fmt, params object[] args)
        {
            Write("WARN", args.Length == 0 ? fmt : string.Format(fmt, args));
        }

        public static void Error(string fmt, params object[] args)
        {
            Write("ERR ", args.Length == 0 ? fmt : string.Format(fmt, args));
        }

        /// 最近 n 行 (诊断复制用, 阶段三反馈入口复用)
        public static string Tail(int n = 50)
        {
            try
            {
                lock (Gate)
                {
                    if (!File.Exists(FilePath())) return "(无日志)";
                    var lines = File.ReadAllLines(FilePath());
                    return string.Join(Environment.NewLine,
                        lines.Skip(Math.Max(0, lines.Length - n)));
                }
            }
            catch { return "(读取日志失败)"; }
        }

        private static void Write(string level, string msg)
        {
            var line = DateTime.Now.ToString("HH:mm:ss") + " [" + level + "] " + msg;
            var handler = OnLine;
            if (handler != null) handler(line);
            try
            {
                lock (Gate)
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(FilePath()));
                    File.AppendAllText(FilePath(), line + Environment.NewLine);
                }
            }
            catch (Exception ex)
            {
                // 日志落盘失败: 兜底写到 exe 旁, 仍失败则静默 (诊断路径问题的关键线索)
                try
                {
                    var fallback = Path.Combine(AppDomain.CurrentDomain.BaseDirectory,
                        "uss_cp_log_fallback.txt");
                    File.AppendAllText(fallback,
                        line + " [fallback: " + ex.Message + "]" + Environment.NewLine);
                }
                catch { }
            }
        }
    }
}
