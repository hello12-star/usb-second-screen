/**
 * VDD (Virtual Display Driver) 状态管理
 *
 * 产品决策 (D10/交接文档 #2):
 *   - 不随发布包分发驱动文件
 *   - 一键安装只从 VDD 官方 GitHub 发布页下载, 保留手动下载入口
 *   - 安装用 pnputil /add-driver <inf> /install (需提权, 系统弹一次确认)
 *
 * 阶段零 PoC 结论: pnputil /enum-drivers 可定位 VDD (mttvdd.inf 等)。
 * 注意: /add-driver 路径可行但未实测 (用户已装驱动), 文案如实标注。
 */

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Text;

namespace Uss.ControlPanel.Core
{
    public static class VddManager
    {
        // VDD 官方仓库 (README 与 start.ps1 同源)
        public const string RepoUrl = "https://github.com/VirtualDrivers/Virtual-Display-Driver";
        public const string ReleasesUrl = RepoUrl + "/releases";
        public const string ReleasesApiUrl =
            "https://api.github.com/repos/VirtualDrivers/Virtual-Display-Driver/releases/latest";

        /// 检测 VDD 是否已安装且活动: 枚举当前显示器, 找非主屏且厂商名为
        /// 虚拟驱动的设备。简化实现: 有副屏即视为已装 (主屏恒 (0,0))。
        /// 局限: 用户副屏是真实显示器时会误判 —— 完整检测用 EnumDisplayDevices
        /// 匹配 DeviceString 含 "Virtual Display" (备用接口)。
        public static bool IsInstalled(out List<MonitorInfo> monitors)
        {
            monitors = MonitorPicker.Enumerate();
            return monitors.Any(m => !m.IsPrimary);
        }

        /// 检测 VDD 设备是否存在于驱动库 (pnputil /enum-drivers 找 mttvdd)
        public static bool IsDriverInStore()
        {
            try
            {
                var psi = new ProcessStartInfo("pnputil", "/enum-drivers")
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    CreateNoWindow = true,
                    StandardOutputEncoding = Encoding.Default
                };
                using (var p = Process.Start(psi))
                {
                    var outText = p.StandardOutput.ReadToEnd();
                    p.WaitForExit(10000);
                    return outText.IndexOf("mttvdd", StringComparison.OrdinalIgnoreCase) >= 0
                        || outText.IndexOf("virtual display", StringComparison.OrdinalIgnoreCase) >= 0;
                }
            }
            catch { return false; }
        }

        /// 打开官方下载页 (无网络 / 下载失败时的兜底路径)
        public static void OpenDownloadPage()
        {
            try { Process.Start(new ProcessStartInfo(ReleasesUrl) { UseShellExecute = true }); }
            catch { }
        }

        /// 从官方 GitHub Release 下载最新 zip。返回下载的文件路径; 失败抛异常。
        /// 说明: 本机 curl 直连 github.com 不通, 但 .NET HttpClient 经系统代理
        /// 通常可用 (用户开加速器)。UI 层捕获异常后给「打开下载页」兜底。
        public static string DownloadLatestZip(Action<int> progressPercent)
        {
            // 1) 查询最新 release 的下载地址 (zip 资产)
            var assetUrl = GetLatestZipAssetUrl();
            if (string.IsNullOrEmpty(assetUrl))
                throw new Exception("未能从 GitHub API 取得最新版本下载地址");

            // 2) 下载
            var tmpDir = Path.Combine(Path.GetTempPath(), "UssControlPanel");
            Directory.CreateDirectory(tmpDir);
            var tmpFile = Path.Combine(tmpDir, "vdd-latest.zip");
            using (var wc = new WebClient())
            {
                wc.Headers.Add("User-Agent", "usb-second-screen-controlpanel");
                wc.DownloadProgressChanged += (s, e) =>
                {
                    if (progressPercent != null) progressPercent(e.ProgressPercentage);
                };
                wc.DownloadFile(assetUrl, tmpFile);
            }
            return tmpFile;
        }

        private static string GetLatestZipAssetUrl()
        {
            try
            {
                var req = (HttpWebRequest)WebRequest.Create(ReleasesApiUrl);
                req.UserAgent = "usb-second-screen-controlpanel";
                req.Timeout = 15000;
                using (var resp = req.GetResponse())
                using (var sr = new StreamReader(resp.GetResponseStream()))
                {
                    var json = sr.ReadToEnd();
                    // 极简解析: 找第一个 https://...github.com/.../download/....zip
                    // 不引 JSON 库; GitHub API 返回顺序中 browser_download_url 可靠
                    var marker = "browser_download_url\":\"";
                    var idx = json.IndexOf(marker);
                    while (idx >= 0)
                    {
                        var start = idx + marker.Length;
                        var end = json.IndexOf('"', start);
                        if (end < 0) break;
                        var url = json.Substring(start, end - start);
                        if (url.EndsWith(".zip", StringComparison.OrdinalIgnoreCase)
                            && url.IndexOf("amd64", StringComparison.OrdinalIgnoreCase) >= 0)
                            return url;
                        idx = json.IndexOf(marker, start);
                    }
                    // 兜底: 任意 zip
                    idx = json.IndexOf(marker);
                    if (idx >= 0)
                    {
                        var start = idx + marker.Length;
                        var end = json.IndexOf('"', start);
                        if (end > start) return json.Substring(start, end - start);
                    }
                    return null;
                }
            }
            catch { return null; }
        }

        /// 解压 zip 中第一个 .inf 并提权安装。infName 用于日志。
        /// 安装命令: pnputil /add-driver <inf> /install (阶段零 PoC, 未实测安装)
        public static bool InstallFromZip(string zipPath, out string error)
        {
            error = null;
            try
            {
                // .NET 4.8 无原生 zip -> 用 PowerShell Expand-Archive
                var tmpDir = Path.Combine(Path.GetTempPath(), "UssControlPanel\\vdd-extract");
                if (Directory.Exists(tmpDir)) Directory.Delete(tmpDir, true);
                Directory.CreateDirectory(tmpDir);

                var psi = new ProcessStartInfo("powershell",
                    "-NoProfile -Command \"Expand-Archive -LiteralPath '" + zipPath +
                    "' -DestinationPath '" + tmpDir + "' -Force\"")
                {
                    UseShellExecute = false,
                    CreateNoWindow = true
                };
                using (var p = Process.Start(psi))
                {
                    if (!p.WaitForExit(120000) || p.ExitCode != 0)
                    {
                        error = "解压失败 (ExitCode=" + p.ExitCode + ")";
                        return false;
                    }
                }

                // 找第一个 inf
                var inf = Directory.GetFiles(tmpDir, "*.inf", SearchOption.AllDirectories)
                    .FirstOrDefault();
                if (inf == null)
                {
                    error = "压缩包内未找到 .inf 驱动文件";
                    return false;
                }

                // 提权安装 (系统弹一次 UAC 确认)
                var install = new ProcessStartInfo("pnputil",
                    "/add-driver \"" + inf + "\" /install")
                {
                    UseShellExecute = true,
                    Verb = "runas", // 提权
                    CreateNoWindow = true
                };
                using (var p = Process.Start(install))
                {
                    p.WaitForExit(300000);
                    if (p.ExitCode != 0)
                    {
                        error = "pnputil 安装返回 " + p.ExitCode + " (用户取消或安装失败)";
                        return false;
                    }
                }
                return true;
            }
            catch (Exception ex)
            {
                error = ex.Message;
                return false;
            }
        }
    }
}
