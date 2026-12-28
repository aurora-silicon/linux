// SPDX-License-Identifier: GPL-2.0-only
/* Included by the firmware 27 IOMFB backend, to run its callback table. */
#include <kunit/test.h>
#include <linux/iommu.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>

/* The display DART's piodma stream, with room for one 16K translation. */
struct iomfb_v27_piodma_dom {
	struct iommu_domain domain;
	unsigned long iova;
	bool mapped;
};

static int iomfb_v27_piodma_map_pages(struct iommu_domain *domain, unsigned long iova,
				      phys_addr_t paddr, size_t pgsize, size_t pgcount,
				      int prot, gfp_t gfp, size_t *mapped)
{
	struct iomfb_v27_piodma_dom *dom =
		container_of(domain, struct iomfb_v27_piodma_dom, domain);

	if (dom->mapped)
		return -EEXIST;
	dom->iova = iova;
	dom->mapped = true;
	*mapped = pgsize * pgcount;
	return 0;
}

static size_t iomfb_v27_piodma_unmap_pages(struct iommu_domain *domain, unsigned long iova,
					   size_t pgsize, size_t pgcount,
					   struct iommu_iotlb_gather *gather)
{
	struct iomfb_v27_piodma_dom *dom =
		container_of(domain, struct iomfb_v27_piodma_dom, domain);

	if (!dom->mapped || dom->iova != iova)
		return 0;
	dom->mapped = false;
	return pgsize * pgcount;
}

static const struct iommu_domain_ops iomfb_v27_piodma_ops = {
	.map_pages = iomfb_v27_piodma_map_pages,
	.unmap_pages = iomfb_v27_piodma_unmap_pages,
};

/*
 * D202 as firmware 27 sends it, for the buffer id and address of the report
 * from a J716c. Read as the older firmware's record, its DVA is 0x1000001ff:
 * the high half of the address and the trailing word.
 */
static void iomfb_v27_unmap_piodma(struct kunit *test)
{
	const u64 dva = 0x1ffffd60000;
	const u32 id = 3;
	u8 map[0xc] = {}, reply[0x10] = {}, unmap[0x18] = {};
	struct dcp_mem_descriptor *memdesc;
	struct iomfb_v27_piodma_dom *dom;
	struct apple_dcp *dcp;
	struct scatterlist sg;
	struct device *dev;
	unsigned int cycle;
	void *buf;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dom = kunit_kzalloc(test, sizeof(*dom), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dom);
	buf = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	dom->domain.type = IOMMU_DOMAIN_UNMANAGED;
	dom->domain.pgsize_bitmap = SZ_16K;
	dom->domain.ops = &iomfb_v27_piodma_ops;
	dev->init_name = "iomfb-v27-piodma-test";
	dcp->dev = dev;
	dcp->iommu_dom = &dom->domain;

	sg_init_one(&sg, buf, SZ_16K);
	memdesc = &dcp->memdesc[id];
	memdesc->buf = buf;
	memdesc->dva = dva;
	memdesc->size = SZ_16K;
	memdesc->map.sgl = &sg;
	memdesc->map.nents = 1;
	memdesc->map.orig_nents = 1;
	set_bit(id, dcp->memdesc_map);

	put_unaligned_le64(id, map);
	put_unaligned_le64(id, unmap);
	put_unaligned_le32(id, unmap + 8);
	put_unaligned_le64(dva, unmap + 12);
	put_unaligned_le32(1, unmap + 20);
	KUNIT_ASSERT_TRUE(test, iomfb_v27_callback_size_valid(201, sizeof(map), sizeof(reply)));
	KUNIT_ASSERT_TRUE(test, iomfb_v27_callback_size_valid(202, sizeof(unmap), 0));

	/* The unmap removes the translation, so the buffer can be mapped again. */
	for (cycle = 0; cycle < 2; cycle++) {
		KUNIT_EXPECT_TRUE(test, cb_handlers[201](dcp, 201, reply, map));
		KUNIT_EXPECT_EQ(test, get_unaligned_le64(reply + 4), dva);
		KUNIT_EXPECT_TRUE(test, dom->mapped);

		KUNIT_EXPECT_TRUE(test, cb_handlers[202](dcp, 202, NULL, unmap));
		KUNIT_EXPECT_FALSE(test, dom->mapped);
		KUNIT_EXPECT_FALSE(test, memdesc->piodma_mapped);
	}

	/* Another address than the buffer's is still refused. */
	KUNIT_EXPECT_TRUE(test, cb_handlers[201](dcp, 201, reply, map));
	put_unaligned_le64(dva + SZ_16K, unmap + 12);
	KUNIT_EXPECT_TRUE(test, cb_handlers[202](dcp, 202, NULL, unmap));
	KUNIT_EXPECT_TRUE(test, dom->mapped);
	KUNIT_EXPECT_TRUE(test, memdesc->piodma_mapped);
}

static struct kunit_case iomfb_v27_piodma_cases[] = {
	KUNIT_CASE(iomfb_v27_unmap_piodma),
	{}
};

static struct kunit_suite iomfb_v27_piodma_suite = {
	.name = "apple-iomfb-v27-piodma",
	.test_cases = iomfb_v27_piodma_cases,
};

kunit_test_suite(iomfb_v27_piodma_suite);
