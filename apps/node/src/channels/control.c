/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <string.h>

#include "clock.h"
#include "control.h"
#include "link.h"
#include "region.h"

static volatile uint32_t hb_ticks;

static void hb_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	hb_ticks++;
}

K_TIMER_DEFINE(hb_timer, hb_expiry, NULL);

/*
 * 故障注入先回应答再执行，host 才能区分"命令没被接受"和"M7 真的挂了"。
 * 应答发出后睡 50 ms 让 vring/MU 通知真正送达，再进入故障。
 */
static void inject_fault(uint8_t op)
{
	k_sleep(K_MSEC(50));
	if (op == IC_CTL_CRASH_BUS) {
		*(volatile uint32_t *)0xFFFFFFFFu = 0xDEADBEEFu;
	} else if (op == IC_CTL_CRASH_PANIC) {
		k_panic();
	} else {
		(void)irq_lock();
		for (;;) {
			__asm__ volatile("nop");
		}
	}
}

static void fill_info(struct control_info_reply *reply)
{
	/*
	 * INFO 报全局聚合（含 HELLO/非法类型/非帧消息），与 status.md 里已公布的
	 * 计数口径一致；LATENCY 的 max 是它自己通道的值，两者不能拿来相加。
	 */
	const struct ic_stats *stats = ic_link_stats_total();

	memset(reply, 0, sizeof(*reply));
	reply->status = IC_STATUS_OK;
	reply->message_version = IC_MSG_VERSION;
	reply->uptime_ms = k_uptime_get_32();
	reply->cycles_per_sec = ic_link_cycles_per_sec();
	reply->region_enabled = ic_region_enabled() ? 1u : 0u;
	reply->region_size = (uint32_t)ic_region_get()->size;
	reply->rx_framed = stats->rx_framed;
	reply->rx_legacy = stats->rx_legacy;
	reply->tx = stats->tx;
	reply->errors = stats->errors;
	reply->max_mu_cycles = stats->max_mu_cycles;
	reply->max_svc_cycles = stats->max_svc_cycles;
	reply->max_total_cycles = stats->max_total_cycles;
	reply->hb_ticks = hb_ticks;
	reply->cycle_source = ic_clock_is_high_res() ? 1u : 0u;
}

int channel_control_handle(const struct ic_msg_hdr *hdr, const void *payload, size_t len)
{
	uint8_t op;

	if (len < 1) {
		return ic_link_reply_status(hdr, IC_STATUS_BAD_LEN, 0, 0);
	}
	op = ((const uint8_t *)payload)[0];

	switch (op) {
	case IC_CTL_INFO: {
		struct control_info_reply reply;

		fill_info(&reply);
		return ic_link_reply(hdr, &reply, sizeof(reply));
	}
	case IC_CTL_HB_ON:
		k_timer_start(&hb_timer, K_MSEC(1000), K_MSEC(1000));
		return ic_link_reply_status(hdr, IC_STATUS_OK, op, hb_ticks);
	case IC_CTL_HB_OFF:
		k_timer_stop(&hb_timer);
		return ic_link_reply_status(hdr, IC_STATUS_OK, op, hb_ticks);
	case IC_CTL_HB_STATUS:
		return ic_link_reply_status(hdr, IC_STATUS_OK, op, hb_ticks);
	case IC_CTL_HOST_STATE: {
		struct control_host_state_reply reply;
		struct ic_link_host_state st;

		ic_link_host_state(&st);
		memset(&reply, 0, sizeof(reply));
		reply.status = IC_STATUS_OK;
		reply.link_ready = st.link_ready;
		reply.generation_valid = st.generation_valid;
		reply.reannounce_pending = st.reannounce_pending;
		reply.generation = st.generation;
		reply.seen_generation = st.seen_generation;
		reply.reannounce_attempts = st.reannounce_attempts;
		return ic_link_reply(hdr, &reply, sizeof(reply));
	}
	case IC_CTL_REGION_SELFTEST: {
		bool ran = false;
		uint32_t mismatches = 0;

		(void)ic_region_selftest(&mismatches, &ran);
		return ic_link_reply_status(hdr, IC_STATUS_OK, op, ran ? mismatches : 0xFFFFFFFFu);
	}
	case IC_CTL_CRASH_BUS:
	case IC_CTL_CRASH_PANIC:
	case IC_CTL_HANG_IRQ:
		/*
		 * 应答必须确认已经进 vring 才注入故障：否则 host 只会看到一个超时，
		 * 与"命令未被接受"完全同形，正是本设计要消除的歧义。
		 */
		if (ic_link_reply_status(hdr, IC_STATUS_OK, op, 0) < 0) {
			return -EAGAIN;
		}
		inject_fault(op);
		return 0;
	default:
		return ic_link_reply_status(hdr, IC_STATUS_BAD_OP, op, 0);
	}
}
