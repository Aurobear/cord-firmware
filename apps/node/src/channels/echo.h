/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CHANNEL_ECHO_H_
#define CHANNEL_ECHO_H_

#include <stddef.h>

#include "message.h"

/* 带帧回显：验证消息层本身，不参与业务。 */
int channel_echo_handle(const struct ic_msg_hdr *hdr, const void *payload, size_t len);

#endif /* CHANNEL_ECHO_H_ */
