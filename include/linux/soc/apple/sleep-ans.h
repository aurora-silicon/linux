/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_SLEEP_ANS_H_
#define _LINUX_SOC_APPLE_SLEEP_ANS_H_
#include <linux/compiler_types.h>
#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>
struct device;
struct pci_dev;
struct module;
typedef int (*apple_sleep_links_fn)(int (*enter)(void));
/*
 * ANS's sleep owner on T6050, whose final stop the sleep makes in its last steps.
 * check is read-only/noirq. stop runs only after all returnable checks; its error
 * cannot cancel the commit. The sleep owns the RUN clear and the domains.
 * domains_ready is a real wake's receipt, never a request to raise power. The owner
 * registers from its own .suspend only.
 */
enum apple_managed_smc_step {
	APPLE_MANAGED_OPEN,
	APPLE_MANAGED_CLOSE,
	APPLE_MANAGED_POWER,
	APPLE_MANAGED_NOTIFY,
	APPLE_MANAGED_AP_IDLE, /* 1 if a consumed notification needs a wake */
	APPLE_MANAGED_AP_ON,
	APPLE_MANAGED_STAMPS,
	APPLE_MANAGED_RECORD,
	APPLE_MANAGED_WAKA,
	APPLE_MANAGED_AWAKE,
	APPLE_MANAGED_RELEASE,
};

typedef int (*apple_managed_smc_fn)(void *, enum apple_managed_smc_step, u32, u64 *);
enum apple_managed_wd_step {
	APPLE_MANAGED_WD_OFF,
	APPLE_MANAGED_WD_ARM,
	APPLE_MANAGED_WD_CHECK,
	APPLE_MANAGED_WD_RETURN,
};

typedef int (*apple_managed_wd_fn)(void *, enum apple_managed_wd_step, u32 *route, u32 *count);
#if IS_ENABLED(CONFIG_APPLE_SOC_SLEEP)
bool apple_sleep_managed_notice_allowed(void);
int apple_sleep_managed_wd_register(void *data, apple_managed_wd_fn fn);
int apple_sleep_managed_smc_register(void *data, apple_managed_smc_fn fn, unsigned int rx_irq);
bool apple_sleep_ans_late(void);
/* Publish callbacks during device PM. Only the suspend owner may stop ANS. */
bool apple_sleep_managed_ans(void);
int apple_sleep_managed_gp_return(void __iomem *rc, bool *checked);
void apple_sleep_atc_state(unsigned int port, void __iomem *reset, bool stopped);
bool apple_sleep_managed_owner(void);
void apple_sleep_set_links_ready(bool (*ready)(void));
int apple_sleep_register_links(struct module *owner, apple_sleep_links_fn run);
int apple_sleep_defer_rescan(struct pci_dev *bridge, unsigned int functions);
/* Device PM callbacks only. This does not confer final-stop ownership. */
bool apple_sleep_managed_device_pm(void);
int apple_sleep_managed_gp(void __iomem *rc, phys_addr_t phy_base);
void apple_sleep_ans_warn_cancelled(void);
int apple_sleep_ans_m5_register(struct device *dev, void __iomem *asc,
	int (*check)(void *), int (*stop)(void *), void *data);
int apple_sleep_ans_m5_preflight(struct device *dev);
int apple_sleep_ans_m5_domains_ready(struct device *dev);
s64 apple_sleep_ans_m5_wd2_remaining_ms(void);
#else
static inline bool apple_sleep_managed_notice_allowed(void) { return false; }
static inline int apple_sleep_managed_wd_register(void *data, apple_managed_wd_fn fn)
{
	return -ENODEV;
}
static inline int apple_sleep_managed_smc_register(void *data, apple_managed_smc_fn fn, unsigned int rx_irq)
{
	return -ENODEV;
}
static inline int apple_sleep_managed_gp_return(void __iomem *rc, bool *checked)
{
	return -ENODEV;
}
static inline void apple_sleep_atc_state(unsigned int port, void __iomem *reset, bool stopped) {}
static inline bool apple_sleep_managed_owner(void) { return false; }
static inline void apple_sleep_set_links_ready(bool (*ready)(void)) { }
static inline int apple_sleep_register_links(struct module *owner, apple_sleep_links_fn run)
{
	return -ENODEV;
}
static inline int apple_sleep_defer_rescan(struct pci_dev *bridge, unsigned int functions)
{
	return -ENODEV;
}
static inline bool apple_sleep_managed_device_pm(void) { return false; }
static inline int apple_sleep_managed_gp(void __iomem *rc, phys_addr_t phy_base) { return -ENODEV; }
static inline bool apple_sleep_managed_ans(void) { return 0; }
static inline void apple_sleep_ans_warn_cancelled(void) { }
static inline bool apple_sleep_ans_late(void)
{
	return false;
}
static inline int apple_sleep_ans_m5_register(struct device *dev, void __iomem *asc,
	int (*check)(void *), int (*stop)(void *), void *data)
{
	return -EOPNOTSUPP;
}
static inline int apple_sleep_ans_m5_preflight(struct device *dev)
{
	return -EOPNOTSUPP;
}
static inline int apple_sleep_ans_m5_domains_ready(struct device *dev)
{
	return -EOPNOTSUPP;
}
static inline s64 apple_sleep_ans_m5_wd2_remaining_ms(void)
{
	return -1;
}
#endif
#endif
