/* SPDX-License-Identifier: Apache-2.0 */
#ifndef IC_CLOCK_H_
#define IC_CLOCK_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * 高频时基。
 *
 * 坑：本板 Zephyr 的 k_cycle_get_32() 走 32.768 kHz 计数器（实测 32768），
 * 分辨率 30.5 µs，量不出 M7 微秒级延迟 —— 第一次 A1 测量就是被这个量化成了 0/30.5。
 * 因此默认用 Cortex-M7 的 DWT->CYCCNT（CPU 周期，~1.25 ns @800 MHz），
 * 并在启动时用已知的 32.768 kHz 计数器标定出 CPU 频率（误差 <1%），
 * 这样即使 SoC 侧改了 M7 频率也不需要写死常数。
 *
 * DWT 不可用时退回 k_cycle_get_32()，并把 ic_clock_is_high_res() 置 false，
 * 让上层能如实报告分辨率而不是假装测得准。
 */
void ic_clock_init(void);

uint32_t ic_clock_get(void);

/* 每秒计数个数：DWT 模式下是标定出的 CPU 频率。 */
uint32_t ic_clock_per_sec(void);

bool ic_clock_is_high_res(void);

#endif /* IC_CLOCK_H_ */
