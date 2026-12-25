/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_EARLYCON_SIMPLEFB_H
#define _LINUX_EARLYCON_SIMPLEFB_H

#ifdef CONFIG_SERIAL_EARLYCON_SIMPLEFB
/* Call this before the memory of the framebuffer is used for anything else. */
void simplefb_stop(void);
#else
static inline void simplefb_stop(void) { }
#endif

#endif
