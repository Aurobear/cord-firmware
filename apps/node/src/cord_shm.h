/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NODE_CORD_SHM_H_
#define NODE_CORD_SHM_H_

/*
 * 在 cord-firmware 现有 ic_region 窗口（0x88300000）的 +0x1000 之后初始化 CordOS ic_shm
 * 目录、多域安全页与 1 kHz 状态通道（绝不触碰前 4096B，保留 +0x0 的 ic_region_hdr）。
 *
 * 必须在 ic_region_selftest() 之后调用。
 */
int cord_shm_init(void);

#endif /* NODE_CORD_SHM_H_ */
