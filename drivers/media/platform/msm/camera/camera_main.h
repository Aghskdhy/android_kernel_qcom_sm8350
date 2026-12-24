/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAMERA_MAIN_H_
#define _CAMERA_MAIN_H_

#include <linux/init.h>

/* base */
int __init cam_req_mgr_init(void);
int __init cam_sync_init(void);
int __init cam_smmu_init_module(void);
int __init cam_cpas_dev_init_module(void);
int __init cam_cdm_intf_init_module(void);
int __init cam_hw_cdm_init_module(void);

/* isp */
int __init cam_csid_ppi170_init_module(void);
int __init cam_ife_csid17x_init_module(void);
int __init cam_ife_csid_lite_init_module(void);
int __init cam_vfe_init_module(void);
int __init cam_isp_dev_init_module(void);

/* sensor */
int __init cam_res_mgr_init(void);
int __init cam_cci_init_module(void);
int __init cam_csiphy_init_module(void);
int __init cam_actuator_driver_init(void);
int __init cam_sensor_driver_init(void);
int __init cam_eeprom_driver_init(void);
int __init cam_ois_driver_init(void);
int __init cam_flash_init_module(void);
int __init cam_ir_led_driver_init(void);

/* icp */
int __init cam_a5_init_module(void);
int __init cam_ipe_init_module(void);
int __init cam_bps_init_module(void);
int __init cam_icp_init_module(void);

/* jpeg, fd, lrme */
int __init cam_jpeg_enc_init_module(void);
int __init cam_jpeg_dma_init_module(void);
int __init cam_jpeg_dev_init_module(void);
int __init cam_fd_hw_init_module(void);
int __init cam_fd_dev_init_module(void);
int __init cam_lrme_hw_init_module(void);
int __init cam_lrme_dev_init_module(void);

/* once every subdevice exists */
int cam_dev_mgr_create_subdev_nodes(void);
int __init cam_cci_late_init(void);

#endif /* _CAMERA_MAIN_H_ */
