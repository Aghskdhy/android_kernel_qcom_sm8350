ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera/cam_utils
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera/cam_req_mgr
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera/cam_core
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera/cam_cpas/include
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera/cam_cpas/cpas_top
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera/cam_cpas/camss_top

obj-$(CONFIG_SPECTRA_CAMERA_SDMMAGPIE) += cpas_top/
obj-$(CONFIG_SPECTRA_CAMERA_SDMMAGPIE) += camss_top/
obj-$(CONFIG_SPECTRA_CAMERA_SDMMAGPIE) += cam_cpas_soc.o cam_cpas_intf.o cam_cpas_hw.o