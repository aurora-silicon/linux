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
 */

#define pr_fmt(fmt) "aura-hibernate: " fmt

#include <linux/device.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/libfdt.h>
#include <linux/memblock.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_fdt.h>
#include <linux/pfn.h>
#include <linux/slab.h>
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
static bool aura_restored_cold;
/* This boot took over the enclave or its DART. Written under lock_system_sleep(). */
static bool aura_sep_claimed;
static u64 aura_layout[2];
/* Where aura puts the device tree on every boot; 0 when it does not. */
static phys_addr_t aura_boot_dt;
#define AURA_BOOT_DT_MAX SZ_2M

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

/*
 * apple_sep leaves this marker on the enclave's node once it has registered its buffers or taken
 * over the boot loader's session, and it stays there when the module is unloaded.
 */
static bool aura_hibernate_sep_used(void)
{
	struct device_node *sep = of_find_compatible_node(NULL, NULL, "apple,sep");
	bool used = of_property_present(sep, "apple,sep-shmem-registered-iova");

	of_node_put(sep);
	return used;
}

static int aura_hibernate_pm_notify(struct notifier_block *nb, unsigned long action,
				    void *data)
{
	/* An image restored now would find the enclave using memory of this kernel. */
	if (action == PM_RESTORE_PREPARE &&
	    (READ_ONCE(aura_sep_claimed) || aura_hibernate_sep_used())) {
		pr_err("not resuming from hibernation: this boot already used the secure enclave\n");
		return notifier_from_errno(-EBUSY);
	}
	if (action == PM_POST_HIBERNATION && pm_hibernate_restored_cold())
		WRITE_ONCE(aura_restored_cold, true);
	return NOTIFY_OK;
}

/**
 * aura_hibernate_claim_sep - Ask to take over the secure enclave in this boot.
 *
 * To be called before anything of the enclave is touched, its DART included: that DART
 * translates for the running enclave, and an image restored later overwrites the page tables
 * this kernel gives it. The transition lock orders the claim against a restore: either the
 * restore sees the claim and is refused, or the claim waits and fails.
 *
 * Does not refuse on pm_hibernate_resume_pending(): if resume= names a device that never
 * appears, that flag never clears, which would strand apple_sep for the whole boot on any
 * distribution that loads the module normally. Recording the claim here ensures any later
 * restore is refused cleanly instead.
 *
 * Return: 0, or -EBUSY while an image is actively being loaded.
 */
int aura_hibernate_claim_sep(void)
{
	unsigned int flags = lock_system_sleep();
	int ret = 0;

	if (pm_hibernate_is_loading())
		ret = -EBUSY;
	else
		WRITE_ONCE(aura_sep_claimed, true);
	unlock_system_sleep(flags);

	return ret;
}
EXPORT_SYMBOL_GPL(aura_hibernate_claim_sep);

static struct notifier_block aura_hibernate_pm_nb = {
	.notifier_call = aura_hibernate_pm_notify,
};

bool aura_hibernate_was_restored_cold(void)
{
	return READ_ONCE(aura_restored_cold);
}
EXPORT_SYMBOL_GPL(aura_hibernate_was_restored_cold);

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
 * shape (the same CPUs, at the same offsets from the mailbox) and that this
 * boot keeps all of it out of the image.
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
		lay->have_base = true;
		lay->base = mbox;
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
	return h;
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

	if (!aura_boot_dt)
		return -ENODEV;
	fdt = memremap(aura_boot_dt, AURA_BOOT_DT_MAX, MEMREMAP_WB);
	if (!fdt)
		return -ENOMEM;
	ret = -EINVAL;
	if (!aura_slot_tree_valid(fdt, aura_boot_dt, aura_layout))
		goto out;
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

struct aura_boot_fdt_node {
	const void *fdt;
	int node;
};

const void *aura_hibernate_boot_prop(void *handle, const char *name, int *lenp)
{
	struct aura_boot_fdt_node *h = handle;
	const void *prop;
	int len = 0;

	if (!h || !h->fdt || h->node < 0 || !name) {
		if (lenp)
			*lenp = -EINVAL;
		return NULL;
	}
	prop = fdt_getprop(h->fdt, h->node, name, &len);
	if (!prop && len == -FDT_ERR_NOTFOUND)
		len = -ENOENT;
	if (lenp)
		*lenp = len;
	return prop;
}
EXPORT_SYMBOL_GPL(aura_hibernate_boot_prop);

/*
 * Visits /chosen/@subnode in the device tree of the running boot, which after a
 * resume from disk is not the one the kernel was started with. Returns -ENODEV
 * when aura does not hand the tree over at a fixed address, -EINVAL when the
 * slot holds no tree for this layout, -ENOENT when @subnode is absent, or @cb's
 * return value (0 if @cb is NULL).
 */
int aura_hibernate_boot_chosen_subnode_visit(const char *subnode,
					     int (*cb)(void *handle, void *ctx),
					     void *ctx)
{
	struct aura_boot_fdt_node handle;
	int chosen, node, ret;
	void *fdt;

	if (!subnode)
		return -EINVAL;
	if (!aura_boot_dt)
		return -ENODEV;
	fdt = memremap(aura_boot_dt, AURA_BOOT_DT_MAX, MEMREMAP_WB);
	if (!fdt)
		return -ENOMEM;
	ret = -EINVAL;
	if (!aura_slot_tree_valid(fdt, aura_boot_dt, aura_layout))
		goto out;
	ret = -ENOENT;
	chosen = fdt_path_offset(fdt, "/chosen");
	if (chosen < 0)
		goto out;
	node = fdt_subnode_offset(fdt, chosen, subnode);
	if (node < 0) {
		ret = node == -FDT_ERR_NOTFOUND ? -ENOENT : -EINVAL;
		goto out;
	}
	handle.fdt = fdt;
	handle.node = node;
	ret = cb ? cb(&handle, ctx) : 0;
out:
	memunmap(fdt);
	return ret;
}
EXPORT_SYMBOL_GPL(aura_hibernate_boot_chosen_subnode_visit);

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
	for (a = start & PAGE_MASK; a < end; a += PAGE_SIZE) {
		if (memblock_is_map_memory(a))
			return false;
		if (a > U64_MAX - PAGE_SIZE)
			break;
	}
	return true;
}

static u64 aura_fdt_read_cells(const fdt32_t *cells, int count)
{
	u64 val = fdt32_to_cpu(cells[0]);

	if (count == 2)
		val = (val << 32) | fdt32_to_cpu(cells[1]);
	return val;
}

static bool aura_fdt_node_available(const void *fdt, int node)
{
	int len = 0;
	const char *status = fdt_getprop(fdt, node, "status", &len);

	if (!status)
		return len == -FDT_ERR_NOTFOUND;
	return len > 0 && status[len - 1] == '\0' &&
	       (!strcmp(status, "okay") || !strcmp(status, "ok"));
}

/*
 * Whether [pa, pa + size) is backed by an available, non-reusable (and no-map
 * when @require_nomap is set) /reserved-memory node in the running boot's
 * device tree and is kept out of Linux-mapped/saved RAM.
 */
bool aura_hibernate_boot_reserved_mem_check(u64 pa, size_t size, bool require_nomap)
{
	int root, node, ac, sc, plen;
	const fdt32_t *p, *reg;
	bool found = false;
	u64 end = pa + size, a;
	void *fdt;

	if (!size || end < pa || !aura_boot_dt)
		return false;
	if (require_nomap) {
		for (a = pa & PAGE_MASK; a < end; a += PAGE_SIZE) {
			if (memblock_is_map_memory(a))
				return false;
			if (a > U64_MAX - PAGE_SIZE)
				break;
		}
	} else if (!aura_fw_region_kept(pa, size)) {
		return false;
	}

	fdt = memremap(aura_boot_dt, AURA_BOOT_DT_MAX, MEMREMAP_WB);
	if (!fdt)
		return false;
	if (!aura_slot_tree_valid(fdt, aura_boot_dt, aura_layout))
		goto out;
	root = fdt_path_offset(fdt, "/reserved-memory");
	if (root < 0)
		goto out;
	p = fdt_getprop(fdt, root, "ranges", &plen);
	if (p ? plen != 0 : plen != -FDT_ERR_NOTFOUND)
		goto out;
	ac = fdt_address_cells(fdt, root);
	sc = fdt_size_cells(fdt, root);
	if (ac < 1 || ac > 2 || sc < 1 || sc > 2)
		goto out;

	fdt_for_each_subnode(node, fdt, root) {
		u64 base, rsize;

		if (!aura_fdt_node_available(fdt, node) ||
		    fdt_getprop(fdt, node, "reusable", &plen) || plen != -FDT_ERR_NOTFOUND ||
		    (require_nomap && !fdt_getprop(fdt, node, "no-map", NULL)))
			continue;
		reg = fdt_getprop(fdt, node, "reg", &plen);
		if (!reg || plen < (int)((ac + sc) * sizeof(*reg)))
			continue;
		base = aura_fdt_read_cells(reg, ac);
		rsize = aura_fdt_read_cells(reg + ac, sc);
		if (rsize && base <= U64_MAX - rsize &&
		    pa >= base && size <= rsize && pa - base <= rsize - size) {
			found = true;
			break;
		}
	}
out:
	memunmap(fdt);
	return found;
}
EXPORT_SYMBOL_GPL(aura_hibernate_boot_reserved_mem_check);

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

	if (!aura_boot_dt || !np)
		return -ENODEV;
	fdt = memremap(aura_boot_dt, AURA_BOOT_DT_MAX, MEMREMAP_WB);
	if (!fdt)
		return -ENOMEM;
	ret = -EINVAL;
	/* The tree aura handed over on this boot, with the same fixed layout. */
	if (!aura_slot_tree_valid(fdt, aura_boot_dt, aura_layout))
		goto out;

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

struct aura_hibernate_reprobe {
	struct work_struct work;
	struct device *dev;
};

static void aura_hibernate_reprobe_work(struct work_struct *work)
{
	struct aura_hibernate_reprobe *rp = container_of(work, struct aura_hibernate_reprobe, work);
	int ret;

	ret = device_reprobe(rp->dev);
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
	queue_work(system_freezable_wq, &rp->work);
	return 0;
}
EXPORT_SYMBOL_GPL(aura_hibernate_reprobe_after_thaw);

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
	 * A restored image must read the resuming boot's live SEP session from
	 * aura's fixed device tree slot instead of the saved tree. Refuse
	 * hibernation if a live SEP handoff is present without that slot.
	 */
	handoff = of_find_node_by_path("/chosen/aurora,sep-handoff");
	aura_sep_handoff = !!handoff;
	of_node_put(handoff);
	hibernation_set_platform_check(aura_hibernate_blocked, aura_sep_handoff ?
			"SEP handoff requires a fixed boot device tree slot" :
			"coprocessor firmware state is not restored from an image");
	return 0;
}
early_initcall(aura_hibernate_block_init);

static int __init aura_hibernate_init(void)
{
	unsigned long kstart = PFN_DOWN(__pa_symbol(_text)), kend = PFN_UP(__pa_symbol(_end));
	struct device_node *chosen, *rmem, *child;
	unsigned int count = 0;
	const void *fdt = initial_boot_params;
	u64 layout[2], dt_slot;
	int i, n;

	if (!of_machine_is_compatible("apple,arm-platform"))
		return 0;

	arm64_hibernate_set_platform(&aura_hibernate_platform);

	/* Only a boot loader that keeps the layout fixed publishes it. */
	chosen = of_find_node_by_path("/chosen");
	if (!chosen ||
	    of_property_read_u64_array(chosen, "aura,hibernate-layout", layout, 2)) {
		of_node_put(chosen);
		return 0;
	}
	/*
	 * The device tree slot. Trusted where this kernel's tree is, or, when a later stage (U-Boot
	 * and the EFI stub) handed the kernel its own copy of aura's tree, where the slot still
	 * holds aura's tree for this layout: those stages do not move the firmware segments, so
	 * aura's tree and the kernel's copy agree on them.
	 */
	if (!of_property_read_u64(chosen, "aura,hibernate-dt", &dt_slot)) {
		bool in_layout = dt_slot >= layout[0] && dt_slot + AURA_BOOT_DT_MAX <= layout[1];
		void *slot_fdt;

		if (in_layout && dt_slot == __fdt_pointer) {
			aura_boot_dt = dt_slot;
		} else if (in_layout) {
			slot_fdt = memremap(dt_slot, AURA_BOOT_DT_MAX, MEMREMAP_WB);
			if (slot_fdt && aura_slot_tree_valid(slot_fdt, dt_slot, layout)) {
				aura_boot_dt = dt_slot;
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
		return 0;
	}
	aura_layout[0] = layout[0];
	aura_layout[1] = layout[1];
	aura_layout_fixed = true;
	if (register_pm_notifier(&aura_hibernate_pm_nb))
		pr_warn("could not register cold-restore PM notifier\n");
	pr_info("fixed boot layout [%#llx, %#llx), %u reserved ranges kept out of the image%s\n",
		layout[0], layout[1], count,
		aura_boot_dt ? ", device tree at a fixed address" : "");
	return 0;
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

static struct kunit_case __refdata aura_hibernate_test_cases[] = {
	KUNIT_CASE(aura_reservation_is_ram_test),
	{}
};

static struct kunit_suite aura_hibernate_test_suite = {
	.name = "aura-hibernate",
	.test_cases = aura_hibernate_test_cases,
};
kunit_test_init_section_suites(&aura_hibernate_test_suite);
#endif
