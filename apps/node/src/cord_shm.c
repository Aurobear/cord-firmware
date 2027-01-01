/* SPDX-License-Identifier: Apache-2.0 */
/*
 * CordOS ic_shm M7 侧数据面发布器（挂在 cord-firmware 既有 apps/node 与 lib/intercore 之上）：
 *
 * 内存映射（基于 ic_region_get()->addr，对齐 DT firmware-data@88300000）：
 *   [+0x0000, +0x0FFF] : 完整保留（liveness-wdt / cord-firmware 的 +0x0 64B ic_region_hdr）
 *   [+0x1000, +0x1FFF] : cord_ic_dir_t       (4096B，启动一次性写入)
 *   [+0x2000, +0x23FF] : cord_safety_page_t  (1024B，1kHz 更新 Domain 0 心跳槽)
 *   [+0x3000, +0x39BF] : SNAPSHOT_RING       (cord/actuator/m7/state，4 关节 × 128B，4 槽)
 *
 * 所有跨核写入仅使用 32 位对齐字搬运 + cord_barrier_ic_store()（零 RMW 指令）。
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <cord/barrier.h>
#include <cord/pod/joint.h>
#include <cord/shm_layout.h>
#include <cord/version.h>

#include "clock.h"
#include "cord_shm.h"
#include "region.h"

LOG_MODULE_REGISTER(cord_shm, LOG_LEVEL_INF);

extern void copy_words32(void *dst, const void *src, uint32_t bytes);

#define CORD_M7_DIR_OFFSET       0x1000u
#define CORD_M7_SAFETY_OFFSET    0x2000u
#define CORD_M7_CHAN_OFFSET       0x3000u
#define CORD_M7_MIN_REGION_BYTES 0x4000u

#define CORD_M7_CHAN_NAME        "cord/actuator/m7/state"
#define CORD_M7_JOINT_COUNT      4u
#define CORD_M7_RING_DEPTH       8u
#define CORD_M7_SLOT_STRIDE      ((uint32_t)sizeof(cord_joint_state_t)) /* 128B */
#define CORD_M7_PAYLOAD_BYTES    (CORD_M7_SLOT_STRIDE * CORD_M7_JOINT_COUNT) /* 512B */
#define CORD_M7_FRAME_STRIDE     (64u + CORD_M7_PAYLOAD_BYTES) /* 576B (64B aligned) */
#define CORD_M7_CHAN_TOTAL_BYTES (CORD_SHM_HDR_BYTES + CORD_M7_RING_DEPTH * CORD_M7_FRAME_STRIDE)

#define CORD_M7_LAYOUT_HASH      0x434F52444D373031ULL /* "CORDM701" */
#define CORD_M7_SESSION_ID       0x4D370001u
#define CORD_M7_DOMAIN_ID        0u
#define CORD_M7_HB_TIMEOUT_MS    50u

#define CORD_M7_THREAD_STACK     2048
#define CORD_M7_THREAD_PRIO      K_PRIO_PREEMPT(4)

static K_THREAD_STACK_DEFINE(cord_shm_stack, CORD_M7_THREAD_STACK);
static struct k_thread cord_shm_thread_data;
static struct k_timer g_tick_timer;
static K_SEM_DEFINE(g_tick_sem, 0, 1);

static void cord_tick_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_sem_give(&g_tick_sem);
}

/* 避免在 4KB 主线程 / 2KB 工作线程栈上分配 4KB 目录与 1KB 安全页缓冲 */
static cord_ic_dir_t g_dir_tmp;
static cord_safety_page_t g_safety_tmp;
static cord_shm_hdr_t g_hdr_tmp;
static cord_joint_state_t g_joints_tmp[CORD_M7_JOINT_COUNT];

static uint8_t *g_base;
static uint32_t g_region_bytes;
static uint32_t g_write_seq;
static uint32_t g_last_cycles;
static uint64_t g_acc_cycles;

/* 将 M7 32 位 DWT 高频周期计数器扩展为 64 位单调纳秒时间戳 */
static uint64_t m7_now_mono_ns(void)
{
	uint32_t now = ic_clock_get();
	uint32_t delta = now - g_last_cycles;
	uint32_t cps = ic_clock_per_sec();

	g_last_cycles = now;
	g_acc_cycles += (uint64_t)delta;
	if (cps == 0u) {
		return (uint64_t)k_uptime_get() * 1000000ULL;
	}
	return (g_acc_cycles / (uint64_t)cps) * 1000000000ULL +
	       ((g_acc_cycles % (uint64_t)cps) * 1000000000ULL) / (uint64_t)cps;
}

static void zero_words32(void *dst, uint32_t bytes)
{
	uint32_t *w = (uint32_t *)dst;
	uint32_t n = bytes >> 2;

	for (uint32_t i = 0u; i < n; ++i) {
		cord_store_u32(w + i, 0u);
	}
}

static void init_safety_page(cord_safety_page_t *pg, uint64_t now_ns)
{
	cord_safety_page_t *tmp = &g_safety_tmp;

	memset(tmp, 0, sizeof(*tmp));
	tmp->magic = CORD_SAFETY_MAGIC;
	tmp->abi_version = CORD_ABI_VERSION;
	tmp->page_size = CORD_SAFETY_PAGE_BYTES;
	tmp->max_domains = CORD_SAFETY_MAX_DOMAINS;
	tmp->active_domain_mask = (1u << CORD_M7_DOMAIN_ID);
	tmp->global_critical_mask = (1u << CORD_M7_DOMAIN_ID);
	tmp->estop_only_mask = 0u;
	tmp->incompat_flags = CORD_INCOMPAT_F_IC_SHM;
	tmp->layout_hash = CORD_M7_LAYOUT_HASH;
	tmp->ic_layout_hash = CORD_M7_LAYOUT_HASH;
	tmp->shm_instance_id = CORD_M7_SESSION_ID;

	tmp->cl1_seqlock = 2u;
	tmp->global_session_id = CORD_M7_SESSION_ID;
	tmp->global_estop_latch = 0u;
	tmp->estop_source_mask = 0u;
	tmp->proxy_flags = 0u;
	tmp->state_revision = 1u;
	tmp->superseded = 0u;

	tmp->domains[CORD_M7_DOMAIN_ID].seqlock = 2u;
	tmp->domains[CORD_M7_DOMAIN_ID].domain_id = CORD_M7_DOMAIN_ID;
	tmp->domains[CORD_M7_DOMAIN_ID].domain_session_id = CORD_M7_SESSION_ID;
	tmp->domains[CORD_M7_DOMAIN_ID].active_epoch = 1u;
	tmp->domains[CORD_M7_DOMAIN_ID].domain_fsm_state = CORD_FSM_RUN;
	tmp->domains[CORD_M7_DOMAIN_ID].domain_flags = CORD_DOM_F_ONLINE;
	tmp->domains[CORD_M7_DOMAIN_ID].fault_scope = CORD_FAULT_SCOPE_GLOBAL;
	tmp->domains[CORD_M7_DOMAIN_ID].fault_summary_bits = 0u;
	tmp->domains[CORD_M7_DOMAIN_ID].heartbeat = 1u;
	tmp->domains[CORD_M7_DOMAIN_ID].heartbeat_timeout_ms = CORD_M7_HB_TIMEOUT_MS;
	tmp->domains[CORD_M7_DOMAIN_ID].last_update_mono_ns = now_ns;
	tmp->domains[CORD_M7_DOMAIN_ID].domain_revision = 1u;

	copy_words32(pg, tmp, (uint32_t)sizeof(*tmp));
	cord_barrier_ic_store();
}

static void init_channel(uint8_t *chan_base)
{
	cord_shm_hdr_t *hdr = &g_hdr_tmp;

	zero_words32(chan_base, CORD_M7_CHAN_TOTAL_BYTES);

	memset(hdr, 0, sizeof(*hdr));
	hdr->magic = CORD_SHM_MAGIC;
	hdr->abi_version = CORD_ABI_VERSION;
	hdr->hdr_size = CORD_SHM_HDR_BYTES;
	hdr->kind = CORD_CH_SNAPSHOT_RING;
	hdr->compat_flags = 0u;
	hdr->incompat_flags = CORD_INCOMPAT_F_IC_SHM | CORD_INCOMPAT_F_RT_NO_SYSCALL;
	hdr->shm_instance_id = CORD_M7_SESSION_ID;
	hdr->max_readers = 0u;
	hdr->layout_hash = CORD_M7_LAYOUT_HASH;
	hdr->schema_hash = 0ULL;
	hdr->slot_stride_bytes = CORD_M7_SLOT_STRIDE;
	hdr->slot_count = CORD_M7_JOINT_COUNT;
	hdr->ring_depth = CORD_M7_RING_DEPTH;
	hdr->data_offset_bytes = CORD_SHM_HDR_BYTES;
	hdr->total_size_bytes = CORD_M7_CHAN_TOTAL_BYTES;
	hdr->lease_timeout_ms = 0u;
	strncpy(hdr->name, CORD_M7_CHAN_NAME, sizeof(hdr->name) - 1u);
	hdr->write_seq = 0u;
	hdr->latest_idx = 0u;
	hdr->superseded = 0u;
	hdr->writer_pid = 0u;
	hdr->writer_heartbeat = 0u;
	hdr->writer_session_id = CORD_M7_SESSION_ID;

	copy_words32(chan_base, hdr, (uint32_t)sizeof(*hdr));
	cord_barrier_ic_store();
}

static void init_ic_dir(cord_ic_dir_t *dir, uint32_t region_bytes)
{
	cord_ic_dir_t *tmp = &g_dir_tmp;

	memset(tmp, 0, sizeof(*tmp));
	/* 最后再置 magic，防止 A55 在目录未写完前就解析到半初始化条目 */
	tmp->magic = 0u;
	tmp->abi_version = CORD_ABI_VERSION;
	tmp->entry_count = 1u;
	tmp->region_total_bytes = region_bytes;
	tmp->ic_layout_hash = CORD_M7_LAYOUT_HASH;
	tmp->safety_page_offset_bytes = CORD_M7_SAFETY_OFFSET;
	tmp->safety_page_bytes = CORD_SAFETY_PAGE_BYTES;

	tmp->entries[0].kind = CORD_CH_SNAPSHOT_RING;
	tmp->entries[0].offset_bytes = CORD_M7_CHAN_OFFSET;
	tmp->entries[0].size_bytes = CORD_M7_CHAN_TOTAL_BYTES;
	tmp->entries[0].flags = 0u;
	tmp->entries[0].schema_hash = 0ULL;
	strncpy(tmp->entries[0].name, CORD_M7_CHAN_NAME, sizeof(tmp->entries[0].name) - 1u);

	copy_words32(dir, tmp, (uint32_t)sizeof(*tmp));
	cord_barrier_ic_store();
	cord_store_u32(&dir->magic, CORD_IC_DIR_MAGIC);
	cord_barrier_ic_store();
}

static void publish_tick(uint32_t seq, uint64_t now_ns)
{
	uint8_t *chan_base = g_base + CORD_M7_CHAN_OFFSET;
	cord_shm_hdr_t *hdr = (cord_shm_hdr_t *)(void *)chan_base;
	uint32_t idx = (seq - 1u) & (CORD_M7_RING_DEPTH - 1u);
	cord_snap_slot_hdr_t *slot = (cord_snap_slot_hdr_t *)(void *)(chan_base +
		CORD_SHM_HDR_BYTES + idx * CORD_M7_FRAME_STRIDE);
	uint8_t *payload_dst = (uint8_t *)(void *)(slot + 1);

	cord_joint_state_t *joints = g_joints_tmp;
	uint32_t s;

	memset(joints, 0, sizeof(g_joints_tmp));
	for (uint32_t j = 0u; j < CORD_M7_JOINT_COUNT; ++j) {
		double phase = (double)((seq + j * 100u) % 1000u) * 0.001;
		joints[j].stamp_mono_ns = now_ns;
		joints[j].q = phase;
		joints[j].dq = 1.0;
		joints[j].tau = 0.1 * (double)(j + 1u);
		joints[j].q_motor = phase;
		joints[j].dq_motor = 1.0;
		joints[j].tau_motor = 0.1 * (double)(j + 1u);
		joints[j].update_seq = seq;
		joints[j].hal_session_id = CORD_M7_SESSION_ID;
		joints[j].control_epoch = 1u;
		joints[j].joint_id = j;
		joints[j].state_flags = CORD_JSTATE_F_ONLINE | CORD_JSTATE_F_ENABLED | CORD_JSTATE_F_CALIBRATED;
		joints[j].mode_actual = CORD_ACT_MODE_CSP;
		joints[j].motor_temp_c = 36.5f;
		joints[j].driver_temp_c = 34.0f;
		joints[j].bus_voltage_v = 48.0f;
		joints[j].phase_current_a = 0.25f;
	}

	/* Seqlock 奇数进入写入 */
	s = cord_load_u32(&slot->seqlock);
	if ((s & 1u) != 0u) {
		s += 1u;
	}
	cord_store_u32(&slot->seqlock, s + 1u);
	cord_barrier_ic_store();

	copy_words32(payload_dst, joints, CORD_M7_PAYLOAD_BYTES);
	cord_store_u32(&slot->frame_seq, seq);
	{
		uint64_t ts = now_ns;
		copy_words32(&slot->write_mono_ns, &ts, (uint32_t)sizeof(ts));
	}
	cord_store_u32(&slot->payload_bytes, CORD_M7_PAYLOAD_BYTES);
	cord_store_u32(&slot->frame_flags, 0u);
	cord_store_u32(&slot->writer_session_id, CORD_M7_SESSION_ID);

	cord_barrier_ic_store();
	cord_store_u32(&slot->seqlock, s + 2u);
	cord_barrier_ic_store();

	cord_store_u32(&hdr->latest_idx, idx);
	cord_store_u32(&hdr->write_seq, seq);
	cord_store_u32(&hdr->writer_heartbeat, seq);
	cord_barrier_ic_store();

	/* 同步更新多域安全页 Domain 0 心跳槽 */
	{
		cord_safety_page_t *pg = (cord_safety_page_t *)(void *)(g_base + CORD_M7_SAFETY_OFFSET);
		cord_domain_slot_t *dom = &pg->domains[CORD_M7_DOMAIN_ID];
		uint32_t ds = cord_load_u32(&dom->seqlock);

		if ((ds & 1u) != 0u) {
			ds += 1u;
		}
		cord_store_u32(&dom->seqlock, ds + 1u);
		cord_barrier_ic_store();

		cord_store_u32(&dom->heartbeat, seq);
		{
			uint64_t ts = now_ns;
			copy_words32(&dom->last_update_mono_ns, &ts, (uint32_t)sizeof(ts));
		}

		cord_barrier_ic_store();
		cord_store_u32(&dom->seqlock, ds + 2u);
		cord_barrier_ic_store();
	}
}

static void cord_shm_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* 经 k_timer(K_TICKS(1)) 按 1024 Hz 硬节拍触发（绝不阻塞 RPMsg 与 WDOG5 health 线程） */
	while (1) {
		k_sem_take(&g_tick_sem, K_FOREVER);
		g_write_seq += 1u;
		publish_tick(g_write_seq, m7_now_mono_ns());
	}
}

int cord_shm_init(void)
{
	const struct ic_region_desc *reg = ic_region_get();
	uint64_t now_ns;

	if (!ic_region_enabled() || reg == NULL || reg->addr == 0u ||
	    reg->size < CORD_M7_MIN_REGION_BYTES) {
		LOG_WRN("cord_shm disabled: ic_region not enabled or too small");
		return -ENODEV;
	}

	g_base = (uint8_t *)reg->addr;
	g_region_bytes = (uint32_t)reg->size;
	g_write_seq = 0u;
	g_last_cycles = ic_clock_get();
	g_acc_cycles = 0ULL;
	now_ns = m7_now_mono_ns();

	/* 先清零 +0x1000..+0x23FF 区域（绝不触碰 +0x0000..+0x0FFF！） */
	init_safety_page((cord_safety_page_t *)(void *)(g_base + CORD_M7_SAFETY_OFFSET), now_ns);
	init_channel(g_base + CORD_M7_CHAN_OFFSET);
	init_ic_dir((cord_ic_dir_t *)(void *)(g_base + CORD_M7_DIR_OFFSET), g_region_bytes);

	/* 先发第一帧再启动 1 kHz 线程 */
	g_write_seq = 1u;
	publish_tick(g_write_seq, m7_now_mono_ns());

	k_thread_create(&cord_shm_thread_data, cord_shm_stack,
			K_THREAD_STACK_SIZEOF(cord_shm_stack),
			cord_shm_thread, NULL, NULL, NULL,
			CORD_M7_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&cord_shm_thread_data, "cord_shm_1khz");
	k_timer_init(&g_tick_timer, cord_tick_expiry, NULL);
	k_timer_start(&g_tick_timer, K_TICKS(1), K_TICKS(1));

	LOG_INF("cord_shm ready: base=0x%08lx size=0x%x chan=%s (%u joints, 1kHz)",
		(unsigned long)reg->addr, g_region_bytes,
		CORD_M7_CHAN_NAME, CORD_M7_JOINT_COUNT);
	return 0;
}
