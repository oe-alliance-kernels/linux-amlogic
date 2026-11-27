/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GTX_VMPEG_H
#define GTX_VMPEG_H

struct vframe_s;

#if defined(CONFIG_PROC_FS) && !defined(MODULE)
void gtx_vmpeg_frame(const struct vframe_s *vf);
void gtx_vmpeg_rate_hint(unsigned long duration);
#else
static inline void gtx_vmpeg_frame(const struct vframe_s *vf) {}
static inline void gtx_vmpeg_rate_hint(unsigned long duration) {}
#endif

#endif
