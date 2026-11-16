# USB Second Screen - Windows 采集/编码模块
#
# 组成:
#   capture/  - DXGI Desktop Duplication 屏幕采集
#   encoder/  - NVIDIA NVENC 硬件编码 (H.265/H.264, 运行时动态加载)
#
# 配置示例:
#   cmake -B build -S . -DUSS_NVENC_SDK_DIR=C:/Video_Codec_SDK_13.0
#   cmake --build build --config Release
#
# 说明:
#   - 需要 Windows SDK (D3D11/DXGI), 链接 d3d11.lib / dxgi.lib / dxguid.lib
#   - NVENC 采用运行时加载 (LoadLibrary NvEncodeAPI64.dll), 不链接 NVENC 库
#   - nvEncodeAPI.h 来自 NVIDIA Video Codec SDK 的 Interface 目录,
#     通过 USS_NVENC_SDK_DIR 指定 SDK 根目录 (该头文件不可随工程分发)

cmake_minimum_required(VERSION 3.20)

project(uss_windows LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "uss_windows 仅支持 Windows (依赖 DXGI/D3D11/NVENC)")
endif()

# C++17
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 源文件是 UTF-8 (无 BOM) 且含大量中文字面量:
# MSVC 默认按系统代码页解析, 会报 C2001/C4819 或产生乱码, 必须显式指定 /utf-8。
if(MSVC)
    add_compile_options(/utf-8 /W4)
else()
    add_compile_options(-Wall -Wextra)
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(WARNING "建议使用 x64 工具链构建 (64 位对应 NvEncodeAPI64.dll)")
endif()

option(USS_ENABLE_NVENC "编译 NVENC 硬件编码模块" ON)
set(USS_NVENC_SDK_DIR "" CACHE PATH
    "NVIDIA Video Codec SDK 根目录 (内含 Interface/nvEncodeAPI.h); 留空则用 bundled third_party/nvenc12")

set(USS_SOURCES
    capture/dxgi_capture.cpp
    capture/dxgi_capture.h
)
set(USS_HEADERS_PUBLIC
    capture/dxgi_capture.h
)

if(USS_ENABLE_NVENC)
    list(APPEND USS_SOURCES
        encoder/nvenc_encoder.cpp
        encoder/nvenc_encoder.h
    )
    list(APPEND USS_HEADERS_PUBLIC encoder/nvenc_encoder.h)
endif()

list(APPEND USS_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/../protocol/uss_protocol.h)

add_library(uss_codec STATIC ${USS_SOURCES})

target_include_directories(uss_codec
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../protocol
)

target_compile_definitions(uss_codec
    PUBLIC
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
)
# Windows SDK: D3D11 + DXGI
target_link_libraries(uss_codec
    PUBLIC
        d3d11
        dxgi
        dxguid
)

if(USS_ENABLE_NVENC)
    # 查找 Video Codec SDK 的 nvEncodeAPI.h
    #
    # 【版本必须匹配驱动】
    # NVENC 的 API 版本由 NVENCAPI_MAJOR_VERSION 决定, 必须 <= 驱动支持的版本,
    # 否则 NvEncodeAPICreateInstance 返回 NV_ENC_ERR_INVALID_VERSION(15)。
    #   实测: 驱动 566.36 + SDK 13.1 (MAJOR=13) -> 失败 (错误 15)
    #         驱动 566.36 + SDK 12.x (MAJOR=12) -> 成功
    # 因此默认使用工程内置的 third_party/nvenc12 (SDK 12), 而非最新 SDK。
    find_path(USS_NVENC_INCLUDE_DIR
        NAMES nvEncodeAPI.h
        HINTS
            "${USS_NVENC_SDK_DIR}/Interface"
            "${USS_NVENC_SDK_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nvenc12"
            "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nvenc"
    )
    if(NOT USS_NVENC_INCLUDE_DIR)
        message(FATAL_ERROR
            "找不到 nvEncodeAPI.h。\n"
            "本工程内置 third_party/nvenc12/nvEncodeAPI.h (SDK 12, 匹配常见驱动)。\n"
            "若改用自有 SDK, 请用 -DUSS_NVENC_SDK_DIR=<SDK根目录> 指定, "
            "并确保其 NVENCAPI_MAJOR_VERSION 不高于驱动支持的版本。")
    endif()

    message(STATUS "NVENC 头文件目录: ${USS_NVENC_INCLUDE_DIR}")
    target_include_directories(uss_codec PRIVATE ${USS_NVENC_INCLUDE_DIR})
    target_compile_definitions(uss_codec PUBLIC USS_ENABLE_NVENC=1)
    # NVENC 运行时加载: 仅依赖运行期的 NvEncodeAPI64.dll, 无需导入库
else()
    target_compile_definitions(uss_codec PUBLIC USS_ENABLE_NVENC=0)
endif()

# ---------------------------------------------------------------------------
# 子模块与可执行程序
#   transport/ - 双传输层 (uss_transport 静态库):
#                  ADB 隧道 (adb_bridge + tcp_transport) —— 当前主力
#                  AOA/WinUSB (aoa_host + usb_transport) —— 参考实现, 保留编译
#   input/     - 输入注入 (uss_input 静态库)
#   app/       - 会话编排 + main (uss_app 可执行程序)
#
# 顶层构建即产出 uss_app.exe:
#   cmake -B build -S . -DUSS_NVENC_SDK_DIR=<SDK根目录>
#   cmake --build build --config Release
# ---------------------------------------------------------------------------
add_subdirectory(transport)
add_subdirectory(input)

if(USS_ENABLE_NVENC)
    add_subdirectory(app)
else()
    message(STATUS "USS_ENABLE_NVENC=OFF: 跳过 app (会话编排层依赖 NVENC 编码模块)")
endif()
