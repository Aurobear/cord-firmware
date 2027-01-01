/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>
#include <cmsis_core.h>

#include "clock.h"

static bool high_res;
static uint32_t calibrated_hz;
static uint32_t timer_hz;

void ic_clock_init(void)
{
	uint32_t cycles_per_sec = sys_clock_hw_cycles_per_sec();

	timer_hz = cycles_per_sec;
	calibrated_hz = cycles_per_sec;
	high_res = false;

	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0) {
		return;
	}

	/* 用 32.768 kHz 计数器量一段固定时长，标定 CPU 频率（125 ms 窗口，误差 <1%）。 */
	uint32_t start_ticks = k_cycle_get_32();
	uint32_t start_cycles = DWT->CYCCNT;
	uint32_t window = cycles_per_sec / 8;

	while ((k_cycle_get_32() - start_ticks) < window) {
		/* 等待，不做别的事以免干扰计数 */
	}
	uint32_t elapsed_ticks = k_cycle_get_32() - start_ticks;
	uint32_t elapsed_cycles = DWT->CYCCNT - start_cycles;

	if (elapsed_ticks == 0) {
		return;
	}
	calibrated_hz = (uint32_t)(((uint64_t)elapsed_cycles * cycles_per_sec) / elapsed_ticks);
	high_res = calibrated_hz > 1000000u;
}

uint32_t ic_clock_get(void)
{
	return high_res ? DWT->CYCCNT : k_cycle_get_32();
}

uint32_t ic_clock_per_sec(void)
{
	return calibrated_hz ? calibrated_hz : timer_hz;
}

bool ic_clock_is_high_res(void)
{
	return high_res;
}
