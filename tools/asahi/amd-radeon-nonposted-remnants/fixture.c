// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t phys_addr_t;
typedef uint64_t resource_size_t;

#define __iomem
#define PAGE_SIZE 16384UL
#define GFP_KERNEL 0
#define PCI_ROM_RESOURCE 6
#define IORESOURCE_MEM_NONPOSTED (1UL << 7)
#define AMDGPU_GEM_DOMAIN_VRAM 0x4
#define AMDGPU_GEM_DOMAIN_GTT 0x2

struct pci_dev {
	phys_addr_t rom;
	size_t romlen;
	unsigned long res_flags[8];
};

struct radeon_device {
	struct pci_dev *pdev;
	u8 *bios;
};

struct ttm_bus {
	bool is_nonposted;
};

struct ttm_resource {
	struct ttm_bus bus;
};

struct ttm_buffer_object {
	struct ttm_resource *resource;
};

struct amdgpu_bo {
	struct ttm_buffer_object tbo;
};

struct amdgpu_mm_table {
	struct amdgpu_bo *bo;
	u64 gpu_addr;
	u32 *cpu_addr;
};

struct amdgpu_virt {
	struct amdgpu_mm_table mm_table;
};

struct amdgpu_device {
	void *dev;
	struct amdgpu_virt virt;
};

static u8 mock_rom[64];
static u8 mock_mm_table_buf[PAGE_SIZE];
static struct ttm_resource mock_res;
static struct amdgpu_bo mock_bo;
static int ioremap_np_calls;
static int ioremap_calls;
static int iounmap_calls;
static int memset_io_calls;
static int plain_memset_calls;

static unsigned long pci_resource_flags(struct pci_dev *pdev, int bar)
{
	return pdev->res_flags[bar];
}

static void *kzalloc(size_t sz, int gfp)
{
	(void)gfp;
	return calloc(1, sz);
}

static void kfree(const void *p)
{
	free((void *)p);
}

static __attribute__((unused)) void __iomem *ioremap_np(phys_addr_t addr, size_t len)
{
	(void)addr;
	(void)len;
	ioremap_np_calls++;
	return mock_rom;
}

static void __iomem *ioremap(phys_addr_t addr, size_t len)
{
	(void)addr;
	(void)len;
	ioremap_calls++;
	return mock_rom;
}

static void iounmap(void __iomem *addr)
{
	assert(addr == mock_rom);
	iounmap_calls++;
}

static void memcpy_fromio(void *dst, const void __iomem *src, size_t n)
{
	memcpy(dst, src, n);
}

static bool amdgpu_sriov_vf(struct amdgpu_device *adev)
{
	(void)adev;
	return true;
}

static int amdgpu_bo_create_kernel(struct amdgpu_device *adev,
				   unsigned long size, int align, u32 domain,
				   struct amdgpu_bo **bo_ptr,
				   u64 *gpu_addr, void **cpu_addr)
{
	(void)adev;
	(void)size;
	(void)align;
	(void)domain;
	mock_bo.tbo.resource = &mock_res;
	*bo_ptr = &mock_bo;
	*gpu_addr = 0x100000ULL;
	*cpu_addr = mock_mm_table_buf;
	return 0;
}

static __attribute__((unused)) void amdgpu_bo_memset(struct amdgpu_bo *bo, void *dst, int val, size_t len)
{
	if (bo->tbo.resource->bus.is_nonposted) {
		memset_io_calls++;
		memset(dst, val, len);
	} else {
		plain_memset_calls++;
		memset(dst, val, len);
	}
}

#define dev_err(dev, fmt, ...) do { (void)(dev); } while (0)
#define dev_info(dev, fmt, ...) do { (void)(dev); } while (0)

#include "extracted.c"

static void test_radeon_platform_bios_nonposted(void)
{
	struct pci_dev pdev = {
		.rom = 0x1000000000ULL,
		.romlen = sizeof(mock_rom),
	};
	struct radeon_device rdev = { .pdev = &pdev };

	memset(mock_rom, 0, sizeof(mock_rom));
	mock_rom[0] = 0x55;
	mock_rom[1] = 0xaa;

	/* Non-posted ROM BAR must use ioremap_np(). */
	pdev.res_flags[PCI_ROM_RESOURCE] = IORESOURCE_MEM_NONPOSTED;
	ioremap_np_calls = 0;
	ioremap_calls = 0;
	iounmap_calls = 0;
	assert(radeon_read_platform_bios(&rdev));
	assert(ioremap_np_calls == 1);
	assert(ioremap_calls == 0);
	assert(iounmap_calls == 1);
	kfree(rdev.bios);

	/* Posted ROM BAR keeps ioremap(). */
	pdev.res_flags[PCI_ROM_RESOURCE] = 0;
	assert(radeon_read_platform_bios(&rdev));
	assert(ioremap_np_calls == 1);
	assert(ioremap_calls == 1);
	assert(iounmap_calls == 2);
	kfree(rdev.bios);
}

static void test_amdgpu_virt_mm_table_nonposted(void)
{
	struct amdgpu_device adev = {};

	memset(mock_mm_table_buf, 0x5a, sizeof(mock_mm_table_buf));
	mock_res.bus.is_nonposted = true;
	memset_io_calls = 0;
	plain_memset_calls = 0;
	assert(amdgpu_virt_alloc_mm_table(&adev) == 0);
	assert(memset_io_calls == 1);
	assert(plain_memset_calls == 0);
	assert(mock_mm_table_buf[0] == 0);
	assert(mock_mm_table_buf[PAGE_SIZE - 1] == 0);

	/* Posted/GTT path uses plain memset. */
	memset(&adev, 0, sizeof(adev));
	memset(mock_mm_table_buf, 0x5a, sizeof(mock_mm_table_buf));
	mock_res.bus.is_nonposted = false;
	assert(amdgpu_virt_alloc_mm_table(&adev) == 0);
	assert(memset_io_calls == 1);
	assert(plain_memset_calls == 1);
}

int main(void)
{
	test_radeon_platform_bios_nonposted();
	test_amdgpu_virt_mm_table_nonposted();
	puts("ok: amd-radeon-nonposted-remnants host tests passed");
	return 0;
}
