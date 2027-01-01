/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CHANNEL_CONTROL_H_
#define CHANNEL_CONTROL_H_

#include <stddef.h>
#include <stdint.h>

#include "message.h"

/* 控制面命令（请求载荷第 1 字节） */
#define IC_CTL_INFO 0x01
#define IC_CTL_HB_ON 0x02
#define IC_CTL_HB_OFF 0x03
#define IC_CTL_HB_STATUS 0x04
#define IC_CTL_REGION_SELFTEST 0x05
/* 只读观测：host 重启检测状态（代数、是否待重建、重试次数）。 */
#define IC_CTL_HOST_STATE 0x06
/* 故障注入：这三个命令成功执行后 M7 不再应答。 */
#define IC_CTL_CRASH_BUS 0x10   /* 写非法地址，触发总线错误/HardFault */
#define IC_CTL_CRASH_PANIC 0x11 /* k_panic，进入 Zephyr fatal */
#define IC_CTL_HANG_IRQ 0x12    /* 关中断后死循环，用于看门狗/复位路径 */

struct __attribute__((packed)) control_info_reply {
	uint8_t status;
	uint8_t reserved[3];
	uint32_t message_version;
	uint32_t uptime_ms;
	uint32_t cycles_per_sec;
	uint32_t region_enabled;
	uint32_t region_size;
	uint32_t rx_framed;
	uint32_t rx_legacy;
	uint32_t tx;
	uint32_t errors;
	uint32_t max_mu_cycles;
	uint32_t max_svc_cycles;
	uint32_t max_total_cycles;
	uint32_t hb_ticks;
	uint32_t cycle_source;
};

struct __attribute__((packed)) control_host_state_reply {
	uint8_t status;
	uint8_t link_ready;
	uint8_t generation_valid;
	uint8_t reannounce_pending;
	uint32_t generation;
	uint32_t seen_generation;
	uint8_t reannounce_attempts;
	uint8_t reserved[3];
};

int channel_control_handle(const struct ic_msg_hdr *hdr, const void *payload, size_t len);

#endif /* CHANNEL_CONTROL_H_ */
