/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_H
#define AURORA_CENTAURI_H
#include <linux/dma-mapping.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define CEN_ALPHA_WINDOW_SIZE SZ_32M
#define CEN_ALPHA_SCRATCH_OFFSET SZ_8M
#define CEN_ALPHA_SCRATCH_SIZE (5 * SZ_1M)

struct centauri_ipc;
struct centauri_wifi;
struct cen_alpha_resources {
	void *context, *messages, *window;
	dma_addr_t context_dma, messages_dma, window_dma;
	void __iomem *bar;
	u32 index[4], mtr, mcr;
};

/*
 * How the N1 is wired to its host: the root port, PHY and PERST pad that
 * centauri_port.c drives, and their link tuning.
 *
 * keep_port_tables: on platforms where port+0x3000/0x3800 hold the
 * PCIe RID2SID and MSIMAP tables programmed by pcie-apple, save and
 * restore RID2SID across the port reset cycle so function 0 retains
 * its IOMMU stream mapping.
 */
struct centauri_wiring {
	u64 port, phy, pad;
	u32 tune_130;
	u16 bridge_id;	/* root port device ID, 0 = any Apple root port */
	bool keep_port_tables;
};

/* What the Wi-Fi firmware accepts in the commands centauri_wifi.c sends. */
struct centauri_proto_caps {
	u16 link_tlv;	/* tag of the link addresses in the interface start */
	bool scan_tlvs;	/* scans name their channels and SSIDs in TLVs */
	u8 join_mode;	/* value of the join's mode TLV (304) */
};

/*
 * One supported machine: its FTAB image, the ROM board word
 * ((board-id << 16) | chip-id, written to BAR+0x807c), its wiring and the
 * protocol its firmware speaks.
 */
struct centauri_board {
	const char *compatible;
	const char *firmware;
	u32 board_word;
	const struct centauri_wiring *wiring;
	const struct centauri_proto_caps *proto;
};

struct centauri {
	struct pci_dev *pdev;
	const struct centauri_board *board;	/* set at probe, NULL on an unknown machine */
	void __iomem *bar;
	resource_size_t size;
	u32 stage_offset;
	struct dentry *debug, *boot_file, *crash_file, *crash_saved_file;
	/* The crash region and the firmware log as a restart found them, kept for debugfs */
	void *crash_saved, *log_saved;
	u32 crash_saved_len, log_saved_len;
	struct dentry *log_saved_file;
	struct mutex boot_lock;
	void *firmware, *descriptor, *msi_page;
	dma_addr_t firmware_dma, descriptor_dma, msi_dma;
	size_t firmware_size;
	u32 image_response;
	u16 msi_original;
	int msi_cap;
	bool boot_attempted;
	bool link_ready;
	struct centauri_ipc *ipc;
	struct centauri_wifi *wifi;
	/* Restart of a stopped firmware: requested by the Wi-Fi code, confirmed and run here */
	struct delayed_work recover_work;
	struct delayed_work boot_work;	/* the probe-time bring-up, run once */
	struct list_head owner_node;	/* entry in centauri_owners for Beta fault routing */
	spinlock_t recover_lock;	/* protects recovery/PM sleep state below */
	struct notifier_block pm_nb;
	unsigned long recover_at[3];
	unsigned long recover_deadline;
	unsigned long recover_deferred_delay;
	unsigned int recover_active;	/* N1 recovery or debugfs boot step currently running */
	bool owner_registered;
	bool pm_nb_registered;
	bool pm_sleeping;	/* system sleep or hibernation transition active */
	bool aspm_sleep_held;	/* ASPM L0s/L1 suppressed across system sleep */
	bool recover_deferred;	/* pending recovery deferred until PM_POST_* */
	bool boot_deferred;	/* pending one-shot boot deferred until PM_POST_* */
	u8 boot_retries;	/* one-shot boot retries after a missing FTAB */
	bool removing;
	bool recover_gave_up;	/* restart limit reached: requests are ignored */
	bool restart_failed;	/* the last restart failed with the link up: try again */
	bool warm_reset;	/* the root port describes the N1's warm reset: restart on a stop */
	bool inject_stall;	/* debugfs test: the next check finds the firmware stopped */
	bool beta_fault;	/* Beta transport reported firmware stop; confirm as stall */
	bool wowlan_irq_wake;	/* Alpha MSI wake enabled across s2idle WoWLAN */
	bool control_sleep_sent;
	bool deep_d3;
	u32 saved_pci_id;
	u32 saved_memswap[3];
};

/*
 * The execution stage. All ones, without a read, behind a port that its host has given up: a
 * read may hang there.
 */
static inline u32 centauri_stage(struct centauri *c)
{
	return pci_dev_is_disconnected(c->pdev) ? U32_MAX : readl(c->bar + 0x8000);
}

extern const struct centauri_board centauri_boards[];	/* ends with an empty entry */

const struct centauri_board *centauri_board_lookup(void);
int centauri_port_cycle(struct centauri *c, int *reset_ret);
bool centauri_warm_reset_described(struct centauri *c);
int centauri_start_ipc(struct centauri *c);
void centauri_save_crash(struct centauri *c);
bool centauri_beta_running(struct centauri *c);
bool centauri_beta_unowned(struct centauri *c);
bool centauri_stop_dma(struct pci_dev *pdev);
void centauri_sync_irqs(struct centauri *c);
bool centauri_stop_ipc(struct centauri *c);
void centauri_free_ipc(struct centauri *c);
bool centauri_alpha_has_msi(struct centauri *c);
int centauri_alpha_set_irq_wake(struct centauri *c, bool enable);
bool centauri_control_running(struct centauri *c);
int centauri_control_sleep(struct centauri *c, bool asleep);
int centauri_alpha_resources(struct centauri *c, struct cen_alpha_resources *resources);
int centauri_alpha_log_buffer(struct centauri *c, void **cpu, dma_addr_t *dma, size_t *size);
int centauri_wifi_register(struct centauri *c, const struct centauri_proto_caps *proto);
void centauri_wifi_unregister(struct centauri *c);
int centauri_wifi_suspend(struct centauri *c);
int centauri_wifi_resume(struct centauri *c);
void centauri_wifi_wake_failed(struct centauri *c, const char *why);
bool centauri_wifi_wowlan_sleeping(struct centauri *c);
bool centauri_wifi_wowlan_event_pending(struct centauri *c);
void centauri_wifi_kick(struct centauri *c);
bool centauri_wifi_stalled(struct centauri *c);
bool centauri_can_restart(struct centauri *c);
void centauri_recovery_request(struct centauri *c, const char *why);

#if IS_ENABLED(CONFIG_APPLE_CENTAURI_KUNIT_TEST)
struct kunit;
struct centauri_ipc *centauri_test_ipc(struct kunit *test, void __iomem *beta_bar);
#endif
#endif
