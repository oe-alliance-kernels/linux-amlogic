/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_GTMEDIA_COMBO_H
#define _LINUX_GTMEDIA_COMBO_H

#include <linux/of.h>

static inline bool gtmedia_is_combo(void)
{
	return of_machine_is_compatible("gtmedia,gt-combo") ||
	       of_machine_is_compatible("gtmedia,gtx-combo");
}

#endif
