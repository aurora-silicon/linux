// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hibernation on Apple Silicon under an aura boot object.
 *
 * A hibernation image restores every saved page to the frame it was taken from, and swsusp saves
 * reserved pages as long as they are mapped. Under aura the memory below Linux's own allocations
 * holds what the boot loader keeps alive across the hand-off: aura itself (resident at EL2), its
 * heap with the firmware buffers it handed over, the device tree, the initramfs, and the ranges
 * the boot firmware placed for the co-processors. Restoring old contents there would overwrite
 * the running boot loader and the live firmware state of the resuming boot.
 *
 * aura marks a boot whose layout is the same on every boot with /chosen/aura,hibernate-layout
 * (start, end of the range it keeps from Linux). On such a boot every /memreserve/ range and every
 * non-reusable /reserved-memory range is registered as nosave, except the kernel image itself
 * and the MTE tag storage when the kernel uses it as RAM.
 * Without the property, hibernation and resume are refused, since the reserved ranges move.
 *
 * The boot firmware still places some firmware segments anew on every boot (the AOP __OS_LOG),
 * inside the range aura keeps from Linux. A kernel restored from an image knows the device tree of
 * the boot it was started on, not of the boot that resumed it. aura therefore hands Linux its
 * device tree at a fixed address inside that range (/chosen/aura,hibernate-dt): the image does not
 * save it, so after a resume the kernel finds this boot's tree at the address it was started with,
 * and aura_hibernate_boot_fw_regions() reads a device's firmware regions from it.
 *
 * aura itself moves with the boot object, and with it its S2R mailbox: a restored kernel reads the
 * mailbox of the boot it runs on from that tree too (aura_hibernate_boot_chosen_u64()).
 *
 * aura may also hand over a live Secure Enclave session (/chosen/aurora,sep-handoff). That session
 * belongs to one boot: a restored kernel has to take over the one of the boot that resumed it, and
 * finds it in the same tree (aura_hibernate_boot_node_prop()). Without the tree at a fixed address
 * it could only register with the enclave a second time, so hibernation is refused then.
 */

#define pr_fmt(fmt) "aura-hibernate: " fmt

#include <linux/async.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/libfdt.h>
#include <linux/memblock.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_fdt.h>
#include <linux/overflow.h>
#include <linux/pfn.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/aura-hibernate.h>
#include <asm/memory.h>
#include <asm/sections.h>
#include <asm/setup.h>
#include <asm/suspend.h>
#if IS_ENABLED(CONFIG_APPLE_AURA_HIBERNATE_KUNIT_TEST)
#include <kunit/test.h>
#endif

static bool aura_layout_fixed;
static bool aura_sep_handoff __ro_after_init;
static u64 aura_layout[2];
/* Where aura puts the device tree on every boot; 0 when it does not. */
static phys_addr_t aura_boot_dt __ro_after_init;
#define AURA_BOOT_DT_MAX SZ_2M
#define AURA_SEP_HANDOFF "/chosen/aurora,sep-handoff"

/*
 * Ranges kept out of the image, in page frames. Filled once at late_initcall,
 * read through the arm64 hibernation platform hooks. A static table avoids
 * register_nosave_region(), which allocates from memblock and is meant for
 * setup_arch() time.
 */
#define AURA_NOSAVE_MAX 128
static struct { unsigned long start, end; } aura_nosave[AURA_NOSAVE_MAX];
static unsigned int aura_nosave_count;

/*
 * Apple silicon Macs run firmware on their coprocessors (storage, secure
 * enclave, display, always-on processor, system controller, GPU and more).
 * Restoring an image means a cold boot through the platform boot chain, which
 * restarts that firmware, but most of the Linux drivers have no
 * freeze/poweroff/restore path that rebuilds their mailbox, ring and DMA state
 * from a cold start. The restored kernel would keep using stale state, so
 * writing and restoring images stays disabled on these machines, except where
 * the boot object gives the OS a fixed memory layout and the drivers rebuild
 * their coprocessor state from the cold boot that restores the image (aura
 * hib=1, see above).
 */
static bool aura_hibernate_blocked(void)
{
	return of_machine_is_compatible("apple,arm-platform") &&
		(!aura_layout_fixed || (aura_sep_handoff && !aura_boot_dt));
}

static bool aura_hibernate_pfn_nosave(unsigned long pfn)
{
	unsigned int i;

	for (i = 0; i < aura_nosave_count; i++)
		if (pfn >= aura_nosave[i].start && pfn < aura_nosave[i].end)
			return true;
	return false;
}

/*
 * Whether no page of [start, end) can reach the image: each is in a range kept out of it, or in
 * memory the kernel does not map (the boot loader's no-map carveouts and firmware ranges, which
 * the kernel never saves), or in no memory at all.
 */
static bool aura_hibernate_range_nosave(u64 start, u64 end)
{
	unsigned long pfn = PFN_DOWN(start), last = PFN_UP(end), next, s, e;
	struct memblock_region *r;
	unsigned int i;
	bool moved;

	while (pfn < last) {
		moved = false;
		for (i = 0; i < aura_nosave_count; i++) {
			if (pfn >= aura_nosave[i].start && pfn < aura_nosave[i].end) {
				pfn = aura_nosave[i].end;
				moved = true;
			}
		}
		if (moved)
			continue;
		/* Skip the unmapped memory or hole at @pfn; mapped memory is saved. */
		next = last;
		for_each_mem_region(r) {
			s = PFN_DOWN(r->base);
			e = PFN_UP(r->base + r->size);
			if (pfn >= s && pfn < e) {
				if (!(r->flags & MEMBLOCK_NOMAP))
					return false;
				next = e;
				break;
			}
			if (s > pfn && s < next)
				next = s;
		}
		pfn = next;
	}
	return true;
}

/*
 * Adds the buffers of the SEP session aura handed over to the layout hash. The
 * restored kernel maps them, for the CPU and through the SEP's DART, where the
 * boot that wrote the image had them, and takes over the resuming boot's
 * session there. A boot with the buffers elsewhere, or only one of the two
 * boots with a session, does not match. The rest of the node describes the
 * session and not its memory, and is read from the resuming boot. That goes
 * for mbl-size too: it is the length of that boot's measured log, not of the
 * buffer at mbl-pa, and the log is copied once, at probe.
 */
static u64 aura_hibernate_sep_layout(u64 h)
{
	static const char * const props[] = {
		"version", "flags",
		"shmem-pa", "shmem-iova", "shmem-size",
		"xarm-in-pa", "xarm-in-iova", "xarm-out-pa", "xarm-out-iova", "xarm-size",
		"sks-in-pa", "sks-in-iova", "sks-out-pa", "sks-out-iova", "sks-size",
		"mbl-pa",
	};
	struct device_node *np = of_find_node_by_path(AURA_SEP_HANDOFF);
	const void *v;
	int i, len;

	if (!np)
		return h;
	h = arm64_hibernate_layout_mix(h, AURA_SEP_HANDOFF, strlen(AURA_SEP_HANDOFF));
	for (i = 0; i < ARRAY_SIZE(props); i++) {
		v = of_get_property(np, props[i], &len);
		if (!v)
			continue;
		h = arm64_hibernate_layout_mix(h, props[i], strlen(props[i]));
		h = arm64_hibernate_layout_mix(h, &len, sizeof(len));
		h = arm64_hibernate_layout_mix(h, v, len);
	}
	of_node_put(np);
	return h;
}

/*
 * The image restores every page to the frame it came from, so the boot that
 * resumes it must give the kernel what the boot that wrote it did: on Apple
 * machines at EL2 the same CTXR exec window (secondaries only execute inside
 * it) and aura's fixed hibernation layout. They are added to the layout cookie
 * of arm64 hibernation.
 *
 * aura's own image moves with the boot object, and its CPU release addresses
 * and S2R mailbox with it, inside the range the layout keeps from Linux. The
 * restored kernel uses neither address of the boot that wrote the image: its
 * CPUs come back from the boot kernel's pen, a CPU started at its reset vector
 * again finds the release target the boot kernel wrote (both kernels run at the
 * window's fixed address), and the T6040 sleep driver takes this boot's mailbox
 * from aura's tree after the restore. What has to match is the spin table's
 * shape (the same CPUs, at the same distances from each other) and that this
 * boot keeps all of it out of the image. aura places the spin table and the
 * mailbox independently, so the distance between those two is not compared.
 */
static u64 aura_hibernate_layout(u64 h, struct arm64_hibernate_layout *lay)
{
	static const char * const chosen_props[] = {
		"aura,hibernate-layout", "aura,hibernate-dt",
		"aurora,ctxr-exec-window",
	};
	u64 mbox = 0, layout[2], win[2];
	struct device_node *np;
	const void *v;
	u8 kept;
	int i, len;

	np = of_find_node_by_path("/chosen");
	for (i = 0; np && i < ARRAY_SIZE(chosen_props); i++) {
		v = of_get_property(np, chosen_props[i], &len);
		if (!v)
			continue;
		h = arm64_hibernate_layout_mix(h, chosen_props[i], strlen(chosen_props[i]));
		h = arm64_hibernate_layout_mix(h, v, len);
	}
	if (np && !of_property_read_u64(np, "aurora,s2r-mailbox", &mbox)) {
		lay->spin_table_moves = true;
		kept = aura_hibernate_range_nosave(mbox, mbox + 1);
		h = arm64_hibernate_layout_mix(h, "aurora,s2r-mailbox",
					       strlen("aurora,s2r-mailbox"));
		h = arm64_hibernate_layout_mix(h, &kept, sizeof(kept));
	}
	/*
	 * Exclude aura's fixed range (minus any CTXR execute window inside it)
	 * from the memblock layout hash when every page in it is kept out of
	 * the image: moving firmware/aura sub-ranges inside it must not break
	 * cold restore matching on SoCs with or without a CTXR execute window.
	 */
	if (np && !of_property_read_u64_array(np, "aura,hibernate-layout", layout, 2)) {
		if (!of_property_read_u64_array(np, "aurora,ctxr-exec-window", win, 2) &&
		    layout[0] <= win[0] && win[0] + win[1] <= layout[1]) {
			lay->ex[lay->nex][0] = layout[0];
			lay->ex[lay->nex][1] = win[0];
			if (aura_hibernate_range_nosave(lay->ex[lay->nex][0],
							lay->ex[lay->nex][1]))
				lay->nex++;
			lay->ex[lay->nex][0] = win[0] + win[1];
			lay->ex[lay->nex][1] = layout[1];
			if (aura_hibernate_range_nosave(lay->ex[lay->nex][0],
							lay->ex[lay->nex][1]))
				lay->nex++;
		} else if (layout[0] < layout[1] &&
			   aura_hibernate_range_nosave(layout[0], layout[1])) {
			lay->ex[lay->nex][0] = layout[0];
			lay->ex[lay->nex][1] = layout[1];
			lay->nex++;
		}
	}
	of_node_put(np);
	return aura_hibernate_sep_layout(h);
}

static const struct arm64_hibernate_platform aura_hibernate_platform = {
	.pfn_nosave = aura_hibernate_pfn_nosave,
	.layout = aura_hibernate_layout,
};

static void __init aura_nosave_add(unsigned long s, unsigned long e)
{
	if (s >= e)
		return;
	if (aura_nosave_count == AURA_NOSAVE_MAX) {
		pr_warn("more than %d reserved ranges; hibernation stays disabled\n",
			AURA_NOSAVE_MAX);
		aura_nosave_count++;
		return;
	}
	if (aura_nosave_count < AURA_NOSAVE_MAX) {
		aura_nosave[aura_nosave_count].start = s;
		aura_nosave[aura_nosave_count].end = e;
		aura_nosave_count++;
	}
}

static void __init aura_nosave_range(u64 start, u64 end, unsigned long kstart, unsigned long kend,
				     const char *what)
{
	unsigned long s = PFN_DOWN(start), e = PFN_UP(end);

	if (s >= e)
		return;
	/* The kernel image is Linux's own and is saved; split the range around it. */
	if (s < kend && e > kstart) {
		if (s < kstart)
			aura_nosave_add(s, kstart);
		if (e > kend)
			aura_nosave_add(kend, e);
	} else {
		aura_nosave_add(s, e);
	}
	pr_debug("nosave %s [%#llx, %#llx)\n", what, start, end);
}

/*
 * Whether @fdt, mapped from @slot, is a tree aura wrote there: a valid header that fits the slot,
 * and a /chosen naming this slot and the fixed layout @layout.
 */
static bool aura_slot_tree_valid(const void *fdt, phys_addr_t slot, const u64 layout[2])
{
	const fdt64_t *v;
	int node, len;

	if (fdt_check_header(fdt) || fdt_totalsize(fdt) > AURA_BOOT_DT_MAX)
		return false;
	node = fdt_path_offset(fdt, "/chosen");
	if (node < 0)
		return false;
	v = fdt_getprop(fdt, node, "aura,hibernate-dt", &len);
	if (!v || len != sizeof(*v) || fdt64_ld(v) != slot)
		return false;
	v = fdt_getprop(fdt, node, "aura,hibernate-layout", &len);
	return v && len == 2 * sizeof(*v) && fdt64_ld(&v[0]) == layout[0] &&
	       fdt64_ld(&v[1]) == layout[1];
}

/*
 * Whether a tree of @size bytes in the slot at @slot survives the restore of an image of this
 * kernel: all of it must be kept out of the image, or the image's old pages replace it. The boot
 * loader reserves what its tree takes, not the whole slot, so this is asked about the tree that
 * is there: the one of the resuming boot may be longer than the one this kernel booted with.
 */
static bool aura_slot_tree_kept(phys_addr_t slot, u32 size)
{
	return aura_hibernate_range_nosave(slot, (u64)slot + size);
}

/*
 * Maps the device tree of the running boot. Undo with memunmap(). Returns -ENODEV when aura does
 * not hand it over at a fixed address, -EINVAL when the slot holds no tree for this layout, or
 * one that the image may have overwritten in part.
 */
static void *aura_boot_tree_map(void)
{
	void *fdt;

	if (!aura_boot_dt)
		return ERR_PTR(-ENODEV);
	fdt = memremap(aura_boot_dt, AURA_BOOT_DT_MAX, MEMREMAP_WB);
	if (!fdt)
		return ERR_PTR(-ENOMEM);
	if (!aura_slot_tree_valid(fdt, aura_boot_dt, aura_layout) ||
	    !aura_slot_tree_kept(aura_boot_dt, fdt_totalsize(fdt))) {
		memunmap(fdt);
		return ERR_PTR(-EINVAL);
	}
	return fdt;
}

/*
 * Copies the property @name of the node at @path from the device tree of the running boot into
 * @buf of @size bytes, and returns its length. A NULL @name only looks for the node. Returns
 * -ENODEV when aura does not hand the tree over at a fixed address, -EINVAL when the slot holds no
 * tree for this layout, -ENOENT when the tree has no such node, -ENODATA when the node has no such
 * property and -E2BIG when it does not fit.
 */
int aura_hibernate_boot_node_prop(const char *path, const char *name, void *buf, int size)
{
	const void *v;
	int node, len, ret;
	void *fdt;

	fdt = aura_boot_tree_map();
	if (IS_ERR(fdt))
		return PTR_ERR(fdt);
	node = fdt_path_offset(fdt, path);
	if (node < 0) {
		/* Only a tree without the node says so; a damaged one does not. */
		ret = node == -FDT_ERR_NOTFOUND ? -ENOENT : -EINVAL;
		goto out;
	}
	ret = 0;
	if (!name)
		goto out;
	v = fdt_getprop(fdt, node, name, &len);
	if (!v) {
		ret = len == -FDT_ERR_NOTFOUND ? -ENODATA : -EINVAL;
		goto out;
	}
	ret = -E2BIG;
	if (len > size)
		goto out;
	/* An empty property may be asked for without a buffer. */
	if (len)
		memcpy(buf, v, len);
	ret = len;
out:
	memunmap(fdt);
	return ret;
}
EXPORT_SYMBOL_GPL(aura_hibernate_boot_node_prop);

/*
 * Reads the u64 property @name of /chosen from the device tree of the running boot, which after a
 * resume from disk is not the one the kernel was started with. Returns 0, -ENODEV when aura does
 * not hand the tree over at a fixed address, -EINVAL when the slot holds no tree for this layout,
 * -ENOENT when the tree has no such property.
 */
int aura_hibernate_boot_chosen_u64(const char *name, u64 *val)
{
	const fdt64_t *v;
	int node, len, ret;
	void *fdt;

	fdt = aura_boot_tree_map();
	if (IS_ERR(fdt))
		return PTR_ERR(fdt);
	ret = -ENOENT;
	node = fdt_path_offset(fdt, "/chosen");
	v = node < 0 ? NULL : fdt_getprop(fdt, node, name, &len);
	if (!v || len != sizeof(*v))
		goto out;
	*val = fdt64_ld(v);
	ret = 0;
out:
	memunmap(fdt);
	return ret;
}
EXPORT_SYMBOL_GPL(aura_hibernate_boot_chosen_u64);

static bool aura_fw_region_kept(u64 start, u64 size)
{
	u64 end = start + size, a;

	if (end < start)
		return false;
	/*
	 * Inside the range aura keeps from Linux below its device tree slot, where the boot
	 * firmware places the firmware: reserved, and not saved in the image. Not the slot or
	 * aura's heap above it.
	 */
	if (start >= aura_layout[0] && end <= aura_boot_dt)
		return true;
	/* Otherwise Linux must neither own nor map any of it (no-map or not RAM). */
	for (a = start & PAGE_MASK; a < end; a += PAGE_SIZE)
		if (memblock_is_map_memory(a))
			return false;
	return true;
}

static u64 aura_fdt_read_cells(const fdt32_t *cells, int count)
{
	u64 val = fdt32_to_cpu(cells[0]);

	if (count == 2)
		val = (val << 32) | fdt32_to_cpu(cells[1]);
	return val;
}

/*
 * Whether @parent and its ancestors impose no non-identity DMA translation on
 * [addr, addr + size): absent dma-ranges, empty dma-ranges, or a 1:1 identity
 * entry (child == parent) covering the range.
 */
static bool aura_fdt_dma_ranges_identity(const void *fdt, int parent, u64 addr, u64 size)
{
	const fdt32_t *ranges;
	int cur = parent;

	while (cur >= 0) {
		int gp, ac, pac, sc, stride, plen, pos;
		bool covered = false;

		ranges = fdt_getprop(fdt, cur, "dma-ranges", &plen);
		if (!ranges || plen == 0) {
			cur = fdt_parent_offset(fdt, cur);
			continue;
		}
		if (plen < 0 || plen % sizeof(*ranges))
			return false;

		gp = fdt_parent_offset(fdt, cur);
		if (gp < 0)
			return false;
		ac = fdt_address_cells(fdt, cur);
		sc = fdt_size_cells(fdt, cur);
		pac = fdt_address_cells(fdt, gp);
		if (ac < 1 || ac > 2 || pac < 1 || pac > 2 || sc < 1 || sc > 2)
			return false;
		stride = ac + pac + sc;
		if ((plen / (int)sizeof(*ranges)) % stride)
			return false;

		for (pos = 0; pos < plen / (int)sizeof(*ranges); pos += stride) {
			u64 child = aura_fdt_read_cells(ranges + pos, ac);
			u64 paddr = aura_fdt_read_cells(ranges + pos + ac, pac);
			u64 rlen = aura_fdt_read_cells(ranges + pos + ac + pac, sc);

			if (child != paddr)
				return false;
			if (addr >= child && size <= rlen && addr - child <= rlen - size)
				covered = true;
		}
		if (!covered)
			return false;
		cur = gp;
	}
	return true;
}

/*
 * Reads the firmware memory-regions of @np (its memory-region phandles, each
 * region's reg and the iommu-addresses entry naming @np) from the device tree
 * of the running boot, which after a resume from disk is not the one the
 * kernel was started with. Returns the number of regions, at most @max, or a
 * negative errno: -ENODEV when aura does not hand the tree over at a fixed
 * address. Only flat, untranslated layouts are accepted: @np's parent without
 * non-identity dma-ranges, a /reserved-memory without a non-empty ranges.
 */
int aura_hibernate_boot_fw_regions(struct device_node *np, struct aura_fw_region *out,
				   unsigned int max)
{
	const fdt32_t *phandles, *p;
	unsigned int n = 0;
	int node, parent, len, ret, i;
	u32 own;
	char *path;
	void *fdt;

	if (!np)
		return -ENODEV;
	/* The tree aura handed over on this boot, with the same fixed layout. */
	fdt = aura_boot_tree_map();
	if (IS_ERR(fdt))
		return PTR_ERR(fdt);

	path = kasprintf(GFP_KERNEL, "%pOF", np);
	if (!path) {
		ret = -ENOMEM;
		goto out;
	}
	node = fdt_path_offset(fdt, path);
	kfree(path);
	ret = -ENOENT;
	if (node < 0)
		goto out;
	ret = -EINVAL;
	own = fdt_get_phandle(fdt, node);
	parent = fdt_parent_offset(fdt, node);
	if (!own || parent < 0)
		goto out;
	phandles = fdt_getprop(fdt, node, "memory-region", &len);
	if (!phandles || len <= 0 || len % sizeof(*phandles))
		goto out;

	for (i = 0; i < len / (int)sizeof(*phandles); i++) {
		int region, rparent, ac, sc, cells, pos, plen;
		const fdt32_t *reg, *iommu;
		u64 phys, size, iova = 0, length = 0;
		bool found = false;

		region = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(phandles[i]));
		if (region < 0)
			goto out;
		rparent = fdt_parent_offset(fdt, region);
		if (rparent < 0)
			goto out;
		p = fdt_getprop(fdt, rparent, "ranges", &plen);
		if (p && plen)
			goto out;
		ac = fdt_address_cells(fdt, rparent);
		sc = fdt_size_cells(fdt, rparent);
		reg = fdt_getprop(fdt, region, "reg", &plen);
		if (ac < 1 || ac > 2 || sc < 1 || sc > 2 || !reg ||
		    plen < (int)((ac + sc) * sizeof(*reg)))
			goto out;
		phys = aura_fdt_read_cells(reg, ac);
		size = aura_fdt_read_cells(reg + ac, sc);

		/* Entries: owner phandle, then an address and a size in the owner's bus cells. */
		iommu = fdt_getprop(fdt, region, "iommu-addresses", &plen);
		if (!iommu || plen <= 0 || plen % sizeof(*iommu))
			goto out;
		cells = plen / sizeof(*iommu);
		for (pos = 0; pos < cells;) {
			u32 ph = fdt32_to_cpu(iommu[pos++]);
			int owner = fdt_node_offset_by_phandle(fdt, ph), op, oac, osc;

			if (owner < 0)
				goto out;
			op = fdt_parent_offset(fdt, owner);
			if (op < 0)
				goto out;
			oac = fdt_address_cells(fdt, op);
			osc = fdt_size_cells(fdt, op);
			if (oac < 1 || oac > 2 || osc < 1 || osc > 2 || oac + osc > cells - pos)
				goto out;
			if (ph == own) {
				if (found)
					goto out;
				found = true;
				iova = aura_fdt_read_cells(iommu + pos, oac);
				length = aura_fdt_read_cells(iommu + pos + oac, osc);
			}
			pos += oac + osc;
		}
		if (!found || length != size || !size)
			goto out;
		if (!aura_fdt_dma_ranges_identity(fdt, parent, phys, size) ||
		    !aura_fdt_dma_ranges_identity(fdt, parent, iova, size))
			goto out;
		if (!aura_fw_region_kept(phys, size)) {
			pr_warn("%pOF: this boot's firmware region [%#llx, +%#llx) is memory Linux owns\n",
				np, phys, size);
			ret = -EBUSY;
			goto out;
		}
		if (n == max) {
			ret = -E2BIG;
			goto out;
		}
		out[n].phys = phys;
		out[n].iova = iova;
		out[n].size = size;
		n++;
	}
	ret = n;
out:
	memunmap(fdt);
	return ret;
}
EXPORT_SYMBOL_GPL(aura_hibernate_boot_fw_regions);

/* Ordered: a supplier (MTP's rtkit-helper) probes again before its consumer (dockchannel-hid). */
static struct workqueue_struct *aura_reprobe_wq;

struct aura_hibernate_reprobe {
	struct work_struct work;
	struct device *dev;
};

static void aura_hibernate_reprobe_work(struct work_struct *work)
{
	struct aura_hibernate_reprobe *rp = container_of(work, struct aura_hibernate_reprobe, work);
	int ret;

	ret = device_reprobe(rp->dev);
	/* Wait for PROBE_PREFER_ASYNCHRONOUS suppliers before checking or probing consumers. */
	async_synchronize_full();
	/* A failed probe is not reported by device_reprobe() itself. */
	if (ret || !READ_ONCE(rp->dev->driver))
		dev_err(rp->dev, "probe after the resume from disk failed: %d\n", ret);
	put_device(rp->dev);
	kfree(rp);
}

/*
 * Unbinds @dev and probes it again once the tasks are thawed, for a driver whose co-processor
 * the boot that resumed the image left halted: its unbind and its probe know how to drop a
 * session that died under it and start the firmware anew, as at boot, and a restore callback
 * cannot run either. The work runs on the freezable workqueue, which the restore finds frozen,
 * so it starts after every device's restore and its complete step, when probing is allowed
 * again. Built in, so that a driver module going away meanwhile leaves nothing behind.
 */
int aura_hibernate_reprobe_after_thaw(struct device *dev)
{
	struct aura_hibernate_reprobe *rp;

	rp = kzalloc_obj(*rp);
	if (!rp)
		return -ENOMEM;
	INIT_WORK(&rp->work, aura_hibernate_reprobe_work);
	rp->dev = get_device(dev);
	queue_work(aura_reprobe_wq, &rp->work);
	return 0;
}
EXPORT_SYMBOL_GPL(aura_hibernate_reprobe_after_thaw);

/*
 * Who has the one SEP session of this boot, which the boot loader hands over or leaves Linux to
 * register: nobody yet, a probe of the SEP driver that has sent nothing so far, the SEP driver
 * for good, or the image being loaded, whose kernel goes on with it. Kept here, in built-in code:
 * a used session stays used when the probe fails later or the driver's module goes away.
 */
enum aura_sep_session {
	AURA_SEP_FREE,
	AURA_SEP_CLAIMED,
	AURA_SEP_USED,
	AURA_SEP_IMAGE,
};

static DEFINE_SPINLOCK(aura_sep_session_lock);
static enum aura_sep_session aura_sep_session;

/**
 * aura_hibernate_sep_session_claim() - Keep images away from the SEP session
 *
 * For the SEP driver's probe, before it changes anything a restored kernel would go on with: the
 * session itself, and the xART store, which opening it may repair. From here on, loading an image
 * is refused. Ended by aura_hibernate_sep_session_used() before the store is opened for writing or
 * the first message is sent, or by aura_hibernate_sep_session_release() if the probe fails before
 * that.
 *
 * Return: 0, or -EPROBE_DEFER while an image is being loaded. If that fails, the driver is probed
 * again.
 */
int aura_hibernate_sep_session_claim(void)
{
	guard(spinlock)(&aura_sep_session_lock);
	if (aura_sep_session == AURA_SEP_IMAGE)
		return -EPROBE_DEFER;
	if (aura_sep_session == AURA_SEP_FREE)
		aura_sep_session = AURA_SEP_CLAIMED;
	return 0;
}
EXPORT_SYMBOL_GPL(aura_hibernate_sep_session_claim);

/* The claimed session is this kernel's from now on: never cleared. */
void aura_hibernate_sep_session_used(void)
{
	guard(spinlock)(&aura_sep_session_lock);
	aura_sep_session = AURA_SEP_USED;
}
EXPORT_SYMBOL_GPL(aura_hibernate_sep_session_used);

/* The probe ends with nothing changed: an image may take the session over. No-op once used. */
void aura_hibernate_sep_session_release(void)
{
	guard(spinlock)(&aura_sep_session_lock);
	if (aura_sep_session == AURA_SEP_CLAIMED)
		aura_sep_session = AURA_SEP_FREE;
}
EXPORT_SYMBOL_GPL(aura_hibernate_sep_session_release);

/*
 * A restored kernel goes on with the SEP session of the boot that loads the image, as the boot
 * loader left it. Probing the SEP waits for the resume, so this refuses only in a kernel that
 * needed the enclave to reach the image, or for a resume asked for later. One lock decides
 * between the two: either the probe has claimed the session and the restore is refused, or the
 * restore has it and the probe waits until PM_POST_RESTORE says that it failed.
 */
static int aura_hibernate_pm_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	bool changed = false;

	if (action != PM_RESTORE_PREPARE && action != PM_POST_RESTORE)
		return NOTIFY_DONE;

	scoped_guard(spinlock, &aura_sep_session_lock) {
		if (action == PM_RESTORE_PREPARE && aura_sep_session == AURA_SEP_FREE) {
			aura_sep_session = AURA_SEP_IMAGE;
			changed = true;
		} else if (action == PM_POST_RESTORE && aura_sep_session == AURA_SEP_IMAGE) {
			aura_sep_session = AURA_SEP_FREE;
			changed = true;
		}
	}
	if (action == PM_POST_RESTORE) {
		/* A probe that waited: nothing else tries again after a restore from user space. */
		if (changed)
			driver_deferred_probe_resume_done();
		return NOTIFY_DONE;
	}
	if (changed)
		return NOTIFY_DONE;
	pr_err("this kernel uses the boot's SEP session, an image cannot take it over\n");
	return notifier_from_errno(-EBUSY);
}

static struct notifier_block aura_hibernate_pm_nb = {
	.notifier_call = aura_hibernate_pm_notify,
	/* Before any driver prepares for a restore that is refused. */
	.priority = INT_MAX,
};

/*
 * With MTE off, arm64_memblock_init() takes the MTE tag storage as ordinary RAM, although the
 * device tree still lists it as reserved. The kernel's pages there belong in the image like any
 * others: left out, the restored kernel finds the resuming boot's data in them. With MTE on the
 * range stays unmapped.
 */
static bool __init aura_reservation_is_ram(const struct device_node *np, phys_addr_t start)
{
	return of_device_is_compatible(np, "apple,mte-tag-storage") &&
		memblock_is_map_memory(PAGE_ALIGN(start));
}

/*
 * Refuses images from before user space can run. aura_hibernate_init() lifts the refusal later in
 * the boot, once it has found a fixed layout and listed the ranges to keep out of the image.
 */
static int __init aura_hibernate_block_init(void)
{
	struct device_node *handoff;

	if (!of_machine_is_compatible("apple,arm-platform"))
		return 0;

	/*
	 * A restored image goes on with the SEP session of the boot that resumed it, which it
	 * finds in that boot's device tree (aura_boot_dt). Without it, images stay refused.
	 */
	handoff = of_find_node_by_path(AURA_SEP_HANDOFF);
	aura_sep_handoff = !!handoff;
	of_node_put(handoff);
	hibernation_set_platform_check(aura_hibernate_blocked, aura_sep_handoff ?
			"the SEP session of the resuming boot cannot be found from an image" :
			"coprocessor firmware state is not restored from an image");
	return 0;
}
early_initcall(aura_hibernate_block_init);

/* Whether the device tree slot at @slot lies inside the fixed layout. */
static bool __init aura_slot_in_layout(u64 slot, const u64 layout[2])
{
	u64 end;

	return !check_add_overflow(slot, (u64)AURA_BOOT_DT_MAX, &end) &&
	       slot >= layout[0] && end <= layout[1];
}

static void __init aura_hibernate_layout_init(void)
{
	unsigned long kstart = PFN_DOWN(__pa_symbol(_text)), kend = PFN_UP(__pa_symbol(_end));
	struct device_node *chosen, *rmem, *child;
	unsigned int count = 0;
	const void *fdt = initial_boot_params;
	u64 layout[2], dt_slot, boot_dt = 0;
	u32 boot_dt_size = 0;
	int i, n;

	/* Only a boot loader that keeps the layout fixed publishes it. */
	chosen = of_find_node_by_path("/chosen");
	if (!chosen ||
	    of_property_read_u64_array(chosen, "aura,hibernate-layout", layout, 2)) {
		of_node_put(chosen);
		return;
	}
	if (layout[0] >= layout[1]) {
		pr_warn("fixed boot layout [%#llx, %#llx) is empty\n", layout[0], layout[1]);
		of_node_put(chosen);
		return;
	}
	/*
	 * The device tree slot. Trusted where this kernel's tree is, or, when a later stage (U-Boot
	 * and the EFI stub) handed the kernel its own copy of aura's tree, where the slot still
	 * holds aura's tree for this layout: those stages do not move the firmware segments, so
	 * aura's tree and the kernel's copy agree on them.
	 */
	if (!of_property_read_u64(chosen, "aura,hibernate-dt", &dt_slot)) {
		bool in_layout = aura_slot_in_layout(dt_slot, layout);
		void *slot_fdt;

		if (in_layout && fdt && dt_slot == __fdt_pointer) {
			boot_dt = dt_slot;
			boot_dt_size = fdt_totalsize(fdt);
		} else if (in_layout) {
			slot_fdt = memremap(dt_slot, AURA_BOOT_DT_MAX, MEMREMAP_WB);
			if (slot_fdt && aura_slot_tree_valid(slot_fdt, dt_slot, layout)) {
				boot_dt = dt_slot;
				boot_dt_size = fdt_totalsize(slot_fdt);
				pr_info("device tree handed over at %pa; using aura's tree at %#llx\n",
					&__fdt_pointer, dt_slot);
			} else {
				pr_warn("device tree at %pa, aura's slot %#llx holds no tree for this layout\n",
					&__fdt_pointer, dt_slot);
			}
			if (slot_fdt)
				memunmap(slot_fdt);
		} else {
			pr_warn("device tree slot %#llx outside the fixed layout\n", dt_slot);
		}
	}
	of_node_put(chosen);

	if (fdt) {
		n = fdt_num_mem_rsv(fdt);
		for (i = 0; i < n; i++) {
			u64 addr, size;

			if (fdt_get_mem_rsv(fdt, i, &addr, &size) || !size)
				continue;
			aura_nosave_range(addr, addr + size, kstart, kend, "memreserve");
			count++;
		}
	}

	rmem = of_find_node_by_path("/reserved-memory");
	for_each_available_child_of_node(rmem, child) {
		struct resource r;

		if (of_property_read_bool(child, "reusable"))
			continue;
		if (of_address_to_resource(child, 0, &r))
			continue;
		if (aura_reservation_is_ram(child, r.start)) {
			pr_info("MTE tag storage %pR is used as RAM: saved with the image\n", &r);
			continue;
		}
		aura_nosave_range(r.start, r.end + 1, kstart, kend, "reserved-memory");
		count++;
	}
	of_node_put(rmem);

	if (aura_nosave_count > AURA_NOSAVE_MAX) {
		aura_nosave_count = 0;
		return;
	}
	/* A restored image would find its own old tree there: hibernation stays refused. */
	if (boot_dt && !aura_slot_tree_kept(boot_dt, boot_dt_size)) {
		pr_warn("device tree at %#llx (%u bytes) is not reserved; an image would overwrite it\n",
			boot_dt, boot_dt_size);
		boot_dt = 0;
	}
	aura_layout[0] = layout[0];
	aura_layout[1] = layout[1];
	aura_boot_dt = boot_dt;
	aura_layout_fixed = true;
	pr_info("fixed boot layout [%#llx, %#llx), %u reserved ranges kept out of the image%s\n",
		layout[0], layout[1], count,
		boot_dt ? ", device tree at a fixed address" : "");
}

static int __init aura_hibernate_init(void)
{
	if (!of_machine_is_compatible("apple,arm-platform"))
		return 0;

	/* Without the queue the drivers could not start again after a restore. */
	aura_reprobe_wq = alloc_ordered_workqueue("aura_hib_reprobe", WQ_FREEZABLE);
	if (aura_reprobe_wq)
		aura_hibernate_layout_init();
	else
		pr_warn("no memory for the probe queue: hibernation stays refused\n");

	arm64_hibernate_set_platform(&aura_hibernate_platform);
	return register_pm_notifier(&aura_hibernate_pm_nb);
}
late_initcall(aura_hibernate_init);

#if IS_ENABLED(CONFIG_APPLE_AURA_HIBERNATE_KUNIT_TEST)
static void __init aura_reservation_is_ram_test(struct kunit *test)
{
	static char tags[] __initdata = "apple,mte-tag-storage";
	static char other[] __initdata = "apple,asc-mem";
	struct property compat = { .name = "compatible" };
	struct device_node np = { .name = "mte-tag-storage", .full_name = "mte-tag-storage",
				  .properties = &compat };
	phys_addr_t ram, none = memblock_end_of_DRAM();
	void *page = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, page);
	ram = ALIGN_DOWN(virt_to_phys(page), PAGE_SIZE);

	/* The kernel took the tag storage as RAM: its pages belong in the image. */
	compat.value = tags;
	compat.length = sizeof(tags);
	KUNIT_EXPECT_TRUE(test, aura_reservation_is_ram(&np, ram));
	/* The first whole page counts, as in arm64_memblock_init(). */
	KUNIT_EXPECT_TRUE(test, aura_reservation_is_ram(&np, ram - PAGE_SIZE + 1));
	/* MTE is on: the tag storage is no memory of Linux. */
	KUNIT_EXPECT_FALSE(test, aura_reservation_is_ram(&np, none));

	/* Any other reservation is kept out, also one that the kernel maps. */
	compat.value = other;
	compat.length = sizeof(other);
	KUNIT_EXPECT_FALSE(test, aura_reservation_is_ram(&np, ram));
	KUNIT_EXPECT_FALSE(test, aura_reservation_is_ram(&np, none));
}

static void __init aura_slot_in_layout_test(struct kunit *test)
{
	static const u64 layout[2] __initconst = { SZ_1G, SZ_2G };
	static const u64 top[2] __initconst = { SZ_1G, U64_MAX };

	KUNIT_EXPECT_TRUE(test, aura_slot_in_layout(SZ_1G, layout));
	KUNIT_EXPECT_TRUE(test, aura_slot_in_layout(SZ_2G - AURA_BOOT_DT_MAX, layout));
	KUNIT_EXPECT_FALSE(test, aura_slot_in_layout(SZ_1G - 1, layout));
	KUNIT_EXPECT_FALSE(test, aura_slot_in_layout(SZ_2G - AURA_BOOT_DT_MAX + 1, layout));
	/* The end of the slot wraps around. */
	KUNIT_EXPECT_FALSE(test, aura_slot_in_layout(U64_MAX - 1, top));
}

/* Every page of the tree has to be kept out of the image, also the last one. */
static void __init aura_slot_tree_kept_test(struct kunit *test)
{
	unsigned int count = aura_nosave_count;
	phys_addr_t slot;
	void *pages;

	if (count >= AURA_NOSAVE_MAX)
		kunit_skip(test, "no room for a range");
	pages = kunit_kmalloc(test, 4 * PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	slot = PAGE_ALIGN(virt_to_phys(pages));

	/* Ordinary memory goes into the image. */
	KUNIT_EXPECT_FALSE(test, aura_slot_tree_kept(slot, 1));
	aura_nosave[count].start = PHYS_PFN(slot);
	aura_nosave[count].end = PHYS_PFN(slot) + 2;
	aura_nosave_count = count + 1;
	KUNIT_EXPECT_TRUE(test, aura_slot_tree_kept(slot, 1));
	KUNIT_EXPECT_TRUE(test, aura_slot_tree_kept(slot, 2 * PAGE_SIZE));
	/* A later boot loader's tree is longer than what this kernel left out. */
	KUNIT_EXPECT_FALSE(test, aura_slot_tree_kept(slot, 2 * PAGE_SIZE + 1));
	aura_nosave_count = count;
}

static int aura_sep_test_notify(unsigned long action)
{
	return notifier_to_errno(aura_hibernate_pm_notify(NULL, action, NULL));
}

static void aura_sep_session_test(struct kunit *test)
{
	enum aura_sep_session session = aura_sep_session;

	aura_sep_session = AURA_SEP_FREE;
	/* The image has it: a probe waits until the restore has failed. */
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_RESTORE_PREPARE), 0);
	KUNIT_EXPECT_EQ(test, aura_hibernate_sep_session_claim(), -EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_POST_RESTORE), 0);

	/* A probe under way has it, before its first message; a failed one gives it back. */
	KUNIT_EXPECT_EQ(test, aura_hibernate_sep_session_claim(), 0);
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_RESTORE_PREPARE), -EBUSY);
	aura_hibernate_sep_session_release();
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_RESTORE_PREPARE), 0);
	/* That refusal must not end an image's load. */
	KUNIT_EXPECT_EQ(test, aura_hibernate_sep_session_claim(), -EPROBE_DEFER);
	aura_hibernate_sep_session_release();
	KUNIT_EXPECT_EQ(test, aura_hibernate_sep_session_claim(), -EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_POST_RESTORE), 0);

	/* Used once, it stays used: after a failed probe, a refused restore and a new probe. */
	KUNIT_EXPECT_EQ(test, aura_hibernate_sep_session_claim(), 0);
	aura_hibernate_sep_session_used();
	aura_hibernate_sep_session_release();
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_RESTORE_PREPARE), -EBUSY);
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_POST_RESTORE), 0);
	KUNIT_EXPECT_EQ(test, aura_hibernate_sep_session_claim(), 0);
	aura_hibernate_sep_session_release();
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_RESTORE_PREPARE), -EBUSY);

	/* Writing an image and sleeping stay possible. */
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_HIBERNATION_PREPARE), 0);
	KUNIT_EXPECT_EQ(test, aura_sep_test_notify(PM_SUSPEND_PREPARE), 0);
	KUNIT_EXPECT_EQ(test, aura_sep_session, AURA_SEP_USED);
	aura_sep_session = session;
}

static struct kunit_case __refdata aura_hibernate_test_cases[] = {
	KUNIT_CASE(aura_reservation_is_ram_test),
	KUNIT_CASE(aura_slot_in_layout_test),
	KUNIT_CASE(aura_slot_tree_kept_test),
	KUNIT_CASE(aura_sep_session_test),
	{}
};

static struct kunit_suite aura_hibernate_test_suite = {
	.name = "aura-hibernate",
	.test_cases = aura_hibernate_test_cases,
};
kunit_test_init_section_suites(&aura_hibernate_test_suite);
#endif
