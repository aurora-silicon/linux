// SPDX-License-Identifier: GPL-2.0-only
/* Mappings, DMA and firmware memory, cache and TLB maintenance, userptr, SG cursors. */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_subpage.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/shmem_fs.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/vmalloc.h>
#include <linux/vmstat.h>
#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>

#include "shim_internal.h"

static int aurora_ro_gem_mmap(struct drm_gem_object *obj,
			      struct vm_area_struct *vma)
{
	if (vma->vm_flags & VM_WRITE)
		return -EACCES;
	vm_flags_clear(vma, VM_MAYWRITE);
	return drm_gem_shmem_object_mmap(obj, vma);
}

static struct drm_gem_object_funcs aurora_ro_shmem_funcs;
static bool aurora_ro_funcs_ready;
static DEFINE_SPINLOCK(aurora_ro_funcs_lock);

void aurora_shim_gem_set_ro_mmap(struct drm_gem_object *obj)
{
	if (!obj || !obj->funcs)
		return;
	if (!smp_load_acquire(&aurora_ro_funcs_ready)) {
		unsigned long flags;

		spin_lock_irqsave(&aurora_ro_funcs_lock, flags);
		if (!aurora_ro_funcs_ready) {
			aurora_ro_shmem_funcs = *obj->funcs;
			aurora_ro_shmem_funcs.mmap = aurora_ro_gem_mmap;
			smp_store_release(&aurora_ro_funcs_ready, true);
		}
		spin_unlock_irqrestore(&aurora_ro_funcs_lock, flags);
	}
	obj->funcs = &aurora_ro_shmem_funcs;
}

#ifdef CONFIG_ARM64
size_t aurora_dcache_stride_cached;

static void aurora_shim_flush_inval_range_nodsb(const void *addr, size_t len)
{
	size_t stride = aurora_dcache_line_size();
	uintptr_t p = (uintptr_t)addr & ~(stride - 1);
	uintptr_t end = (uintptr_t)addr + len;

	if (!len)
		return;
	for (; p < end; p += stride)
		asm volatile("dc civac, %0" : : "r"(p) : "memory");
}
#else
static void aurora_shim_flush_inval_range_nodsb(const void *addr, size_t len) {}
#endif

static void aurora_shim_pages_write(struct page **pages, size_t off,
				    const void *src, size_t len)
{
	size_t end = off + len;

	while (off < end) {
		size_t in = offset_in_page(off);
		size_t n = min_t(size_t, PAGE_SIZE - in, end - off);
		void *va = kmap_local_page(pages[off >> PAGE_SHIFT]);

		if (src) {
			memcpy(va + in, src, n);
			src += n;
		} else {
			memset(va + in, 0, n);
		}
		aurora_shim_clean_range_nodsb(va + in, n);
		kunmap_local(va);
		off += n;
		cond_resched();
	}
#ifdef CONFIG_ARM64
	asm volatile("dsb sy" : : : "memory");
#endif
}

int aurora_shim_vma_allow(struct drm_gem_object *obj, struct drm_file *file)
{
	if (!obj || !file)
		return -EINVAL;
	return drm_vma_node_allow(&obj->vma_node, file);
}

void aurora_shim_vma_revoke(struct drm_gem_object *obj, struct drm_file *file)
{
	if (obj && file)
		drm_vma_node_revoke(&obj->vma_node, file);
}

void *aurora_shim_memremap(u64 phys, size_t size, bool is_wb)
{
	unsigned long flags = is_wb ? MEMREMAP_WB : MEMREMAP_WC;

	if (!is_wb &&
	    region_intersects(phys, size, IORESOURCE_SYSTEM_RAM,
			      IORES_DESC_NONE) == REGION_INTERSECTS)
		flags = MEMREMAP_WB;
	return memremap(phys, size, flags);
}

void aurora_shim_mem_unmap(void *cpu, bool is_wb)
{
	(void)is_wb;
	if (cpu)
		memunmap(cpu);
}

void *aurora_shim_ioremap_res(struct platform_device *pdev, int idx,
			      const char *name, u64 *phys_out, u64 *size_out)
{
	struct resource *res = NULL;
	void __iomem *base;
	resource_size_t sz;

	if (name)
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res && idx >= 0)
		res = platform_get_resource(pdev, IORESOURCE_MEM, idx);
	if (!res)
		return NULL;

	sz = resource_size(res);
	/* Clamp ASC mapping to 0x4000 so it never overlaps adjacent mbox at +0x8000 */
	if (name && !strcmp(name, "asc") && sz > 0x4000)
		sz = 0x4000;

	if (res->flags & IORESOURCE_MEM_NONPOSTED)
		base = ioremap_np(res->start, sz);
	else
		base = ioremap(res->start, sz);
	if (!base)
		return NULL;
	if (phys_out)
		*phys_out = res->start;
	if (size_out)
		*size_out = sz;
	return (void __force *)base;
}

void aurora_shim_iounmap(void *base)
{
	if (base)
		iounmap((void __iomem __force *)base);
}

static void *aurora_alloc_mapped_page(struct device *dev, gfp_t gfp, u64 *dma_out)
{
	struct page *page = alloc_page(gfp);

	if (!page)
		return NULL;
	if (dev) {
		dma_addr_t dma = dma_map_page(dev, page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);

		if (dma_mapping_error(dev, dma)) {
			__free_page(page);
			return NULL;
		}
		*dma_out = (u64)dma;
	} else {
		*dma_out = (u64)page_to_phys(page);
	}
	return page_address(page);
}

void *aurora_shim_dma_alloc(struct device *dev, size_t size, u64 *dma_out)
{
	dma_addr_t dma = 0;
	void *cpu;

#ifdef CONFIG_ARM64
	BUILD_BUG_ON(PAGE_SIZE != 16384);
#endif

	if (size <= PAGE_SIZE)
		return aurora_alloc_mapped_page(dev, GFP_KERNEL | __GFP_ZERO, dma_out);

	if (dev) {
		cpu = dma_alloc_coherent(dev, size, &dma, GFP_KERNEL | __GFP_ZERO);
		if (cpu)
			*dma_out = (u64)dma;
		return cpu;
	}
	cpu = kzalloc(size, GFP_KERNEL);
	if (cpu)
		*dma_out = (u64)virt_to_phys(cpu);
	return cpu;
}

void *aurora_shim_pt_alloc(struct device *dev, u64 *dma_out)
{
	return aurora_alloc_mapped_page(dev, GFP_KERNEL_ACCOUNT | __GFP_ZERO, dma_out);
}

void aurora_shim_dma_free(struct device *dev, size_t size, void *cpu, u64 dma)
{
	if (!cpu)
		return;
	if (size <= PAGE_SIZE) {
		struct page *page = virt_to_page(cpu);

		if (dev)
			dma_unmap_page(dev, (dma_addr_t)dma, PAGE_SIZE, DMA_BIDIRECTIONAL);
		__free_page(page);
		return;
	}
	if (dev)
		dma_free_coherent(dev, size, cpu, (dma_addr_t)dma);
	else
		kfree(cpu);
}

#define AURORA_MEM_WC		BIT(0)
#define AURORA_MEM_VMAP		BIT(1)
#define AURORA_MEM_ACCOUNT	BIT(2)

struct aurora_mem_chunk {
	struct page *page;
	dma_addr_t dma;
	unsigned int order;
};

struct aurora_fw_mem {
	struct device *dev;
	/* Every page of the object in order, for vmap and CPU writes. */
	struct page **pages;
	/* The chunks the pages came in, each freed as allocated. */
	struct aurora_mem_chunk *chunks;
	void *cpu;
	size_t nr_pages;
	size_t filled;
	size_t nr_chunks;
	unsigned int flags;
	bool vmapped;
};

/* Objects allocated and not yet freed, for the KUnit cases. */
static atomic_long_t aurora_mem_live = ATOMIC_LONG_INIT(0);

void *aurora_shim_mem_new(struct device *dev, size_t nr_pages,
			  unsigned int flags)
{
	struct aurora_fw_mem *m;

	if (!nr_pages)
		return NULL;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	m->dev = dev;
	m->nr_pages = nr_pages;
	m->flags = flags;
	m->pages = kvcalloc(nr_pages, sizeof(*m->pages), GFP_KERNEL);
	m->chunks = kvcalloc(nr_pages, sizeof(*m->chunks), GFP_KERNEL);
	if (!m->pages || !m->chunks) {
		kvfree(m->chunks);
		kvfree(m->pages);
		kfree(m);
		return NULL;
	}
	atomic_long_inc(&aurora_mem_live);
	return m;
}

static gfp_t aurora_shim_mem_chunk_gfp(unsigned int order, bool account)
{
	gfp_t gfp = GFP_KERNEL | __GFP_ZERO;

	if (account)
		gfp |= __GFP_ACCOUNT;
	if (order)
		gfp = (gfp & ~__GFP_DIRECT_RECLAIM) | __GFP_NORETRY |
		      __GFP_NOWARN | __GFP_NOMEMALLOC;
	return gfp;
}

unsigned int aurora_shim_mem_chunk_gfp_bits(unsigned int order, bool account)
{
	gfp_t gfp = aurora_shim_mem_chunk_gfp(order, account);
	unsigned int bits = 0;

	if (gfp & __GFP_DIRECT_RECLAIM)
		bits |= BIT(0);
	if (gfp & __GFP_KSWAPD_RECLAIM)
		bits |= BIT(1);
	if (gfp & __GFP_ZERO)
		bits |= BIT(2);
	if (gfp & __GFP_ACCOUNT)
		bits |= BIT(3);
	if (gfp & __GFP_NORETRY)
		bits |= BIT(4);
	return bits;
}

int aurora_shim_mem_add_chunk(void *handle, unsigned int order)
{
	struct aurora_fw_mem *m = handle;
	struct page *page;
	dma_addr_t dma;
	size_t i, n;

	if (!m || order > MAX_PAGE_ORDER)
		return -EINVAL;
	n = (size_t)1 << order;
	if (n > m->nr_pages - m->filled)
		return -EINVAL;
	page = alloc_pages(aurora_shim_mem_chunk_gfp(order,
						      m->flags & AURORA_MEM_ACCOUNT),
			   order);
	if (!page)
		return -ENOMEM;
	if (m->flags & AURORA_MEM_WC)
		aurora_shim_flush_inval_range_nodsb(page_address(page),
						    PAGE_SIZE << order);
	if (m->dev) {
		dma = dma_map_page_attrs(m->dev, page, 0, PAGE_SIZE << order,
					 DMA_BIDIRECTIONAL,
					 m->flags & AURORA_MEM_WC ?
					 DMA_ATTR_SKIP_CPU_SYNC : 0);
		if (dma_mapping_error(m->dev, dma)) {
			__free_pages(page, order);
			return -ENOMEM;
		}
	} else {
		dma = (dma_addr_t)page_to_phys(page);
	}
	m->chunks[m->nr_chunks++] = (struct aurora_mem_chunk){
		.page = page, .dma = dma, .order = order,
	};
	for (i = 0; i < n; i++)
		m->pages[m->filled + i] = page + i;
	m->filled += n;
	return 0;
}

int aurora_shim_mem_finish(void *handle, u64 *pages_out, size_t max_pages,
			   void **cpu_out)
{
	struct aurora_fw_mem *m = handle;
	size_t i;

	if (!m || !pages_out || !cpu_out || m->filled != m->nr_pages ||
	    m->nr_pages > max_pages)
		return -EINVAL;

	for (i = 0; i < m->nr_chunks; i++) {
		const struct aurora_mem_chunk *c = &m->chunks[i];
		size_t j, n = (size_t)1 << c->order;

		for (j = 0; j < n; j++)
			*pages_out++ = c->dma + j * PAGE_SIZE;
	}
	if (m->flags & AURORA_MEM_WC)
		aurora_shim_dsb_sy();
	*cpu_out = NULL;
	if (!(m->flags & AURORA_MEM_VMAP))
		return 0;
	if (m->flags & AURORA_MEM_WC) {
		m->cpu = vmap(m->pages, m->nr_pages, VM_MAP,
			      pgprot_writecombine(PAGE_KERNEL));
		m->vmapped = true;
	} else if (m->nr_pages == 1) {
		m->cpu = page_address(m->pages[0]);
		m->vmapped = false;
	} else {
		m->cpu = vmap(m->pages, m->nr_pages, VM_MAP, PAGE_KERNEL);
		m->vmapped = true;
	}
	if (!m->cpu)
		return -ENOMEM;
	*cpu_out = m->cpu;
	return 0;
}

int aurora_shim_mem_write(void *handle, size_t off, const void *src,
			  size_t len)
{
	struct aurora_fw_mem *m = handle;
	size_t end;

	if (!m || m->filled != m->nr_pages)
		return -EINVAL;
	if (!len)
		return 0;
	if (check_add_overflow(off, len, &end) ||
	    end > m->nr_pages * PAGE_SIZE)
		return -EINVAL;
	aurora_shim_pages_write(m->pages, off, src, len);
	return 0;
}

long aurora_shim_mem_live(void)
{
	return atomic_long_read(&aurora_mem_live);
}

void aurora_shim_fw_free(void *handle)
{
	struct aurora_fw_mem *m = handle;
	size_t i;

	if (!m)
		return;
	if (m->vmapped && m->cpu)
		vunmap(m->cpu);
	for (i = 0; i < m->nr_chunks; i++) {
		struct aurora_mem_chunk *c = &m->chunks[i];

		if (m->dev)
			dma_unmap_page(m->dev, c->dma, PAGE_SIZE << c->order,
				       DMA_BIDIRECTIONAL);
		__free_pages(c->page, c->order);
	}
	kvfree(m->chunks);
	kvfree(m->pages);
	kfree(m);
	atomic_long_dec(&aurora_mem_live);
}

void *aurora_shim_gem_vmap(struct drm_gem_object *obj, void **cookie_out)
{
	struct iosys_map *map;
	int ret;

	if (!obj || !cookie_out)
		return NULL;
	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return NULL;
	ret = drm_gem_vmap(obj, map);
	if (ret || map->is_iomem || !map->vaddr) {
		if (!ret)
			drm_gem_vunmap(obj, map);
		kfree(map);
		return NULL;
	}
	*cookie_out = map;
	return map->vaddr;
}

void aurora_shim_gem_vunmap(struct drm_gem_object *obj, void *cookie)
{
	struct iosys_map *map = cookie;

	if (!map)
		return;
	if (obj)
		drm_gem_vunmap(obj, map);
	kfree(map);
}

#ifdef CONFIG_ARM64
void aurora_shim_clean_range_nodsb(const void *addr, size_t len)
{
	aurora_clean_range_nodsb(addr, len);
}

void aurora_shim_clean_range(const void *addr, size_t len)
{
	aurora_clean_range(addr, len);
}

void aurora_shim_flush_inval_range(const void *addr, size_t len)
{
	aurora_shim_flush_inval_range_nodsb(addr, len);
	asm volatile("dsb sy" : : : "memory");
}

void aurora_shim_dsb_sy(void) { aurora_dsb_sy(); }
void aurora_shim_dsb_ld(void) { asm volatile("dsb ld" : : : "memory"); }
#else
void aurora_shim_clean_range_nodsb(const void *addr, size_t len) {}
void aurora_shim_clean_range(const void *addr, size_t len) {}
void aurora_shim_flush_inval_range(const void *addr, size_t len) {}
/* Non-ARM64 full barrier fallback. */
void aurora_shim_dsb_sy(void) { smp_mb(); }
/* Non-ARM64 read barrier fallback. */
void aurora_shim_dsb_ld(void) { smp_rmb(); }
#endif

#ifdef CONFIG_ARM64
void aurora_shim_tlbi_vmalle1os(void)
{
	asm volatile(".arch armv8.4-a\n\tdsb sy\n\ttlbi vmalle1os\n\tdsb sy" : : : "memory");
}

void aurora_shim_tlbi_aside1os(u32 asid)
{
	u64 val = (u64)asid << 48;

	asm volatile(".arch armv8.4-a\n\tdsb sy\n\ttlbi aside1os, %0\n\tdsb sy"
		     : : "r"(val) : "memory");
}

static void aurora_shim_tlbi_vae1os(u32 asid, u64 va)
{
	u64 val = ((u64)asid << 48) | ((va >> 12) & 0xffffffffffcULL);

	asm volatile(".arch armv8.4-a\n\ttlbi vae1os, %0" : : "r"(val) : "memory");
}

void aurora_shim_tlbi_rvae1os_range_nodsb(u32 asid, u64 va, u64 size)
{
	u64 pages = size >> 14, cur_va = va;

	while (pages > 0) {
		u32 scale = 0;
		u64 num, covered, arg;

		while (scale < 3 && (pages >> (5 * (scale + 1) + 1)) > 0)
			scale++;
		num = min_t(u64, 31, (pages >> (5 * scale + 1)));
		if (!num) {
			aurora_shim_tlbi_vae1os(asid, cur_va);
			cur_va += 16384;
			pages--;
			continue;
		}
		covered = (num + 1) << (5 * scale + 1);
		if (covered > pages) {
			num--;
			covered = (num + 1) << (5 * scale + 1);
		}
		arg = ((u64)asid << 48) | (2ULL << 46) | ((u64)scale << 44) |
		      (num << 39) | ((cur_va >> 14) & GENMASK_ULL(36, 0));
		asm volatile(".arch armv8.4-a\n\ttlbi rvae1os, %0" : : "r"(arg) : "memory");
		cur_va += covered << 14;
		pages -= covered;
	}
}

void aurora_shim_tlbi_pages_nodsb(u32 asid, u64 va, u64 size)
{
	u64 page, last;

	if (!size)
		return;
	page = va >> 14;
	last = (va + size - 1) >> 14;
	for (; page <= last; page++)
		aurora_shim_tlbi_vae1os(asid, page << 14);
}
#else
/* Non-ARM64 ordering fallback for TLBI. */
void aurora_shim_tlbi_vmalle1os(void) { smp_mb(); }
/* Non-ARM64 ordering fallback for ASID TLBI. */
void aurora_shim_tlbi_aside1os(u32 asid) { smp_mb(); }
void aurora_shim_tlbi_rvae1os_range_nodsb(u32 asid, u64 va, u64 size) {}
void aurora_shim_tlbi_pages_nodsb(u32 asid, u64 va, u64 size) {}
#endif

void aurora_shim_zero_wc(void *ptr, size_t len)
{
	memset_io((void __iomem __force *)ptr, 0, len);
}

u64 aurora_shim_swap_free_bytes(void)
{
	return (u64)max_t(long, 0, get_nr_swap_pages()) << PAGE_SHIFT;
}

void aurora_shim_gem_reclaim_state(struct drm_gem_object *obj,
				   bool *bounded_out, u32 *gfp_out)
{
	bool bounded = false;
	u32 gfp = 0;

	if (obj) {
		struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);

		dma_resv_lock(obj->resv, NULL);
		bounded = shmem->pages_bounded_reclaim;
		if (obj->filp && obj->filp->f_mapping)
			gfp = (__force u32)mapping_gfp_mask(obj->filp->f_mapping);
		dma_resv_unlock(obj->resv);
	}
	if (bounded_out)
		*bounded_out = bounded;
	if (gfp_out)
		*gfp_out = gfp;
}

void aurora_shim_mem_headroom(u64 *avail_out, u64 *swap_free_out,
			      u64 *evictable_anon_out)
{
	u64 avail = (u64)max_t(long, 0, si_mem_available()) << PAGE_SHIFT;
	u64 swap_free = (u64)max_t(long, 0, get_nr_swap_pages()) << PAGE_SHIFT;
	u64 anon_pages = (u64)global_node_page_state(NR_ACTIVE_ANON) +
			 (u64)global_node_page_state(NR_INACTIVE_ANON);

	*avail_out = avail;
	*swap_free_out = swap_free;
	*evictable_anon_out = anon_pages << PAGE_SHIFT;
}

u64 aurora_shim_sys_ram_bytes(void)
{
	struct sysinfo si;

	si_meminfo(&si);
	return (u64)si.totalram * si.mem_unit;
}

/*
 * GEM_USERPTR headroom, as in drm/asahi: an import may not push available
 * memory (MemAvailable) below 1/8 of RAM, capped at 2 GiB (about 1.9 GiB on a
 * 16 GiB Mac). Pinned pages cannot be reclaimed, so an import past that point
 * would drive reclaim into a livelock and the OOM killer onto whatever else
 * runs, the compositor first; it fails with -ENOMEM instead.
 */
#define AURORA_USERPTR_RESERVE_MAX		SZ_2G
/*
 * Imports smaller than this skip the reserve, so small buffers keep working
 * while MemAvailable is under it, which is normal with a browser or game open.
 */
#define AURORA_USERPTR_HEADROOM_MIN_BYTES	SZ_16M
/* Pages pinned per pin_user_pages_fast() call: 64 MiB at 16 KiB pages. */
#define AURORA_USERPTR_PIN_CHUNK		4096UL

static u64 aurora_userptr_reserve_bytes(u64 total_ram)
{
	return min_t(u64, total_ram / 8, AURORA_USERPTR_RESERVE_MAX);
}

static bool aurora_userptr_headroom_enforced(u64 size)
{
	return size >= AURORA_USERPTR_HEADROOM_MIN_BYTES;
}

/*
 * Whether an import of @size bytes, @file_bytes of them in file-backed
 * mappings, is refused before pinning: pinning those can take all of them off
 * MemAvailable, and @avail cannot spare that and keep @reserve.
 */
static bool aurora_userptr_precheck_refused(u64 size, u64 file_bytes,
					    u64 avail, u64 reserve)
{
	if (!aurora_userptr_headroom_enforced(size) ||
	    file_bytes < AURORA_USERPTR_HEADROOM_MIN_BYTES)
		return false;
	return avail < reserve || file_bytes > avail - reserve;
}

/*
 * Whether pinning a chunk of @chunk_bytes left available memory below
 * @reserve by using up memory: pinning evictable file-LRU pages
 * (@file_pages), or faulting or swapping in at least half the chunk.
 * Pinning anonymous memory that is already resident takes nothing off
 * MemAvailable, so it is allowed below the reserve; comparing the drop with
 * half the chunk keeps unrelated page faults elsewhere from refusing it.
 */
static bool aurora_userptr_chunk_exceeded_reserve(u64 avail_before,
						  u64 avail_after,
						  u64 chunk_bytes,
						  unsigned long file_pages,
						  u64 reserve)
{
	if (avail_after >= reserve)
		return false;
	if (file_pages)
		return true;
	return avail_before > avail_after &&
	       avail_before - avail_after >= max_t(u64, chunk_bytes / 2, 1);
}

static u64 aurora_userptr_mem_available(void)
{
	/* Already excludes file pages counted as pinned below. */
	return (u64)si_mem_available() << PAGE_SHIFT;
}

/*
 * Bytes of [@addr, @addr + @size) in @mm mapped by regular file-backed VMAs
 * that are not shmem and not mlocked. A long-term pin keeps their page cache
 * from being evicted (MAP_SHARED) or copies it into new anonymous pages
 * (MAP_PRIVATE), either way taking up to this much off MemAvailable.
 */
static int aurora_userptr_range_file_bytes(struct mm_struct *mm,
					   unsigned long addr,
					   unsigned long size, u64 *out)
{
	unsigned long end = addr + size;
	unsigned long cur = addr;
	u64 total = 0;

	*out = 0;
	if (!size || end < addr)
		return 0;
	if (mmap_read_lock_killable(mm))
		return -EINTR;
	while (cur < end) {
		struct vm_area_struct *vma = find_vma(mm, cur);
		unsigned long seg_start, seg_end;

		if (!vma || vma->vm_start >= end)
			break;
		seg_start = max(cur, vma->vm_start);
		seg_end = min(end, vma->vm_end);
		if (vma->vm_file && !(vma->vm_flags & VM_LOCKED) &&
		    !shmem_mapping(vma->vm_file->f_mapping))
			total += seg_end - seg_start;
		cur = seg_end;
	}
	mmap_read_unlock(mm);
	*out = total;
	return 0;
}

/*
 * Pages of @pages[0..@count) on the evictable file LRU: not anonymous, not
 * swap-backed (shmem), not unevictable or mlocked. si_mem_available() counts
 * these as reclaimable until si_mem_account_pinned_file_pages() says they are
 * pinned.
 */
static unsigned long aurora_userptr_count_file_lru(struct page **pages,
						   unsigned long count)
{
	unsigned long i, file_pages = 0;

	for (i = 0; i < count; i++) {
		struct folio *folio = page_folio(pages[i]);

		if (!folio_test_anon(folio) && !folio_test_swapbacked(folio) &&
		    !folio_test_unevictable(folio) && !folio_test_mlocked(folio))
			file_pages++;
	}
	return file_pages;
}

#ifdef CONFIG_MM_SUBPAGE
struct aurora_user_fragments {
	unsigned long count;
	unsigned long max_records;
	unsigned long granule;
	unsigned long per_page;
	struct user_page_fragment records[];
};

static struct page *aurora_whole_native_page(const struct user_page_fragment *rec,
					     unsigned long n,
					     unsigned long granule)
{
	unsigned long i;

	if (!IS_ALIGNED(rec->offset, PAGE_SIZE))
		return NULL;
	for (i = 0; i < n; i++) {
		if (rec[i].folio != rec->folio || rec[i].length != granule ||
		    rec[i].offset != rec->offset + i * granule)
			return NULL;
	}
	return folio_page(rec->folio, rec->offset >> PAGE_SHIFT);
}

static int aurora_userptr_alloc_fragments(struct mm_struct *mm,
					  unsigned long nr_pages,
					  void **frags_out)
{
	unsigned long granule = mm_page_size(mm);
	unsigned long per_page;
	struct aurora_user_fragments *frags;

	*frags_out = NULL;
	if (granule >= PAGE_SIZE)
		return 0;

	per_page = PAGE_SIZE / granule;
	if (nr_pages > (ULONG_MAX >> PAGE_SHIFT) / per_page)
		return -ENOMEM;

	frags = kvzalloc(struct_size(frags, records, nr_pages * per_page),
			 GFP_KERNEL_ACCOUNT);
	if (!frags)
		return -ENOMEM;

	frags->max_records = nr_pages * per_page;
	frags->granule = granule;
	frags->per_page = per_page;
	*frags_out = frags;
	return 0;
}

static long aurora_pin_user_fragments_chunk(struct mm_struct *mm,
					    unsigned long start,
					    unsigned long chunk_pages,
					    unsigned int gup_flags,
					    struct page **pages,
					    void *frags_opaque)
{
	struct aurora_user_fragments *frags = frags_opaque;
	unsigned long start_rec = frags->count;
	unsigned long length = chunk_pages << PAGE_SHIFT;
	unsigned long done = 0;
	unsigned long i;

	while (done < length) {
		long n;

		if (fatal_signal_pending(current))
			return -EINTR;
		if (frags->count >= frags->max_records)
			return -EFAULT;

		n = pin_user_fragments_remote(mm, start + done, length - done,
					      gup_flags,
					      frags->records + frags->count,
					      frags->max_records - frags->count);
		if (n <= 0)
			return n ? n : -EFAULT;
		for (i = frags->count; i < frags->count + n; i++)
			done += frags->records[i].length;
		frags->count += n;
	}

	if (frags->count - start_rec != chunk_pages * frags->per_page)
		return -EFAULT;

	for (i = 0; i < chunk_pages; i++) {
		const struct user_page_fragment *rec =
			&frags->records[start_rec + i * frags->per_page];

		pages[i] = aurora_whole_native_page(rec, frags->per_page,
						    frags->granule);
		if (!pages[i])
			return -EFAULT;
	}
	return (long)chunk_pages;
}

static void aurora_release_pinned_pages(struct page **pages,
					unsigned long nr_pages, void *frags,
					bool dirty, bool dirty_lock)
{
	if (frags) {
		struct aurora_user_fragments *sub = frags;

		if (sub->count)
			release_user_fragments(sub->records, sub->count, dirty);
		kvfree(sub);
	} else if (nr_pages) {
		if (dirty_lock)
			unpin_user_pages_dirty_lock(pages, nr_pages, dirty);
		else
			unpin_user_pages(pages, nr_pages);
	}
}
#else
static int aurora_userptr_alloc_fragments(struct mm_struct *mm,
					  unsigned long nr_pages,
					  void **frags_out)
{
	*frags_out = NULL;
	return 0;
}

static long aurora_pin_user_fragments_chunk(struct mm_struct *mm,
					    unsigned long start,
					    unsigned long chunk_pages,
					    unsigned int gup_flags,
					    struct page **pages,
					    void *frags_opaque)
{
	return -EOPNOTSUPP;
}

static void aurora_release_pinned_pages(struct page **pages,
					unsigned long nr_pages, void *frags,
					bool dirty, bool dirty_lock)
{
	if (nr_pages) {
		if (dirty_lock)
			unpin_user_pages_dirty_lock(pages, nr_pages, dirty);
		else
			unpin_user_pages(pages, nr_pages);
	}
}
#endif

/*
 * Pins @size bytes at @userptr in the current process, long-term, and maps
 * them for @dev. All of the range is pinned or none of it. Fails with -ENOMEM
 * where the import would push available memory below the reserve, -EINTR on a
 * fatal signal, and -EFAULT where a page cannot be pinned. On success
 * *@file_pages_out pages are accounted with si_mem_account_pinned_file_pages(),
 * which aurora_shim_userptr_unpin() reverses.
 */
int aurora_shim_userptr_pin(struct device *dev, u64 userptr, u64 size,
			    bool readonly, struct page ***pages_out,
			    unsigned long *nr_pages_out,
			    unsigned long *file_pages_out,
			    struct sg_table **sgt_out,
			    struct mm_struct **mm_out,
			    void **frags_out)
{
	unsigned long nr_pages = size >> PAGE_SHIFT;
	unsigned int gup_flags = FOLL_LONGTERM | (readonly ? 0 : FOLL_WRITE);
	bool enforce = aurora_userptr_headroom_enforced(size);
	struct mm_struct *mm = current->mm;
	unsigned long file_pages = 0;
	unsigned long done = 0;
	struct page **pages;
	struct sg_table *sgt;
	void *frags = NULL;
	u64 reserve = 0;
	int ret;

	if (!nr_pages || !dev || (size & ~PAGE_MASK) ||
	    (userptr & ~PAGE_MASK) || nr_pages > INT_MAX)
		return -EINVAL;
	if (!mm)
		return -EFAULT;

	if (enforce) {
		u64 file_bytes;

		reserve = aurora_userptr_reserve_bytes((u64)totalram_pages()
						       << PAGE_SHIFT);
		ret = aurora_userptr_range_file_bytes(mm, userptr, size,
						      &file_bytes);
		if (ret)
			return ret;
		if (aurora_userptr_precheck_refused(size, file_bytes,
						    aurora_userptr_mem_available(),
						    reserve))
			return -ENOMEM;
	}

	pages = kvmalloc_array(nr_pages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;

	ret = aurora_userptr_alloc_fragments(mm, nr_pages, &frags);
	if (ret) {
		kvfree(pages);
		return ret;
	}

	while (done < nr_pages) {
		unsigned long chunk = min(nr_pages - done,
					  AURORA_USERPTR_PIN_CHUNK);
		u64 avail_before = 0;
		unsigned long file;
		long pinned;

		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto unpin;
		}
		if (enforce)
			avail_before = aurora_userptr_mem_available();
		if (frags)
			pinned = aurora_pin_user_fragments_chunk(mm,
								 userptr + (done << PAGE_SHIFT),
								 chunk,
								 gup_flags,
								 pages + done,
								 frags);
		else
			pinned = pin_user_pages_fast(userptr + (done << PAGE_SHIFT),
						     chunk, gup_flags,
						     pages + done);
		if (pinned <= 0) {
			ret = pinned ? (int)pinned : -EFAULT;
			goto unpin;
		}
		pinned = min_t(unsigned long, pinned, chunk);
		file = aurora_userptr_count_file_lru(pages + done, pinned);
		done += pinned;
		if (file) {
			si_mem_account_pinned_file_pages(file);
			file_pages += file;
		}
		if (enforce &&
		    aurora_userptr_chunk_exceeded_reserve(avail_before,
							  aurora_userptr_mem_available(),
							  (u64)pinned << PAGE_SHIFT,
							  file, reserve)) {
			ret = -ENOMEM;
			goto unpin;
		}
	}

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt) {
		ret = -ENOMEM;
		goto unpin;
	}

	ret = sg_alloc_table_from_pages(sgt, pages, nr_pages, 0, size,
					GFP_KERNEL);
	if (ret)
		goto free_sgt;

	ret = dma_map_sgtable(dev, sgt,
			      readonly ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL,
			      DMA_ATTR_SKIP_CPU_SYNC);
	if (ret)
		goto free_table;

	mmgrab(mm);
	atomic64_add(nr_pages, &mm->pinned_vm);

	*pages_out = pages;
	*nr_pages_out = nr_pages;
	*file_pages_out = file_pages;
	*sgt_out = sgt;
	*mm_out = mm;
	*frags_out = frags;
	return 0;

free_table:
	sg_free_table(sgt);
free_sgt:
	kfree(sgt);
unpin:
	aurora_release_pinned_pages(pages, done, frags, false, false);
	if (file_pages)
		si_mem_account_pinned_file_pages(-(long)file_pages);
	kvfree(pages);
	return ret;
}

void aurora_shim_userptr_unpin(struct device *dev, struct page **pages,
			       unsigned long nr_pages,
			       unsigned long file_pages, struct sg_table *sgt,
			       bool readonly, struct mm_struct *mm,
			       void *frags)
{
	if (sgt) {
		if (dev)
			dma_unmap_sgtable(dev, sgt,
					  readonly ? DMA_TO_DEVICE
						   : DMA_BIDIRECTIONAL,
					  DMA_ATTR_SKIP_CPU_SYNC);
		sg_free_table(sgt);
		kfree(sgt);
	}
	if (pages) {
		aurora_release_pinned_pages(pages, nr_pages, frags, !readonly,
					    true);
		kvfree(pages);
	}
	if (file_pages)
		si_mem_account_pinned_file_pages(-(long)file_pages);
	if (mm) {
		atomic64_sub(nr_pages, &mm->pinned_vm);
		mmdrop(mm);
	}
}

/* Returns 0, or the number of the first userptr headroom case that fails. */
int aurora_shim_userptr_headroom_selftest(void)
{
	static const struct {
		u64 before, after, chunk;
		unsigned long file;
		bool exceeded;
	} chunks[] = {
		/* Above the reserve: always allowed. */
		{ 4ULL * SZ_1G, 3ULL * SZ_1G, SZ_64M, 1024, false },
		{ 3ULL * SZ_1G, SZ_2G, SZ_64M, 1024, false },
		/* Resident anonymous memory below it, small drops: allowed. */
		{ SZ_1G, SZ_1G, SZ_64M, 0, false },
		{ SZ_1G, 1100ULL * SZ_1M, SZ_64M, 0, false },
		{ 1900ULL * SZ_1M, 1899ULL * SZ_1M, SZ_64M, 0, false },
		{ 1900ULL * SZ_1M, 1900ULL * SZ_1M - SZ_32M + 1, SZ_64M, 0,
		  false },
		/* Faulting or swapping in half the chunk or more: refused. */
		{ 1900ULL * SZ_1M, 1900ULL * SZ_1M - SZ_32M, SZ_64M, 0, true },
		{ 2100ULL * SZ_1M, 2000ULL * SZ_1M, SZ_64M, 0, true },
		{ SZ_1G, 960ULL * SZ_1M, SZ_64M, 0, true },
		/* Pinning file-LRU pages below it: always refused. */
		{ SZ_1G, SZ_1G, SZ_64M, 64, true },
	};
	static const struct {
		u64 size, file, avail;
		bool refused;
	} prechecks[] = {
		/* Under 16 MiB, or under 16 MiB of file pages: no check. */
		{ SZ_16M - PAGE_SIZE, SZ_16M - PAGE_SIZE, 0, false },
		{ SZ_1G, SZ_16M - PAGE_SIZE, 0, false },
		{ SZ_1G, 0, SZ_1G, false },
		/* File pages must fit above the reserve. */
		{ SZ_16M, SZ_16M, SZ_2G + SZ_16M, false },
		{ SZ_16M, SZ_16M, SZ_2G + SZ_16M - 1, true },
		{ 10ULL * SZ_1G, 10ULL * SZ_1G, 12ULL * SZ_1G, false },
		{ 10ULL * SZ_1G, 10ULL * SZ_1G, 11ULL * SZ_1G, true },
		{ SZ_1G, SZ_16M, SZ_1G, true },
	};
	u64 reserve = aurora_userptr_reserve_bytes(16ULL * SZ_1G);
	unsigned int i, n = 1;

	if (aurora_userptr_reserve_bytes(SZ_512M) != SZ_64M)
		return n;
	n++;
	if (aurora_userptr_reserve_bytes(SZ_1G) != SZ_128M)
		return n;
	n++;
	if (reserve != SZ_2G)
		return n;
	n++;
	if (aurora_userptr_reserve_bytes(128ULL * SZ_1G) != SZ_2G)
		return n;
	n++;
	if (aurora_userptr_headroom_enforced(SZ_16M - 1) ||
	    !aurora_userptr_headroom_enforced(SZ_16M))
		return n;
	for (i = 0; i < ARRAY_SIZE(chunks); i++) {
		n++;
		if (aurora_userptr_chunk_exceeded_reserve(chunks[i].before,
							  chunks[i].after,
							  chunks[i].chunk,
							  chunks[i].file,
							  reserve) !=
		    chunks[i].exceeded)
			return n;
	}
	for (i = 0; i < ARRAY_SIZE(prechecks); i++) {
		n++;
		if (aurora_userptr_precheck_refused(prechecks[i].size,
						    prechecks[i].file,
						    prechecks[i].avail,
						    reserve) !=
		    prechecks[i].refused)
			return n;
	}
	return 0;
}

struct aurora_sg_cursor {
	struct scatterlist *sg;
	unsigned int left;
	u64 off;
};

int aurora_shim_sg_cursor_init(struct aurora_sg_cursor *c, struct sg_table *sgt,
			       size_t start, size_t count)
{
	u64 skip = (u64)start * PAGE_SIZE, need = ((u64)start + count) * PAGE_SIZE, seen = 0;
	struct scatterlist *sg;
	unsigned int i;

	if (!sgt || !count)
		return -EINVAL;
	c->sg = NULL;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 len = sg_dma_len(sg);

		if (!c->sg && skip < seen + len) {
			c->sg = sg;
			c->left = sgt->nents - i;
			c->off = skip - seen;
		}
		seen += len;
		if (seen >= need)
			return 0;
	}
	return -EINVAL;
}

/* The DMA addresses of the next @n pages from @c, which init counted, into @out. */
void aurora_shim_sg_cursor_fill(struct aurora_sg_cursor *c, u64 *out, size_t n)
{
	while (n--) {
		*out++ = sg_dma_address(c->sg) + c->off;
		c->off += PAGE_SIZE;
		if (c->off >= sg_dma_len(c->sg) && c->left > 1) {
			c->sg = sg_next(c->sg);
			c->left--;
			c->off = 0;
		}
	}
}

int aurora_shim_sg_cursor_selftest(void)
{
	static const u64 base[3] = { SZ_1G, 2ULL * SZ_1G, 3ULL * SZ_1G };
	static const unsigned int pages[3] = { 2, 1, 3 };
	static const u64 want[4] = { SZ_1G + PAGE_SIZE, 2ULL * SZ_1G, 3ULL * SZ_1G,
				     3ULL * SZ_1G + PAGE_SIZE };
	struct aurora_sg_cursor c;
	struct scatterlist *sg;
	struct sg_table sgt;
	unsigned int i;
	u64 out[4];
	int ret = 0;

	if (sg_alloc_table(&sgt, 3, GFP_KERNEL))
		return -ENOMEM;
	for_each_sg(sgt.sgl, sg, 3, i) {
		sg_dma_address(sg) = base[i];
		sg_dma_len(sg) = pages[i] * PAGE_SIZE;
	}
	if (aurora_shim_sg_cursor_init(&c, &sgt, 1, 4)) {
		ret = 1;
	} else {
		aurora_shim_sg_cursor_fill(&c, out, 1);
		aurora_shim_sg_cursor_fill(&c, out + 1, 3);
		for (i = 0; i < 4 && !ret; i++)
			if (out[i] != want[i])
				ret = 2 + i;
	}
	if (!ret && aurora_shim_sg_cursor_init(&c, &sgt, 5, 1))
		ret = 6;
	if (!ret) {
		aurora_shim_sg_cursor_fill(&c, out, 1);
		if (out[0] != 3ULL * SZ_1G + 2 * PAGE_SIZE)
			ret = 7;
	}
	if (!ret && aurora_shim_sg_cursor_init(&c, &sgt, 0, 7) != -EINVAL)
		ret = 8;
	sg_free_table(&sgt);
	return ret;
}

/*
 * Lazy O(log n) cumulative segment-end index for repeated nonzero seeks into a
 * multi-segment sg_table (linux#5438). Mirrored by shim.rs SgSeekCache.
 */
struct aurora_sg_seek_cache {
	struct sg_table *sgt;
	struct scatterlist **sgs;
	u64 *ends;
	unsigned int nents;
	unsigned int indexed;
	u64 prefix_bytes;
	u64 total_bytes;
	u8 nonzero_seeks;
	u64 backing_gen;
};

void aurora_shim_sg_seek_cache_free(struct aurora_sg_seek_cache *cache)
{
	if (!cache)
		return;
	kvfree(cache->sgs);
	kvfree(cache->ends);
	memset(cache, 0, sizeof(*cache));
}

static void aurora_sg_seek_build(struct aurora_sg_seek_cache *cache,
				 struct sg_table *sgt)
{
	struct scatterlist **sgs;
	u64 *ends;
	struct scatterlist *sg;
	unsigned int i, indexed = 0;
	u64 seen = 0, prefix = 0;
	bool valid_prefix = true;

	if (!sgt || sgt->nents <= 1)
		return;

	sgs = kvcalloc(sgt->nents, sizeof(*sgs), GFP_KERNEL_ACCOUNT);
	if (!sgs)
		return;
	ends = kvcalloc(sgt->nents, sizeof(*ends), GFP_KERNEL_ACCOUNT);
	if (!ends) {
		kvfree(sgs);
		return;
	}

	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 len = sg_dma_len(sg);

		if (valid_prefix &&
		    (len == 0 || !IS_ALIGNED(len, PAGE_SIZE) ||
		     len > U64_MAX - seen)) {
			valid_prefix = false;
		}
		if (len > U64_MAX - seen) {
			seen = U64_MAX;
		} else {
			seen += len;
		}
		if (valid_prefix) {
			sgs[indexed] = sg;
			ends[indexed] = seen;
			indexed++;
			prefix = seen;
		}
	}

	cache->sgt = sgt;
	cache->sgs = sgs;
	cache->ends = ends;
	cache->nents = sgt->nents;
	cache->indexed = indexed;
	cache->prefix_bytes = prefix;
	cache->total_bytes = seen;
}

int aurora_shim_sg_cursor_init_indexed(struct aurora_sg_cursor *c,
				       struct aurora_sg_seek_cache *cache,
				       struct sg_table *sgt, u64 backing_gen,
				       size_t start, size_t count)
{
	u64 skip, need;
	unsigned int lo, hi;

	if (!sgt || !count)
		return -EINVAL;

	/* Fast paths: zero-offset, single-segment, or no cache stay allocation-free. */
	if (!cache || start == 0 || sgt->nents <= 1)
		return aurora_shim_sg_cursor_init(c, sgt, start, count);

	/*
	 * A released shmem table is kfree()d and a later rebuild may reuse its
	 * address and entry count, so the table pointer alone cannot tell a
	 * stale index apart: the owner bumps @backing_gen before each release.
	 */
	if (cache->sgt != sgt || cache->nents != sgt->nents ||
	    cache->backing_gen != backing_gen) {
		aurora_shim_sg_seek_cache_free(cache);
		cache->sgt = sgt;
		cache->nents = sgt->nents;
		cache->backing_gen = backing_gen;
	}

	/* Keep the first nonzero seek linear without index allocation. */
	if (!cache->ends) {
		if (!cache->nonzero_seeks) {
			cache->nonzero_seeks = 1;
			return aurora_shim_sg_cursor_init(c, sgt, start, count);
		}
		aurora_sg_seek_build(cache, sgt);
		if (!cache->ends)
			return aurora_shim_sg_cursor_init(c, sgt, start, count);
	}

	if (start > (size_t)(U64_MAX >> PAGE_SHIFT) ||
	    count > (size_t)(U64_MAX >> PAGE_SHIFT) - start)
		return -EINVAL;
	skip = (u64)start * PAGE_SIZE;
	need = ((u64)start + count) * PAGE_SIZE;

	if (need > cache->total_bytes)
		return -EINVAL;

	if (cache->indexed > 0 && skip < cache->prefix_bytes) {
		lo = 0;
		hi = cache->indexed;
		while (lo < hi) {
			unsigned int mid = lo + (hi - lo) / 2;

			if (cache->ends[mid] <= skip)
				lo = mid + 1;
			else
				hi = mid;
		}
		c->sg = cache->sgs[lo];
		c->left = cache->nents - lo;
		c->off = skip - (lo ? cache->ends[lo - 1] : 0);
		return 0;
	}

	/* Past the valid prefix: fall back to linear scan for identical error semantics. */
	return aurora_shim_sg_cursor_init(c, sgt, start, count);
}

int aurora_shim_sg_seek_index_selftest(void)
{
	struct sg_table sgt;
	struct aurora_sg_seek_cache cache = {};
	struct aurora_sg_cursor c_idx, c_lin;
	struct scatterlist *sg;
	const unsigned int segs = 32;
	unsigned int i, total_pages = 0;
	u64 addr_idx, addr_lin;
	int ret = 0;

	if (sg_alloc_table(&sgt, segs, GFP_KERNEL))
		return -ENOMEM;

	for_each_sg(sgt.sgl, sg, segs, i) {
		unsigned int np = (i % 4) + 1;

		sg_dma_address(sg) = (u64)(i + 1) * SZ_1G;
		sg_dma_len(sg) = np * PAGE_SIZE;
		total_pages += np;
	}
	sgt.nents = segs;

	/* Zero-offset seek must NOT allocate index. */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, 0, 1) || cache.ends) {
		ret = 1;
		goto out;
	}
	/* First nonzero seek must stay linear (no index yet). */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, 1, 1) || cache.ends) {
		ret = 2;
		goto out;
	}
	/* Second nonzero seek lazily builds the index covering all 32 segments. */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, 2, 1) ||
	    !cache.ends || cache.indexed != segs) {
		ret = 3;
		goto out;
	}
	/* Verify exact equivalence with linear cursor across every single page offset. */
	for (i = 0; i < total_pages; i++) {
		if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, i, 1) ||
		    aurora_shim_sg_cursor_init(&c_lin, &sgt, i, 1)) {
			ret = 10 + (int)i;
			goto out;
		}
		aurora_shim_sg_cursor_fill(&c_idx, &addr_idx, 1);
		aurora_shim_sg_cursor_fill(&c_lin, &addr_lin, 1);
		if (addr_idx != addr_lin) {
			ret = 1000 + (int)i;
			goto out;
		}
	}
	/* Out-of-range request must return -EINVAL. */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0,
					       total_pages, 1) != -EINVAL) {
		ret = 4;
		goto out;
	}

	/*
	 * Release and rebuild the table at the same address with the same
	 * number of entries but different segment lengths, as a shmem BO's
	 * idle release and restore can. The index built over the old table
	 * must not be used once the backing generation moves on.
	 */
	sg_free_table(&sgt);
	if (sg_alloc_table(&sgt, segs, GFP_KERNEL)) {
		aurora_shim_sg_seek_cache_free(&cache);
		return -ENOMEM;
	}
	for_each_sg(sgt.sgl, sg, segs, i) {
		unsigned int np = 4 - (i % 4);

		sg_dma_address(sg) = (u64)(i + 101) * SZ_1G;
		sg_dma_len(sg) = np * PAGE_SIZE;
	}
	sgt.nents = segs;
	for (i = 1; i < total_pages; i++) {
		if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 1, i, 1) ||
		    aurora_shim_sg_cursor_init(&c_lin, &sgt, i, 1)) {
			ret = 5000 + (int)i;
			goto out;
		}
		aurora_shim_sg_cursor_fill(&c_idx, &addr_idx, 1);
		aurora_shim_sg_cursor_fill(&c_lin, &addr_lin, 1);
		if (addr_idx != addr_lin) {
			ret = 6000 + (int)i;
			goto out;
		}
	}

out:
	aurora_shim_sg_seek_cache_free(&cache);
	sg_free_table(&sgt);
	return ret;
}

void *aurora_shim_memcg_get(void)
{
	return get_mem_cgroup_from_mm(current->mm);
}

void aurora_shim_memcg_put(void *memcg)
{
	mem_cgroup_put(memcg);
}

/* Makes @memcg the one new pages are charged to; returns the previous one. */
void *aurora_shim_memcg_enter(void *memcg)
{
	return set_active_memcg(memcg);
}

void aurora_shim_memcg_leave(void *old)
{
	set_active_memcg(old);
}

/* The memory cgroup the current task charges to instead of its own, if any. */
void *aurora_shim_memcg_active(void)
{
#ifdef CONFIG_MEMCG
	return in_task() ? current->active_memcg : this_cpu_read(int_active_memcg);
#else
	return NULL;
#endif
}

static unsigned int uat_cont_pte = 1;
module_param(uat_cont_pte, uint, 0644);
MODULE_PARM_DESC(uat_cont_pte,
		 "Enable 2 MiB ARM64 contiguous L3 PTE (PTE_CONT) user UAT mappings (0=off, 1=on, default=1)");

static unsigned int uat_huge_shmem;
module_param(uat_huge_shmem, uint, 0444);
MODULE_PARM_DESC(uat_huge_shmem,
		 "Enable huge=within_size shmem tmpfs mount for GEM BOs at probe (0=off, 1=on, default=0)");

static atomic64_t uat_stats[6];

static int uat_stat_get(char *buf, const struct kernel_param *kp)
{
	size_t idx = (size_t)(uintptr_t)kp->arg;

	return sysfs_emit(buf, "%lld\n", (long long)atomic64_read(&uat_stats[idx]));
}

static const struct kernel_param_ops uat_stat_ops = {
	.get = uat_stat_get,
};

#define UAT_STAT_PARAM(name, idx, desc)				\
	module_param_cb(name, &uat_stat_ops, (void *)(uintptr_t)(idx), 0444); \
	MODULE_PARM_DESC(name, desc)

UAT_STAT_PARAM(uat_cont_blocks, 0, "Live 2 MiB PTE_CONT groups mapped");
UAT_STAT_PARAM(uat_cont_splits, 1, "Total 2 MiB PTE_CONT BBM splits");
UAT_STAT_PARAM(uat_bbm_tlbi, 2, "Total BBM ASID TLBIs issued for large mappings");
UAT_STAT_PARAM(uat_large_miss_align, 3, "Large user writes skipped for VA misalignment");
UAT_STAT_PARAM(uat_large_miss_pa_align, 4, "Aligned VA groups skipped for PA misalignment");
UAT_STAT_PARAM(uat_large_miss_contig, 5, "Aligned VA+PA groups skipped for non-contiguity");

bool aurora_shim_uat_cont_enabled(void)
{
	return READ_ONCE(uat_cont_pte) != 0;
}

void aurora_shim_uat_stat_add(u32 id, s64 delta)
{
	if (id < ARRAY_SIZE(uat_stats))
		atomic64_add(delta, &uat_stats[id]);
}

#ifdef CONFIG_KUNIT
s64 aurora_shim_uat_stat_get(u32 id)
{
	if (id < ARRAY_SIZE(uat_stats))
		return atomic64_read(&uat_stats[id]);
	return 0;
}
#endif

/*
 * Must be called single-threaded during device probe before drm_dev_register().
 * Creates a huge=within_size shmem tmpfs mount at probe only when explicitly
 * opted in via uat_huge_shmem=1.
 */
void aurora_shim_huge_mnt_create(struct drm_device *ddev)
{
	struct vfsmount *mnt;
	int ret;

	if (!ddev || !READ_ONCE(uat_huge_shmem))
		return;
	if (drm_gem_get_huge_mnt(ddev))
		return;
	ret = drm_gem_huge_mnt_create(ddev, "within_size");
	mnt = drm_gem_get_huge_mnt(ddev);
	if (ret || IS_ERR(mnt)) {
		if (IS_ERR(mnt))
			ret = PTR_ERR(mnt);
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
		ddev->huge_mnt = NULL;
#endif
		mnt = NULL;
	}
	if (ret)
		dev_warn(ddev->dev,
			 "drm_aurora: huge shmem mount failed (%d)\n", ret);
	else if (mnt) {
		drm_gem_huge_mnt_set_compact_order(ddev, get_order(SZ_2M));
		dev_info(ddev->dev,
			 "drm_aurora: huge shmem mount active (within_size, compact_order=%u)\n",
			 drm_gem_get_huge_compact_order(ddev));
	}
}
