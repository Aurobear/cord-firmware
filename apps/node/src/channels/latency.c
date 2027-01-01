/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>
#include <string.h>

#include "clock.h"
#include "latency.h"
#include "link.h"

static uint32_t latency_total;

int channel_latency_handle(const struct ic_msg_hdr *hdr, const void *payload, size_t len)
{
	struct latency_req req = {0};
	struct latency_reply reply;
	const struct ic_timing *prev;
	const struct ic_stats *stats;

	memset(&reply, 0, sizeof(reply));
	reply.seq = hdr->seq;
	if (len < sizeof(req)) {
		/* 显式回错误状态：让 host 能区分"协议错"和"M7 死了"。 */
		reply.status = IC_STATUS_BAD_LEN;
		return ic_link_reply(hdr, &reply, sizeof(reply));
	}
	memcpy(&req, payload, sizeof(req));
	if (req.flags & IC_LATENCY_FLAG_RESET) {
		latency_total = 0;
		ic_link_reset_stats();
	}

	latency_total++;
	prev = ic_link_prev_timing();
	stats = ic_link_stats();

	reply.status = IC_STATUS_OK;
	reply.seed = req.seed;
	reply.mu_cycles = ic_link_current_mu();
	reply.prev_seq = prev->seq;
	reply.prev_svc_cycles = prev->svc;
	reply.prev_total_cycles = prev->total;
	reply.max_mu_cycles = stats->max_mu_cycles;
	reply.max_svc_cycles = stats->max_svc_cycles;
	reply.max_total_cycles = stats->max_total_cycles;
	reply.cycles_per_sec = ic_link_cycles_per_sec();
	reply.total_messages = latency_total;
	reply.cycle_source = ic_clock_is_high_res() ? 1u : 0u;
	return ic_link_reply(hdr, &reply, sizeof(reply));
}
