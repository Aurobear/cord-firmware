# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# 共享数据区默认关闭：地址必须先由 BSP 在 Linux DT 里预留（见 lib/intercore/region.h）。
# 必须在 find_package(Zephyr) 之前设置：module 的 CMake 在 find_package 期间就会执行。
set(FW_SHM_ADDR 0 CACHE STRING "Shared data region base (0 = disabled)")
set(FW_SHM_SIZE 0 CACHE STRING "Shared data region size in bytes")

# 可选引入 CordOS 纯核心 RTOS 模块（ports/rtos），为空时与既有 apps/node 构建完全一致。
set(CORD_RTOS_MODULE_DIR "" CACHE PATH "Optional CordOS ports/rtos Zephyr module path")

# 本仓库根（zephyr/module.yml）作为 Zephyr module 引入：底座由 module 的
# CMakeLists 用 zephyr_library_named() 编成独立库，不塞进 app 的 target_sources。
list(APPEND ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/../..)
if(NOT CORD_RTOS_MODULE_DIR STREQUAL "")
    set(CONFIG_CORD_IC_SHM "y")
    list(APPEND ZEPHYR_EXTRA_MODULES ${CORD_RTOS_MODULE_DIR})
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(frdm_imx95_node)

target_include_directories(app PRIVATE
    ${LIBMETAL_INCLUDE_DIR}
    ${OPENAMP_INCLUDE_DIR}
)
target_sources(app PRIVATE
    src/main.c
    src/channels/echo.c
    src/channels/control.c
    src/channels/latency.c
    src/health.c
)
if(NOT CORD_RTOS_MODULE_DIR STREQUAL "")
    target_sources(app PRIVATE src/cord_shm.c)
    target_compile_definitions(app PRIVATE CORD_SHM_ENABLE=1)
endif()
