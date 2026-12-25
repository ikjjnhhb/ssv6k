/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/init.h>
#include <linux/module.h>

#include "ssv6k.h"

/* Register the SDIO driver when the module is loaded. */
static int __init ssv6k_init(void)
{
	return ssv6k_sdio_register();
}

/* Unregister the SDIO driver; probe/remove handle device cleanup. */
static void __exit ssv6k_exit(void)
{
	ssv6k_sdio_unregister();
}

module_init(ssv6k_init);
module_exit(ssv6k_exit);

MODULE_AUTHOR("SSV6K contributors");
MODULE_DESCRIPTION("Fresh out-of-tree SSV6051 SDIO wireless driver");
MODULE_FIRMWARE(SSV6K_FIRMWARE_NAME);
MODULE_LICENSE("GPL");
