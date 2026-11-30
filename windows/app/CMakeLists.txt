# USB Second Screen - Windows 会话编排层 / 可执行程序
#
# 依赖同级的三个模块库:
#   ../capture/dxgi_capture.h      (由 ../CMakeLists.txt 的 uss_codec 目标提供)
#   ../encoder/nvenc_encoder.h     (同上, 需 -DUSS_ENABLE_NVENC=ON)
#   ../transport/                  (uss_transport 静态库)
#
# 使用方式 (推荐: 由 windows/CMakeLists.txt 通过 add_subdirectory(app) 引入,
# 此时 uss_codec / uss_transport 已完成定义):
#   cmake -B build -S .
#   cmake --build build --config Release
#
# 单独构建本目录时, 需要先让上层把 uss_codec / uss_transport 目标加入构建树。

cmake_minimum_required(VERSION 3.20)

# 既支持被上层 add_subdirectory(app) 引入, 也支持本目录单独配置
project(uss_app LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "uss_app 仅支持 Windows (依赖 DXGI/D3D11/NVENC/WinUSB)")
endif()

# ---------------------------------------------------------------------------
# 依赖目标保障:
#   - uss_codec    : capture/ + encoder/ (见 ../CMakeLists.txt)
#   - uss_transport: transport/        (见 ../transport/CMakeLists.txt)
# 若上层尚未引入, 这里按相对路径补上, 保证本目录可独立配置。
# ---------------------------------------------------------------------------
if(NOT TARGET uss_codec)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/.."
                         "${CMAKE_CURRENT_BINARY_DIR}/uss_codec")
    else()
        message(FATAL_ERROR "找不到上层 windows/CMakeLists.txt, 无法构建 uss_codec")
    endif()
endif()

if(NOT TARGET uss_transport)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../transport/CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../transport"
                         "${CMAKE_CURRENT_BINARY_DIR}/uss_transport")
    else()
        message(FATAL_ERROR "找不到 windows/transport/CMakeLists.txt, 无法构建 uss_transport")
    endif()
endif()

# 输入注入模块 (触摸/手写笔/鼠标降级)
if(NOT TARGET uss_input)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../input/CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../input"
                         "${CMAKE_CURRENT_BINARY_DIR}/uss_input")
    else()
        message(FATAL_ERROR "找不到 windows/input/CMakeLists.txt, 无法构建 uss_input")
    endif()
endif()

# 会话编排层依赖 NVENC 模块 (uss_codec 在 USS_ENABLE_NVENC=OFF 时不编译编码器)
get_target_property(_uss_codec_defs uss_codec INTERFACE_COMPILE_DEFINITIONS)
if(_uss_codec_defs AND "USS_ENABLE_NVENC=0" IN_LIST _uss_codec_defs)
    message(FATAL_ERROR
        "app 会话编排层依赖 NVENC 编码模块, 请使用 -DUSS_ENABLE_NVENC=ON 重新配置")
endif()

# 可执行程序: session.cpp + main.cpp
add_executable(uss_app
    session.h
    session.cpp
    main.cpp
)

target_link_libraries(uss_app
    PRIVATE
        uss_codec        # capture/ + encoder/ (含 D3D11/DXGI 依赖)
        uss_transport    # WinUSB + AOA (含 setupapi/winusb/cfgmgr32)
        uss_input        # 输入注入 (InjectTouchInput / InjectSyntheticPointerInput)
)

# CommandLineToArgvW 的导入库: MSVC 用 shell32, MinGW 的 shell32 也提供该符号
# (MinGW 没有独立的 shellapi 库, 故统一链接 shell32)
target_link_libraries(uss_app PRIVATE shell32)

target_include_directories(uss_app
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

# 关键: uss_codec 以 PRIVATE 方式包含 nvEncodeAPI.h (它自己的实现细节),
# 但 session.h 间接包含 nvenc_encoder.h -> <nvEncodeAPI.h>,
# 因此 uss_app 也必须能看到 Video Codec SDK 的 Interface 目录。
find_path(USS_APP_NVENC_INCLUDE_DIR
    NAMES nvEncodeAPI.h
    HINTS
        "${USS_NVENC_SDK_DIR}/Interface"
        "${USS_NVENC_SDK_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/nvenc12"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/nvenc"
)
if(USS_APP_NVENC_INCLUDE_DIR)
    target_include_directories(uss_app PRIVATE ${USS_APP_NVENC_INCLUDE_DIR})
else()
    message(FATAL_ERROR
        "找不到 nvEncodeAPI.h (app 层需要它, 因为 session.h 包含 nvenc_encoder.h)。\n"
        "请用 -DUSS_NVENC_SDK_DIR=<SDK根目录> 指定 (其下 Interface/nvEncodeAPI.h)。")
endif()

# 与 uss_codec / uss_transport 保持一致的编译定义
target_compile_definitions(uss_app
    PRIVATE
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
)

set_target_properties(uss_app PROPERTIES
    OUTPUT_NAME "uss_app"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(WARNING "uss_app 建议使用 x64 工具链 (64 位对应 NvEncodeAPI64.dll)")
endif()

# 方便开发: 把可执行文件输出到 build/bin, 运行时与 DLL 同目录
set_target_properties(uss_app PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
foreach(_uss_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${_uss_config}" _uss_config_upper)
    set_target_properties(uss_app PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${_uss_config_upper} "${CMAKE_BINARY_DIR}/bin"
    )
endforeach()

# USS_NVENC_SDK_DIR 下若有 nvEncodeAPI64.dll, 复制到输出目录便于运行
if(USS_NVENC_SDK_DIR)
    file(GLOB _uss_nvenc_dlls
        "${USS_NVENC_SDK_DIR}/Interface/nvEncodeAPI64.dll"
        "${USS_NVENC_SDK_DIR}/nvEncodeAPI64.dll"
    )
    if(_uss_nvenc_dlls)
        add_custom_command(TARGET uss_app POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_uss_nvenc_dlls} "$<TARGET_FILE_DIR:uss_app>"
            COMMENT "复制 nvEncodeAPI64.dll 到输出目录"
        )
    endif()
endif()
