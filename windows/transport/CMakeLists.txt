# USB Second Screen - Windows 传输层 (WinUSB + AOA / ADB 隧道)
# 依赖: Windows SDK (SetupAPI / WinUSB / CfgMgr32), Winsock2 (ws2_32), C++17
#
# 两套传输实现并存:
#   tcp_transport  - ADB reverse 隧道方案: 当前主力 (adb_bridge + tcp_transport)
#   usb_transport  - AOA (WinUSB) 方案: 参考实现, 默认不参与编译
# 两者线格式完全一致 (protocol_codec), 上层可二选一。
#
# AOA 参考实现默认不编译 (USS_BUILD_AOA=OFF): 它依赖 WinUSB 替换设备驱动,
# 在 Android 设备上实测不可用 (见 session.h 的说明), 保留源码仅作参考。
# 需要研究/调试 AOA 时显式开启: -DUSS_BUILD_AOA=ON (需设备接口已由 WinUSB 接管)。

cmake_minimum_required(VERSION 3.16)
project(uss_transport LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "uss_transport 仅支持 Windows (WinUSB + SetupAPI + Winsock2)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# AOA 参考实现默认不编译 (WinUSB 路线在当前目标设备上不可用, 仅保留源码)
option(USS_BUILD_AOA "编译 AOA/WinUSB 参考实现 (usb_transport/aoa_host)" OFF)

# 协议定义 (uss_protocol.h) 位于仓库 protocol/ 目录
set(USS_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../protocol")

set(_uss_transport_sources
    # ---- ADB 隧道方案 (当前主力) ----
    adb_bridge.h
    adb_bridge.cpp
    tcp_transport.h
    tcp_transport.cpp
    # ---- 公共协议编解码 ----
    protocol_codec.h
    protocol_codec.cpp
    ${USS_PROTOCOL_DIR}/uss_protocol.h
)
if(USS_BUILD_AOA)
    list(APPEND _uss_transport_sources
        # ---- AOA 方案 (参考实现, 默认不编译) ----
        aoa_host.h
        aoa_host.cpp
        usb_transport.h
        usb_transport.cpp
    )
endif()

add_library(uss_transport STATIC ${_uss_transport_sources})

target_include_directories(uss_transport
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}   # 供上层包含 adb_bridge.h / tcp_transport.h 等
        ${USS_PROTOCOL_DIR}           # uss_protocol.h
)

# UNICODE 版本 Windows API; NOMINMAX 避免 min/max 宏与 std 冲突
# _WIN32_WINNT: 目标 Windows 7+ (GetTickCount64 / SO_EXCLUSIVEADDRUSE 需要)
target_compile_definitions(uss_transport
    PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0601
)

# Windows SDK 系统库:
#   ws2_32.lib    — Winsock2: WSAStartup / socket / bind / listen / accept /
#                   select / send / recv / setsockopt (ADB 隧道)
#   setupapi.lib  — SetupDi* 设备枚举 (AOA, 仅 USS_BUILD_AOA=ON 时需要)
#   winusb.lib    — WinUsb_* 传输 (AOA, 仅 USS_BUILD_AOA=ON 时需要)
#   cfgmgr32.lib  — CM_Get_Device_IDW 硬件 ID 查询 (AOA, 仅 USS_BUILD_AOA=ON 时需要)
target_link_libraries(uss_transport
    PUBLIC
        ws2_32
)
if(USS_BUILD_AOA)
    target_link_libraries(uss_transport
        PUBLIC
            setupapi
            winusb
            cfgmgr32
    )
endif()
