/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NODE_HEALTH_H_
#define NODE_HEALTH_H_

/**
 * @brief Arm the task watchdog on WDOG5 and start the health thread.
 *
 * Must be called after the WDOG driver is initialised (the device is
 * POST_KERNEL, so any call from main()/APPLICATION is late enough).
 *
 * @return 0 on success, negative errno otherwise (no channel means no cover).
 */
int health_init(void);

#endif /* NODE_HEALTH_H_ */
