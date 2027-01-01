/* SPDX-License-Identifier: Apache-2.0 */
/*
 * 通用节点应用：把 lib/intercore 装成一块可运行的 M7 固件。
 *
 * 每个通道一个 RPMsg 端点，端点名统一 rpmsg-raw（Linux rpmsg_chrdev 只按名字绑定），
 * 主循环按注册顺序建端点，HELLO 由 link 层统一应答：
 *   IC_MSG_ECHO    回显（消息层自检，也承接老“原样回包”语义）
 *   IC_MSG_CONTROL 信息查询 / 心跳 / 故障注入
 *   IC_MSG_LATENCY 实时性打点
 *
 * 具体业务（电机、采样等）应当在 channels 目录下新增通道并在下面登记类型，
 * 不要改 link、clock、region 三个基础层。
 */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "channels/control.h"
#include "channels/echo.h"
#include "channels/latency.h"
#include "health.h"
#include "clock.h"
#include "link.h"
#include "message.h"
#include "region.h"
#ifdef CORD_SHM_ENABLE
#include "cord_shm.h"
#endif

LOG_MODULE_REGISTER(node, LOG_LEVEL_INF);

int main(void)
{
	uint32_t mismatches = 0;
	bool ran = false;
	int ret;

	ic_clock_init();
	/* 注册必须在 ic_link_init() 之前：端点由 init 一次性创建，之后不再接受注册。 */
	ret = ic_link_add_channel(IC_MSG_ECHO, channel_echo_handle);
	if (!ret) {
		ret = ic_link_add_channel(IC_MSG_CONTROL, channel_control_handle);
	}
	if (!ret) {
		ret = ic_link_add_channel(IC_MSG_LATENCY, channel_latency_handle);
	}
	if (ret) {
		LOG_ERR("channel registration failed: %d", ret);
		return ret;
	}
	ret = ic_link_init();
	if (ret) {
		LOG_ERR("intercore link init failed: %d", ret);
		return ret;
	}
	if (health_init() != 0) {
		/* 没有通道 = 没有看护：明确记录，不静默继续 */
		LOG_ERR("health init failed; WDOG5 is not in use");
	}
	(void)ic_region_selftest(&mismatches, &ran);
	LOG_INF("node ready: region=%s cycles/s=%u high_res=%d payload=%u",
		ic_region_enabled() ? "on" : "off", ic_clock_per_sec(),
		ic_clock_is_high_res() ? 1 : 0, ic_link_max_payload());
	if (ran) {
		LOG_WRN("region selftest mismatches=%u", mismatches);
	}
#ifdef CORD_SHM_ENABLE
	if (cord_shm_init() != 0) {
		LOG_WRN("cord_shm init skipped or failed");
	}
#endif
	ic_link_run();
	return 0;
}
