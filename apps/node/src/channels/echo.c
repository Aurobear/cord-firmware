/* SPDX-License-Identifier: Apache-2.0 */
#include <stddef.h>

#include "echo.h"
#include "link.h"
#include "message.h"

int channel_echo_handle(const struct ic_msg_hdr *hdr, const void *payload, size_t len)
{
	return ic_link_reply(hdr, payload, len);
}
