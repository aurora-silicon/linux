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
struct centauri {
	struct pci_dev *pdev;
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
	spinlock_t recover_lock;	/* protects recovery/PM sleep state below */
	struct notifier_block pm_nb;
	unsigned long recover_at[3];
	unsigned long recover_deadline;
	unsigned long recover_deferred_delay;
	unsigned int recover_active;	/* N1 recovery or debugfs boot step currently running */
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
	bool wowlan_irq_wake;	/* Alpha MSI wake enabled across s2idle WoWLAN */
};

/*
 * The N1's PCIe root port on each SoC (centauri_port.c): the addresses of port 0,
 * its PHY and its PERST# pad, and the link tuning. The N1 is on port 0, with the
 * same pad on all boards of a SoC, on every board known so far.
 *
 * keep_port_tables: on platforms where port+0x3000/0x3800 hold the
 * PCIe RID2SID and MSIMAP tables programmed by pcie-apple, save and
 * restore RID2SID across the port reset cycle so function 0 retains
 * its IOMMU stream mapping.
 */
struct centauri_soc {
	const char *compatible;
	u16 chip_id;
	u64 port, phy, pad;
	u32 tune_130;
	u16 bridge_id;	/* root port device ID, 0 = any Apple root port */
	bool keep_port_tables;
};

static inline const struct centauri_soc *centauri_soc(void)
{
	static const struct centauri_soc socs[] = {
		{ "apple,t8142", 0x8142, 0x488028000ULL, 0x48f010000ULL, 0x39a000300ULL,
		  0x03020000, 0x100c, false },
		{ "apple,t8152", 0x8152, 0x388028000ULL, 0x38f010000ULL, 0x31a00000cULL,
		  0x208, 0, true },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(socs); i++)
		if (of_machine_is_compatible(socs[i].compatible))
			return &socs[i];
	return NULL;
}

/*
 * What the device tree of an older boot loader leaves out: the N1 got its firmware-name in
 * November 2026 and its apple,centauri-platform-id in December 2026. Do not add a board here,
 * describe its N1 in the device tree. The rows can go once no boot loader passes such a tree,
 * except for old_requests.
 *
 * old_requests: the board still sends two older values. TLV 385 for the link addresses is from
 * the macOS 26 firmware it was brought up with; the macOS 27 firmware takes them in TLV 386.
 * Join mode 0 is what the driver sent on every board before it got mode 5 on the others.
 * This is no hardware difference: the J813 and J815 load the same image. It stays until a J813
 * has joined with mode 5.
 */
struct centauri_board {
	const char *compatible;
	const char *firmware;
	u32 board_word;
	bool old_requests;
};

static inline const struct centauri_board *centauri_board(void)
{
	static const struct centauri_board boards[] = {
		{ "apple,j813", "apple/centauri/j813-ftab.bin", 0x00248142, true },
		{ "apple,j815", "apple/centauri/j815-ftab.bin", 0x00268142 },
		{ "apple,j873g", "apple/centauri/j873-ftab.bin", 0x00248152 },
		{ "apple,j804", "apple/centauri/j804-ftab.bin", 0x00228152 },
		{ "apple,j833ct", "apple/centauri/j833ct-ftab.bin", 0x00268152 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(boards); i++)
		if (of_machine_is_compatible(boards[i].compatible))
			return &boards[i];
	return NULL;
}

static inline bool centauri_old_requests(void)
{
	const struct centauri_board *board = centauri_board();

	return board && board->old_requests;
}

int centauri_port_cycle(struct pci_dev *pdev, int *reset_ret);
bool centauri_warm_reset_described(struct pci_dev *pdev);
int centauri_start_ipc(struct centauri *c);
void centauri_save_crash(struct centauri *c);
bool centauri_beta_running(struct centauri *c);
bool centauri_stop_dma(struct pci_dev *pdev);
void centauri_sync_irqs(struct centauri *c);
bool centauri_stop_ipc(struct centauri *c);
void centauri_free_ipc(struct centauri *c);
bool centauri_alpha_has_msi(struct centauri *c);
int centauri_alpha_set_irq_wake(struct centauri *c, bool enable);
int centauri_alpha_resources(struct centauri *c, struct cen_alpha_resources *resources);
int centauri_alpha_log_buffer(struct centauri *c, void **cpu, dma_addr_t *dma, size_t *size);
int centauri_wifi_register(struct centauri *c);
void centauri_wifi_unregister(struct centauri *c);
int centauri_wifi_suspend(struct centauri *c);
int centauri_wifi_resume(struct centauri *c);
bool centauri_wifi_wowlan_sleeping(struct centauri *c);
bool centauri_wifi_wowlan_event_pending(struct centauri *c);
void centauri_wifi_kick(struct centauri *c);
bool centauri_wifi_stalled(struct centauri *c);
void centauri_recovery_request(struct centauri *c, const char *why);
#endif
