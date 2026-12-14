/*
 * gpu.h - shared helpers of the display drivers in core/drivers/gpu/
 * (EDID parsing, the standard mode list, logging). The drivers themselves
 * use only kapi.h; each registers a display_t (kapi.h "displays").
 */
#ifndef PORTALS_GPU_H
#define PORTALS_GPU_H

#include "kapi.h"

#define GPU_MAX_MODES 48

/* Parse an EDID block (128+ bytes): the detailed timings (the first one is
 * the monitor's preferred mode, flagged DMODE_PREFERRED), the established
 * and the standard timings. All modes get DMODE_EDID. Returns the count
 * (0 if the header or checksum is wrong). */
int  gpu_edid_modes(const u8 *edid, int len, display_mode_t *out, int max);
/* The monitor's name from the EDID (descriptor 0xFC), "" if none. */
void gpu_edid_name(const u8 *edid, int len, char *name, int n);

/* Build a display's mode list: the EDID modes plus the common VESA/PC
 * resolutions (60 Hz), keeping those within max_w x max_h, >= 640x480 and
 * fitting in vram (0 = no limit) at 32 bits per pixel; sorted by size,
 * duplicates removed; the current mode flagged DMODE_CURRENT. If no EDID
 * mode is preferred, `preferred` (w << 16 | h, 0 = none) is. */
int  gpu_build_modes(const display_mode_t *edid, int nedid, u32 max_w, u32 max_h, u64 vram,
                     u32 preferred, const display_mode_t *cur, display_mode_t *out, int max);
/* Is w x h @ refresh one of the modes (refresh 0 = any)? */
int  gpu_mode_listed(const display_mode_t *m, int n, u32 w, u32 h, u32 refresh);
/* "[gpu] NAME: 640x480 800x600 ... (preferred WxH)" on the log */
void gpu_log_modes(display_t *d);

#endif
