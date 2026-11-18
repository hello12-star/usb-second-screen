// 独立测量: DXGI Desktop Duplication 每秒实际送出多少帧 (不编码、不传输)
// 目的: 区分 "采集环节上限" 与 "编码/传输环节上限"
#include <windows.h>
#include <dxgi1_2.h>
#include <d3d11.h>
#include <cstdio>
#include <chrono>
#include <vector>
#include <string>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

template <typename T>
class ComPtr {
public:
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    T** GetAddressOf() { return &p; }
    T* Get() const { return p; }
    T* operator->() const { return p; }
    void Reset() { if (p) { p->Release(); p = nullptr; } }
    bool As(REFIID iid, void** out) const {
        return p && SUCCEEDED(p->QueryInterface(iid, out));
    }
};

static int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int main(int argc, char** argv) {
    std::wstring target;
    if (argc > 1) {
        std::string s = argv[1];
        target.assign(s.begin(), s.end());
    }
    // 模拟每帧处理耗时 (毫秒): 验证「处理延迟是否导致 DXGI 侧丢帧」
    int simulateMs = 0;
    if (argc > 2) simulateMs = atoi(argv[2]);
    std::printf("模拟每帧处理耗时: %d ms\n", simulateMs);

    // 枚举所有输出
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(factory.GetAddressOf())))) {
        std::printf("CreateDXGIFactory1 失败\n");
        return 1;
    }

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC chosenDesc{};
    bool found = false;

    for (UINT ai = 0; factory->EnumAdapters1(ai, adapter.GetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++ai) {
        ComPtr<IDXGIOutput> out;
        for (UINT oi = 0; adapter->EnumOutputs(oi, out.GetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++oi) {
            DXGI_OUTPUT_DESC desc{};
            out->GetDesc(&desc);
            std::wstring name = desc.DeviceName;
            std::printf("输出: %ls  %ldx%ld attached=%d\n", name.c_str(),
                        desc.DesktopCoordinates.right - desc.DesktopCoordinates.left,
                        desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top,
                        desc.AttachedToDesktop);
            if (!found && (target.empty() || name == target)) {
                chosenDesc = desc;
                found = true;
                break;
            }
            out.Reset();
        }
        if (found) break;
        adapter.Reset();
    }

    if (!found) { std::printf("未找到目标输出\n"); return 1; }

    // 重新在正确适配器上取 output
    ComPtr<IDXGIFactory1> factory2;
    CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory2.GetAddressOf()));
    for (UINT ai = 0; factory2->EnumAdapters1(ai, adapter.GetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++ai) {
        for (UINT oi = 0; adapter->EnumOutputs(oi, output.GetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++oi) {
            DXGI_OUTPUT_DESC desc{};
            output->GetDesc(&desc);
            if (std::wstring(desc.DeviceName) == chosenDesc.DeviceName) goto gotOutput;
            output.Reset();
        }
        adapter.Reset();
    }
gotOutput:

    std::printf("\n目标: %ls\n", chosenDesc.DeviceName);

    // 创建 D3D11 设备
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL obtained;
    HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 2, D3D11_SDK_VERSION,
                                   device.GetAddressOf(), &obtained, ctx.GetAddressOf());
    if (FAILED(hr)) { std::printf("D3D11CreateDevice 失败 0x%08lX\n", (unsigned long)hr); return 1; }

    ComPtr<IDXGIOutput1> output1;
    if (!output.As(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(output1.GetAddressOf()))) {
        std::printf("IDXGIOutput1 失败\n");
        return 1;
    }

    ComPtr<IDXGIOutputDuplication> dup;
    hr = output1->DuplicateOutput(device.Get(), dup.GetAddressOf());
    if (FAILED(hr)) { std::printf("DuplicateOutput 失败 0x%08lX\n", (unsigned long)hr); return 1; }

    std::printf("\n开始测量 10 秒 (不编码/不传输, 纯采集)...\n");
    std::printf("%-8s %-10s %-12s %-12s\n", "窗口", "新帧数", "fps", "静态帧数");

    const int64_t startUs = NowUs();
    int64_t windowStartUs = startUs;
    int64_t lastPresent = -1;
    int windowNew = 0, windowStatic = 0, windowTotal = 0;
    int64_t totalNew = 0, totalStatic = 0, totalAll = 0;

    while (true) {
        const int64_t now = NowUs();
        if (now - startUs >= 10'000'000) break;

        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        hr = dup->AcquireNextFrame(100, &info, res.GetAddressOf());
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) { std::printf("AcquireNextFrame 失败 0x%08lX\n", (unsigned long)hr); break; }

        ++windowTotal;
        ++totalAll;

        const bool isStatic = (lastPresent >= 0 &&
                               info.LastPresentTime.QuadPart == lastPresent);
        if (isStatic) { ++windowStatic; ++totalStatic; }
        else { ++windowNew; ++totalNew; }
        lastPresent = info.LastPresentTime.QuadPart;

        res.Reset();
        dup->ReleaseFrame();

        // 模拟处理耗时: 放在 ReleaseFrame 之后, 等价于 uss_app "取到帧 -> 编码 -> 释放"
        // 的实际时序 (uss_app 是在编码完成后才 ReleaseFrame)
        if (simulateMs > 0) {
            ::Sleep(static_cast<DWORD>(simulateMs));
        }

        const int64_t elapsed = now - windowStartUs;
        if (elapsed >= 1'000'000) {
            const double sec = elapsed / 1e6;
            std::printf("%-8.1fs %-10d %-12.1f %-12d\n", (now - startUs) / 1e6,
                        windowNew, windowNew / sec, windowStatic);
            windowStartUs = now;
            windowNew = windowStatic = 0;
        }
    }

    std::printf("\n===== 汇总 =====\n");
    std::printf("总 AcquireNextFrame 成功次数: %lld\n", (long long)totalAll);
    std::printf("其中 新帧(LastPresentTime 变化): %lld (%.1f fps)\n", (long long)totalNew,
                totalNew / 10.0);
    std::printf("其中 静态帧(重复): %lld\n", (long long)totalStatic);

    dup->ReleaseFrame();
    return 0;
}
