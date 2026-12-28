// SPDX-License-Identifier: GPL-2.0-only
/* Included by mmap.c to exercise the resource walk without mapping MMIO. */
#include <kunit/test.h>

static void devmem_remove_window(void *data)
{
	remove_resource(data);
	kfree(data);
}

static void devmem_remove_bank(void *data)
{
	remove_resource(data);
}

static void devmem_add_bank(struct kunit *test, struct resource *window,
			    unsigned int page)
{
	struct resource *bank;

	bank = kunit_kzalloc(test, sizeof(*bank), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bank);
	*bank = DEFINE_RES_MEM_NAMED(window->start + page * PAGE_SIZE + 4, 4, "test bank");
	KUNIT_ASSERT_EQ(test, request_resource(window, bank), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, devmem_remove_bank, bank), 0);
}

static void devmem_iomem_holes(struct kunit *test)
{
	struct resource *window;
	phys_addr_t start;

	/* Reserve a free window, then expose only the banks in pages 1, 2 and 4. */
	window = alloc_free_mem_region(&iomem_resource, 6 * PAGE_SIZE, PAGE_SIZE,
				       "devmem test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, window);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, devmem_remove_window, window), 0);
	start = window->start;
	devmem_add_bank(test, window, 1);
	devmem_add_bank(test, window, 2);
	devmem_add_bank(test, window, 4);
	kunit_release_action(test, devmem_remove_window, window);

	/* One small bank and two consecutive pages containing separate banks. */
	KUNIT_EXPECT_TRUE(test, devmem_pages_present(start + PAGE_SIZE, PAGE_SIZE));
	KUNIT_EXPECT_TRUE(test, devmem_pages_present(start + PAGE_SIZE, 2 * PAGE_SIZE));

	/* Zero-length range, unclaimed page, leading, interior and trailing holes. */
	KUNIT_EXPECT_FALSE(test, devmem_pages_present(start + PAGE_SIZE, 0));
	KUNIT_EXPECT_FALSE(test, devmem_pages_present(start, PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, devmem_pages_present(start, 2 * PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, devmem_pages_present(start + PAGE_SIZE, 4 * PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, devmem_pages_present(start + 4 * PAGE_SIZE, 2 * PAGE_SIZE));
}

static struct kunit_case devmem_cases[] = {
	KUNIT_CASE(devmem_iomem_holes),
	{}
};

static struct kunit_suite devmem_suite = {
	.name = "arm64-devmem",
	.test_cases = devmem_cases,
};

kunit_test_suite(devmem_suite);
