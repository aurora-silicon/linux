/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_DISPLAY_MATCHES_H_
#define _LINUX_SOC_APPLE_DISPLAY_MATCHES_H_

/*
 * Display component masters, including trees without the generic fallback.
 * DART needs the complete set even in a crash kernel without DRM. The DRM
 * driver only binds the optional masters when their backend is enabled.
 */
#define APPLE_DISPLAY_SUBSYSTEM_MATCHES(...) { \
	{ .compatible = "apple,display-subsystem" }, \
	{ .compatible = "apple,t6030-display-subsystem" }, \
	{ .compatible = "apple,t8122-display-subsystem" }, \
	{ .compatible = "apple,t6031-display-subsystem" }, \
	{ .compatible = "apple,t6034-display-subsystem" }, \
	__VA_ARGS__ \
	{} \
}

/* Older boot loaders use the diagnostics name for the same master. */
#define APPLE_DISPLAY_SUBSYSTEM_ALL APPLE_DISPLAY_SUBSYSTEM_MATCHES( \
	{ .compatible = "apple,t8132-display-subsystem" }, \
	{ .compatible = "apple,t8132-display-diagnostics" }, \
)

#endif
