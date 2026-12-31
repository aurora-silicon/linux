# SPDX-License-Identifier: GPL-2.0-only OR MIT

CFLAGS_trace.o = -I$(src)

appledrm-y := apple_drv.o apple_resume.o
appledrm-y += afk.o afk-cmd.o afk-compact.o afk-epic.o dcp.o dcp-fabric.o dcp-fabric-route.o dcp-fabric-tunnel.o dcp-fabric-hdmi.o dcp-fabric-pm.o dcp_backlight.o dptxep.o iomfb.o parser.o systemep.o
appledrm-y += dcp-ext-link.o
appledrm-y += dcp-peer-v26_6.o dcp-peer-v27.o dcp-peer-probe-v27.o
appledrm-$(CONFIG_APPLE_SOC_SLEEP) += dcp-v27-sleep.o dcp-t6030-ext272.o
appledrm-y += dcp-hdmi.o
appledrm-$(CONFIG_DRM_APPLE_CEC) += cec.o
appledrm-$(CONFIG_DRM_APPLE_AUDIO) += audio.o
appledrm-$(CONFIG_DRM_APPLE_AUDIO) += av.o
appledrm-y += connector.o dcp-panel-adt.o dcp-display-metadata.o dcp-180hz.o
appledrm-y += dcp-prc-cal.o
appledrm-y += dcp-ddc.o dcp-dp-link.o
appledrm-y += ibootep.o
appledrm-y += iomfb_v12_3.o
appledrm-y += iomfb_v13_3.o
appledrm-y += iomfb_v14_7_tpl.o
appledrm-y += iomfb_v26_6_desktop.o
appledrm-y += iomfb-properties.o
appledrm-y += iomfb_v14_7.o iomfb_v14_7_link.o
appledrm-$(CONFIG_DRM_APPLE_DCP_T8132) += iomfb_m4.o t8132_ext_drm.o
appledrm-$(CONFIG_DRM_APPLE_DCP_T8152) += t8152_atc.o t8152_aux.o t8152_dptx.o
appledrm-$(CONFIG_DRM_APPLE_DCP_T8152) += t8152_hdmi.o
appledrm-$(CONFIG_DRM_APPLE_DCP_T8152) += iomfb_iboot.o iboot_drm.o
appledrm-y += iomfb_h17p.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += iomfb_h17p_test.o parser_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += iomfb_v27_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += iomfb-properties-test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += iomfb_v13_edr_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += iomfb_external_hdr_hints_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += apple_drv_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += apple_resume_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += apple_unplug_crtc_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += apple_boot_display_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-syslog-test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-route-supplier-test.dtbo.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += parser_mode_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_external_resume_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_external_ready_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_external_announce_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_external_relink_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_hdmi_retry_test.o
appledrm-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_dropped_swap_test.o
appledrm-y += iomfb-client.o
appledrm-$(CONFIG_APPLE_T8122_FW26) += iomfb_v26_6.o iomfb_v26_6_link.o j613_dcp_activate.o
appledrm-y += iomfb_v27.o
appledrm-y += epic/dpavservep.o
appledrm-y += epic/panelavep.o
appledrm-y += plane.o
appledrm-$(CONFIG_DRM_PANIC) += apple_panic.o
ifdef CONFIG_DRM_PANIC
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += apple_panic_test.o
endif
appledrm-y += dcp-indicator.o
appledrm-$(CONFIG_DRM_APPLE_HDCP) += dcp-hdcp.o dcp-hdcp-tx.o


appledrm-$(CONFIG_TRACING) += trace.o

obj-$(CONFIG_DRM_APPLE) += appledrm.o
apple-t8152-typec-y := t8152_typec.o
obj-$(CONFIG_DRM_APPLE_T8152_TYPEC) += apple-t8152-typec.o
apple-dptx-aux-y := dptx-aux.o
obj-$(CONFIG_DRM_APPLE_DPTX_AUX) += apple-dptx-aux.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += afk_test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_backlight_test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-indicator-test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-announce-test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-m4-frame-test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-hdcp-test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp-hdcp-wire-test.o

obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += afk-service-test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_cec_test.o
obj-$(CONFIG_DRM_APPLE_KUNIT_TEST) += dcp_scale_test.o

obj-$(CONFIG_DRM_APPLE_PARSER_KUNIT_TEST) += afkv2-test.o
appledrm-$(CONFIG_DRM_APPLE_PARSER_KUNIT_TEST) += afk-parser-test.o parser-bounds-test.o

appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += parser-test.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += hotplug-test.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += v14-board-test.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += v14-plane-test.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += audio-no-sio-test.dtbo.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += dcp-audio-idle-test.dtbo.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += dcp-h17p-ext-route-test.dtbo.o
appledrm-$(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) += dcp-south-pmgr-test.dtbo.o
