/**
 * oneVPL 官方头文件转发入口。
 *
 * 实际头文件位于 third_party/onevpl-headers/vpl/ (取自 Intel oneVPL 仓库
 * api/vpl, MIT 许可, 见目录内 LICENSE 与 NOTICE)。CMake 已将
 * third_party/onevpl-headers 加入 include 路径 (见 windows/CMakeLists.txt)。
 */
#pragma once

#include <vpl/mfx.h>
#include <vpl/mfxvideo.h>
#include <vpl/mfxmemory.h>
#include <vpl/mfxdispatcher.h>
