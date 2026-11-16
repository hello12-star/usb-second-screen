# USB Second Screen - Windows 传输层 (WinUSB + AOA / ADB 隧道)
# 依赖: Windows SDK (SetupAPI / WinUSB / CfgMgr32), Winsock2 (ws2_32), C++17
#
# 两套传输实现并存:
#   usb_transport  - AOA (WinUSB) 方案: 保留作为参考实现, 部分设备上不可用
#   tcp_transport  - ADB reverse 隧道方案: 当前主力 (adb_bridge + tcp_transport)
# 两者线格式完全一致 (protocol_codec), 上层可二选一。

cmake_minimum_required(VERSION 3.16)
project(uss_transport LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "uss_transport 仅支持 Windows (WinUSB + SetupAPI + Winsock2)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 协议定义 (uss_protocol.h) 位于仓库 protocol/ 目录
set(USS_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../protocol")

add_library(uss_transport STATIC
    # ---- ADB 隧道方案 (当前主力) ----
    adb_bridge.h
    adb_bridge.cpp
    tcp_transport.h
    tcp_transport.cpp
    # ---- AOA 方案 (参考实现, 保留编译) ----
    aoa_host.h
    aoa_host.cpp
    usb_transport.h
    usb_transport.cpp
    # ---- 公共协议编解码 ----
    protocol_codec.h
    protocol_codec.cpp
    ${USS_PROTOCOL_DIR}/uss_protocol.h
)

target_include_directories(uss_transport
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}   # 供上层包含 adb_bridge.h / tcp_transport.h / usb_transport.h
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
#   setupapi.lib  — SetupDi* 设备枚举 (AOA)
#   winusb.lib    — WinUsb_* 传输 (AOA)
#   cfgmgr32.lib  — CM_Get_Device_IDW 硬件 ID 查询 (AOA)
#   ws2_32.lib    — Winsock2: WSAStartup / socket / bind / listen / accept /
#                   select / send / recv / setsockopt (ADB 隧道)
target_link_libraries(uss_transport
    PUBLIC
        setupapi
        winusb
        cfgmgr32
        ws2_32
)
