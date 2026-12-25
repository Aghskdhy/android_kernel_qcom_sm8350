// SPDX-License-Identifier: GPL-2.0-only
/*
 * Registration of the camera drivers in the order of their dependencies.
 *
 * The camera blocks do not know deferred probing: a block that probes before
 * the CPAS block, or a manager that probes before the blocks that it manages,
 * fails for good.  With one initcall per driver this depended on the order in
 * which the suppliers of the devices bound.  Register the drivers one after
 * the other instead, after the deferred probing of the regulators, clocks,
 * interconnects and IOMMUs that all of them need.
 */

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/of.h>

#include "cam_cpas_api.h"
#include "camera_main.h"

struct camera_component {
	const char *name;
	int (*init)(void);
};

#define CAMERA_COMPONENT(fn)	{ .name = #fn, .init = fn }

static const struct camera_component camera_base[] __initconst = {
	CAMERA_COMPONENT(cam_req_mgr_init),
	CAMERA_COMPONENT(cam_sync_init),
	CAMERA_COMPONENT(cam_smmu_init_module),
	CAMERA_COMPONENT(cam_cpas_dev_init_module),
};

static const struct camera_component camera_blocks[] __initconst = {
	CAMERA_COMPONENT(cam_cdm_intf_init_module),
	CAMERA_COMPONENT(cam_hw_cdm_init_module),

	CAMERA_COMPONENT(cam_csid_ppi170_init_module),
	CAMERA_COMPONENT(cam_ife_csid17x_init_module),
	CAMERA_COMPONENT(cam_ife_csid_lite_init_module),
	CAMERA_COMPONENT(cam_vfe_init_module),
	CAMERA_COMPONENT(cam_isp_dev_init_module),

	CAMERA_COMPONENT(cam_res_mgr_init),
	CAMERA_COMPONENT(cam_cci_init_module),
	CAMERA_COMPONENT(cam_csiphy_init_module),
	CAMERA_COMPONENT(cam_actuator_driver_init),
	CAMERA_COMPONENT(cam_sensor_driver_init),
	CAMERA_COMPONENT(cam_eeprom_driver_init),
	CAMERA_COMPONENT(cam_ois_driver_init),
	CAMERA_COMPONENT(cam_flash_init_module),
	CAMERA_COMPONENT(cam_ir_led_driver_init),

	CAMERA_COMPONENT(cam_a5_init_module),
	CAMERA_COMPONENT(cam_ipe_init_module),
	CAMERA_COMPONENT(cam_bps_init_module),
	CAMERA_COMPONENT(cam_icp_init_module),

	CAMERA_COMPONENT(cam_jpeg_enc_init_module),
	CAMERA_COMPONENT(cam_jpeg_dma_init_module),
	CAMERA_COMPONENT(cam_jpeg_dev_init_module),

	CAMERA_COMPONENT(cam_fd_hw_init_module),
	CAMERA_COMPONENT(cam_fd_dev_init_module),

	CAMERA_COMPONENT(cam_lrme_hw_init_module),
	CAMERA_COMPONENT(cam_lrme_dev_init_module),
};

static void __init camera_register(const struct camera_component *component,
	int num)
{
	int i, rc;

	for (i = 0; i < num; i++) {
		rc = component[i].init();
		if (rc)
			pr_err("camera: %s failed, rc=%d\n",
				component[i].name, rc);
	}
}

static int __init camera_init(void)
{
	struct cam_hw_version camera_version, cpas_version;
	struct device_node *np;
	uint32_t family, caps;
	int rc;

	np = of_find_compatible_node(NULL, NULL, "qcom,cam-req-mgr");
	if (!np)
		return 0;
	of_node_put(np);

	wait_for_device_probe();
	camera_register(camera_base, ARRAY_SIZE(camera_base));
	/* A block that still had to wait for a supplier probes here */
	wait_for_device_probe();

	/* Every other block is a client of CPAS */
	rc = cam_cpas_get_hw_info(&family, &camera_version, &cpas_version,
		&caps);
	if (rc) {
		pr_err("camera: CPAS did not probe, camera disabled, rc=%d\n",
			rc);
		return 0;
	}
	pr_info("camera: family %u, camera %u.%u.%u, cpas %u.%u.%u, caps %#x\n",
		family, camera_version.major, camera_version.minor,
		camera_version.incr, cpas_version.major, cpas_version.minor,
		cpas_version.incr, caps);

	camera_register(camera_blocks, ARRAY_SIZE(camera_blocks));

	rc = cam_dev_mgr_create_subdev_nodes();
	if (rc)
		pr_err("camera: no subdevice nodes, rc=%d\n", rc);
	else
		cam_cci_late_init();

	return 0;
}
late_initcall_sync(camera_init);
