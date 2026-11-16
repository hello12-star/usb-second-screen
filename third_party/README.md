# NVIDIA NVENC 头文件

本目录放置 nvEncodeAPI.h（来自 FFmpeg/nv-codec-headers，MIT 许可）。

## 为什么固定用 SDK 12，而不是最新版

NVENC 的 API 版本由 NVENCAPI_MAJOR_VERSION 决定，**必须不高于驱动支持的版本**，
否则 NvEncodeAPICreateInstance 返回 NV_ENC_ERR_INVALID_VERSION (15)。

实测记录（RTX 4060 Laptop + 驱动 566.36）：

| 头文件 SDK | NVENCAPI_MAJOR_VERSION | 结果 |
|---|---|---|
| 13.1 | 13 | ❌ 错误 15 (INVALID_VERSION) |
| 12.x | 12 | ✅ 成功 |

驱动 566.36 对应 SDK 12.x。**升级显卡驱动后可换用更新的 SDK。**

## 目录

- 
venc12/nvEncodeAPI.h — SDK 12，当前使用

## 许可证

FFmpeg/nv-codec-headers 为 MIT 许可，可自由分发。
真实的 NVIDIA Video Codec SDK 头文件不可随工程分发，故此处用 MIT 的等价替代。
