/**
 * USB Second Screen - 可执行程序入口
 *
 * 命令行参数:
 *   --list-monitors        列出所有桌面显示器后退出
 *   --monitor <name>       采集目标显示器设备名 (如 \\.\DISPLAY47 或 DISPLAY47); 默认主显示器
 *   --fps <n>              目标帧率 (默认 60, 范围 1..480)
 *   --bitrate <bps>        目标码率, 支持 8000000 / 8000k / 8m 写法 (默认 8000000)
 *   --codec <auto|h265|h264>  编码格式偏好 (默认 auto: 优先 H.265)
 *   --preset <1..4>        NVENC 预设, 1 最快 ... 4 最清晰 (默认 2)
 *   --gop <n>              IDR 间隔帧数 (不传 = 按编码后端默认: NVENC 30 / 核显 120)
 *   -h / --help            显示帮助
 *
 * 退出码: 0 = 正常退出, 1 = 启动失败, 2 = 运行期致命错误
 */

#include "session.h"
#include "../encoder/nvenc_encoder.h"   // NvencBackend::IsRuntimeAvailable (提前探测)

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <Windows.h>
#include <shellapi.h>
#include <dxgi1_2.h>
#include <d3d11.h>

namespace {

// 全局会话指针: 仅供 Ctrl+C 处理器跨线程调用 requestStop()
std::atomic<uss::app::Session*> g_session{nullptr};

// 控制台中断处理器: 只置停止标志, 不阻塞、不做清理
BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT: {
        uss::app::Session* session = g_session.load();
        if (session != nullptr) {
            session->requestStop();
        }
        return TRUE;  // 已处理: 由主循环负责优雅退出
    }
    default:
        return FALSE;
    }
}

void PrintUsage() {
    std::printf(
        "USB Second Screen - PC 端\n"
        "\n"
        "用法: uss_app [选项]\n"
        "\n"
        "选项:\n"
        "  --list-monitors          列出所有桌面显示器后退出\n"
        "  --probe-encoder          探测编码后端可用性后退出 (供控制软件预检)\n"
        "                           输出 KEY=VALUE 行: BACKEND/NVENC/QSV/REASON/CATEGORY\n"
        "                           CATEGORY: ok | no-intel-gpu | vpl-unavailable |\n"
        "                                     nvenc-unavailable | cross-gpu\n"
        "  --monitor <name>         采集目标显示器, 如 \\\\.\\\\DISPLAY47 或 DISPLAY47\n"
        "                           (默认: 主显示器)\n"
        "  --serial <id>            目标 Android 设备序列号 (多设备时使用)\n"
        "  --fps <n>                目标帧率, 1..480 (默认 60)\n"
        "  --bitrate <bps>          目标码率, 如 8000000 / 8000k / 8m (默认 8000000)\n"
        "  --codec <auto|h265|h264> 编码格式偏好 (默认 auto)\n"
        "  --preset <1..4>          质量预设, 1 最快 ... 4 最清晰 (默认 2)\n"
        "  --encoder <auto|nvenc|qsv> 编码后端 (默认 auto: 先 NVENC 后 QSV)\n"
        "  --gop <n>                IDR 间隔帧数 (不传 = 按编码后端默认: NVENC 30 / 核显 120)\n"
        "  --fill-mode <fill|fit>   画面填充: fill=铺满 (默认) / fit=主屏比例 letterbox\n"
        "  -h, --help               显示本帮助\n"
        "\n"
        "示例:\n"
        "  uss_app --list-monitors\n"
        "  uss_app --monitor DISPLAY47 --fps 120 --bitrate 20m\n");
}

// 编码器预检探测 (--probe-encoder, 控制软件 GUI 调用):
// 浅探测: 只查运行时可用性 (NvEncodeAPI64.dll / libvpl.dll), 不建编码会话。
// 深探测 (--probe-encoder --monitor X): 真实创建该显示器的 D3D11 设备并
//   Initialize 编码器后立刻销毁, 能精确探出跨卡 (MFX_ERR_INVALID_HANDLE) 等
//   只有真初始化才暴露的问题。约耗数百 ms, GUI 启动前调用可接受。
// 输出机器可读 KEY=VALUE 行 + 结尾 RESULT=ok|fail, GUI 按行解析。
// REASON 含中文, GUI 侧按 UTF-8 解码。
int ProbeEncoder(uss::encoder::Backend choice, const std::wstring& monitor) {
    // ---- 深探测: 按目标显示器真实初始化一次编码器 ----
    if (!monitor.empty()) {
        const char* backendName =
            (choice == uss::encoder::Backend::Nvenc) ? "NVENC"
            : (choice == uss::encoder::Backend::Qsv) ? "QSV" : "AUTO";

        // 按显示器名定位 DXGI output, 并在它所属的适配器上建 D3D11 设备
        // (单次枚举同时取得 output 与 adapter, 与真实采集路径 LocateTargetOutput 一致)
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        bool found = false;
        {
            IDXGIFactory1* factory = nullptr;
            if (SUCCEEDED(::CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                               (void**)&factory))) {
                IDXGIAdapter1* adapter = nullptr;
                for (UINT a = 0; !found &&
                     factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
                    IDXGIOutput* output = nullptr;
                    for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
                        DXGI_OUTPUT_DESC desc{};
                        if (SUCCEEDED(output->GetDesc(&desc)) &&
                            wcscmp(desc.DeviceName, monitor.c_str()) == 0) {
                            HRESULT hr = ::D3D11CreateDevice(
                                adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                nullptr, 0, D3D11_SDK_VERSION, &device, &fl, &context);
                            if (FAILED(hr)) {
                                std::printf("BACKEND=%s\n", backendName);
                                std::printf("CATEGORY=device-failed\n");
                                std::printf("REASON=D3D11CreateDevice 失败 (hr=0x%08lX)\n",
                                            (unsigned long)hr);
                                std::printf("RESULT=fail\n");
                                output->Release();
                                adapter->Release();
                                factory->Release();
                                return 2;
                            }
                            found = true;
                        }
                        output->Release();
                        if (found) break;
                    }
                    adapter->Release();
                }
                factory->Release();
            }
        }
        if (!found) {
            std::printf("BACKEND=%s\n", backendName);
            std::printf("CATEGORY=monitor-not-found\n");
            std::printf("REASON=未找到显示器 %s\n", uss::app::ToUtf8(monitor).c_str());
            std::printf("RESULT=fail\n");
            return 2;
        }

        // 用小尺寸编码器配置做真实初始化探测 (2800x2000 的 Query/Init 耗时更长)
        uss::encoder::EncoderConfig cfg;
        cfg.width = 1280;
        cfg.height = 720;
        cfg.fpsNum = 60;
        cfg.fpsDen = 1;
        cfg.bitrateBps = 8000000;
        cfg.gopLength = 120;
        cfg.qualityLevel = 1;
        cfg.codec = uss::protocol::VideoCodec::H265;
        auto result = uss::encoder::CreateEncoder(choice, cfg, device);
        const bool ok = result.encoder != nullptr;

        std::printf("BACKEND=%s\n", ok ? result.backendName : backendName);
        std::printf("NVENC=%d\n",
                    ok ? (result.backendName == std::string("NVENC") ? 1 : 0)
                       : (choice != uss::encoder::Backend::Qsv &&
                          uss::encoder::IsBackendAvailable(uss::encoder::Backend::Nvenc) ? 1 : 0));
        std::printf("QSV=%d\n",
                    ok ? (result.backendName == std::string("QSV") ? 1 : 0)
                       : (choice != uss::encoder::Backend::Nvenc &&
                          uss::encoder::IsBackendAvailable(uss::encoder::Backend::Qsv) ? 1 : 0));

        std::string category = "ok";
        std::string reason;
        if (!ok) {
            // 失败分类: 核显路径的 SetHandle 失败 = 跨卡
            if (choice == uss::encoder::Backend::Qsv &&
                result.failReason.find("不是 Intel 核显适配器") != std::string::npos) {
                category = "cross-gpu";
            } else if (choice == uss::encoder::Backend::Qsv) {
                category = "vpl-unavailable";
            } else if (choice == uss::encoder::Backend::Nvenc) {
                category = "nvenc-unavailable";
            } else {
                category = "auto-unavailable";
            }
            reason = result.failReason;
        } else if (choice == uss::encoder::Backend::Auto) {
            // Auto 成功: 报告实际选中的后端
            reason = result.backendName;
        }

        std::printf("CATEGORY=%s\n", category.c_str());
        std::printf("REASON=%s\n", reason.c_str());
        std::printf("SELECTED=%s\n", ok ? result.backendName : "");
        std::printf("RESULT=%s\n", ok ? "ok" : "fail");
        result.encoder.reset();  // 立即销毁探测会话
        if (context) context->Release();
        if (device) device->Release();
        return ok ? 0 : 2;
    }

    // ---- 浅探测 (无 --monitor): 只查运行时 ----
    std::string nvencReason;
    std::string qsvReason;
    const bool nvencOk =
        uss::encoder::IsBackendAvailable(uss::encoder::Backend::Nvenc, &nvencReason);
    const bool qsvOk =
        uss::encoder::IsBackendAvailable(uss::encoder::Backend::Qsv, &qsvReason);

    std::string category = "ok";
    std::string reason;

    if (choice == uss::encoder::Backend::Nvenc) {
        if (!nvencOk) {
            category = "nvenc-unavailable";
            reason = nvencReason;
        }
    } else if (choice == uss::encoder::Backend::Qsv) {
        if (!qsvOk) {
            // 区分「无核显硬件」与「运行时不可用」: libvpl.dll 是 Win11 系统组件,
            // 老机器缺失属环境问题而非硬件缺失; 硬件有无无法在此精确判定,
            // GUI 文案对两种情况都给「更新驱动/系统」指引。
            category = "vpl-unavailable";
            reason = qsvReason;
        }
    } else {  // Auto
        if (!nvencOk && !qsvOk) {
            category = "auto-unavailable";
            reason = "NVENC: " + nvencReason + "; QSV: " + qsvReason;
        }
    }

    const char* backendName =
        (choice == uss::encoder::Backend::Nvenc) ? "NVENC"
        : (choice == uss::encoder::Backend::Qsv) ? "QSV" : "AUTO";

    std::printf("BACKEND=%s\n", backendName);
    std::printf("NVENC=%d\n", nvencOk ? 1 : 0);
    std::printf("QSV=%d\n", qsvOk ? 1 : 0);
    std::printf("CATEGORY=%s\n", category.c_str());
    std::printf("REASON=%s\n", reason.c_str());
    std::printf("RESULT=%s\n", (category == "ok") ? "ok" : "fail");
    return (category == "ok") ? 0 : 2;
}

// 解析码率: 支持纯数字与 k/m/g 后缀 (大小写不敏感)
bool ParseBitrate(const char* text, uint32_t* outBps) {
    if (text == nullptr || *text == '\0') {
        return false;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text) {
        return false;
    }
    unsigned long long multiplier = 1;
    if (*end != '\0') {
        switch (*end) {
        case 'k':
        case 'K':
            multiplier = 1000ULL;
            break;
        case 'm':
        case 'M':
            multiplier = 1000ULL * 1000ULL;
            break;
        case 'g':
        case 'G':
            multiplier = 1000ULL * 1000ULL * 1000ULL;
            break;
        default:
            return false;  // 非法后缀
        }
        ++end;
        if (*end != '\0') {
            return false;
        }
    }
    const unsigned long long bps = value * multiplier;
    if (bps == 0 || bps > 0xFFFFFFFFULL) {
        return false;
    }
    *outBps = static_cast<uint32_t>(bps);
    return true;
}

// 解析无符号整数并校验范围
bool ParseUInt(const char* text, uint32_t minValue, uint32_t maxValue, uint32_t* out) {
    if (text == nullptr || *text == '\0') {
        return false;
    }
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0') {
        return false;
    }
    if (value < minValue || value > maxValue) {
        return false;
    }
    *out = static_cast<uint32_t>(value);
    return true;
}

// 规范化显示器名: 允许只写 DISPLAY47, 自动补 \\\\.\\ 前缀 (CaptureConfig 要求完整设备名)
std::wstring NormalizeMonitorName(const std::wstring& name) {
    if (name.empty()) {
        return name;  // 空 = 主显示器, 保持为空
    }
    // 已带 \\.\ 前缀则原样返回
    if (name.size() >= 4 && name[0] == L'\\' && name[1] == L'\\' && name[2] == L'.' &&
        name[3] == L'\\') {
        return name;
    }
    return L"\\\\.\\" + name;
}

// 列出显示器; 返回枚举到的数量
size_t ListMonitors() {
    const std::vector<uss::capture::MonitorInfo> monitors =
        uss::capture::DxgiCapture::EnumMonitors();

    if (monitors.empty()) {
        std::printf("未枚举到任何桌面显示器 (请确认显卡驱动与显示器已连接)\n");
        return 0;
    }

    std::printf("共 %zu 个桌面显示器:\n", monitors.size());
    std::printf("  %-22s %-6s %-12s %-16s %s\n", "设备名", "主屏", "适配器/输出", "分辨率",
                "桌面位置");
    for (const uss::capture::MonitorInfo& monitor : monitors) {
        const std::string deviceName = uss::app::ToUtf8(monitor.deviceName);
        const int32_t width = monitor.desktopRect.right - monitor.desktopRect.left;
        const int32_t height = monitor.desktopRect.bottom - monitor.desktopRect.top;
        const std::string position =
            "(" + std::to_string(monitor.desktopRect.left) + "," +
            std::to_string(monitor.desktopRect.top) + ")";

        std::printf("  %-22s %-6s %u/%-10u %ux%-11d %s\n", deviceName.c_str(),
                    monitor.primary ? "是" : "否", monitor.adapterIndex, monitor.outputIndex,
                    width, height, position.c_str());
        // 未接入桌面的输出无法被 Desktop Duplication 采集, 单独提示
        if (!monitor.attachedToDesktop) {
            std::printf("  %-22s (未接入桌面, 当前不可采集)\n", "");
        }
    }
    return monitors.size();
}

// 校验指定显示器是否存在; 不存在时打印可选列表
bool ValidateMonitor(const std::wstring& deviceName) {
    const std::vector<uss::capture::MonitorInfo> monitors =
        uss::capture::DxgiCapture::EnumMonitors();
    for (const uss::capture::MonitorInfo& monitor : monitors) {
        if (::lstrcmpiW(monitor.deviceName.c_str(), deviceName.c_str()) == 0) {
            return true;
        }
    }
    std::printf("错误: 未找到显示器 \"%s\"\n\n",
                uss::app::ToUtf8(deviceName).c_str());
    ListMonitors();
    return false;
}

} // namespace

int main(int argc, char** argv) {
    static_cast<void>(argc);
    static_cast<void>(argv);

    // 启用 Per-Monitor V2 DPI 感知, 保证 GetCursorInfo / DXGI DesktopCoordinates /
    // 输入注入均处于同一物理像素坐标系, 避免多屏不同缩放比下的鼠标坐标偏移。
    {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        if (user32 != nullptr) {
            using SetDpiCtxFn = BOOL(WINAPI*)(HANDLE);
            auto fn = reinterpret_cast<SetDpiCtxFn>(
                reinterpret_cast<void*>(
                    ::GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
            if (fn == nullptr || !fn(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)))) {
                ::SetProcessDPIAware();
            }
        }
    }

    // 控制台改用 UTF-8, 保证中文日志正常显示
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);

    // 用宽字符命令行解析, 支持中文路径/显示器名
    int wargc = 0;
    LPWSTR* wargv = ::CommandLineToArgvW(::GetCommandLineW(), &wargc);
    if (wargv == nullptr) {
        std::fprintf(stderr, "解析命令行失败\n");
        return 1;
    }

    uss::app::SessionOptions options;
    bool listMonitors = false;
    bool probeEncoder = false;

    // 取下一个参数 (UTF-8); 缺失时返回 false
    auto nextValue = [&wargc, &wargv](int& index, std::string* out) -> bool {
        if (index + 1 >= wargc) {
            return false;
        }
        ++index;
        *out = uss::app::ToUtf8(wargv[index]);
        return true;
    };

    // ---- 解析参数 ----
    for (int i = 1; i < wargc; ++i) {
        const std::wstring arg = wargv[i];

        if (arg == L"-h" || arg == L"--help") {
            PrintUsage();
            ::LocalFree(wargv);
            return 0;
        }
        if (arg == L"--list-monitors") {
            listMonitors = true;
            continue;
        }
        if (arg == L"--probe-encoder") {
            probeEncoder = true;
            continue;
        }
        if (arg == L"--monitor") {
            if (i + 1 >= wargc) {
                std::printf("错误: 参数 --monitor 缺少取值\n");
                ::LocalFree(wargv);
                return 1;
            }
            ++i;
            options.monitorName = NormalizeMonitorName(wargv[i]);
            continue;
        }
        if (arg == L"--serial") {
            if (i + 1 >= wargc) {
                std::printf("错误: 参数 --serial 缺少取值\n");
                ::LocalFree(wargv);
                return 1;
            }
            ++i;
            options.deviceSerial = wargv[i];
            continue;
        }
        if (arg == L"--fps") {
            std::string value;
            if (!nextValue(i, &value) || !ParseUInt(value.c_str(), 1, 480, &options.fps)) {
                std::printf("错误: --fps 取值非法 (允许 1..480)\n");
                ::LocalFree(wargv);
                return 1;
            }
            continue;
        }
        if (arg == L"--bitrate") {
            std::string value;
            if (!nextValue(i, &value) ||
                !ParseBitrate(value.c_str(), &options.bitrateBps)) {
                std::printf("错误: --bitrate 取值非法 (示例: 8000000 / 8000k / 8m)\n");
                ::LocalFree(wargv);
                return 1;
            }
            continue;
        }
        if (arg == L"--codec") {
            if (i + 1 >= wargc) {
                std::printf("错误: 参数 --codec 缺少取值\n");
                ::LocalFree(wargv);
                return 1;
            }
            ++i;
            const std::wstring codec = wargv[i];
            if (codec == L"auto") {
                options.codec = uss::app::CodecPreference::Auto;
            } else if (codec == L"h265" || codec == L"hevc") {
                options.codec = uss::app::CodecPreference::H265;
            } else if (codec == L"h264" || codec == L"avc") {
                options.codec = uss::app::CodecPreference::H264;
            } else {
                std::printf("错误: --codec 取值非法 (auto / h265 / h264)\n");
                ::LocalFree(wargv);
                return 1;
            }
            continue;
        }
        if (arg == L"--encoder") {
            std::string value;
            if (!nextValue(i, &value)) {
                std::printf("错误: --encoder 缺少取值 (auto|nvenc|qsv)\n");
                ::LocalFree(wargv);
                return 1;
            }
            if (value == "auto") {
                options.encoderBackend = uss::encoder::Backend::Auto;
            } else if (value == "nvenc") {
                options.encoderBackend = uss::encoder::Backend::Nvenc;
            } else if (value == "qsv") {
                options.encoderBackend = uss::encoder::Backend::Qsv;
            } else {
                std::printf("错误: --encoder 取值非法 (允许 auto|nvenc|qsv)\n");
                ::LocalFree(wargv);
                return 1;
            }
            continue;
        }
        if (arg == L"--preset") {
            std::string value;
            if (!nextValue(i, &value) ||
                !ParseUInt(value.c_str(), 1, 4, &options.presetLevel)) {
                std::printf("错误: --preset 取值非法 (允许 1..4)\n");
                ::LocalFree(wargv);
                return 1;
            }
            continue;
        }
        if (arg == L"--cursor") {
            // 把鼠标指针合成进视频帧 (与画面严格同帧)
            options.cursorOverlay = true;
            continue;
        }
        if (arg == L"--fill-mode") {
            std::string value;
            if (!nextValue(i, &value)) {
                std::printf("错误: --fill-mode 缺少取值\n");
                ::LocalFree(wargv);
                return 1;
            }
            if (value == "fill" || value == "fillmode" || value == "1") {
                options.fillMode = 1;
            } else if (value == "fit" || value == "0") {
                options.fillMode = 0;
            } else {
                std::printf("错误: --fill-mode 取值非法 (fill / fit)\n");
                ::LocalFree(wargv);
                return 1;
            }
            continue;
        }
        if (arg == L"--gop") {
            std::string value;
            if (!nextValue(i, &value) ||
                !ParseUInt(value.c_str(), 1, 3600, &options.gopLength)) {
                std::printf("错误: --gop 取值非法 (允许 1..3600)\n");
                ::LocalFree(wargv);
                return 1;
            }
            options.gopLengthExplicit = true;
            continue;
        }

        std::printf("错误: 未知参数 \"%s\"\n\n", uss::app::ToUtf8(arg).c_str());
        PrintUsage();
        ::LocalFree(wargv);
        return 1;
    }

    // ---- --list-monitors: 列出显示器后退出 ----
    if (listMonitors) {
        ListMonitors();
        ::LocalFree(wargv);
        return 0;
    }

    // 编码器预检 (控制软件 GUI 用): 输出 KEY=VALUE 后退出。
    // 带 --monitor 时做深探测 (真实初始化编码器, 可探出跨卡)
    if (probeEncoder) {
        const int rc = ProbeEncoder(options.encoderBackend, options.monitorName);
        ::LocalFree(wargv);
        return rc;
    }

    // ---- 校验目标显示器 ----
    if (!options.monitorName.empty() && !ValidateMonitor(options.monitorName)) {
        ::LocalFree(wargv);
        return 1;
    }

    // ---- 打印启动配置 ----
    uss::app::LogInfo("USB Second Screen PC 端启动");
    uss::app::LogInfo("  目标显示器: %s",
                      options.monitorName.empty()
                          ? "主显示器"
                          : uss::app::ToUtf8(options.monitorName).c_str());
    uss::app::LogInfo("  目标帧率: %u fps", options.fps);
    uss::app::LogInfo("  目标码率: %.2f Mbps (CBR)",
                      static_cast<double>(options.bitrateBps) / 1000000.0);
    uss::app::LogInfo("  编码偏好: %s",
                      options.codec == uss::app::CodecPreference::H264
                          ? "H.264"
                          : (options.codec == uss::app::CodecPreference::H265 ? "H.265"
                                                                            : "自动 (优先 H.265)"));
    uss::app::LogInfo("  编码预设: P%u, IDR 间隔: %u 帧", options.presetLevel,
                      options.gopLength);
    uss::app::LogInfo("  编码后端: %s",
                      options.encoderBackend == uss::encoder::Backend::Nvenc
                          ? "NVENC (强制)"
                          : (options.encoderBackend == uss::encoder::Backend::Qsv
                                 ? "QSV (强制)"
                                 : "AUTO (先 NVENC 后 QSV)"));

    // NVENC 运行时可用性提前提示 (仅 Auto/Nvenc 模式; 详细错误由会话初始化给出)
    if (options.encoderBackend != uss::encoder::Backend::Qsv &&
        !uss::encoder::NvencBackend::IsRuntimeAvailable()) {
        if (options.encoderBackend == uss::encoder::Backend::Nvenc) {
            uss::app::LogError("未检测到 NVENC 运行时 (NvEncodeAPI64.dll), 无法开始编码");
            uss::app::LogError("请安装 NVIDIA 显卡驱动 (需要 GTX 10 系列及以上)");
            ::LocalFree(wargv);
            return 1;
        }
        uss::app::LogWarn("NVENC 不可用, 将尝试 QSV (Media Foundation) 后端");
    }

    ::LocalFree(wargv);

    // ---- 注册 Ctrl+C 处理器 ----
    uss::app::Session session;
    g_session.store(&session);
    if (!::SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE)) {
        uss::app::LogWarn("注册控制台中断处理器失败, Ctrl+C 将无法优雅退出");
    }

    // ---- 启动会话 ----
    std::string error;
    if (!session.start(options, &error)) {
        uss::app::LogError("会话启动失败: %s", error.c_str());
        g_session.store(nullptr);
        return 1;
    }

    // ---- 主循环 (阻塞, 直到 Ctrl+C / 对端 DISCONNECT / 致命错误) ----
    const int exitCode = session.run();
    g_session.store(nullptr);

    uss::app::LogInfo("程序退出 (退出码 %d)", exitCode);
    return exitCode;
}
