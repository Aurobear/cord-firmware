/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/devicetree.h>
/*
 * resource table 模板随代码一起放在 ITCM（单映像），
 * 由 CONFIG_OPENAMP_COPY_RSC_TABLE 在启动时复制到 DT 的 DDR 地址。
 * 这样 embedded 模式只需一个 -m7 映像。
 */
#include <zephyr/arch/arm/cortex_m/scripts/linker.ld>
SECTIONS
{
	SECTION_PROLOGUE(.resource_table,, SUBALIGN(4))
	{
		KEEP(*(.resource_table*))
	} GROUP_LINK_IN(ROMABLE_REGION)
}

