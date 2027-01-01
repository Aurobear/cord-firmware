/* SPDX-License-Identifier: Apache-2.0 */
#ifndef IC_LINK_H_
#define IC_LINK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "message.h"

/*
 * 单帧的时间分解（单位：CPU 周期，取自 clock.c：默认 DWT->CYCCNT，回退 32.768 kHz 计数器）。
 *
 *   mu    = MU 通知进入 → 端点回调进入（排队/唤醒）
 *   svc   = 端点回调进入 → 应答写回 vring 返回（业务 + 发送）
 *   total = mu + svc，同一帧内相加
 *
 * 关键约束：svc 只有在应答发出之后才知道，所以**本条应答里装不下本条消息的 svc**。
 * 因此 link 层按通道保存最近一次完成的测量，通道回复时带上 prev_*（连同 prev_seq），
 * host 按 seq 配对即可还原每帧的 total，不需要猜。
 */
/* 非消息帧（老回显）在 prev_timing 里的 seq 哨兵，host 用它把这类样本排除在配对之外。 */
#define IC_SEQ_UNSET 0xFFFFFFFFu

struct ic_timing {
	uint32_t seq;
	uint32_t mu;
	uint32_t svc;
	uint32_t total;
};

/*
 * 计数与极值。同一份结构有两种口径：
 *   - ic_link_stats()       当前通道（只在通道回调内调用；HELLO 不计入）
 *   - ic_link_stats_total() 全局聚合（含 HELLO、非法类型与非帧消息）
 * 混合流量下两者不等，报数据时必须说明用的是哪一个。
 */
struct ic_stats {
	uint32_t rx_framed;
	uint32_t rx_legacy;
	uint32_t tx;
	uint32_t errors; /* trysend 失败、载荷超长或非帧数据落在非 ECHO 端点 */
	uint32_t max_mu_cycles;
	uint32_t max_svc_cycles;
	uint32_t max_total_cycles;
};

/*
 * 通道句柄：定义在 link.c，通道只拿它回转回复，不碰字段。
 * 设计取舍：比起让 ic_link_reply() 读一个隐式"当前通道"全局，显式句柄能在
 * 从 k_timer/ISR 回复时直接把错误暴露出来，而不是串包到上一个通道。
 */
struct ic_link_channel;

/* 返回 0 表示处理完成（是否已应答由 sink 自己决定）。 */
typedef int (*ic_sink_t)(const struct ic_msg_hdr *hdr, const void *payload, size_t len);

/* 最多注册的通道数：每个通道一个 RPMsg 端点 + 一份 512 字节发送缓冲。
 * 取值来自 Kconfig（CONFIG_IC_MAX_CHANNELS，见 lib/intercore/Kconfig），
 * 改它要同时看 TCM 预算。 */
#define IC_LINK_MAX_CHANNELS CONFIG_IC_MAX_CHANNELS

/* 协商出的单帧载荷至少要装得下最大的通道应答（control_info_reply 为 64 字节），
 * 否则 INFO/RESET 类应答永远回不去。control.h 里的尺寸由那个头保证。 */
#define IC_LINK_MIN_PAYLOAD 64u

/* 通道注册：必须在 ic_link_init() 之前完成，重复 type / 超出上限返回负 errno。 */
int ic_link_add_channel(uint8_t type, ic_sink_t sink);

int ic_link_init(void);
void ic_link_run(void) __attribute__((noreturn));

/* 当前回调所属通道；回调外返回 NULL（回调结束就清掉）。 */
struct ic_link_channel *ic_link_current(void);

/* 按通道类型查句柄；未注册返回 NULL。给定时器/线程做主动上报时取句柄。 */
struct ic_link_channel *ic_link_channel(uint8_t type);

/* host 是否已经给这个通道发过至少一条消息（之后 dest 才可知）。 */
bool ic_link_bound(const struct ic_link_channel *ch);

/*
 * 主动发送（事件/上报）：任意上下文可调，不阻塞。
 * - 未绑定（host 还没发过消息）返回 -ENOTCONN；
 * - vring 无空 buffer 时返回 rpmsg_trysendto 的负值，由调用方计数或丢弃；
 * - 帧头带 IC_MSG_FLAG_EVENT，seq 来自独立的事件序号（不与请求/应答混用）。
 */
int ic_link_send(struct ic_link_channel *ch, const void *payload, size_t len);

/* 用显式通道句柄回复；只有句柄等于当前回调通道时才发送，否则返回 -EAGAIN。 */
int ic_link_reply_from(struct ic_link_channel *ch, const struct ic_msg_hdr *req,
		       const void *payload, size_t len);

/* 便捷形式：回复当前通道。只允许在 sink 内、非中断上下文调用。 */
int ic_link_reply(const struct ic_msg_hdr *req, const void *payload, size_t len);

/* 回一条通用状态应答（各通道共用），用于统一失败语义。 */
int ic_link_reply_status(const struct ic_msg_hdr *req, uint8_t status, uint8_t op,
			 uint32_t value);

/* 非帧消息原样回包（仅 ECHO 通道），保留老验收用例的回显语义。 */
int ic_link_echo_legacy(const void *data, size_t len);

/* 只读观测：host 重启检测的内部状态（诊断用，不改变行为）。 */
struct ic_link_host_state {
	uint32_t generation;          /* 本次从共享区读到的代数（0 = 无效/未写入） */
	uint32_t seen_generation;     /* 已采纳的代数 */
	uint8_t generation_valid;     /* seen_generation 是否有效 */
	uint8_t reannounce_pending;   /* 是否还有待完成的重建 */
	uint8_t reannounce_attempts;  /* 已尝试次数 */
	uint8_t link_ready;           /* 端点是否就绪 */
};

void ic_link_host_state(struct ic_link_host_state *st);

uint32_t ic_link_cycles_per_sec(void);
/* 协商后的单帧载荷上限；init 成功前为 0。 */
uint32_t ic_link_max_payload(void);
/* 本帧的 mu（回调进入时已确定，可在 sink 内读取）。 */
uint32_t ic_link_current_mu(void);
/* 当前通道上一次**已完成**的帧测量；sink 用它回报 prev_*。 */
const struct ic_timing *ic_link_prev_timing(void);
/* 当前通道的计数（只在 sink 内有效；回调外返回 NULL）。 */
const struct ic_stats *ic_link_stats(void);
/* 全局聚合计数（含 HELLO/非法类型/非帧消息），任何上下文可读。 */
const struct ic_stats *ic_link_stats_total(void);
/* 清零累计极值：当前通道 + 全局（不动其它通道的极值）。 */
void ic_link_reset_stats(void);

#endif /* IC_LINK_H_ */
