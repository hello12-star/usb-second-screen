# USB Second Screen - Windows 输入注入模块 (Touch / Pen / Mouse fallback)
#
# 依赖: Windows SDK (User32), C++17
#   - user32.lib — InitializeTouchInjection / InjectTouchInput /
#                  CreateSyntheticPointerDevice / InjectSyntheticPointerInput /
#                  DestroySyntheticPointerDevice / SendInput / GetSystemMetrics
#
# 目标库: uss_input (STATIC)，对外暴露 input_injector.h 与协议头 uss_protocol.h。
#
# 用法一 (由上层 add_subdirectory 引入, 推荐):
#   add_subdirectory(input)              # 在 windows/CMakeLists.txt 或根 CMakeLists.txt
#   target_link_libraries(uss_host PRIVATE uss_input)
#
# 用法二 (独立构建, 仅做编译自检):
#   cmake -B build -S windows/input
#   cmake --build build --config Release
#
# 【重要】InjectSyntheticPointerInput / CreateSyntheticPointerDevice /
#   DestroySyntheticPointerDevice / POINTER_TYPE_INFO 要求 Windows 10 version 1809
#   (build 17763) 及以上的 Windows SDK 头文件。
#   依据: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-injectsyntheticpointerinput
#         Requirements -> Minimum supported client: Windows 10, version 1809
#   本工程显式定义 NTDDI_VERSION=0x0A000006 (NTDDI_WIN10_RS5) 以让 winuser.h 输出这些声明。
#   若使用更旧的 SDK, 手写笔注入后端无法编译, 需升级 SDK。

cmake_minimum_required(VERSION 3.16)

# 独立构建时才声明 project (作为子目录时沿用父工程设置)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(uss_input LANGUAGES CXX)
endif()

if(NOT WIN32)
    message(FATAL_ERROR "uss_input 仅支持 Windows (依赖 User32 触摸/指针注入 API)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 协议定义 (uss_protocol.h) 位于仓库 protocol/ 目录
set(USS_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../protocol" CACHE PATH
    "uss_protocol.h 所在目录")

if(NOT EXISTS "${USS_PROTOCOL_DIR}/uss_protocol.h")
    message(FATAL_ERROR "找不到 uss_protocol.h: ${USS_PROTOCOL_DIR}")
endif()

set(USS_INPUT_SOURCES
    input_injector.h
    input_injector.cpp
    ${USS_PROTOCOL_DIR}/uss_protocol.h
)

add_library(uss_input STATIC ${USS_INPUT_SOURCES})

target_include_directories(uss_input
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}   # 供上层包含 input_injector.h
        ${USS_PROTOCOL_DIR}           # uss_protocol.h
)

# UNICODE 版本 Windows API; NOMINMAX 避免 min/max 宏与 std 冲突。
# _WIN32_WINNT / NTDDI_VERSION 提到 Windows 10 RS5(1809)，
# 否则 winuser.h 不会声明 POINTER_TYPE_INFO / HSYNTHETICPOINTERDEVICE /
# CreateSyntheticPointerDevice / InjectSyntheticPointerInput。
target_compile_definitions(uss_input
    PUBLIC
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A000006   # NTDDI_WIN10_RS5
)

# MSVC: UTF-8 源码 (文件含中文注释) + 合理警告等级
if(MSVC)
    target_compile_options(uss_input PRIVATE /utf-8 /W4)
endif()

# user32.lib — 触摸/指针注入与 SendInput
target_link_libraries(uss_input
    PUBLIC
        user32
)
