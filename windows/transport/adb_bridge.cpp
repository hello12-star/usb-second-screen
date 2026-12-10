/**
 * USB Second Screen - ADB 反向隧道桥实现 (架构说明见 adb_bridge.h)
 *
 * 进程执行策略:
 *   - 一律 CreateProcessW + 匿名管道, 不用 system() (会弹控制台窗口, 且拿不到
 *     输出与退出码, 无法区分 "设备未授权" 与 "adb 不在" 这类关键失败原因)
 *   - 子进程 stdout / stderr 重定向到同一个管道写端, 输出顺序与终端一致
 *   - 读管道用 PeekNamedPipe 轮询 + WaitForSingleObject(子进程, 50ms):
 *     边等边读, 既不会因为输出塞满管道而死锁, 也能在超时后强制结束子进程
 *
 * adb reverse 的语义:
 *   `adb reverse tcp:<设备端口> tcp:<主机端口>` —— 第一个参数是设备侧监听端口,
 *   第二个是主机侧被连接端口。本项目两端同号 (27183 / 27184), 且顺序必须是
 *   "Windows 先 listen -> 再 adb reverse -> Android 再 connect"。
 *
 * adb reverse 的失效场景 (为什么每次重连都要重新 setup):
 *   映射保存在 adb server 进程与设备侧 adbd 中, 设备重新插拔、授权被撤销、
 *   adb server 重启 (adb kill-server) 都会让映射消失。
 */

#include "adb_bridge.h"

#include <algorithm>
#include <cctype>
#include <vector>

// Win32: CreateProcessW / 管道 / 环境变量 / 文件属性
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>

namespace uss {
namespace transport {

namespace {

// 单条 adb 命令默认超时: 首次执行会拉起 adb server, 需要留出余量
constexpr uint32_t kDefaultCommandTimeoutMs = 15000;
// 清理类命令 (reverse --remove) 用短超时, 失败无所谓
constexpr uint32_t kCleanupCommandTimeoutMs = 5000;
// 捕获输出上限: 正常 adb 输出只有几十字节, 防止异常输出吃光内存
constexpr size_t kMaxCaptureBytes = 256 * 1024;

// 调试日志 (OutputDebugStringA), 风格与 usb_transport.cpp 保持一致。
// 只提供 std::string 版本: 字符串字面量会自动构造临时 std::string, 两种写法都可用。
void logLine(const std::string& text) {
    ::OutputDebugStringA("[uss::adb] ");
    ::OutputDebugStringA(text.c_str());
    ::OutputDebugStringA("\n");
}

// ---------- 字符串转换 ----------

// UTF-16 -> UTF-8 (adb 输出是 UTF-8 / ASCII)
std::string toUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                             static_cast<int>(text.size()), nullptr, 0,
                                             nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                          out.data(), length, nullptr, nullptr);
    return out;
}

// UTF-8 -> UTF-16 (设备序列号在 Config 里是 wstring, 在 adb 参数里是 UTF-16,
// 内部统一用 UTF-8 std::string 保存, 便于与 adb devices 的输出比较)
std::wstring fromUtf8(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                             static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring out(static_cast<size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                          out.data(), length);
    return out;
}

// 去除首尾空白 (空格 / 制表 / 回车 / 换行)
std::string trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// 宽字符版本的去空白 (PATH 等环境变量里可能混入空格)
std::wstring trimWide(const std::wstring& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == L' ' || text[begin] == L'\t' ||
                           text[begin] == L'\r' || text[begin] == L'\n')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == L' ' || text[end - 1] == L'\t' ||
                           text[end - 1] == L'\r' || text[end - 1] == L'\n')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// 读取环境变量; 不存在/为空返回 false
bool readEnv(const wchar_t* name, std::wstring* value) {
    value->clear();
    const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1) {
        return false;  // 不存在, 或长度为 0
    }
    std::vector<wchar_t> buffer(static_cast<size_t>(needed), L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), needed);
    if (written == 0 || written >= needed) {
        return false;
    }
    value->assign(buffer.data(), static_cast<size_t>(written));
    return true;
}

// 是否为已存在的普通文件
bool fileExists(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// 是否为已存在的目录
bool dirExists(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// 去掉路径尾部反斜杠 (环境变量常带尾斜杠, 如 ProgramFiles)
std::wstring stripTrailingSlash(std::wstring path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    return path;
}

// 拼接路径 (自动补反斜杠)
std::wstring joinPath(const std::wstring& dir, const wchar_t* name) {
    if (dir.empty()) {
        return std::wstring();
    }
    std::wstring out = dir;
    if (out.back() != L'\\' && out.back() != L'/') {
        out.push_back(L'\\');
    }
    out += name;
    return out;
}

// 路径比较 (Windows 路径大小写不敏感)。
// 不用 CompareStringOrdinal: 它在 WIN32_LEAN_AND_MEAN 下需要额外包含 winnls.h,
// 这里手写 ASCII 折叠已足够 (路径比较只需避免重复候选).
bool samePath(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca - L'A' + L'a');
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb - L'A' + L'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

// 候选路径去重追加
void pushCandidate(std::vector<std::wstring>* list, const std::wstring& path) {
    if (path.empty()) {
        return;
    }
    for (const std::wstring& existing : *list) {
        if (samePath(existing, path)) {
            return;
        }
    }
    list->push_back(path);
}

// 按 Windows 命令行解析规则追加一个参数 (必要时加引号 + 转义内部引号)
// 规则: 含空格/制表/引号的参数用双引号包裹; 引号前的反斜杠数量需翻倍,
//       引号本身写作 \" (即 "2n 个反斜杠 + 引号" -> 2n+1 个反斜杠 + 引号)
void appendQuotedArg(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) {
        cmd.push_back(L' ');
    }
    const bool needQuote =
        arg.empty() || arg.find_first_of(L" \t\n\v\"") != std::wstring::npos;
    if (!needQuote) {
        cmd += arg;
        return;
    }
    cmd.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            cmd.append(backslashes * 2 + 1, L'\\');
            cmd.push_back(L'"');
            backslashes = 0;
            continue;
        }
        if (backslashes > 0) {
            cmd.append(backslashes, L'\\');
            backslashes = 0;
        }
        cmd.push_back(ch);
    }
    if (backslashes > 0) {
        cmd.append(backslashes * 2, L'\\');  // 收尾反斜杠紧邻结束引号, 需翻倍
    }
    cmd.push_back(L'"');
}

// 从 `adb devices` 输出中提取 "已就绪" 设备的序列号。
// 输出样例 (行尾可能带 \r\n, 末尾通常有一行空行):
//   List of devices attached
//   R58M12345\tdevice
//   emulator-5554\tdevice
//   0123456789\tunauthorized
//   ABCDEF\toffline
// 只收录状态恰好为 device 的条目; unauthorized / offline / no permissions 全部跳过,
// 由上层给出 "未授权" 之类的准确提示。
std::vector<std::string> parseDevicesOutput(const std::string& output) {
    std::vector<std::string> serials;
    size_t pos = 0;
    while (pos < output.size()) {
        const size_t lineEnd = output.find('\n', pos);
        const std::string line =
            trim(output.substr(pos, lineEnd == std::string::npos ? std::string::npos
                                                                : lineEnd - pos));
        pos = (lineEnd == std::string::npos) ? output.size() : lineEnd + 1;
        if (line.empty()) {
            continue;
        }
        // 跳过标题行与 adb server 启动提示
        if (line.rfind("List of devices attached", 0) == 0 ||
            line.rfind("* daemon", 0) == 0 || line.rfind("adb server", 0) == 0) {
            continue;
        }
        // 形如 "序列号<TAB>状态"; 部分 adb 版本用空格分隔, 两种都接受
        const size_t sep = line.find_first_of(" \t");
        if (sep == std::string::npos) {
            continue;
        }
        const std::string serial = trim(line.substr(0, sep));
        const std::string state = trim(line.substr(sep + 1));
        if (serial.empty()) {
            continue;
        }
        // 只接受就绪状态。状态字段可能是纯 "device", 也可能附带附加信息
        // (某些 adb 版本/参数会输出 "device product:... model:... device:...")。
        // 必须排除 "devices" 这类前缀相同但语义不同的词 (标题行已前置过滤, 这里再兜一层)。
        if (state.rfind("device", 0) != 0) {
            continue;
        }
        if (state.size() > 6 && state[6] != ' ' && state[6] != '\t') {
            continue;  // 例如 "devices", 不是有效状态
        }
        serials.push_back(serial);
    }
    return serials;
}

// 把序列号列表拼成 ", " 分隔的字符串 (错误提示用)
std::string joinSerials(const std::vector<std::string>& serials) {
    std::string joined;
    for (const std::string& serial : serials) {
        if (!joined.empty()) {
            joined += ", ";
        }
        joined += serial;
    }
    return joined;
}

} // namespace

// ==================== 构造 / 析构 ====================

AdbBridge::AdbBridge() = default;

AdbBridge::~AdbBridge() {
    teardown();  // 尽力清理, 幂等
}

// ==================== adb.exe 定位 ====================

bool AdbBridge::LocateAdb(std::wstring* outPath, std::string* error) {
    if (outPath == nullptr) {
        if (error != nullptr) {
            *error = "LocateAdb: outPath 为空";
        }
        return false;
    }
    outPath->clear();

    // 候选路径按优先级收集 (pushCandidate 内部做大小写不敏感去重)
    std::vector<std::wstring> candidates;

    // 1) 环境变量 ADB_PATH: 可能指向 adb.exe, 也可能指向 platform-tools 目录
    std::wstring envValue;
    if (readEnv(L"ADB_PATH", &envValue)) {
        const std::wstring value = stripTrailingSlash(envValue);
        if (fileExists(value)) {
            pushCandidate(&candidates, value);
        } else if (dirExists(value)) {
            pushCandidate(&candidates, joinPath(value, L"adb.exe"));
        }
    }

    // 2) %LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe (Android Studio 默认位置)
    std::wstring localAppData;
    if (readEnv(L"LOCALAPPDATA", &localAppData)) {
        pushCandidate(&candidates,
                      joinPath(joinPath(stripTrailingSlash(localAppData), L"Android"),
                               L"Sdk\\platform-tools\\adb.exe"));
    }

    // 3) Program Files 下常见的独立安装位置
    const wchar_t* const programEnvs[] = {L"ProgramFiles", L"ProgramFiles(x86)",
                                          L"ProgramW6432"};
    for (const wchar_t* envName : programEnvs) {
        std::wstring dir;
        if (!readEnv(envName, &dir)) {
            continue;
        }
        dir = stripTrailingSlash(dir);
        pushCandidate(&candidates,
                      joinPath(dir, L"Android\\Android Studio\\platform-tools\\adb.exe"));
        pushCandidate(&candidates, joinPath(dir, L"Android\\platform-tools\\adb.exe"));
        pushCandidate(&candidates, joinPath(dir, L"adb\\adb.exe"));
    }

    // 4) PATH 中的每个目录
    std::wstring pathEnv;
    if (readEnv(L"PATH", &pathEnv)) {
        size_t begin = 0;
        while (begin <= pathEnv.size()) {
            const size_t end = pathEnv.find(L';', begin);
            std::wstring dir = pathEnv.substr(
                begin, end == std::wstring::npos ? std::wstring::npos : end - begin);
            dir = stripTrailingSlash(trimWide(dir));
            // 去掉包裹的引号 (部分安装器会写成 "C:\...\platform-tools")
            if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') {
                dir = dir.substr(1, dir.size() - 2);
            }
            if (!dir.empty()) {
                pushCandidate(&candidates, joinPath(dir, L"adb.exe"));
            }
            if (end == std::wstring::npos) {
                break;
            }
            begin = end + 1;
        }
    }

    // 按优先级逐个检查
    for (const std::wstring& candidate : candidates) {
        if (fileExists(candidate)) {
            *outPath = candidate;
            logLine("已找到 adb.exe: " + toUtf8(candidate));
            return true;
        }
    }

    if (error != nullptr) {
        *error =
            "未找到 adb.exe。请安装 Android SDK Platform-Tools 并开启设备 USB 调试, "
            "或用环境变量 ADB_PATH 指向 adb.exe (也可以是它所在的 platform-tools 目录)";
    }
    return false;
}

// ==================== 进程执行 (CreateProcessW + 管道) ====================

bool AdbBridge::runCommand(const std::wstring& adbPath,
                           const std::vector<std::wstring>& args, uint32_t timeoutMs,
                           CommandResult* result) {
    CommandResult local;
    CommandResult* out = (result != nullptr) ? result : &local;
    *out = CommandResult();

    if (adbPath.empty() || !fileExists(adbPath)) {
        out->error = "adb.exe 路径无效或文件不存在: " + toUtf8(adbPath);
        return false;
    }

    // ---- 组装命令行: 首项是可执行文件路径, 其后是各参数 ----
    std::wstring commandLine;
    appendQuotedArg(commandLine, adbPath);
    for (const std::wstring& arg : args) {
        appendQuotedArg(commandLine, arg);
    }
    // CreateProcessW 要求 lpCommandLine 指向可写缓冲区, 故拷入 vector<wchar_t>
    std::vector<wchar_t> cmdBuffer(commandLine.begin(), commandLine.end());
    cmdBuffer.push_back(L'\0');

    // ---- 输出重定向管道 ----
    // 子进程继承写端, 父进程保留读端; 父进程在 CreateProcessW 之后必须立刻关闭
    // 自己的写端副本, 否则管道永远等不到 EOF。
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE readPipe = INVALID_HANDLE_VALUE;
    HANDLE writePipe = INVALID_HANDLE_VALUE;
    if (::CreatePipe(&readPipe, &writePipe, &sa, 0) == FALSE) {
        out->error = "CreatePipe 失败 (错误码 " + std::to_string(::GetLastError()) + ")";
        return false;
    }
    // 读端仅属于父进程: 清掉继承位, 否则子进程也持有读端, 管道不会 EOF
    if (::SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0) == FALSE) {
        out->error = "SetHandleInformation 失败 (错误码 " +
                     std::to_string(::GetLastError()) + ")";
        ::CloseHandle(readPipe);
        ::CloseHandle(writePipe);
        return false;
    }

    // stdin 用 NUL 设备: STARTF_USESTDHANDLES 要求三个句柄都有效且可继承
    HANDLE nulInput = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    &sa, OPEN_EXISTING, 0, nullptr);

    // ---- 启动进程 ----
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;   // 不弹出子进程窗口
    startup.hStdOutput = writePipe;  // stdout -> 管道
    startup.hStdError = writePipe;   // stderr -> 同一管道 (保持输出顺序)
    startup.hStdInput = nulInput;    // adb 不读 stdin

    PROCESS_INFORMATION process{};
    // CREATE_NO_WINDOW: 控制台程序不分配新控制台, 避免闪黑框
    const BOOL created = ::CreateProcessW(
        nullptr,          // lpApplicationName: 由命令行首项解析 (支持 PATH 相对名)
        cmdBuffer.data(), // lpCommandLine
        nullptr,          // lpProcessAttributes
        nullptr,          // lpThreadAttributes
        TRUE,             // bInheritHandles: 需要继承管道写端
        CREATE_NO_WINDOW,
        nullptr,          // lpEnvironment: 继承父进程环境
        nullptr,          // lpCurrentDirectory: 继承父进程目录
        &startup, &process);

    // 父进程的写端副本与 NUL 句柄用完即关
    ::CloseHandle(writePipe);
    writePipe = INVALID_HANDLE_VALUE;
    if (nulInput != INVALID_HANDLE_VALUE) {
        ::CloseHandle(nulInput);
        nulInput = INVALID_HANDLE_VALUE;
    }

    if (created == FALSE) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(readPipe);
        out->error = "启动 adb 进程失败 (错误码 " + std::to_string(err) + "): " +
                     toUtf8(adbPath);
        return false;
    }
    out->started = true;
    if (process.hThread != nullptr) {
        ::CloseHandle(process.hThread);
        process.hThread = nullptr;
    }

    // ---- 边读边等: 先读管道再判断退出状态, 避免 "输出塞满管道 -> 死锁" ----
    const uint32_t effectiveTimeout = (timeoutMs == 0) ? kDefaultCommandTimeoutMs : timeoutMs;
    const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(effectiveTimeout);
    bool timedOut = false;
    std::string buffer;

    // 非阻塞排空当前可读数据
    auto drainAvailable = [&readPipe, &buffer]() {
        for (;;) {
            DWORD available = 0;
            if (::PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                return;  // 管道已断开 (子进程已退出并关闭写端)
            }
            if (available == 0) {
                return;
            }
            char chunk[4096];
            const DWORD want = (available < sizeof(chunk)) ? available
                                                           : static_cast<DWORD>(sizeof(chunk));
            DWORD read = 0;
            if (::ReadFile(readPipe, chunk, want, &read, nullptr) == FALSE || read == 0) {
                return;
            }
            if (buffer.size() < kMaxCaptureBytes) {
                buffer.append(chunk, read);
            }
        }
    };

    for (;;) {
        drainAvailable();
        const DWORD waitResult = ::WaitForSingleObject(process.hProcess, 50);
        if (waitResult == WAIT_OBJECT_0) {
            break;  // 进程已退出
        }
        if (::GetTickCount64() >= deadline) {
            timedOut = true;
            break;
        }
    }

    if (timedOut) {
        // 超时: 强制结束, 避免 adb 卡死拖住重连流程
        ::TerminateProcess(process.hProcess, 1);
        ::WaitForSingleObject(process.hProcess, 2000);
    } else {
        // 进程已退出: 把管道残余数据读干 (写端关闭后 ReadFile 返回 FALSE)
        for (;;) {
            char chunk[4096];
            DWORD read = 0;
            if (::ReadFile(readPipe, chunk, static_cast<DWORD>(sizeof(chunk)), &read, nullptr) ==
                    FALSE ||
                read == 0) {
                break;
            }
            if (buffer.size() < kMaxCaptureBytes) {
                buffer.append(chunk, read);
            }
        }
    }

    DWORD exitCode = 1;
    if (::GetExitCodeProcess(process.hProcess, &exitCode) == FALSE) {
        exitCode = 1;
    }
    ::CloseHandle(process.hProcess);
    ::CloseHandle(readPipe);

    out->exitCode = exitCode;
    out->output = buffer;

    if (timedOut) {
        out->error = "adb 命令超时 (" + std::to_string(effectiveTimeout) + " ms)";
        return false;
    }
    if (exitCode != 0) {
        const std::string detail = trim(buffer);
        out->error = "adb 命令失败 (退出码 " + std::to_string(exitCode) + ")" +
                     (detail.empty() ? std::string() : (": " + detail));
        return false;
    }
    return true;
}

// ==================== 设备列表 ====================

bool AdbBridge::ListDevices(const std::wstring& adbPath,
                            std::vector<std::string>* serials, std::string* error) {
    if (serials == nullptr) {
        if (error != nullptr) {
            *error = "ListDevices: serials 为空";
        }
        return false;
    }
    serials->clear();

    CommandResult result;
    if (!runCommand(adbPath, {L"devices"}, kDefaultCommandTimeoutMs, &result)) {
        if (error != nullptr) {
            *error = result.error.empty() ? "执行 adb devices 失败" : result.error;
        }
        return false;
    }
    *serials = parseDevicesOutput(result.output);
    return true;  // 空列表也算成功, 由调用方判断 "无已授权设备"
}

// ==================== reverse 映射 ====================

bool AdbBridge::addReverse(uint16_t port, std::string* error) {
    // `adb reverse tcp:<port> tcp:<port>`: 设备侧监听 port, 转发到主机 port
    const std::wstring spec = L"tcp:" + std::to_wstring(port);
    std::vector<std::wstring> args;
    if (!serial_.empty()) {
        args.push_back(L"-s");  // 指定设备, 多设备环境避免歧义
        args.push_back(fromUtf8(serial_));
    }
    args.push_back(L"reverse");
    args.push_back(spec);
    args.push_back(spec);

    CommandResult result;
    if (!runCommand(adbPath_, args, kDefaultCommandTimeoutMs, &result)) {
        // adb 客户端在 daemon 冷启动时不等待就绪, reverse 会直接以退出码 1 失败
        // (实测 kill adb 后每次重试都是这个原因, 与 adb.log 无关)。start-server 会
        // 阻塞到 daemon 可用, 故失败后先拉起 daemon 再重试一次。
        CommandResult serverResult;
        if (runCommand(adbPath_, {L"start-server"}, kDefaultCommandTimeoutMs, &serverResult)) {
            CommandResult retry;
            if (runCommand(adbPath_, args, kDefaultCommandTimeoutMs, &retry)) {
                logLine("reverse 映射已建立 (daemon 拉起后重试): tcp:" + std::to_string(port));
                return true;
            }
            result = retry;
        }
        if (error != nullptr) {
            *error = "建立 reverse 映射 tcp:" + std::to_string(port) + " 失败: " +
                     (result.error.empty() ? std::string("未知错误") : result.error);
        }
        return false;
    }
    logLine("reverse 映射已建立: tcp:" + std::to_string(port));
    return true;
}

void AdbBridge::removeReverse(uint16_t port) {
    const std::wstring spec = L"tcp:" + std::to_wstring(port);
    std::vector<std::wstring> args;
    if (!serial_.empty()) {
        args.push_back(L"-s");
        args.push_back(fromUtf8(serial_));
    }
    args.push_back(L"reverse");
    args.push_back(L"--remove");
    args.push_back(spec);

    // 清理失败无需上报 (设备已拔出 / 映射本就不存在都会失败)
    CommandResult result;
    if (!runCommand(adbPath_, args, kCleanupCommandTimeoutMs, &result)) {
        logLine("移除 reverse 映射失败 (已忽略): tcp:" + std::to_string(port));
        return;
    }
    logLine("reverse 映射已移除: tcp:" + std::to_string(port));
}

// ==================== 隧道生命周期 ====================

bool AdbBridge::setup(const Config& cfg, std::string* error) {
    // 幂等: 先清掉上一次可能残留的映射 (设备重连后旧映射已失效, 失败忽略)
    teardown();

    cfg_ = cfg;
    if (cfg_.videoPort == 0 || cfg_.controlPort == 0 ||
        cfg_.videoPort == cfg_.controlPort) {
        if (error != nullptr) {
            *error = "AdbBridge::Config 端口非法 (需要两个不同的非 0 端口)";
        }
        return false;
    }

    // ---- 1. 定位 adb.exe ----
    if (!cfg_.adbPath.empty()) {
        if (!fileExists(cfg_.adbPath)) {
            if (error != nullptr) {
                *error = "指定的 adb 路径不存在: " + toUtf8(cfg_.adbPath);
            }
            return false;
        }
        adbPath_ = cfg_.adbPath;
    } else if (!LocateAdb(&adbPath_, error)) {
        return false;
    }

    // ---- 2. 确认设备在线并选定序列号 ----
    // `adb devices` 会顺带拉起 adb server, 首次执行可能需要几秒
    std::vector<std::string> serials;
    std::string listError;
    if (!ListDevices(adbPath_, &serials, &listError)) {
        if (error != nullptr) {
            *error = listError;
        }
        return false;
    }
    if (serials.empty()) {
        if (error != nullptr) {
            *error =
                "adb 未发现已授权的在线设备。请确认: (1) 设备已开启 USB 调试, "
                "(2) 已在设备上点击 \"允许 USB 调试\" 授权本机, "
                "(3) 数据线支持数据传输 (不是仅充电线); "
                "可用 adb devices 自查 (unauthorized / offline 均不算在线)";
        }
        return false;
    }

    if (!cfg_.deviceSerial.empty()) {
        const std::string wanted = toUtf8(cfg_.deviceSerial);
        if (std::find(serials.begin(), serials.end(), wanted) == serials.end()) {
            if (error != nullptr) {
                *error = "指定的设备不在线: " + wanted + " (当前在线: " +
                         joinSerials(serials) + ")";
            }
            return false;
        }
        serial_ = wanted;
    } else {
        // 未指定: 取第一个在线设备 (多设备场景建议显式指定)
        serial_ = serials.front();
        if (serials.size() > 1) {
            logLine("检测到多个在线设备, 默认使用第一个: " + serial_ +
                    " (全部: " + joinSerials(serials) + ")");
        }
    }
    logLine("目标设备: " + serial_);

    // ---- 3. 建立两条 reverse 映射 ----
    // 调用约定: Windows 侧必须已经 listen (见 TcpTransport::connect 的顺序),
    // 否则 Android 侧连上后会被立刻拒绝。
    if (!addReverse(cfg_.videoPort, error)) {
        teardown();
        return false;
    }
    videoReversed_ = true;
    if (!addReverse(cfg_.controlPort, error)) {
        teardown();
        return false;
    }
    controlReversed_ = true;

    setupDone_ = true;
    return true;
}

void AdbBridge::teardown() {
    // 只移除确实建立过的映射, 避免首次 setup 就白发两条注定失败的 adb 命令
    if (!adbPath_.empty()) {
        if (videoReversed_) {
            removeReverse(cfg_.videoPort);
            videoReversed_ = false;
        }
        if (controlReversed_) {
            removeReverse(cfg_.controlPort);
            controlReversed_ = false;
        }
    }
    setupDone_ = false;
    serial_.clear();
}

// ==================== 存活检查 ====================

bool AdbBridge::isDeviceAlive() {
    if (adbPath_.empty()) {
        return false;
    }
    std::vector<std::wstring> args;
    if (!serial_.empty()) {
        args.push_back(L"-s");
        args.push_back(fromUtf8(serial_));
    }
    args.push_back(L"get-state");

    CommandResult result;
    if (!runCommand(adbPath_, args, kCleanupCommandTimeoutMs, &result)) {
        return false;
    }
    // 正常输出为 "device\n"; offline / unauthorized 时退出码非 0 或输出不同
    return trim(result.output).rfind("device", 0) == 0;
}

} // namespace transport
} // namespace uss
