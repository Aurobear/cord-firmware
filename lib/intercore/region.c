/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>

#include "region.h"

/* 自检采样点数（含首尾） */
#define IC_REGION_SAMPLES 8U

#ifndef FW_SHM_ADDR
#define FW_SHM_ADDR 0
#endif
#ifndef FW_SHM_SIZE
#define FW_SHM_SIZE 0
#endif

static const struct ic_region_desc region = {
	.addr = (uintptr_t)FW_SHM_ADDR,
	.size = (size_t)FW_SHM_SIZE,
	.enabled = (FW_SHM_ADDR != 0) && (FW_SHM_SIZE != 0),
};

const struct ic_region_hdr *ic_region_hdr(void)
{
	if (!region.enabled || region.size < sizeof(struct ic_region_hdr)) {
		return NULL;
	}
	return (const struct ic_region_hdr *)region.addr;
}

uint32_t ic_region_host_generation(void)
{
	const struct ic_region_hdr *h = ic_region_hdr();

	if (h == NULL || h->magic != IC_REGION_HDR_MAGIC ||
	    h->ver != IC_REGION_HDR_VER ||
	    (h->flags & IC_REGION_HDR_F_GEN_VALID) == 0U) {
		return 0U;
	}
	return h->host_generation;
}

bool ic_region_enabled(void)
{
	return region.enabled;
}

const struct ic_region_desc *ic_region_get(void)
{
	return &region;
}

int ic_region_selftest(uint32_t *mismatches, bool *ran)
{
	/* 前 64 B 是控制头（host 写、M7 读），自检从头部之后开始 */
	size_t skip = sizeof(struct ic_region_hdr) / sizeof(uint32_t);
	size_t total, words;
	volatile uint32_t *w;
	uint32_t bad = 0;

	if (mismatches != NULL) {
		*mismatches = 0;
	}
	if (ran != NULL) {
		*ran = false;
	}
	if (!region.enabled) {
		return 0;
	}

	total = region.size / sizeof(uint32_t);
	/* 必须容纳控制头 + 至少两个采样字；否则下面的减法会下溢成野写 */
	if (total <= skip + 1U) {
		return -EINVAL;
	}
	w = (volatile uint32_t *)region.addr + skip;
	words = total - skip;

	/*
	 * 抽样而不是全窗扫描：窗口是按 MiB 计的 DDR，M7 关着 D-cache 时逐字节
	 * volatile 读写会让主线程跑数十秒，期间 task_wdt 的 kick 线程仍要抢 CPU
	 * —— 实测会触发 WDOG5 复位循环。这里按字长访问、均匀取 8 个采样点（含首尾），
	 * 足以发现"窗口没映射/被别的核改用"这类问题。
	 */
	for (uint32_t i = 0; i < IC_REGION_SAMPLES; i++) {
		size_t idx = (size_t)((uint64_t)i * (words - 1U) /
				      (IC_REGION_SAMPLES - 1U));

		w[idx] = 0xA5A50000U | i;
		/* volatile 读写同址，编译器不会重排；无需额外屏障 */
		if (w[idx] != (0xA5A50000U | i)) {
			bad++;
		}
	}

	if (mismatches != NULL) {
		*mismatches = bad;
	}
	if (ran != NULL) {
		*ran = true;
	}
	return 0;
}
