/**
 * USB Second Screen - 编码器工厂实现
 *
 * 后端探测与选择逻辑 (v0.4 阶段一):
 *   Auto: 先 NVENC 后 QSV; Nvenc/Qsv: 仅探测指定后端。
 * 失败原因汇总为可读文本, 供会话层日志与未来控制软件 GUI 显示。
 */

#include "encoder.h"

#include "nvenc_encoder.h"
#include "vpl_backend.h"

#include <cstdio>

namespace uss {
namespace encoder {

namespace {

// NVENC 运行时探测: NvEncodeAPI64.dll 是否存在 (无驱动机器上快速失败)
bool NvencAvailable() {
    return NvencBackend::IsRuntimeAvailable();
}

} // namespace

const char* BackendName(Backend b) {
    switch (b) {
    case Backend::Nvenc:
        return "NVENC";
    case Backend::Qsv:
        return "QSV";
    case Backend::Auto:
    default:
        return "AUTO";
    }
}

bool IsBackendAvailable(Backend b, std::string* reason) {
    auto setReason = [&](const std::string& r) {
        if (reason) *reason = r;
    };

    if (b == Backend::Nvenc) {
        if (NvencAvailable()) return true;
        setReason("未找到 NvEncodeAPI64.dll (需要 NVIDIA 显卡及较新驱动)");
        return false;
    }
    if (b == Backend::Qsv) {
        std::string probeError;
        if (VplBackend::IsRuntimeAvailable(&probeError)) return true;
        setReason(probeError);
        return false;
    }

    // Auto: 任一后端可用即可 (实际选择顺序与 CreateEncoder 一致: NVENC 优先)
    std::string nvencReason;
    if (NvencAvailable()) return true;
    nvencReason = "NVENC: 未找到 NvEncodeAPI64.dll (需要 NVIDIA 显卡及较新驱动)";
    std::string qsvReason;
    std::string probeError;
    if (VplBackend::IsRuntimeAvailable(&probeError)) return true;
    qsvReason = "QSV: " + probeError;
    setReason("无可用编码后端 [AUTO] (" + nvencReason + "; " + qsvReason + ")");
    return false;
}

CreateResult CreateEncoder(Backend choice, const EncoderConfig& config, ID3D11Device* device) {
    CreateResult result;

    auto tryNvenc = [&]() -> bool {
        if (!NvencAvailable()) {
            result.failReason =
                "NVENC 不可用: 未找到 NvEncodeAPI64.dll (需要 NVIDIA 显卡及较新驱动)";
            return false;
        }
        auto enc = std::make_unique<NvencBackend>();
        if (!enc->Initialize(config, device)) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), " (NVENCSTATUS=%d)",
                          static_cast<int>(enc->GetLastStatus()));
            result.failReason = std::string("NVENC 编码器初始化失败") + buf;
            return false;
        }
        result.encoder = std::move(enc);
        result.backendName = "NVENC";
        return true;
    };

    auto tryQsv = [&]() -> bool {
        // QSV 后端 (阶段一后续提交): 先探测硬件编码 MFT 是否存在
        std::string probeError;
        if (!VplBackend::IsRuntimeAvailable(&probeError)) {
            result.failReason = "QSV 不可用: " + probeError;
            return false;
        }
        auto enc = std::make_unique<VplBackend>();
        if (!enc->Initialize(config, device)) {
            result.failReason =
                std::string("QSV 编码器初始化失败: ") + enc->GetLastErrorText();
            return false;
        }
        result.encoder = std::move(enc);
        result.backendName = "QSV";
        return true;
    };

    if (choice == Backend::Nvenc) {
        tryNvenc();
        return result;
    }
    if (choice == Backend::Qsv) {
        tryQsv();
        return result;
    }

    // Auto: NVENC 优先 (独显编码性能普遍更好), 失败再试 QSV
    const std::string nvencReason =
        NvencAvailable() ? "" : "未找到 NvEncodeAPI64.dll";
    if (tryNvenc()) {
        return result;
    }
    const std::string firstReason = result.failReason;
    if (tryQsv()) {
        return result;
    }
    result.failReason = "无可用编码后端 [AUTO]: NVENC(" + nvencReason + "), QSV(" +
                        result.failReason + ")";
    (void)firstReason;
    return result;
}

} // namespace encoder
} // namespace uss
