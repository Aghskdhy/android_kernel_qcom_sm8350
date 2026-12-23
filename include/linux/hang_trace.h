/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_HANG_TRACE_H
#define _LINUX_HANG_TRACE_H

#include <linux/init.h>
#include <linux/types.h>

struct device;
struct device_driver;

#ifdef CONFIG_HANG_TRACE
/* Returns a slot for hang_trace_probe_end() or -ENODEV to skip the probe. */
int hang_trace_probe_begin(struct device *dev, struct device_driver *drv);
void hang_trace_probe_end(int slot);
void hang_trace_initcall(initcall_t fn);
void hang_trace_smc_begin(u32 id);
void hang_trace_smc_end(void);
bool hang_trace_freeze(void);
/* Replaces the screen contents and keeps other output away. */
void simplefb_show(const char *text);
void simplefb_release(void);
#else
static inline int hang_trace_probe_begin(struct device *dev,
					 struct device_driver *drv)
{
	return 0;
}
static inline void hang_trace_probe_end(int slot) { }
static inline void hang_trace_initcall(initcall_t fn) { }
static inline void hang_trace_smc_begin(u32 id) { }
static inline void hang_trace_smc_end(void) { }
static inline bool hang_trace_freeze(void) { return false; }
#endif

#endif
