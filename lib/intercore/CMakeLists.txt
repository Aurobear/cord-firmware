# SPDX-License-Identifier: Apache-2.0
#
# 底座作为独立的 Zephyr 库编译：应用只依赖它，不把 intercore 的源文件塞进自己的
# target_sources。可配置项走 Kconfig（见同目录 Kconfig），不写死在头文件里。

zephyr_library_named(intercore)

zephyr_library_sources(
    clock.c
    link.c
    region.c
)

# 头文件对 app 也可见：apps/node/src/channels 直接 include "link.h" / "message.h"。
zephyr_include_directories(${CMAKE_CURRENT_SOURCE_DIR})

# 共享数据区地址由构建时给出（默认 0 = 禁用，见 region.h 的地址约束）。
zephyr_library_compile_definitions(
    FW_SHM_ADDR=${FW_SHM_ADDR}
    FW_SHM_SIZE=${FW_SHM_SIZE}
)
