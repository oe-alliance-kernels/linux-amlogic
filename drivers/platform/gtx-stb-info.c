// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

static int gtx_info_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "%s\n", (const char *)seq->private);
	return 0;
}

static int __init gtx_stb_info_init(void)
{
	struct proc_dir_entry *stb, *info;
	const char *model;

	if (of_machine_is_compatible("gtmedia,gt-combo"))
		model = "gtcombo";
	else if (of_machine_is_compatible("gtmedia,gtx-combo"))
		model = "gtxcombo";
	else
		return 0;
	stb = proc_mkdir("stb", NULL);
	if (!stb)
		return -ENOMEM;
	info = proc_mkdir("info", stb);
	if (!info || !proc_mkdir("audio", stb) || !proc_mkdir("fp", stb) || !proc_mkdir("power", stb) ||
	    !proc_create_single_data("model", 0444, info, gtx_info_show, (void *)model) ||
	    !proc_create_single_data("boxtype", 0444, info, gtx_info_show, (void *)model) ||
	    !proc_create_single_data("chipset", 0444, info, gtx_info_show, "s905x3")) {
		proc_remove(stb);
		return -ENOMEM;
	}
	return 0;
}
device_initcall(gtx_stb_info_init);
