/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __WL2866D_H
#define __WL2866D_H

#include <linux/types.h>

int wl2866d_camera_power_up(uint16_t camera_id);
int wl2866d_camera_power_down(uint16_t camera_id);
int wl2866d_camera_power_up_all(void);
int wl2866d_camera_power_down_all(void);
int wl2866d_camera_power_up_eeprom(void);
int wl2866d_camera_power_down_eeprom(void);

#endif /* __WL2866D_H */
