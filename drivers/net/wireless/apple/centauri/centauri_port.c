// SPDX-License-Identifier: GPL-2.0-only
/* Preboot -> boot port cycle, transcribed from the J813 measured proxy
 * alpha_wifi_scan.py pcie_cycle/apple_teardown/apple_bringup sequence.
 * Apertures and the PERST pad come from the wiring descriptors below; those were
 * verified from the live ADT. The T8152 one reuses the J813 sequence with T8152 addresses and
 * config +0x130 = 0x208: the reset table and the lane window bits equal the T8152 bring-up that
 * links port 0 in m1n1, but the cycle itself (link down, retrain with firmware running) has not
 * been run on a J873. This temporary board helper belongs in the host-controller driver.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/mfd/macsmc.h>
#include <linux/of_platform.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include "centauri.h"

static const struct centauri_wiring t8142_wiring = {
	.port = 0x488028000ULL,
	.phy = 0x48f010000ULL,
	.pad = 0x39a000300ULL,
	.tune_130 = 0x03020000,
	.bridge_id = 0x100c,
};

static const struct centauri_wiring t8152_wiring = {
	.port = 0x388028000ULL,
	.phy = 0x38f010000ULL,
	.pad = 0x31a00000cULL,
	.tune_130 = 0x208,
	.keep_port_tables = true,
};

static const struct centauri_proto_caps j813_proto = {
	.link_tlv = 385,
	.scan_tlvs = true,
	.join_mode = 0,
};

static const struct centauri_proto_caps j815_proto = {
	.link_tlv = 386,
	.scan_tlvs = true,
	.join_mode = 5,
};

/*
 * The N1's device-tree node describes neither the wiring nor the protocol on
 * these machines, so the machine's compatible selects both, here only.
 */
const struct centauri_board centauri_boards[] = {
	{ "apple,j813", "apple/centauri/j813-ftab.bin", 0x00248142,
	  &t8142_wiring, &j813_proto },
	{ "apple,j815", "apple/centauri/j815-ftab.bin", 0x00268142,
	  &t8142_wiring, &j815_proto },
	{ "apple,j873g", "apple/centauri/j873-ftab.bin", 0x00248152,
	  &t8152_wiring, &j815_proto },
	{ "apple,j804", "apple/centauri/j804-ftab.bin", 0x00228152,
	  &t8152_wiring, &j815_proto },
	{ "apple,j833ct", "apple/centauri/j833ct-ftab.bin", 0x00268152,
	  &t8152_wiring, &j815_proto },
	{ }
};

const struct centauri_board *centauri_board_lookup(void)
{
	const struct centauri_board *board;

	for (board = centauri_boards; board->compatible; board++)
		if (of_machine_is_compatible(board->compatible))
			return board;
	return NULL;
}

/* The wiring of the root port above function 0, or NULL if it is not the one described. */
static const struct centauri_wiring *port_wiring(struct centauri *c)
{
	const struct centauri_wiring *wiring = c->board ? c->board->wiring : NULL;
	struct pci_dev *bridge = c->pdev->bus->self;

	if (!wiring || !bridge || bridge->vendor != PCI_VENDOR_ID_APPLE ||
	    (wiring->bridge_id && bridge->device != wiring->bridge_id))
		return NULL;
	return wiring;
}

static void update(void __iomem *base, u32 offset, u32 clear, u32 set)
{
	writel((readl(base + offset) & ~clear) | set, base + offset);
}

static bool wait_bits(void __iomem *address, u32 mask, u32 wanted, u32 us)
{
	u32 value;

	return !readl_poll_timeout(address, value, (value & mask) == wanted, 100, us);
}

/*
 * The N1's warm reset, as the root port describes it (bindings/pci/apple,pcie.yaml, as on the
 * T6050 boards): "apple,function-warm-reset" names the SMC and the key (the ADT's pci-bridge0
 * function-warm_reset), "apple,warm-reset-writes" the writes.
 */
static int warm_reset_parse(struct pci_dev *pdev, struct apple_smc_warm_reset *wr)
{
	struct pci_dev *bridge = pdev->bus->self;

	if (!IS_REACHABLE(CONFIG_MFD_MACSMC) || !bridge)
		return -ENODEV;
	return apple_smc_warm_reset_parse(pci_device_to_OF_node(bridge), wr);
}

/*
 * The root port describes a warm reset, and centauri_port_cycle() can cycle this port: only
 * then does the driver restart a stopped N1, so a restart never tears the functions down on a
 * board whose port cycle would refuse.
 */
bool centauri_warm_reset_described(struct centauri *c)
{
	struct apple_smc_warm_reset wr;

	if (!port_wiring(c))
		return false;
	if (warm_reset_parse(c->pdev, &wr))
		return false;
	apple_smc_warm_reset_put(&wr);
	return true;
}

/*
 * Given while the port is down and not set up: the link then trains a chip that was just
 * reset. PERST# alone leaves the firmware running.
 */
static int warm_reset(struct pci_dev *pdev)
{
	struct apple_smc_warm_reset wr;
	int ret;

	ret = warm_reset_parse(pdev, &wr);
	if (!ret) {
		ret = apple_smc_warm_reset(&wr, false);
		apple_smc_warm_reset_put(&wr);
	}
	dev_info(&pdev->dev, "warm reset through the SMC: %d\n", ret);
	return ret;
}

/*
 * Take the N1's port down and train it again. With @reset_ret, the N1 is warm reset while
 * the port is down and the reset's result is stored there; the link comes up either way.
 * Returns the link's result.
 */
int centauri_port_cycle(struct centauri *c, int *reset_ret)
{
	static const u32 reset[][2] = {
		{0x88, 0x110}, {0x100, ~0U}, {0x148, ~0U}, {0x210, ~0U},
		{0x80, 0}, {0x84, 0}, {0x104, 0xfffffff0}, {0x124, 0x100},
		{0x16c, 0}, {0x13c, 0}, {0x800, 0x00100100},
		{0x808, 0x001001ff}, {0x82c, 0x00010000},
	};
	u32 tune[][2] = {
		{0x130, 0}, {0x140, 0x10}, {0x144, 0x00253770},
		{0x21c, 0}, {0x834, 0}, {0x83c, 0},
	};
	const struct centauri_wiring *wiring = port_wiring(c);
	struct pci_dev *pdev = c->pdev;
	struct pci_dev *bridge = pdev->bus->self;
	void __iomem *port, *phy, *pad;
	u32 value, gpio, identity;
	u16 link;
	unsigned int lanes, i;
	int ret = -ETIMEDOUT, pm;
	bool ack, l2;
	u32 rid2sid[16], msimap[256], msicfg = 0, msiaddr = 0, valid = 0;
	bool saved = false;

	if (!wiring)
		return -ENODEV;
	tune[0][1] = wiring->tune_130;
	port = ioremap(wiring->port, 0x4000);
	phy = ioremap(wiring->phy, 0x1000);
	pad = ioremap(wiring->pad, sizeof(u32));
	if (!port || !phy || !pad) {
		ret = -ENOMEM;
		goto out;
	}
	gpio = readl(pad);
	if (gpio & BIT(21)) {
		ret = -EPERM;
		goto out;
	}
	ret = pci_save_state(bridge);
	if (ret)
		goto out;
	ret = pci_save_state(pdev);
	if (ret)
		goto out;
	if (wiring->keep_port_tables)
		for (i = 0; i < ARRAY_SIZE(rid2sid); i++)
			rid2sid[i] = readl(port + 0x3000 + 4 * i);
	/* The reset below also clears an MSI controller's setup (pcie-apple, pcie-apple-msi). */
	for (i = 0; i < ARRAY_SIZE(msimap); i++)
		msimap[i] = readl(port + 0x3800 + 4 * i);
	msicfg = readl(port + 0x124);
	msiaddr = readl(port + 0x16c);
	saved = true;
	pcie_capability_read_word(bridge, PCI_EXP_LNKSTA, &link);
	lanes = (link & PCI_EXP_LNKSTA_NLW) >> PCI_EXP_LNKSTA_NLW_SHIFT;
	lanes = lanes >= 1 && lanes <= 16 ? BIT(lanes) - 1 : 1;
	pm = pci_find_capability(pdev, PCI_CAP_ID_PM);
	if (pm) {
		pci_write_config_word(pdev, pm + PCI_PM_CTRL, 0x103);
		msleep(10);
	}
	update(port, 0x800, 0, 0x100);
	writel(0x11, port + 0x88);
	ack = wait_bits(port + 0x88, 1, 0, 500000);
	l2 = wait_bits(port + 0x208, BIT(6), BIT(6), 500000);
	dev_info(&pdev->dev, "port preboot transition: PME ack=%d L2=%d\n", ack, l2);
	/* Endpoint reads cease here until the root LTSSM is back in L0. */
	pci_write_config_word(bridge, PCI_COMMAND, 0);
	pci_read_config_dword(bridge, PCI_PRIMARY_BUS, &value);
	pci_write_config_dword(bridge, PCI_PRIMARY_BUS, value & 0xff0000ff);
	update(phy, 0, BIT(31), 0);
	writel((gpio & ~0xfU) | 2, pad);
	if (readl(pad) != ((gpio & ~0xfU) | 2)) {
		ret = -EIO;
		goto out;
	}
	wait_bits(port + 0x804, BIT(2), 0, 50000);
	wait_bits(port + 0x820, 0x1ff, 0, 100000);
	update(port, 0x13c, 0, 0x100);
	for (i = 0; i < 200; i++) {
		pci_read_config_dword(bridge, 0x728, &value);
		if ((value & 0x3f) == 0x14)
			break;
		usleep_range(1000, 1200);
	}
	wait_bits(port + 0x208, BIT(12), 0, 200000);
	readl(phy);
	wait_bits(port + 0xa8, 3, 0, 10000);
	update(port, 0x82c, 0, BIT(24));
	wait_bits(port + 0xa8, lanes << 16, lanes << 16, 20000);
	update(port, 0x82c, 0, BIT(16));
	udelay(10);
	update(port, 0x82c, 1, 0);
	udelay(10);
	update(port, 0x82c, BIT(24), 0);
	update(port, 0x13c, 0x100, 0);
	update(phy, 0, BIT(31), 0);
	update(phy, 0, 0x400, 0);
	update(phy, 0, 0x200, 0);
	update(phy, 0, 0, 0x10);
	update(phy, 0, 1, 0);
	update(phy, 0, 2, 0);
	writel(~0U, port + 0x100);
	update(port, 0x800, 1, 0);
	wait_bits(port + 0x804, 1, 0, 200000);
	update(phy, 0, BIT(31), 0);
	for (i = 0; i < ARRAY_SIZE(reset); i++)
		writel(reset[i][1], port + reset[i][0]);
	for (i = 0; i < 16; i++)
		writel(0, port + 0x3000 + 4 * i);
	for (i = 0; i < 256; i++)
		writel(0, port + 0x3800 + 4 * i);
	for (i = 0; i < ARRAY_SIZE(tune); i++)
		writel(tune[i][1], port + tune[i][0]);
	if (reset_ret)
		*reset_ret = warm_reset(pdev);
	update(port, 0x800, 0, 1);
	udelay(10);
	update(phy, 0, 0, 1);
	if (!wait_bits(phy, 4, 4, 50000))
		goto timed_out;
	update(phy, 0, 0, 2);
	if (!wait_bits(phy, 8, 8, 50000))
		goto timed_out;
	update(phy, 0, 0x10, 0);
	udelay(100);
	update(phy, 0, 0, 0x200);
	update(phy, 0, 0, 0x400);
	udelay(100);
	update(port, 0x82c, 0, 1);
	writel((gpio & ~0xfU) | 3, pad);
	udelay(100);
	readl(phy);
	wait_bits(port + 0xa8, 3, 0, 20000);
	update(port, 0x82c, BIT(16), 0);
	if (!wait_bits(port + 0x804, 1, 1, 200000))
		goto timed_out;
	update(port, 0x800, 0x100, 0);
	pci_read_config_dword(bridge, 0x8bc, &value);
	pci_write_config_dword(bridge, 0x8bc, value ^ 1);
	pci_read_config_dword(bridge, 0x80, &value);
	pci_write_config_dword(bridge, 0x80, value | 0x400);
	update(phy, 0, 0, BIT(31));
	update(port, 0x80, 0, 1);
	for (i = 0; i < 2000; i++) {
		pci_read_config_dword(bridge, 0x728, &value);
		if ((value & 0x3f) == 0x11)
			break;
		usleep_range(1000, 1200);
	}
	if (i == 2000)
		goto timed_out;
	msleep(100);
	pci_restore_state(bridge);
	/* Bus numbers/windows now restored; endpoint config may be read again. */
	pci_read_config_dword(pdev, PCI_VENDOR_ID, &identity);
	if (identity != 0x1901106b && identity != 0x1900106b) {
		ret = -ENODEV;
		goto out;
	}
	pci_restore_state(pdev);
	if (pm) {
		pci_write_config_word(pdev, pm + PCI_PM_CTRL, 0);
		msleep(10);
	}
	dev_info(&pdev->dev, "port transition complete: endpoint=%#x LTSSM=%#x\n",
		 identity, value & 0x3f);
	ret = 0;
	goto out;
timed_out:
	ret = -ETIMEDOUT;
out:
	if (saved) {
		if (wiring->keep_port_tables)
			for (i = 0; i < ARRAY_SIZE(rid2sid); i++) {
				writel(rid2sid[i], port + 0x3000 + 4 * i);
				valid += !!(rid2sid[i] & BIT(31));
			}
		for (i = 0; i < ARRAY_SIZE(msimap); i++)
			writel(msimap[i], port + 0x3800 + 4 * i);
		writel(msiaddr, port + 0x16c);
		writel(msicfg, port + 0x124);
		dev_info(&pdev->dev, "restored %u RID2SID entries and the MSI setup %#x/%#x (ret %d)\n",
			 valid, msicfg, msiaddr, ret);
	}
	if (pad)
		iounmap(pad);
	if (phy)
		iounmap(phy);
	if (port)
		iounmap(port);
	return ret;
}
