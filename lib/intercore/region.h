/* SPDX-License-Identifier: Apache-2.0 */
#ifndef IC_REGION_H_
#define IC_REGION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 共享内存数据面（描述符模式）的地址抽象。
 *
 * 约束（不可绕开，见 cord-bsp docs/bsp/ipc/05-M7固件交付契约.md §4）：
 * - [0x88000000,0x88120000) 已被 Linux DT 保留给 4 个 vring + vdev0buffer；
 * - [0x88120000,0x88220000) 只是"候选固件窗"，未在 DT 预留，且 linux_cma 的
 *   alloc-ranges 可能覆盖它；
 * - rsc-table 之后就是 Linux 内存。
 * 因此本模块默认地址为 0 = 禁用：真正启用要先在 Linux DT 里预留区间（BSP 改动）
 * 并确认 CMA 不冲突，再用 -DFW_SHM_ADDR/-DFW_SHM_SIZE 打开。
 *
 * 关闭状态下，业务数据仍然能走 RPMsg 载荷（每条消息最多 IC_MSG_MAX_PAYLOAD 字节）。
 */
/*
 * 共享区首 64 字节是**控制头**（由 host 写、M7 读），协议 v2 的一部分：
 * host 每次启动写一个新的 host_generation；M7 轮询到变化即认为 host 重启过，
 * 销毁并重建自己的 RPMsg 端点（重新走 nameservice 公告），使 /dev/rpmsgN 自动恢复。
 * 之所以不放进 OpenAMP 资源表：资源表模板由 Zephyr 上游维护，本地追加 vendor 条目
 * 需要改上游树；region 是本项目自有窗口，用它承载更小耦合。
 */
#define IC_REGION_HDR_MAGIC 0x47424349u /* 'I','C','B','G' */
#define IC_REGION_HDR_VER 1u
#define IC_REGION_HDR_F_GEN_VALID 0x0001u

struct ic_region_hdr {
	uint32_t magic;
	uint16_t ver;
	uint16_t flags; /* IC_REGION_HDR_F_GEN_VALID */
	uint32_t host_generation;
	uint32_t reserved[13]; /* 补齐到 64 B，与文档和 host 侧结构一致 */
};

_Static_assert(sizeof(struct ic_region_hdr) == 64,
	       "ic_region_hdr must stay 64 bytes (shared ABI with the Linux writer)");

struct ic_region_desc {
	uintptr_t addr;
	size_t size;
	bool enabled;
};

bool ic_region_enabled(void);
const struct ic_region_desc *ic_region_get(void);

/* 控制头（未启用或未写入时返回 NULL）；host 启动代数（无效时返回 0）。 */
const struct ic_region_hdr *ic_region_hdr(void);
uint32_t ic_region_host_generation(void);
const struct ic_region_desc *ic_region_get(void);

/* 写读比对自检；返回不一致的字节数（未启用时返回 0 并置 *ran=false）。 */
int ic_region_selftest(uint32_t *mismatches, bool *ran);

#endif /* IC_REGION_H_ */
