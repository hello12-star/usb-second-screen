/**
 * 用户设置持久化 (JSON -> %APPDATA%\UssControlPanel\settings.json)
 *
 * 保存: 编码器选择 / 帧率 / 码率 / 显示器选择 / 上次 VDD 分辨率等。
 * .NET 4.8 自带 System.Text? 否 (3.0+ 才有) -> 用 JavaScriptSerializer
 * (System.Web.Extensions, 4.x 自带) 或手写简单 KV。为减少依赖, 用
 * JavaScriptSerializer。
 */

using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace Uss.ControlPanel.Core
{
    public class Settings
    {
        // ---- 编码 ----
        public string Encoder = "auto";        // auto | nvenc | qsv
        public string Bitrate = "40m";         // uss_app --bitrate 参数原样保存
        public int Fps = 0;                    // 0 = 跟随虚拟屏刷新率

        // ---- 显示器 ----
        public string MonitorName = "";        // 空 = 自动选第一块副屏
        public int VddWidth = 2800;            // VDD 分辨率切换目标
        public int VddHeight = 2000;

        // ---- 光标合成 ----

        // ---- 路径 ----
        public string AdbPath = "";            // 空 = 自动探测常见路径
        public string ApkPath = "";            // 可选, 未安装 App 时自动安装

        public static Settings Load()
        {
            try
            {
                var path = FilePath();
                if (!File.Exists(path)) return new Settings();
                var json = File.ReadAllText(path);
                return FromJson(json);
            }
            catch
            {
                // 损坏时回退默认值, 不阻塞启动
                return new Settings();
            }
        }

        public void Save()
        {
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(FilePath()));
                File.WriteAllText(FilePath(), ToJson());
            }
            catch
            {
                // 保存失败不致命 (只读盘 / 权限问题), 下次启动用默认值
            }
        }

        // ---- 手写极简 JSON (字段均为 string/int/bool, 无嵌套; 避免引入
        //      System.Web.Extensions 依赖) ----

        private static string JsonEscape(string s)
        {
            if (s == null) return "";
            var sb = new StringBuilder();
            foreach (var c in s)
            {
                switch (c)
                {
                    case '"': sb.Append("\\\""); break;
                    case '\\': sb.Append("\\\\"); break;
                    case '\n': sb.Append("\\n"); break;
                    case '\r': sb.Append("\\r"); break;
                    case '\t': sb.Append("\\t"); break;
                    default:
                        if ((uint)c < 0x20) sb.AppendFormat("\\u{0:x4}", (int)c);
                        else sb.Append(c);
                        break;
                }
            }
            return sb.ToString();
        }

        private string ToJson()
        {
            var sb = new StringBuilder();
            sb.Append("{\n");
            sb.Append("  \"encoder\": \"").Append(JsonEscape(Encoder)).Append("\",\n");
            sb.Append("  \"bitrate\": \"").Append(JsonEscape(Bitrate)).Append("\",\n");
            sb.Append("  \"fps\": ").Append(Fps).Append(",\n");
            sb.Append("  \"monitor\": \"").Append(JsonEscape(MonitorName)).Append("\",\n");
            sb.Append("  \"vddWidth\": ").Append(VddWidth).Append(",\n");
            sb.Append("  \"vddHeight\": ").Append(VddHeight).Append(",\n");
            sb.Append("  \"adbPath\": \"").Append(JsonEscape(AdbPath)).Append("\",\n");
            sb.Append("  \"apkPath\": \"").Append(JsonEscape(ApkPath)).Append("\"\n");
            sb.Append("}");
            return sb.ToString();
        }

        private static string ReadStringField(string json, string key, string def)
        {
            var marker = "\"" + key + "\"";
            var idx = json.IndexOf(marker, StringComparison.OrdinalIgnoreCase);
            if (idx < 0) return def;
            idx = json.IndexOf(':', idx + marker.Length);
            if (idx < 0) return def;
            idx = json.IndexOf('"', idx);
            if (idx < 0) return def;
            var end = json.IndexOf('"', idx + 1);
            if (end < 0) return def;
            return json.Substring(idx + 1, end - idx - 1);
        }

        private static int ReadIntField(string json, string key, int def)
        {
            var s = ReadRawField(json, key);
            int v;
            if (int.TryParse(s, out v)) return v;
            return def;
        }

        private static bool ReadBoolField(string json, string key, bool def)
        {
            var s = ReadRawField(json, key);
            if (s == "true") return true;
            if (s == "false") return false;
            return def;
        }

        private static string ReadRawField(string json, string key)
        {
            var marker = "\"" + key + "\"";
            var idx = json.IndexOf(marker, StringComparison.OrdinalIgnoreCase);
            if (idx < 0) return "";
            idx = json.IndexOf(':', idx + marker.Length);
            if (idx < 0) return "";
            var end = Math.Min(
                json.IndexOf(',', idx) < 0 ? json.Length : json.IndexOf(',', idx),
                json.IndexOf('}', idx) < 0 ? json.Length : json.IndexOf('}', idx));
            var seg = json.Substring(idx + 1, end - idx - 1).Trim().Trim('"');
            return seg;
        }

        private static Settings FromJson(string json)
        {
            var s = new Settings
            {
                Encoder = ReadStringField(json, "encoder", "auto"),
                Bitrate = ReadStringField(json, "bitrate", "40m"),
                Fps = ReadIntField(json, "fps", 0),
                MonitorName = ReadStringField(json, "monitor", ""),
                VddWidth = ReadIntField(json, "vddWidth", 2800),
                VddHeight = ReadIntField(json, "vddHeight", 2000),
                AdbPath = ReadStringField(json, "adbPath", ""),
                ApkPath = ReadStringField(json, "apkPath", ""),
            };
            return s;
        }

        public static string FilePath()
        {
            var dir = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
                "UssControlPanel");
            return Path.Combine(dir, "settings.json");
        }
    }
}
