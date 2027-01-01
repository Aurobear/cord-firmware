/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CHANNEL_LATENCY_H_
#define CHANNEL_LATENCY_H_

#include <stddef.h>
#include <stdint.h>

#include "message.h"

/*
 * A1 实时性打点通道。
 *
 * 一条应答装不下本条消息的 svc（应答发出后才知道），所以应答里：
 *   - mu_cycles     属于本条消息（回调进入时已定）
 *   - prev_*        属于上一条**已完成**的消息，用 prev_seq 标明是哪一条
 * host 按 seq 把 mu 与 prev_svc/prev_total 配对，得到每帧真实的 total。
 * host 侧实现见 cord-bsp/tools/rpmsg-bench.py。
 */
#define IC_LATENCY_FLAG_RESET 0x0001u

struct __attribute__((packed)) latency_req {
	uint32_t seed;  /* 回显用，host 用它校验配对 */
	uint16_t size;  /* host 发送本消息时的载荷长度 */
	uint16_t flags; /* IC_LATENCY_FLAG_RESET 清零累计极值 */
};

struct __attribute__((packed)) latency_reply {
	uint8_t status; /* IC_STATUS_* 与 ic_status_reply 一致，短载荷也回状态而不是沉默 */
	uint8_t reserved;
	uint16_t reserved2;
	uint32_t seq;               /* = 请求 seq */
	uint32_t seed;              /* = 请求 seed */
	uint32_t mu_cycles;         /* 本条消息：MU 通知 → 回调进入 */
	uint32_t prev_seq;          /* 下面三个字段属于哪一条消息 */
	uint32_t prev_svc_cycles;   /* 上一条：回调进入 → 应答发出 */
	uint32_t prev_total_cycles; /* 上一条：mu + svc */
	uint32_t max_mu_cycles;     /* 自上次 RESET 起的累计极值 */
	uint32_t max_svc_cycles;
	uint32_t max_total_cycles;
	uint32_t cycles_per_sec;
	uint32_t total_messages; /* 已处理的 LATENCY 请求数 */
	uint32_t cycle_source;   /* 1 = DWT CPU 周期，0 = 32.768 kHz 计时器（30.5 µs 分辨率） */
};

int channel_latency_handle(const struct ic_msg_hdr *hdr, const void *payload, size_t len);

#endif /* CHANNEL_LATENCY_H_ */
