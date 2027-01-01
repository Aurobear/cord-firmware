/* SPDX-License-Identifier: Apache-2.0 */
/*
 * 线上消息格式：cord-firmware 固件与 Linux 侧共用的唯一契约。
 *
 * 设计取舍：
 * - 每个通道一个 RPMsg 端点，端点名统一 rpmsg-raw。Linux 的 rpmsg_chrdev 只按名字
 *   匹配（drivers/rpmsg/rpmsg_char.c 的 id_table），每个 NS 通告建一个 /dev/rpmsgN；
 *   用自定义端点名反而拿不到设备节点。
 * - 端点序号由 Linux 按 NS 通告顺序分配，不能用来认通道，因此每个端点都要能回答
 *   IC_MSG_HELLO（由 link 层统一应答，通道代码不参与）。
 * - 兼容老行为：长度 < 16 或 magic 不匹配的消息在 ECHO 端点上按"原样回包"处理，
 *   这样老验收用例（8..496 字节原样回显）不需要改写；这套语义原由 rpmsg_echo 应用
 *   提供，现在由 apps/node 的 ECHO 通道承担。
 * - 本头文件只管格式，不含传输实现：替换传输层不需要改这里。
 */
#ifndef IC_MESSAGE_H_
#define IC_MESSAGE_H_

#include <assert.h>
#include <stdint.h>

#define IC_MSG_MAGIC 0x424C5746u /* "FWLB"，与已发布固件保持同值 */
#define IC_MSG_VERSION 2u
#define IC_MSG_HDR_SIZE 16u

/*
 * 单条 RPMsg 消息的字节上限是 Linux 内核常量，不是 vring 协商值：
 * drivers/rpmsg/virtio_rpmsg_bus.c 的 MAX_RPMSG_BUF_SIZE 写死 512。
 * 一条 RPMsg 消息 = struct rpmsg_hdr(16) + 本层帧(IC_MSG_HDR_SIZE + 载荷)，所以：
 *   非帧原样回包（老行为）            上限 512-16 = 496
 *   成帧消息载荷（本层帧头也要占位）    上限 512-16-16 = 480
 * 运行期真实上限由 link 在 init 后按 rpmsg_virtio_get_tx_buffer_size() 落定（该函数
 * 在 device 角色下已经扣掉 rpmsg_hdr）；下面两个宏只用于静态缓冲与编译期断言。
 */
#define IC_RPMSG_BUF_SIZE 512u
#define IC_RPMSG_HDR_SIZE 16u
#define IC_RAW_MAX_PAYLOAD (IC_RPMSG_BUF_SIZE - IC_RPMSG_HDR_SIZE)
#define IC_MSG_MAX_PAYLOAD (IC_RAW_MAX_PAYLOAD - IC_MSG_HDR_SIZE)

/* 端点名：必须与 Linux rpmsg_chrdev 的匹配名一致，否则不会生成 /dev/rpmsgN。 */
#define IC_ENDPOINT_NAME "rpmsg-raw"

/* 请求 type；回复 = 请求 type | IC_MSG_REPLY */
#define IC_MSG_REPLY 0x80u

/*
 * 头部 flags 位定义。
 * EVENT 表示这是 M7 主动上报的事件，不是对某个请求的应答；host 不应把它
 * 拿去和 pending 请求按 seq 配对。
 */
#define IC_MSG_FLAG_EVENT 0x0001u
#define IC_MSG_ECHO 0x01u    /* 带帧回显，用于验证帧层本身 */
#define IC_MSG_CONTROL 0x02u /* 控制面：信息查询、心跳、故障注入 */
#define IC_MSG_LATENCY 0x03u /* A1：实时性打点 */
#define IC_MSG_HELLO 0x04u   /* 端点自描述：link 层统一应答，通道不参与 */

/* 能力位，HELLO 应答里报告；host 据此决定用哪些通道，不靠端点序号。 */
#define IC_CAP_HELLO 0x0001u
#define IC_CAP_TIMING 0x0002u       /* LATENCY 通道提供 mu/svc 周期打点 */
#define IC_CAP_FAULT_INJECT 0x0004u /* CONTROL 通道提供故障注入命令 */
#define IC_CAP_REGION 0x0008u       /* 共享数据区已启用 */
/*
 * v2 新增：M7 会在 host 启动代数变化时自动重建端点并重新公告（见 region.h 的
 * ic_region_hdr）。host 看到该位才应假定"AP 单独复位后通道会自动回来"。
 */
#define IC_CAP_HOST_BOOT_ID 0x0010u

/* 通用状态码：各通道共用，避免"无应答"同时表示协议错与设备死。 */
#define IC_STATUS_OK 0u
#define IC_STATUS_BAD_OP 1u
#define IC_STATUS_BAD_LEN 2u
#define IC_STATUS_BAD_TYPE 3u
#define IC_STATUS_INTERNAL 4u

struct __attribute__((packed)) ic_msg_hdr {
	uint32_t magic;
	uint8_t ver;
	uint8_t type;
	uint16_t flags;
	uint32_t seq;
	uint16_t len; /* 载荷长度，不含消息头 */
	uint16_t reserved;
};

static_assert(sizeof(struct ic_msg_hdr) == IC_MSG_HDR_SIZE, "消息头必须是 16 字节");

/* 通道错误应答：各通道共用，host 靠 status 区分失败原因。 */
struct __attribute__((packed)) ic_status_reply {
	uint8_t status;
	uint8_t op;
	uint16_t reserved;
	uint32_t value;
};

/*
 * HELLO：每个端点自报"我是哪个通道、支持什么、载荷上限多少"。
 * 存在的理由：多端点后 host 不能靠 /dev/rpmsgN 的序号认通道
 * （序号由 Linux 按 NS 通告顺序分配），必须由 M7 自己说明。
 * 请求载荷为空；应答如下。两个核都是小端，不做字节序转换。
 */
struct __attribute__((packed)) ic_hello_reply {
	uint8_t status;
	uint8_t proto_version; /* = IC_MSG_VERSION */
	uint8_t channel_type;  /* 该端点承载的通道，IC_MSG_* */
	uint8_t reserved;
	uint16_t caps;        /* IC_CAP_* 位图 */
	uint16_t max_payload; /* 协商后的载荷上限（含分片前的单帧上限） */
	uint32_t uptime_ms;   /* M7 侧 uptime（32 位，49.7 天回绕），host 用它识别重启 */
	uint32_t cycles_per_sec;
};

static_assert(sizeof(struct ic_hello_reply) == 16, "HELLO 应答必须是 16 字节");

static inline int ic_msg_valid(const void *data, uint32_t size)
{
	const struct ic_msg_hdr *hdr = (const struct ic_msg_hdr *)data;

	if (size < IC_MSG_HDR_SIZE || hdr->magic != IC_MSG_MAGIC) {
		return 0;
	}
	if (hdr->ver != IC_MSG_VERSION || hdr->len > size - IC_MSG_HDR_SIZE) {
		return 0;
	}
	return 1;
}

#endif /* IC_MESSAGE_H_ */
