# SPDX-License-Identifier: GPL-2.0-only
ccflags-y := -I$(src)
obj-${CONFIG_USB4} := thunderbolt.o
thunderbolt-objs := nhi.o ctl.o tb.o switch.o cap.o pci.o path.o tunnel.o eeprom.o
thunderbolt-objs += domain.o dma_port.o icm.o property.o xdomain.o lc.o tmu.o usb4.o
thunderbolt-objs += usb4_port.o nvm.o retimer.o quirks.o clx.o
ifneq ($(CONFIG_USB4_APPLE_SOC),)
thunderbolt-objs += path-sleep.o tb-cio-sleep.o
endif

thunderbolt-${CONFIG_ACPI} += acpi.o
thunderbolt-$(CONFIG_DEBUG_FS) += debugfs.o
thunderbolt-$(CONFIG_USB4_CONFIGFS) += configfs.o
thunderbolt-${CONFIG_USB4_KUNIT_TEST} += test.o
CFLAGS_test.o += $(DISABLE_STRUCTLEAK_PLUGIN)

thunderbolt_dma_test-${CONFIG_USB4_DMA_TEST} += dma_test.o
obj-$(CONFIG_USB4_DMA_TEST) += thunderbolt_dma_test.o

thunderbolt_stream-${CONFIG_USB4_STREAM} += stream.o
obj-$(CONFIG_USB4_STREAM) += thunderbolt_stream.o

obj-$(CONFIG_USB4_APPLE_SOC) += thunderbolt_apple.o
thunderbolt_apple-y := apple.o apple-cio-sleep.o apple-dpin-state.o apple-router-sleep.o
thunderbolt_apple-$(CONFIG_USB4_APPLE_DPIN_KUNIT_TEST) += apple-dpin-test.o
obj-$(CONFIG_USB4_APPLE_LINK_LOST_KUNIT_TEST) += apple-link-lost-test.o
