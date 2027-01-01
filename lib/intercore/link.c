/* SPDX-License-Identifier: Apache-2.0 */
/*
 * 链路层：RPMsg/OpenAMP 初始化、MU7 通知、通道分发与单帧计时。
 *
 * vring/rsc 契约不变（shm 0x88000000、rsc 0x88220000、MU7），与已删的 rpmsg_echo 应用相同。
 * 差别是：每个通道一个 RPMsg 端点（名字统一 rpmsg-raw，由 Linux rpmsg_chrdev 绑定），
 * 端点上先回答 HELLO 自描述，再按注册的通道类型分发。
 *
 * 计时口径（一条应答里装不下本条消息的 svc，见 link.h 的说明）：
 * 回调进入时定下 mu，应答发出后补上 svc 与 total，并把这一帧的完整测量存为该通道的 prev。
 *
 * 并发约束：所有回调都在 ic_link_run() 这个单线程事件循环里执行；current 指针只在
 * 回调栈内有效。不要在 k_timer/ISR 里回复，reply 会返回 -EAGAIN 而不是串包。
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/logging/log.h>
#include <openamp/open_amp.h>
#include <metal/io.h>
#include <metal/sys.h>
#include <resource_table.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>

#include "clock.h"
#include "link.h"
#include "message.h"
#include "region.h"

#define SHM_NODE DT_CHOSEN(zephyr_ipc_shm)
#define RSC_DDR_ADDR ((uintptr_t)DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_rsc_table)))

/* 日志级别来自 Kconfig（CONFIG_IC_LOG_LEVEL），模块名固定为 intercore。 */
LOG_MODULE_REGISTER(intercore, CONFIG_IC_LOG_LEVEL);

static const struct mbox_dt_spec mbox_tx =
	MBOX_DT_SPEC_GET(DT_CHOSEN(zephyr_ipc), tx);
static const struct mbox_dt_spec mbox_rx =
	MBOX_DT_SPEC_GET(DT_CHOSEN(zephyr_ipc), rx);
static K_SEM_DEFINE(kick, 0, 1);

static struct metal_io_region shm_io, table_io;
static metal_phys_addr_t shm_phys = DT_REG_ADDR(SHM_NODE), table_phys;
static struct rpmsg_virtio_device rvdev;
static struct fw_resource_table *rsc;
static struct virtio_device *vdev;

struct ic_link_channel {
	uint8_t type;
	ic_sink_t sink;
	struct rpmsg_endpoint ept;
	struct ic_timing prev;
	struct ic_stats stats;
	uint32_t current_mu;
	/* 主动发送用：对端地址（首帧学得）与端点指针（首个回调拿到）。 */
	struct rpmsg_endpoint *tx_ept;
	uint32_t dst;
	bool bound;
	uint8_t tx[IC_RPMSG_BUF_SIZE];
};

static struct ic_link_channel channels[IC_LINK_MAX_CHANNELS];
static uint8_t channel_count;
static bool link_ready;

/*
 * 发送缓冲锁：应答在 ic_link_run() 线程，主动发送可能来自定时器/其他线程，
 * 而每个通道只有一份 tx[]，必须串行化组帧。trysend 本身不会阻塞。
 */
static K_MUTEX_DEFINE(tx_lock);
/* 主动上报用序号，和请求/应答的 seq 不共用：host 靠 type 区分事件与应答。 */
static uint32_t event_seq;

/* 当前正在处理的通道：由 endpoint_cb 设置，只在回调栈内有效。 */
static struct ic_link_channel *current;
static uint32_t cur_src;
static volatile uint32_t kick_cycles;
static volatile int kick_pending;
static struct ic_stats total;
/* 协商后的载荷上限，init 成功后非 0。 */
static uint32_t max_payload;

static const struct ic_timing no_timing;

/* 一个 vdev 有 rvq/svq 两个队列，resource table 里也是两个 vring 描述。 */
#define IC_LINK_VRING_COUNT 2u

static void notified(const struct device *dev, mbox_channel_id_t channel_id, void *user_data,
		     struct mbox_msg *data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);
	ARG_UNUSED(user_data);
	ARG_UNUSED(data);

	kick_cycles = ic_clock_get();
	kick_pending = 1;
	k_sem_give(&kick);
}

static int notify_host(void *priv, uint32_t id)
{
	ARG_UNUSED(priv);

	/* 与 Linux 侧约定相同：数据字的 bit16 起是触发的 vring 下标（imx_rproc_kick）。 */
	uint32_t message = id << 16;
	struct mbox_msg msg = {
		.data = &message,
		.size = sizeof(message),
	};
	int ret = mbox_send_dt(&mbox_tx, &msg);

	return ret < 0 ? ret : 0;
}

static int send_raw(struct ic_link_channel *ch, const void *data, size_t len, uint32_t dst,
		    bool count_channel)
{
	int ret = rpmsg_trysendto(&ch->ept, data, len, dst);

	if (ret < 0) {
		if (count_channel) {
			ch->stats.errors++;
		}
		total.errors++;
		return ret;
	}
	if (count_channel) {
		ch->stats.tx++;
	}
	total.tx++;
	return 0;
}

/* 超长时回一条 BAD_LEN 状态应答（8 字节一定装得下），而不是沉默：
 * 沉默会让 host 把“载荷太大”与“M7 挂了”归为同一种超时。 */
static int reply_oversize(struct ic_link_channel *ch, const struct ic_msg_hdr *req)
{
	struct ic_status_reply reply = {
		.status = IC_STATUS_BAD_LEN,
		.op = 0,
		.reserved = 0,
		.value = (uint32_t)max_payload,
	};
	struct ic_msg_hdr *hdr = (struct ic_msg_hdr *)ch->tx;

	hdr->magic = IC_MSG_MAGIC;
	hdr->ver = IC_MSG_VERSION;
	hdr->type = req->type | IC_MSG_REPLY;
	hdr->flags = 0;
	hdr->seq = req->seq;
	hdr->len = (uint16_t)sizeof(reply);
	hdr->reserved = 0;
	memcpy(ch->tx + IC_MSG_HDR_SIZE, &reply, sizeof(reply));
	(void)send_raw(ch, ch->tx, IC_MSG_HDR_SIZE + sizeof(reply), cur_src, true);
	return -EMSGSIZE;
}

/* count_channel=false 用于 HELLO：自描述不应计入业务通道的收发计数。 */
static int reply_from(struct ic_link_channel *ch, const struct ic_msg_hdr *req,
		      const void *payload, size_t len, bool count_channel)
{
	struct ic_msg_hdr *hdr;

	if (ch == NULL || ch != current) {
		/* 回调外或跨通道回复：直接用全局缓冲会串到别的通道，直接拒绝。 */
		return -EAGAIN;
	}
	if (len > IC_MSG_MAX_PAYLOAD || len > max_payload) {
		int ret_oversize = reply_oversize(ch, req);

		return ret_oversize;
	}
	/*
	 * 与主动发送共用通道 tx[]，必须串行化组帧；这里在事件循环线程里，可以等
	 * （另一方持锁只做一次 memcpy + 非阻塞 trysend）。
	 */
	if (k_mutex_lock(&tx_lock, K_FOREVER) != 0) {
		return -EBUSY;
	}
	hdr = (struct ic_msg_hdr *)ch->tx;
	hdr->magic = IC_MSG_MAGIC;
	hdr->ver = IC_MSG_VERSION;
	hdr->type = req->type | IC_MSG_REPLY;
	hdr->flags = 0;
	hdr->seq = req->seq;
	hdr->len = (uint16_t)len;
	hdr->reserved = 0;
	if (len && payload) {
		memcpy(ch->tx + IC_MSG_HDR_SIZE, payload, len);
	}
	int ret = send_raw(ch, ch->tx, IC_MSG_HDR_SIZE + len, cur_src, count_channel);

	k_mutex_unlock(&tx_lock);
	return ret;
}

int ic_link_reply_from(struct ic_link_channel *ch, const struct ic_msg_hdr *req,
		       const void *payload, size_t len)
{
	if (k_is_in_isr()) {
		return -EAGAIN;
	}
	return reply_from(ch, req, payload, len, true);
}

struct ic_link_channel *ic_link_current(void)
{
	return current;
}

int ic_link_reply(const struct ic_msg_hdr *req, const void *payload, size_t len)
{
	return ic_link_reply_from(current, req, payload, len);
}

int ic_link_reply_status(const struct ic_msg_hdr *req, uint8_t status, uint8_t op,
			 uint32_t value)
{
	struct ic_status_reply reply = {
		.status = status,
		.op = op,
		.reserved = 0,
		.value = value,
	};

	return ic_link_reply(req, &reply, sizeof(reply));
}

int ic_link_echo_legacy(const void *data, size_t len)
{
	/* 原样回包不走本层消息头，所以上限是 rpmsg 单帧（496），不是成帧载荷（480）。 */
	if (current == NULL || len > IC_RAW_MAX_PAYLOAD) {
		if (current != NULL) {
			current->stats.errors++;
			total.errors++;
		}
		return -EMSGSIZE;
	}
	return send_raw(current, data, len, cur_src, true);
}

struct ic_link_channel *ic_link_channel(uint8_t type)
{
	for (uint8_t i = 0; i < channel_count; i++) {
		if (channels[i].type == type) {
			return &channels[i];
		}
	}
	return NULL;
}

bool ic_link_bound(const struct ic_link_channel *ch)
{
	return ch != NULL && ch->bound;
}

int ic_link_send(struct ic_link_channel *ch, const void *payload, size_t len)
{
	struct ic_msg_hdr *hdr;
	uint32_t dst;
	int ret;

	if (ch == NULL || !ch->bound || ch->tx_ept == NULL || !link_ready) {
		/* host 还没发过消息：remote 侧此刻不知道对端地址，不能发。 */
		return -ENOTCONN;
	}
	if (len > IC_MSG_MAX_PAYLOAD || len > max_payload) {
		ch->stats.errors++;
		total.errors++;
		return -EMSGSIZE;
	}
	/* 非阻塞拿锁：调用方可能在定时器/实时线程里，不能在这里等。 */
	if (k_mutex_lock(&tx_lock, K_NO_WAIT) != 0) {
		ch->stats.errors++;
		total.errors++;
		return -EBUSY;
	}
	hdr = (struct ic_msg_hdr *)ch->tx;
	hdr->magic = IC_MSG_MAGIC;
	hdr->ver = IC_MSG_VERSION;
	hdr->type = ch->type;
	hdr->flags = IC_MSG_FLAG_EVENT;
	hdr->seq = event_seq++;
	hdr->len = (uint16_t)len;
	hdr->reserved = 0;
	if (len && payload) {
		memcpy(ch->tx + IC_MSG_HDR_SIZE, payload, len);
	}
	dst = ch->dst;
	ret = send_raw(ch, ch->tx, IC_MSG_HDR_SIZE + len, dst, true);
	k_mutex_unlock(&tx_lock);
	return ret;
}

static uint16_t caps_for(uint8_t type)
{
	uint16_t caps = IC_CAP_HELLO;

	switch (type) {
	case IC_MSG_LATENCY:
		caps |= IC_CAP_TIMING;
		break;
	case IC_MSG_CONTROL:
		caps |= IC_CAP_FAULT_INJECT;
		if (ic_region_enabled()) {
			caps |= IC_CAP_REGION;
		}
		if (ic_region_host_generation() != 0U) {
			caps |= IC_CAP_HOST_BOOT_ID;
		}
		break;
	default:
		break;
	}
	return caps;
}

static int reply_hello(struct ic_link_channel *ch, const struct ic_msg_hdr *req)
{
	struct ic_hello_reply reply = {
		.status = IC_STATUS_OK,
		.proto_version = IC_MSG_VERSION,
		.channel_type = ch->type,
		.reserved = 0,
		.caps = caps_for(ch->type),
		.max_payload = (uint16_t)max_payload,
		.uptime_ms = k_uptime_get_32(),
		.cycles_per_sec = ic_clock_per_sec(),
	};

	return reply_from(ch, req, &reply, sizeof(reply), false);
}

static void record_timing(struct ic_link_channel *ch, uint32_t mu, uint32_t svc, uint32_t seq,
			  bool measure)
{
	uint32_t elapsed = mu + svc;

	if (svc > total.max_svc_cycles) {
		total.max_svc_cycles = svc;
	}
	if (elapsed > total.max_total_cycles) {
		total.max_total_cycles = elapsed;
	}
	if (!measure) {
		return;
	}
	ch->prev.seq = seq;
	ch->prev.mu = mu;
	ch->prev.svc = svc;
	ch->prev.total = elapsed;
	if (mu > ch->stats.max_mu_cycles) {
		ch->stats.max_mu_cycles = mu;
	}
	if (svc > ch->stats.max_svc_cycles) {
		ch->stats.max_svc_cycles = svc;
	}
	if (elapsed > ch->stats.max_total_cycles) {
		ch->stats.max_total_cycles = elapsed;
	}
}

static void handle_framed(struct ic_link_channel *ch, const void *data, uint32_t *seq,
			  bool *measure)
{
	const struct ic_msg_hdr *hdr = (const struct ic_msg_hdr *)data;
	const void *payload = (const uint8_t *)data + IC_MSG_HDR_SIZE;

	total.rx_framed++;
	if (hdr->type == IC_MSG_HELLO) {
		/*
		 * 自描述请求不进通道，也不写该通道的 prev/stats：
		 * 否则 host 的 LATENCY 配对会拿到 HELLO 的 prev_seq。
		 */
		*measure = false;
		(void)reply_hello(ch, hdr);
		return;
	}
	ch->stats.rx_framed++;
	*seq = hdr->seq;
	if (hdr->type != ch->type) {
		(void)ic_link_reply_status(hdr, IC_STATUS_BAD_TYPE, hdr->type, 0);
		return;
	}
	if (ch->sink) {
		(void)ch->sink(hdr, payload, hdr->len);
	}
}

static void handle_legacy(struct ic_link_channel *ch, const void *data, size_t len)
{
	ch->stats.rx_legacy++;
	total.rx_legacy++;
	if (ch->type != IC_MSG_ECHO) {
		/* 非帧数据落在业务通道上：只计数，不回包（回包会让发送方以为协议成立）。
		 * 但"帧头 magic 对、版本不对"必须留一次日志，否则 v1 host 看起来只是超时，
		 * 与"M7 挂了"无法区分。
		 */
		ch->stats.errors++;
		total.errors++;
		if (len >= IC_MSG_HDR_SIZE &&
		    ((const struct ic_msg_hdr *)data)->magic == IC_MSG_MAGIC) {
			static bool warned_version;

			if (!warned_version) {
				warned_version = true;
				LOG_WRN("frame version mismatch: got %u, expect %u (host client outdated?)",
					((const struct ic_msg_hdr *)data)->ver,
					IC_MSG_VERSION);
			}
		}
		return;
	}
	(void)ic_link_echo_legacy(data, len);
}

static uint32_t measure_mu(void)
{
	uint32_t mu;

	if (kick_pending) {
		kick_pending = 0;
		mu = ic_clock_get() - kick_cycles;
	} else {
		/* 通知合并：本轮没有独立 MU 事件，排队时间记为已知下限 0。 */
		mu = 0;
	}
	if (mu > total.max_mu_cycles) {
		total.max_mu_cycles = mu;
	}
	return mu;
}

static int endpoint_cb(struct rpmsg_endpoint *ept, void *data, size_t len,
		       uint32_t src, void *priv)
{
	struct ic_link_channel *ch = priv;
	uint32_t entry = ic_clock_get();
	uint32_t seq = IC_SEQ_UNSET;
	bool measure = true;

	ARG_UNUSED(ept);
	if (ch == NULL) {
		return RPMSG_SUCCESS;
	}
	current = ch;
	cur_src = src;
	/* 首帧确定对端地址与端点指针，之后才能在回调外主动发送。 */
	ch->tx_ept = ept;
	ch->dst = src;
	ch->bound = true;
	ch->current_mu = measure_mu();

	if (ic_msg_valid(data, (uint32_t)len)) {
		handle_framed(ch, data, &seq, &measure);
	} else {
		handle_legacy(ch, data, len);
	}
	/* 应答已经发出，到这里才凑齐这一帧的 svc/total。 */
	record_timing(ch, ch->current_mu, ic_clock_get() - entry, seq, measure);
	/* 回调结束就清掉上下文指针：非回调上下文回复必须失败，而不是串到上一个通道。 */
	current = NULL;
	cur_src = 0;
	return RPMSG_SUCCESS;
}

int ic_link_add_channel(uint8_t type, ic_sink_t sink)
{
	uint8_t i;

	if (link_ready) {
		return -EALREADY;
	}
	if (sink == NULL) {
		return -EINVAL;
	}
	/* 0、HELLO 与带应答位的类型永远到不了 sink（HELLO 被 link 层拦截，
	 * 带 0x80 的值是应答类型），注册成功只会变成“通道存在但没反应”。 */
	if (type == 0 || (type & IC_MSG_REPLY) != 0 || type == IC_MSG_HELLO) {
		return -EINVAL;
	}
	if (channel_count >= IC_LINK_MAX_CHANNELS) {
		return -ENOSPC;
	}
	for (i = 0; i < channel_count; i++) {
		if (channels[i].type == type) {
			return -EEXIST;
		}
	}
	channels[channel_count].type = type;
	channels[channel_count].sink = sink;
	channel_count++;
	return 0;
}

static int link_init_vrings(void)
{
	for (uint8_t i = 0; i < IC_LINK_VRING_COUNT; i++) {
		struct fw_rsc_vdev_vring *ring = i ? rsc_table_get_vring1(rsc) :
						     rsc_table_get_vring0(rsc);

		int ret = rproc_virtio_init_vring(vdev, i, ring->notifyid,
						  (void *)(uintptr_t)ring->da, &shm_io,
						  ring->num, ring->align);
		if (ret) {
			return ret;
		}
	}
	return 0;
}

/* metal / resource table / vring / rpmsg 设备初始化。失败就直接返回，不做半初始化回滚：
 * 本函数只在启动时调用一次，失败意味着固件不该继续跑。 */
static int link_setup_virtio(void)
{
	struct metal_init_params params = METAL_INIT_DEFAULTS;
	void *table;
	int size, ret;

	if (!mbox_is_ready_dt(&mbox_tx) || !mbox_is_ready_dt(&mbox_rx)) {
		LOG_ERR("MU7 mailbox not ready");
		return -ENODEV;
	}
	ret = metal_init(&params);
	if (ret) {
		return ret;
	}
	rsc_table_get(&table, &size);
	/*
	 * runtime（Linux 加载）时表已由 Linux 写入并打补丁，不能再覆盖；
	 * embedded（启动链拉起）时该地址还没有有效表，需要把模板放过去。
	 */
	rsc = (struct fw_resource_table *)RSC_DDR_ADDR;
	if (rsc->hdr.ver != 1U) {
		memcpy(rsc, table, size);
	}
	table = rsc;
	table_phys = (uintptr_t)table;
	metal_io_init(&shm_io, (void *)shm_phys, &shm_phys, DT_REG_SIZE(SHM_NODE), -1, 0, NULL);
	metal_io_init(&table_io, table, &table_phys, size, -1, 0, NULL);
	ret = mbox_register_callback_dt(&mbox_rx, notified, NULL);
	if (ret) {
		return ret;
	}
	ret = mbox_set_enabled_dt(&mbox_rx, true);
	if (ret) {
		return ret;
	}

	vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE, VDEV_ID, rsc_table_to_vdev(table),
					&table_io, NULL, notify_host, NULL);
	if (!vdev) {
		return -ENOMEM;
	}
	LOG_INF("waiting for Linux virtio; rsc=%p", table);
	rproc_virtio_wait_remote_ready(vdev);
	ret = link_init_vrings();
	if (ret) {
		return ret;
	}
	return rpmsg_init_vdev(&rvdev, vdev, NULL, &shm_io, NULL);
}

/*
 * 载荷上限按协商值取：Linux 的 MAX_RPMSG_BUF_SIZE 是内核常量，vring 尺寸变化会先在
 * 这里体现。取不到就拒绝启动，避免"宣称 496 实际被静默截断"。
 */
static int link_negotiate_payload(void)
{
	struct rpmsg_device *rdev = rpmsg_virtio_get_rpmsg_device(&rvdev);
	int negotiated = rpmsg_virtio_get_tx_buffer_size(rdev);

	if (negotiated <= (int)IC_MSG_HDR_SIZE) {
		LOG_ERR("rpmsg tx buffer too small: %d", negotiated);
		return -ENOMEM;
	}
	max_payload = (uint32_t)negotiated - IC_MSG_HDR_SIZE;
	if (max_payload > IC_MSG_MAX_PAYLOAD) {
		max_payload = IC_MSG_MAX_PAYLOAD;
	}
	if (max_payload < IC_LINK_MIN_PAYLOAD) {
		LOG_ERR("rpmsg payload %u too small for channel replies", max_payload);
		return -ENOMEM;
	}
	LOG_INF("rpmsg payload: negotiated=%d usable=%u", negotiated, max_payload);
	return 0;
}

static int link_create_endpoints(void)
{
	struct rpmsg_device *rdev = rpmsg_virtio_get_rpmsg_device(&rvdev);
	int ret;

	for (uint8_t i = 0; i < channel_count; i++) {
		/* 本版 OpenAMP 的 rpmsg_create_ept 没有 priv 参数，回调里的 priv 取自
		 * ept->priv（rpmsg.c 的 rpmsg_register_endpoint 转传），所以先填好再注册。
		 */
		channels[i].ept.priv = &channels[i];
		ret = rpmsg_create_ept(&channels[i].ept, rdev, IC_ENDPOINT_NAME,
				       RPMSG_ADDR_ANY, RPMSG_ADDR_ANY, endpoint_cb, NULL);
		if (ret) {
			LOG_ERR("channel %u endpoint failed: %d", i, ret);
			return ret;
		}
		LOG_INF("channel 0x%02x endpoint addr=0x%x", channels[i].type,
			channels[i].ept.addr);
	}
	return 0;
}

/*
 * host 重启检测（协议 v2）：host 每次启动会在共享区控制头写一个新的
 * host_generation；代数变化说明 AP 重启过，而 M7 自己没重启，因此 nameservice
 * 公告状态在 Linux 侧已经丢了。这里销毁旧端点并重建——rpmsg_create_ept() 会重新
 * 走公告，Linux 侧 /dev/rpmsgN 随之恢复。
 */
static uint32_t seen_host_generation;
static bool seen_host_generation_valid;
/* 重建失败后保留重试意图：一次失败不能让 M7 永久失去通道（见评审 P1）。 */
static bool reannounce_pending;
static uint8_t reannounce_attempts;
#define IC_LINK_REANNOUNCE_MAX 5U

/* 端点重建时清掉跨代残留：bound/dst/tx_ept/prev 都属于上一代 host 会话。 */
static void link_channel_reset(struct ic_link_channel *ch)
{
	ch->bound = false;
	ch->tx_ept = NULL;
	ch->dst = RPMSG_ADDR_ANY;
	ch->current_mu = 0;
	ch->prev = no_timing;
}

static void link_check_host_reset(void)
{
	uint32_t gen = ic_region_host_generation();

	if (gen == 0U) {
		return; /* region 未启用或 host 还没写：无事可做 */
	}
	if (!seen_host_generation_valid) {
		seen_host_generation = gen;
		seen_host_generation_valid = true;
		return;
	}
	if (gen != seen_host_generation) {
		seen_host_generation = gen;
		reannounce_pending = true;
		reannounce_attempts = 0;
	}
	if (!reannounce_pending) {
		return;
	}
	if (reannounce_attempts >= IC_LINK_REANNOUNCE_MAX) {
		/* 只报一次，然后停在"无端点"状态等 host 下次重启 */
		if (reannounce_attempts == IC_LINK_REANNOUNCE_MAX) {
			LOG_ERR("giving up re-announcing after %u attempts",
				reannounce_attempts);
			reannounce_attempts++;
		}
		return;
	}

	reannounce_attempts++;
	LOG_WRN("host rebooted (generation=%u), re-announcing %u endpoints (attempt %u/%u)",
		gen, channel_count, reannounce_attempts, IC_LINK_REANNOUNCE_MAX);

	/* 先关门再拆：避免发送路径在销毁循环期间打到已销毁的 ept */
	link_ready = false;
	for (uint8_t i = 0; i < channel_count; i++) {
		link_channel_reset(&channels[i]);
		rpmsg_destroy_ept(&channels[i].ept);
	}
	if (link_create_endpoints() == 0) {
		link_ready = true;
		reannounce_pending = false;
		LOG_INF("endpoints re-announced after host reboot");
	} else {
		LOG_ERR("endpoint re-create failed (attempt %u/%u), retrying",
			reannounce_attempts, IC_LINK_REANNOUNCE_MAX);
	}
}

void ic_link_host_state(struct ic_link_host_state *st)
{
	if (st == NULL) {
		return;
	}
	st->generation = ic_region_host_generation();
	st->seen_generation = seen_host_generation;
	st->generation_valid = seen_host_generation_valid ? 1U : 0U;
	st->reannounce_pending = reannounce_pending ? 1U : 0U;
	st->reannounce_attempts = reannounce_attempts;
	st->link_ready = link_ready ? 1U : 0U;
}

int ic_link_init(void)
{
	int ret;

	if (channel_count == 0) {
		return -EINVAL;
	}
	ret = link_setup_virtio();
	if (!ret) {
		ret = link_negotiate_payload();
	}
	if (!ret) {
		ret = link_create_endpoints();
	}
	if (ret) {
		return ret;
	}
	link_ready = true;
	LOG_INF("link ready: channels=%u payload=%u", channel_count, max_payload);
	return 0;
}

void ic_link_run(void)
{
	for (;;) {
		/*
		 * 200 ms 超时同时承担 host 重启检测：没有 MU 通知时也会醒来检查
		 * 共享区控制头里的 host 启动代数（协议 v2）。不用独立线程是因为
		 * libintercore 是静态库，K_THREAD_DEFINE 在该上下文里不会启动。
		 */
		int ret = k_sem_take(&kick, K_MSEC(200));

		link_check_host_reset();
		if (ret != 0) {
			continue;
		}
		/* MU 通知可能合并：两个 host 分配的 ring id 都要服务。 */
		rproc_virtio_notified(vdev, rsc_table_get_vring0(rsc)->notifyid);
		rproc_virtio_notified(vdev, rsc_table_get_vring1(rsc)->notifyid);
	}
}

uint32_t ic_link_cycles_per_sec(void)
{
	return ic_clock_per_sec();
}

uint32_t ic_link_max_payload(void)
{
	return max_payload;
}

uint32_t ic_link_current_mu(void)
{
	return current ? current->current_mu : 0;
}

const struct ic_timing *ic_link_prev_timing(void)
{
	return current ? &current->prev : &no_timing;
}

const struct ic_stats *ic_link_stats(void)
{
	/* 回调外没有“当前通道”：返回 NULL，避免调用方拿到上一条消息的残留计数。 */
	return current ? &current->stats : NULL;
}

const struct ic_stats *ic_link_stats_total(void)
{
	return &total;
}

void ic_link_reset_stats(void)
{
	/* 只清当前通道 + 全局：LATENCY 的 RESET 不该顺手抹掉别的通道的极值证据。 */
	total.max_mu_cycles = 0;
	total.max_svc_cycles = 0;
	total.max_total_cycles = 0;
	if (current != NULL) {
		current->stats.max_mu_cycles = 0;
		current->stats.max_svc_cycles = 0;
		current->stats.max_total_cycles = 0;
	}
}
