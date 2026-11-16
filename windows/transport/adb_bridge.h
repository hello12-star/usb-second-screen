/**
 * USB Second Screen - ADB 反向隧道桥 (AdbBridge)
 *
 * 背景: AOA (Android Open Accessory) 方案在部分设备/机型上不稳定 (设备重枚举失败、
 * 厂商 ROM 拦截 AOA 切换). 本模块改用 Android 官方调试通道 ADB 做传输隧道:
 *
 *   Windows 监听 127.0.0.1:27183 (视频) / 127.0.0.1:27184 (控制)
 *        ↓  Windows 执行: adb reverse tcp:27183 tcp:27183
 *        ↓                adb reverse tcp:27184 tcp:27184
 *   Android 连接自己的 127.0.0.1:27183 / 127.0.0.1:27184
 *        ↓  adb server 把流量经 USB 线转发到 Windows
 *
 * 全程只走 USB 数据线 + 本机回环地址: 不经过局域网, 不需要两端在同一 WiFi,
 * 也不需要设备 root. 前提是设备已开启 "USB 调试" 并在电脑上授权过。
 *
 * 关键事实:
 *   - `adb reverse` 建立的映射保存在 **adb server 进程** 中, 一旦设备重新插拔、
 *     授权被撤销或 adb server 重启, 映射就会失效, 必须重新执行本类的 setup()。
 *     因此调用方 (TcpTransport) 每次重连都要重新调用 setup(), 而不是只做一次。
 *   - 本类内部一律用 CreateProcessW + 匿名管道捕获输出 (不使用 system(),
 *     因为 system() 会弹出控制台窗口、无法捕获输出、也无法拿到退出码)。
 *
 * 线程模型: 本类自身不做同步, 与 AoaHost 一致 —— 所有成员函数必须在同一线程
 *          串行调用。TcpTransport 通过 "先 join worker 再 teardown" 保证这点。
 */

#pragma once

#if !defined(_WIN32)
#  error "uss::transport 仅支持 Windows 平台 (AdbBridge 依赖 CreateProcessW)"
#endif

// 目标系统: Windows 7+ (GetTickCount64 等 API 需要 _WIN32_WINNT >= 0x0600)。
// 必须在任何 Windows 头文件被包含之前定义, 因此放在头文件最前面;
// 与 aoa_host.h 保持一致, 用 #ifndef 保护以免与上层 (session.h 的 0x0A00) 冲突。
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0601
#endif

#include <cstdint>
#include <string>
#include <vector>

namespace uss {
namespace transport {

class AdbBridge {
public:
    // 隧道配置
    struct Config {
        std::wstring adbPath;       // adb.exe 完整路径; 空 = 自动查找 (见 LocateAdb)
        uint16_t videoPort = 27183;   // 视频通道: Windows 监听端口 = Android 连接端口
        uint16_t controlPort = 27184; // 控制通道: 同上
        std::wstring deviceSerial;  // 目标设备序列号; 空 = 取 adb devices 的第一个在线设备
    };

    // 一次 adb 命令的执行结果
    struct CommandResult {
        bool started = false;   // 进程是否成功创建
        uint32_t exitCode = 1;  // 进程退出码 (未启动时为 1)
        std::string output;     // stdout + stderr 合并文本
        std::string error;      // 启动/等待/超时等失败原因 (仅失败时非空)
    };

    AdbBridge();
    ~AdbBridge();

    AdbBridge(const AdbBridge&) = delete;
    AdbBridge& operator=(const AdbBridge&) = delete;

    // ---------- 静态工具 ----------

    // 查找 adb.exe, 依次尝试:
    //   1) 环境变量 ADB_PATH (可指向 adb.exe 或 platform-tools 目录)
    //   2) %LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe (Android Studio 默认位置)
    //   3) %ProgramFiles% / %ProgramFiles(x86)% / %ProgramW6432% 下的常见安装位置
    //   4) 在 PATH 中搜索 adb.exe
    static bool LocateAdb(std::wstring* outPath, std::string* error);

    // 列出在线设备序列号 (解析 `adb devices`, 只收录状态为 device 的设备)
    // 注意: 设备列表为空不算失败 (返回 true + 空列表), 便于调用方给出准确提示
    static bool ListDevices(const std::wstring& adbPath,
                            std::vector<std::string>* serials, std::string* error);

    // 执行一条 adb 命令并捕获输出。
    // 实现要点: CreateProcessW + CreatePipe 重定向 stdout/stderr; 先读完管道再等进程
    // 退出 (用 PeekNamedPipe 轮询, 避免 "子进程输出塞满管道而父进程在等待" 的死锁)。
    // 返回 true 表示进程正常退出且退出码为 0。
    static bool runCommand(const std::wstring& adbPath,
                           const std::vector<std::wstring>& args,
                           uint32_t timeoutMs, CommandResult* result);

    // ---------- 隧道生命周期 ----------

    // 建立 reverse 映射: 定位 adb -> 选择设备 -> 两条 adb reverse tcp:X tcp:X
    // 幂等: 内部先 teardown() 清掉可能残留的旧映射
    bool setup(const Config& cfg, std::string* error);

    // 移除 reverse 映射 (尽力而为: 设备已拔出时 adb 会失败, 忽略错误)
    void teardown();

    // 检查设备是否仍在线 (adb get-state == device), 可用于心跳/诊断
    bool isDeviceAlive();

    // ---------- 只读访问器 ----------
    const std::wstring& adbPath() const { return adbPath_; }
    const std::string& deviceSerial() const { return serial_; }
    bool isSetup() const { return setupDone_; }
    const Config& config() const { return cfg_; }

private:
    // 添加 / 移除单条 reverse 映射 (内部使用, 失败时填充 error)
    bool addReverse(uint16_t port, std::string* error);
    void removeReverse(uint16_t port);

    Config cfg_{};
    std::wstring adbPath_;  // 已定位的 adb.exe 路径
    std::string serial_;    // 已选定的设备序列号 (UTF-8)
    bool setupDone_ = false;
    // 两条映射各自的建立状态: teardown() 只清理确实建立过的, 避免无谓的 adb 调用
    bool videoReversed_ = false;
    bool controlReversed_ = false;
};

} // namespace transport
} // namespace uss
