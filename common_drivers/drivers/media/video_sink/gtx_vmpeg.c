// SPDX-License-Identifier: GPL-2.0-only
/* Read-only Enigma2 status for the primary Amlogic VFM receiver. */
#include <linux/gtmedia-combo.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/amlogic/media/vfm/vframe.h>

#include "gtx_vmpeg.h"

#if defined(CONFIG_PROC_FS) && !defined(MODULE)
enum gtx_vmpeg_field {
	GTX_XRES,
	GTX_YRES,
	GTX_PROGRESSIVE,
	GTX_FRAMERATE,
	GTX_GAMMA,
};

static const char * const gtx_vmpeg_names[] = {
	[GTX_XRES] = "xres",
	[GTX_YRES] = "yres",
	[GTX_PROGRESSIVE] = "progressive",
	[GTX_FRAMERATE] = "framerate",
	[GTX_GAMMA] = "gamma",
};

static DEFINE_SPINLOCK(gtx_vmpeg_lock);
static bool gtx_vmpeg_enabled;
static struct {
	u32 width, height, scan, duration;
	u32 hint, signal_type;
} gtx_vmpeg;

void gtx_vmpeg_rate_hint(unsigned long duration)
{
	unsigned long flags;

	if (!READ_ONCE(gtx_vmpeg_enabled))
		return;
	spin_lock_irqsave(&gtx_vmpeg_lock, flags);
	gtx_vmpeg.hint = duration <= U32_MAX ? duration : 0;
	spin_unlock_irqrestore(&gtx_vmpeg_lock, flags);
}

void gtx_vmpeg_frame(const struct vframe_s *vf)
{
	unsigned long flags;
	u32 width = 0, height = 0, scan = 0, duration = 0;

	if (!READ_ONCE(gtx_vmpeg_enabled))
		return;
	if (vf && vf->source_type == VFRAME_SOURCE_TYPE_OTHERS &&
	    !(vf->flag & (VFRAME_FLAG_EMPTY_FRAME_V4L | VFRAME_FLAG_FAKE_FRAME)) &&
	    !(vf->type & VIDTYPE_V4L_EOS)) {
		width = vf->type & VIDTYPE_COMPRESS ? vf->compWidth : vf->width;
		height = vf->type & VIDTYPE_COMPRESS ? vf->compHeight : vf->height;
		scan = (vf->type_original ?: vf->type) & VIDTYPE_TYPEMASK;
		/* A field or a repeated picture does not give a whole-frame period. */
		if (scan == VIDTYPE_PROGRESSIVE &&
		    (vf->type & VIDTYPE_TYPEMASK) == VIDTYPE_PROGRESSIVE &&
		    !vf->duration_pulldown)
			duration = vf->duration;
	}
	spin_lock_irqsave(&gtx_vmpeg_lock, flags);
	if (!vf)
		gtx_vmpeg.hint = 0;
	gtx_vmpeg.width = width;
	gtx_vmpeg.height = height;
	gtx_vmpeg.scan = scan;
	gtx_vmpeg.signal_type = width && height ? vf->signal_type : 0;
	gtx_vmpeg.duration = duration;
	spin_unlock_irqrestore(&gtx_vmpeg_lock, flags);
}

/* vmpeg12's frame_rate_tab truncates the NTSC periods to 96 kHz ticks. */
static u32 gtx_vmpeg_millihz(u32 duration)
{
	switch (duration) {
	case 96000000 / 23976:
		return 23976;
	case 96000000 / 29970:
		return 29970;
	case 96000000 / 59940:
		return 59940;
	default:
		return DIV_ROUND_CLOSEST_ULL(96000000ULL, duration);
	}
}

static int gtx_vmpeg_show(struct seq_file *seq, void *unused)
{
	unsigned long flags;
	enum gtx_vmpeg_field field = (unsigned long)seq->private;
	u32 width, height, scan, duration, signal_type;

	spin_lock_irqsave(&gtx_vmpeg_lock, flags);
	width = gtx_vmpeg.width;
	height = gtx_vmpeg.height;
	scan = gtx_vmpeg.scan;
	signal_type = gtx_vmpeg.signal_type;
	duration = gtx_vmpeg.hint ?: gtx_vmpeg.duration;
	spin_unlock_irqrestore(&gtx_vmpeg_lock, flags);
	if (!width || !height)
		return -ENODATA;

	switch (field) {
	case GTX_XRES:
	case GTX_YRES:
		seq_printf(seq, "%08x\n", field == GTX_XRES ? width : height);
		break;
	case GTX_PROGRESSIVE:
		if (scan != VIDTYPE_PROGRESSIVE && scan != VIDTYPE_INTERLACE_TOP &&
		    scan != VIDTYPE_INTERLACE_BOTTOM)
			return -ENODATA;
		seq_printf(seq, "%u\n", (unsigned int)(scan == VIDTYPE_PROGRESSIVE));
		break;
	case GTX_GAMMA:
		/* The decoder folds the alternative transfer SEI into the frame's VUI. */
		switch ((signal_type >> 8) & 0xff) {
		case 16: /* SMPTE ST 2084 */
		case 0x30: /* Amlogic HDR10+ marker, with a PQ base layer */
			seq_puts(seq, "2\n");
			break;
		case 18: /* ARIB STD-B67 */
			seq_puts(seq, "3\n");
			break;
		default:
			seq_puts(seq, "0\n");
		}
		break;
	case GTX_FRAMERATE:
		if (!duration)
			return -ENODATA;
		seq_printf(seq, "%u\n", gtx_vmpeg_millihz(duration));
		break;
	}
	return 0;
}

static int __init gtx_vmpeg_init(void)
{
	struct proc_dir_entry *vmpeg, *primary;
	unsigned long i;

	if (!gtmedia_is_combo())
		return 0;
	/* The GTX platform driver creates /proc/stb in its device_initcall. */
	vmpeg = proc_mkdir("stb/vmpeg", NULL);
	if (!vmpeg)
		return -ENOMEM;
	primary = proc_mkdir("0", vmpeg);
	if (!primary)
		goto failed;
	for (i = 0; i < ARRAY_SIZE(gtx_vmpeg_names); i++)
		if (!proc_create_single_data(gtx_vmpeg_names[i], 0444, primary,
					     gtx_vmpeg_show, (void *)i))
			goto failed;
	WRITE_ONCE(gtx_vmpeg_enabled, true);
	return 0;
failed:
	proc_remove(vmpeg);
	return -ENOMEM;
}
late_initcall(gtx_vmpeg_init);
#endif
