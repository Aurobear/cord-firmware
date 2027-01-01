/* SPDX-License-Identifier: Apache-2.0 */
/*
 * health: feed the Zephyr task watchdog from a context that must keep being
 * scheduled.
 *
 * subsys/task_wdt does the work: it tracks channels, feeds the hardware
 * watchdog while channels are alive, and stops scheduling once a channel
 * expires. This file only (a) registers one channel and (b) kicks it from a
 * low-priority thread, so "the scheduler still runs this thread" becomes the
 * health criterion. If a higher-priority thread monopolises the CPU, the kick
 * stops, the channel expires, task_wdt stops feeding WDOG5 and the SM resets
 * only this domain (FAULT_WDOG5 -> lm_reset LM1).
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log.h>
#include <zephyr/task_wdt/task_wdt.h>

#include "health.h"

LOG_MODULE_REGISTER(health, LOG_LEVEL_INF);

#define HEALTH_CHANNEL_TIMEOUT_MS 500
#define HEALTH_KICK_PERIOD_MS     150
#define HEALTH_THREAD_PRIORITY    K_PRIO_PREEMPT(10)

static const struct device *const wdt = DEVICE_DT_GET(DT_NODELABEL(wdog5));
static int health_channel = -1;

static void health_expired(int channel_id, void *user_data)
{
	ARG_UNUSED(user_data);

	/*
	 * Deliberately no sys_reboot() here: task_wdt stops rescheduling after the
	 * callback, so WDOG5 expires and the SM performs lm_reset(LM1). Calling
	 * sys_reboot() would issue a core-level NVIC_SystemReset instead of the
	 * FCCU path this design relies on.
	 */
	LOG_ERR("task_wdt channel %d expired; WDOG5 will reset this domain", channel_id);
}

static void health_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		if (health_channel >= 0) {
			task_wdt_feed(health_channel);
		}
		k_msleep(HEALTH_KICK_PERIOD_MS);
	}
}

K_THREAD_DEFINE(health_tid, 1024, health_thread, NULL, NULL, NULL,
		HEALTH_THREAD_PRIORITY, 0, 0);

int health_init(void)
{
	int ret;

	if (!device_is_ready(wdt)) {
		LOG_ERR("WDOG5 device not ready");
		return -ENODEV;
	}

	ret = task_wdt_init(wdt);
	if (ret != 0) {
		LOG_ERR("task_wdt_init failed: %d", ret);
		return ret;
	}

	health_channel = task_wdt_add(HEALTH_CHANNEL_TIMEOUT_MS, health_expired, NULL);
	if (health_channel < 0) {
		LOG_ERR("task_wdt_add failed: %d", health_channel);
		return health_channel;
	}

	LOG_INF("task_wdt armed: channel=%d timeout=%d ms (kick every %d ms)",
		health_channel, HEALTH_CHANNEL_TIMEOUT_MS, HEALTH_KICK_PERIOD_MS);
	return 0;
}
