// SPDX-License-Identifier: GPL-2.0-only
/* Included by apple-dart-core.c to exercise domain and command lifecycles. */
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>

struct apple_dart_test_window {
	const char *soc;
	u32 ias;
	u32 sid;
	u64 base;
	u64 size;
};

static void apple_dart_test_dcp_adt_target(struct kunit *test)
{
	static const u8 air[] = "J713";
	static const u8 mini[] = "J773g";
	static const u8 sibling[] = "J999";
	static const u8 bad_id[] = "J7aa";
	static const u8 padded[] = "J713\0";
	static const u8 no_nul[] = { 'J', '7', '1', '3', 'x' };

	KUNIT_EXPECT_TRUE(test, dcp_adt_target_matches("apple,j713", air, sizeof(air)));
	KUNIT_EXPECT_TRUE(test, dcp_adt_target_matches("apple,j773g", mini, sizeof(mini)));
	KUNIT_EXPECT_TRUE(test, dcp_adt_target_matches("apple,j999", sibling, sizeof(sibling)));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,j7aa", bad_id, sizeof(bad_id)));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,j715", air, sizeof(air)));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,t8132", air, sizeof(air)));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,j773", mini, sizeof(mini)));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,j713", air, 0));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,j713", padded, sizeof(padded)));
	KUNIT_EXPECT_FALSE(test, dcp_adt_target_matches("apple,j713", no_nul, sizeof(no_nul)));
}

/* PARAMS read back from a window that is not a DART must not probe. */
static void apple_dart_test_topology(struct kunit *test)
{
	/* T8112 DARTs: 16 KiB pages, 36-bit address space, 16 streams. */
	KUNIT_EXPECT_TRUE(test, apple_dart_topology_valid(SZ_16K, 36, 36, 16));
	/* T6020 PCIe-C fixed topology and the T8020 32-bit IOVA. */
	KUNIT_EXPECT_TRUE(test, apple_dart_topology_valid(SZ_16K, 42, 42, 64));
	KUNIT_EXPECT_TRUE(test, apple_dart_topology_valid(SZ_4K, 32, 36, 16));
	/* A zero address width would make DMA_BIT_MASK(0). */
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(SZ_16K, 0, 36, 16));
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(SZ_16K, 36, 0, 16));
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(SZ_16K, 65, 36, 16));
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(SZ_16K, 36, 36, 0));
	/* A page shift of 0 reads as a 1-byte page. */
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(1, 36, 36, 16));
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(SZ_64K, 36, 36, 16));
	KUNIT_EXPECT_FALSE(test, apple_dart_topology_valid(0, 0, 0, 0));
}

static void apple_dart_test_iommu_specifiers(struct kunit *test)
{
	static const struct apple_dart_test_window windows[] = {
		{ "t6000", 32, 0, 0, 0xfc000000 },
		{ "t6020", 42, 5, 0x10000000000, 0x1000000000 },
		{ "t8112", 36, 5, 0x800000000, 0x7ffff0000 },
	};
	struct device *dev;
	int i;

	dev = kunit_device_register(test, "apple-dart-window-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	for (i = 0; i < ARRAY_SIZE(windows); i++) {
		const struct apple_dart_test_window *window = &windows[i];
		struct of_phandle_args args = { .args_count = 1 };
		struct apple_dart *dart;
		dma_addr_t dma_min;
		dma_addr_t dma_max;
		int ret;

		dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dart);
		dart->ias = window->ias;
		dart->pgsize = SZ_16K;
		dart->dma_min = window->base;
		dart->dma_max = window->base + window->size - 1;

		args.args[0] = window->sid;
		ret = apple_dart_parse_dma_window(dev, dart, &args,
						  &dma_min, &dma_max);
		KUNIT_ASSERT_EQ_MSG(test, ret, 0, "%s legacy specifier",
				    window->soc);
		KUNIT_EXPECT_EQ_MSG(test, dma_min, (dma_addr_t)window->base,
				    "%s legacy window start", window->soc);
		KUNIT_EXPECT_EQ_MSG(test, dma_max,
				    (dma_addr_t)(window->base + window->size - 1),
				    "%s legacy window end", window->soc);

		dart->dma_min = 0;
		dart->dma_max = DMA_BIT_MASK(dart->ias);
		args.args_count = 5;
		args.args[1] = upper_32_bits(window->base);
		args.args[2] = lower_32_bits(window->base);
		args.args[3] = upper_32_bits(window->size);
		args.args[4] = lower_32_bits(window->size);
		ret = apple_dart_parse_dma_window(dev, dart, &args,
						  &dma_min, &dma_max);
		KUNIT_ASSERT_EQ_MSG(test, ret, 0, "%s 5-cell specifier",
				    window->soc);
		KUNIT_EXPECT_EQ_MSG(test, dma_min, (dma_addr_t)window->base,
				    "%s 5-cell window start", window->soc);
		KUNIT_EXPECT_EQ_MSG(test, dma_max,
				    (dma_addr_t)(window->base + window->size - 1),
				    "%s 5-cell window end", window->soc);
	}
}

static void apple_dart_test_consumer_window(struct kunit *test)
{
	__be32 value[] = { cpu_to_be32(0x100), 0, cpu_to_be32(0x10), 0 };
	struct property property = {
		.name = "apple,dma-range",
		.length = sizeof(value),
		.value = value,
	};
	struct device_node node = { .properties = &property };
	struct of_phandle_args args = { .args_count = 1 };
	struct apple_dart *dart;
	struct device *dev;
	dma_addr_t dma_min, dma_max;
	int i, ret;

	dev = kunit_device_register(test, "apple-dart-consumer-window-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->ias = 36;
	dart->pgsize = SZ_16K;
	dev->of_node = &node;

	/*
	 * On a 36-bit DART the 1 TiB scanout alias lies above the translated
	 * bits. It survives both DART defaults, but only inside each stream's
	 * own window: the second DART excludes its top 64 KiB, so the shared
	 * aperture must too.
	 */
	for (i = 0; i < 2; i++) {
		dart->dma_min = i ? 0 : 0x10000000000;
		dart->dma_max = i ? 0xffffeffff : 0x10fffffffff;
		ret = apple_dart_parse_dma_window(dev, dart, &args,
						  &dma_min, &dma_max);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, dma_min, (dma_addr_t)0x10000000000);
		KUNIT_EXPECT_EQ(test, dma_max,
				(dma_addr_t)(i ? 0x10ffffeffff : 0x10fffffffff));
	}

	/* A five-cell stream window narrows the consumer aperture the same way. */
	args.args_count = 5;
	args.args[3] = 0xf;
	args.args[4] = 0xffff0000;
	ret = apple_dart_parse_dma_window(dev, dart, &args, &dma_min, &dma_max);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, dma_min, (dma_addr_t)0x10000000000);
	KUNIT_EXPECT_EQ(test, dma_max, (dma_addr_t)0x10ffffeffff);

	/* An override must not make a malformed stream specifier acceptable. */
	args.args[3] = 0;
	args.args[4] = 0;
	KUNIT_EXPECT_EQ(test, apple_dart_parse_dma_window(dev, dart, &args,
							 &dma_min, &dma_max), -EINVAL);

	/* PIODMA is a different consumer of the same external display DART. */
	dev->of_node = NULL;
	args.args_count = 1;
	args.args[0] = 4;
	ret = apple_dart_parse_dma_window(dev, dart, &args, &dma_min, &dma_max);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, dma_min, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, dma_max, (dma_addr_t)0xffffeffff);
}

/*
 * The T8122 display DARTs translate 42 bits, so the 1 TiB scanout window is no
 * alias there: it is disjoint from a low window on the DART, and a DART that
 * serves both must have none, with each consumer naming its own.
 */
static void apple_dart_test_t8122_consumer_window(struct kunit *test)
{
	static const struct {
		u64 dart_min, dart_max, base, size;
		int ret;
		u64 min, max;
	} windows[] = {
		/* Scanout: the panel's DART, the external one with a low window. */
		{ 0x10000000000, 0x10fffffffff, 0x10000000000, 0x1000000000,
		  0, 0x10000000000, 0x10fffffffff },
		{ 0, 0xffffeffff, 0x10000000000, 0x1000000000, -EINVAL },
		/* The external DART without one: scanout, then PIODMA. */
		{ 0, DMA_BIT_MASK(42), 0x10000000000, 0x1000000000,
		  0, 0x10000000000, 0x10fffffffff },
		{ 0, DMA_BIT_MASK(42), 0, 0xfffff0000, 0, 0, 0xffffeffff },
	};
	__be64 value[2];
	struct property property = {
		.name = "apple,dma-range",
		.length = sizeof(value),
		.value = value,
	};
	struct device_node node = { .properties = &property };
	struct of_phandle_args args = { .args_count = 1 };
	struct apple_dart *dart;
	struct device *dev;
	dma_addr_t dma_min, dma_max;
	int i;

	dev = kunit_device_register(test, "apple-dart-t8122-window-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->ias = 42;
	dart->pgsize = SZ_16K;
	dev->of_node = &node;

	for (i = 0; i < ARRAY_SIZE(windows); i++) {
		value[0] = cpu_to_be64(windows[i].base);
		value[1] = cpu_to_be64(windows[i].size);
		dart->dma_min = windows[i].dart_min;
		dart->dma_max = windows[i].dart_max;
		KUNIT_EXPECT_EQ_MSG(test, apple_dart_parse_dma_window(dev, dart, &args, &dma_min,
								      &dma_max),
				    windows[i].ret, "window %d", i);
		if (windows[i].ret)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, dma_min, (dma_addr_t)windows[i].min, "window %d", i);
		KUNIT_EXPECT_EQ_MSG(test, dma_max, (dma_addr_t)windows[i].max, "window %d", i);
	}
	dev->of_node = NULL;
}

static void apple_dart_test_disjoint_consumer_window(struct kunit *test)
{
	/* 2 GiB at the 1 TiB alias; its low bits start at 2 GiB. */
	__be64 value[] = { cpu_to_be64(0x10080000000), cpu_to_be64(SZ_2G) };
	struct property property = {
		.name = "apple,dma-range",
		.length = sizeof(value),
		.value = value,
	};
	struct device_node node = { .properties = &property };
	struct of_phandle_args args = { .args_count = 1 };
	struct apple_dart *dart;
	struct device *dev;
	dma_addr_t dma_min, dma_max;

	dev = kunit_device_register(test, "apple-dart-disjoint-window-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->ias = 36;
	dart->pgsize = SZ_16K;
	dev->of_node = &node;

	/* The stream's window ends where the consumer's low bits begin. */
	dart->dma_min = 0;
	dart->dma_max = SZ_2G - 1;
	KUNIT_EXPECT_EQ(test, apple_dart_parse_dma_window(dev, dart, &args,
							 &dma_min, &dma_max), -EINVAL);

	/* The same holds for a stream window given by a five-cell specifier. */
	dart->dma_max = DMA_BIT_MASK(dart->ias);
	args.args_count = 5;
	args.args[1] = 0x100;
	args.args[2] = 0;
	args.args[3] = 0;
	args.args[4] = 0x80000000;
	KUNIT_EXPECT_EQ(test, apple_dart_parse_dma_window(dev, dart, &args,
							 &dma_min, &dma_max), -EINVAL);

	/* One page of overlap is enough, and only that page is returned. */
	args.args[4] = 0x80004000;
	KUNIT_EXPECT_EQ(test, apple_dart_parse_dma_window(dev, dart, &args,
							 &dma_min, &dma_max), 0);
	KUNIT_EXPECT_EQ(test, dma_min, (dma_addr_t)0x10080000000);
	KUNIT_EXPECT_EQ(test, dma_max, (dma_addr_t)0x10080003fff);
	dev->of_node = NULL;
}

static void apple_dart_test_invalid_consumer_window(struct kunit *test)
{
	static const struct {
		u64 base, size;
	} windows[] = {
		{ 0, 0 },
		{ U64_MAX - SZ_16K + 1, 2 * SZ_16K },
		{ 1, SZ_16K },
		{ 0, SZ_16K + 1 },
		{ 0, BIT_ULL(37) },
	};
	__be64 value[2];
	struct property property = {
		.name = "apple,dma-range",
		.length = sizeof(value),
		.value = value,
	};
	struct device_node node = { .properties = &property };
	struct of_phandle_args args = { .args_count = 1 };
	struct apple_dart *dart;
	struct device *dev;
	dma_addr_t dma_min, dma_max;
	int i;

	dev = kunit_device_register(test, "apple-dart-invalid-window-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->ias = 36;
	dart->pgsize = SZ_16K;
	dev->of_node = &node;
	for (i = 0; i < ARRAY_SIZE(windows); i++) {
		value[0] = cpu_to_be64(windows[i].base);
		value[1] = cpu_to_be64(windows[i].size);
		KUNIT_EXPECT_EQ(test, apple_dart_parse_dma_window(dev, dart, &args,
							 &dma_min, &dma_max), -EINVAL);
	}
	property.length = sizeof(__be32);
	KUNIT_EXPECT_LT(test, apple_dart_parse_dma_window(dev, dart, &args,
							 &dma_min, &dma_max), 0);
	dev->of_node = NULL;
}

static void apple_dart_test_before_attach(struct kunit *test)
{
	struct apple_dart_master_cfg master = {};
	struct apple_dart_domain *domain;
	struct apple_dart *dart;
	struct io_pgtable_ops *ops;
	size_t mapped = 0;
	int ret;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	dart->dev = kunit_device_register(test, "apple-dart-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dart->hw = &apple_dart_hw_t8103;
	dart->pgsize = PAGE_SIZE;
	dart->ias = 32;
	dart->oas = 36;
	dart->dma_max = DMA_BIT_MASK(32);
	dart->num_streams = 16;
	dart->locked = true;
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	mutex_init(&domain->init_lock);
	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);
	/* of_xlate() starts each master with the window of its DART. */
	master.dma_min = dart->dma_min;
	master.dma_max = dart->dma_max;
	writel(dart->hw->ttbr_valid, dart->regs + DART_TTBR(dart, 0, 0));
	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(domain, &master), 0);
	ops = domain->pgtbl_ops;
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	/* The IOMMU core installs firmware reservations before attach_dev(). */
	ret = apple_dart_map_pages(&domain->domain, 0, SZ_1M, PAGE_SIZE, 1,
				   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL, &mapped);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, mapped, (size_t)PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, apple_dart_iotlb_sync_map(&domain->domain, 0, PAGE_SIZE), 0);
	KUNIT_EXPECT_EQ(test, ops->iova_to_phys(ops, 0), (phys_addr_t)SZ_1M);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&domain->stream_maps[0].sidmap[0]), 0L);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_COMMAND), 0U);

	/*
	 * A stream whose locked roots are not mapped yet is left to attach,
	 * which publishes the complete page table.
	 */
	KUNIT_EXPECT_EQ(test, apple_dart_domain_add_streams(domain, &master), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_iotlb_sync_map(&domain->domain, 0, PAGE_SIZE), 0);

	pm_runtime_disable(dart->dev);
	free_io_pgtable_ops(ops);
}

/* U-Boot's keyboard entry is replaced in one write, and nothing else is. */
static void apple_dart_test_boot_slot(struct kunit *test)
{
	const phys_addr_t tables = 0x1007f800000ULL;
	const u64 boot = FIELD_PREP(GENMASK_ULL(37, 10), tables >> 14) | APPLE_DART_PTE_VALID;
	const u64 next = boot + BIT(10), foreign = boot + BIT(11);
	struct apple_dart dart = { .pgsize = SZ_16K, .ias = 42, .oas = 42 };
	u64 live[] = { foreign, 0, boot, 0 };
	u64 owned[ARRAY_SIZE(live)] = {};
	u64 ours[ARRAY_SIZE(live)] = {};

	/* No replacement yet: the firmware keeps the entry it runs on. */
	KUNIT_EXPECT_FALSE(test, apple_dart_claim_boot_slot(&dart, live, owned, ours,
							    ARRAY_SIZE(live), tables));
	KUNIT_EXPECT_EQ(test, owned[2], 0ULL);

	/* Unclaimed, the entry is somebody else's. */
	ours[2] = next;
	KUNIT_EXPECT_EQ(test, apple_dart_publish_root(&dart, live, owned, ours, NULL,
						      ARRAY_SIZE(live), false), -EBUSY);
	KUNIT_EXPECT_EQ(test, live[2], boot);

	KUNIT_EXPECT_TRUE(test, apple_dart_claim_boot_slot(&dart, live, owned, ours,
							   ARRAY_SIZE(live), tables));
	KUNIT_EXPECT_EQ(test, live[2], boot);
	KUNIT_EXPECT_EQ(test, apple_dart_publish_root(&dart, live, owned, ours, NULL,
						      ARRAY_SIZE(live), false), 0);
	KUNIT_EXPECT_EQ(test, live[0], foreign);
	KUNIT_EXPECT_EQ(test, live[1], 0ULL);
	KUNIT_EXPECT_EQ(test, live[2], next);
	KUNIT_EXPECT_EQ(test, owned[2], next);

	/* The next attach finds nothing of the boot loader's. */
	KUNIT_EXPECT_FALSE(test, apple_dart_claim_boot_slot(&dart, live, owned, ours,
							    ARRAY_SIZE(live), tables));

	/* Another firmware's entry in the way is still refused. */
	ours[0] = next;
	KUNIT_EXPECT_FALSE(test, apple_dart_claim_boot_slot(&dart, live, owned, ours,
							    ARRAY_SIZE(live), tables));
	KUNIT_EXPECT_EQ(test, apple_dart_publish_root(&dart, live, owned, ours, NULL,
						      ARRAY_SIZE(live), false), -EBUSY);
	KUNIT_EXPECT_EQ(test, live[0], foreign);
}

static void apple_dart_test_locked_handoff(struct kunit *test)
{
	struct apple_dart_stream_map stream = {};
	struct io_pgtable_cfg cfg = {};
	struct apple_dart *dart;
	u64 live[] = { 0x1001, 0, 0x3001, 0 };
	u64 owned[ARRAY_SIZE(live)] = {};
	u64 ours[] = { 0x4001, 0x5001, 0, 0 };

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->hw = &apple_dart_hw_t8103;
	dart->num_streams = 1;
	dart->pgsize = sizeof(live);
	spin_lock_init(&dart->lock);
	dart->locked_ttbr[0][0] = live;
	dart->locked_owned[0][0] = owned;
	stream.dart = dart;
	__set_bit(0, stream.sidmap);
	cfg.apple_dart_cfg.n_ttbrs = 1;
	cfg.apple_dart_cfg.ttbr[0] = ours;

	/* Legacy firmware mappings are rebuilt by the IOMMU core at handoff. */
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, false, false), 0);
	KUNIT_EXPECT_MEMEQ(test, live, ours, sizeof(live));
	KUNIT_EXPECT_MEMEQ(test, owned, ours, sizeof(owned));
	apple_dart_retire_root(live, owned, ARRAY_SIZE(live));
	KUNIT_EXPECT_EQ(test, live[0], 0ULL);
	KUNIT_EXPECT_EQ(test, live[1], 0ULL);

	/* Older T8110 instances also use the legacy display handoff. */
	dart->hw = &apple_dart_hw_t8110;
	dart->version = 0x0200;
	live[0] = 0x1001;
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, false, false), 0);
	KUNIT_EXPECT_MEMEQ(test, live, ours, sizeof(live));
}

static void apple_dart_test_sync_unknown_roots(struct kunit *test)
{
	struct apple_dart_stream_map stream = {};
	struct io_pgtable_cfg cfg = {};
	struct apple_dart *dart;
	u64 live[] = { 0x1001, 0, 0, 0 };
	u64 ours[] = { 0, 0x2001, 0, 0 };

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->hw = &apple_dart_hw_t8110;
	dart->version = 0x0202;
	dart->num_streams = 1;
	dart->pgsize = sizeof(live);
	spin_lock_init(&dart->lock);
	/* The live root is mapped, its ownership shadow is not yet. */
	dart->locked_ttbr[0][0] = live;
	stream.dart = dart;
	__set_bit(0, stream.sidmap);
	cfg.apple_dart_cfg.n_ttbrs = 1;
	cfg.apple_dart_cfg.ttbr[0] = ours;

	/* An early TLB sync skips the stream and leaves the root alone... */
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, true, false), 0);
	KUNIT_EXPECT_EQ(test, live[0], 0x1001ULL);
	KUNIT_EXPECT_EQ(test, live[1], 0ULL);
	/* ...but publishing at attach still requires both. */
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, false, false), -EIO);
	KUNIT_EXPECT_EQ(test, live[1], 0ULL);
}

static void apple_dart_test_firmware_roots(struct kunit *test)
{
	struct apple_dart_stream_map stream = {};
	struct io_pgtable_cfg cfg = {};
	struct apple_dart *dart;
	u64 live[] = { 0x1001, 0, 0, 0 };
	u64 owned[ARRAY_SIZE(live)] = {};
	u64 ours[] = { 0, 0x2001, 0, 0 };

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->hw = &apple_dart_hw_t8110;
	dart->version = 0x0202;
	dart->num_streams = 1;
	dart->pgsize = sizeof(live);
	spin_lock_init(&dart->lock);
	dart->locked_ttbr[0][0] = live;
	dart->locked_owned[0][0] = owned;
	stream.dart = dart;
	__set_bit(0, stream.sidmap);
	cfg.apple_dart_cfg.n_ttbrs = 1;
	cfg.apple_dart_cfg.ttbr[0] = ours;

	KUNIT_ASSERT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, false, false), 0);
	KUNIT_EXPECT_EQ(test, live[0], 0x1001ULL);
	KUNIT_EXPECT_EQ(test, live[1], 0x2001ULL);
	ours[0] = 0x3001;
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, false, false), -EBUSY);
	dart->version = 0x0203;
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(&cfg, &stream, false, false), -EBUSY);
	KUNIT_EXPECT_EQ(test, live[0], 0x1001ULL);
	/* Teardown must preserve a root which firmware has since replaced. */
	live[1] = 0x4001;
	apple_dart_retire_root(live, owned, ARRAY_SIZE(live));
	KUNIT_EXPECT_EQ(test, live[0], 0x1001ULL);
	KUNIT_EXPECT_EQ(test, live[1], 0x4001ULL);
}

static struct apple_dart *apple_dart_test_t8110(struct kunit *test, const char *name)
{
	struct apple_dart *dart;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	/* From version 2.2 the error registers are at 0x4000. */
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_32K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	dart->hw = &apple_dart_hw_t8110;
	dart->version = 0x0202;
	dart->num_streams = 1;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);
	return dart;
}

static void apple_dart_test_stream_bounds(struct kunit *test)
{
	struct of_phandle_args args = { .args_count = 1 };
	struct apple_dart_master_cfg *cfg;
	struct apple_dart *dart;
	struct device *dev;

	dart = apple_dart_test_t8110(test, "apple-dart-bounds");
	dart->num_streams = 32;
	dart->ias = 36;
	dart->pgsize = SZ_16K;
	dart->dma_max = DMA_BIT_MASK(36);
	dev = kunit_device_register(test, "apple-dart-bounds-master");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->iommu);

	scoped_guard(mutex, &iommu_probe_device_lock) {
		args.args[0] = 32;
		KUNIT_EXPECT_EQ(test, apple_dart_configure_stream(dev, dart, &args), -EINVAL);
		KUNIT_EXPECT_PTR_EQ(test, dev_iommu_priv_get(dev), NULL);
		args.args[0] = U32_MAX;
		KUNIT_EXPECT_EQ(test, apple_dart_configure_stream(dev, dart, &args), -EINVAL);
		KUNIT_EXPECT_PTR_EQ(test, dev_iommu_priv_get(dev), NULL);

		args.args[0] = 31;
		KUNIT_EXPECT_EQ(test, apple_dart_configure_stream(dev, dart, &args), 0);
		cfg = dev_iommu_priv_get(dev);
		KUNIT_EXPECT_NOT_NULL(test, cfg);
		if (cfg) {
			/* Reject a five-cell specifier before narrowing the aperture. */
			args.args_count = 5;
			args.args[0] = 32;
			args.args[4] = SZ_16K;
			KUNIT_EXPECT_EQ(test, apple_dart_configure_stream(dev, dart, &args),
					-EINVAL);
			KUNIT_EXPECT_EQ(test, cfg->dma_max, dart->dma_max);
			KUNIT_EXPECT_EQ(test, cfg->stream_maps[0].sidmap[0], BIT(31));
			apple_dart_free_master(cfg);
		}
	}
	dev->iommu = NULL;
	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_paired_groups(struct kunit *test)
{
	struct apple_dart_master_cfg cfg = {};
	struct iommu_group *group, *found;
	struct apple_dart *first, *second;
	struct device *dev;

	first = apple_dart_test_t8110(test, "apple-dart-group-a");
	second = apple_dart_test_t8110(test, "apple-dart-group-b");
	dev = kunit_device_register(test, "apple-dart-group-master");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->iommu);
	dev->iommu->priv = &cfg;
	cfg.stream_maps[0].dart = first;
	cfg.stream_maps[1].dart = second;
	__set_bit(0, cfg.stream_maps[0].sidmap);
	__set_bit(0, cfg.stream_maps[1].sidmap);

	group = iommu_group_alloc();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, group);
	second->sid2group[0] = group;
	found = apple_dart_device_group(dev);
	KUNIT_EXPECT_PTR_EQ(test, found, ERR_PTR(-EINVAL));
	if (!IS_ERR(found))
		iommu_group_put(found);

	first->sid2group[0] = group;
	found = apple_dart_device_group(dev);
	KUNIT_EXPECT_PTR_EQ(test, found, group);
	if (!IS_ERR(found))
		iommu_group_put(found);

	second->sid2group[0] = NULL;
	found = apple_dart_device_group(dev);
	KUNIT_EXPECT_PTR_EQ(test, found, ERR_PTR(-EINVAL));
	if (!IS_ERR(found))
		iommu_group_put(found);

	first->sid2group[0] = NULL;
	iommu_group_put(group);
	dev->iommu = NULL;
	pm_runtime_disable(second->dev);
	pm_runtime_disable(first->dev);
}

static void apple_dart_test_multi_dart_pm(struct kunit *test)
{
	struct of_phandle_args args = { .args_count = 1 };
	struct iommu_domain *old = &apple_dart_identity_domain;
	struct iommu_domain *paging = NULL;
	struct apple_dart *darts[3];
	struct device *dev;
	int i, ret = 0;

	dev = kunit_device_register(test, "apple-dart-pm-master");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	darts[0] = apple_dart_test_t8110(test, "apple-dart-pm-a");
	darts[1] = apple_dart_test_t8110(test, "apple-dart-pm-b");
	darts[2] = apple_dart_test_t8110(test, "apple-dart-pm-c");
	dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->iommu);

	/* Each provider contributes its own SID 0, as on the T6031 ANE. */
	scoped_guard(mutex, &iommu_probe_device_lock) {
		for (i = 0; i < ARRAY_SIZE(darts); i++) {
			darts[i]->ias = 36;
			darts[i]->oas = 42;
			darts[i]->pgsize = SZ_16K;
			darts[i]->dma_max = DMA_BIT_MASK(36);
			darts[i]->supports_bypass = true;
			ret = apple_dart_configure_stream(dev, darts[i], &args);
			if (ret)
				break;
		}
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		goto out;

	/* A failure on the last provider must unwind both earlier gets. */
	scoped_guard(spinlock_irqsave, &darts[2]->dev->power.lock)
		darts[2]->dev->power.runtime_error = -EIO;
	ret = apple_dart_attach_dev_identity(&apple_dart_identity_domain, dev, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	for (i = 0; i < ARRAY_SIZE(darts); i++) {
		KUNIT_EXPECT_EQ(test, atomic_read(&darts[i]->dev->power.usage_count), 0);
		KUNIT_EXPECT_EQ(test, readl(darts[i]->regs + DART_TCR(darts[i], 0)), 0U);
	}

	KUNIT_EXPECT_EQ(test, pm_runtime_set_active(darts[2]->dev), 0);
	ret = apple_dart_attach_dev_identity(&apple_dart_identity_domain, dev, NULL);
	KUNIT_EXPECT_EQ(test, ret, 0);
	for (i = 0; i < ARRAY_SIZE(darts); i++) {
		KUNIT_EXPECT_EQ(test, atomic_read(&darts[i]->dev->power.usage_count), 0);
		KUNIT_EXPECT_EQ(test, readl(darts[i]->regs + DART_TCR(darts[i], 0)),
				darts[i]->hw->tcr_bypass);
	}

	/* A T8110 root requires a kernel allocation of at least 16 KiB. */
	if (PAGE_SIZE >= SZ_16K) {
		u32 root;

		paging = apple_dart_domain_alloc_paging(dev);
		KUNIT_EXPECT_NOT_ERR_OR_NULL(test, paging);
		if (IS_ERR_OR_NULL(paging))
			goto out;
		ret = apple_dart_attach_dev_paging(paging, dev, old);
		KUNIT_EXPECT_EQ(test, ret, 0);
		root = readl(darts[0]->regs + DART_TTBR(darts[0], 0, 0));
		KUNIT_EXPECT_TRUE(test, root & DART_T8110_TTBR_VALID);
		for (i = 0; i < ARRAY_SIZE(darts); i++) {
			struct apple_dart *dart = darts[i];

			KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)),
					dart->hw->tcr_enabled);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)), root);
		}
		old = paging;
	}

	ret = apple_dart_attach_dev_blocked(&apple_dart_blocked_domain, dev, old);
	KUNIT_EXPECT_EQ(test, ret, 0);
	for (i = 0; i < ARRAY_SIZE(darts); i++) {
		KUNIT_EXPECT_EQ(test, atomic_read(&darts[i]->dev->power.usage_count), 0);
		KUNIT_EXPECT_EQ(test, readl(darts[i]->regs + DART_TCR(darts[i], 0)), 0U);
	}
out:
	if (!IS_ERR_OR_NULL(paging))
		apple_dart_domain_free(paging);
	if (dev_iommu_priv_get(dev))
		apple_dart_release_device(dev);
	dev->iommu = NULL;
	for (i = 0; i < ARRAY_SIZE(darts); i++)
		pm_runtime_disable(darts[i]->dev);
}

static void apple_dart_test_unmap_flush_after_publish_failure(struct kunit *test)
{
	struct iommu_iotlb_gather gather = { .start = 0, .end = SZ_16K - 1 };
	struct apple_dart_stream_map stream = {};
	struct apple_dart_domain *domain;
	struct apple_dart *locked, *other;
	struct io_pgtable *iop;
	u64 live[] = { 0x1001, 0, 0, 0 };
	u64 owned[ARRAY_SIZE(live)] = {};
	u64 ours[] = { 0x3001, 0, 0, 0 };
	u32 sentinel = 0x40;

	/* A locked stream whose root slot firmware holds: publishing fails. */
	locked = apple_dart_test_t8110(test, "apple-dart-flush-locked");
	locked->locked = true;
	locked->pgsize = sizeof(live);
	locked->locked_ttbr[0][0] = live;
	locked->locked_owned[0][0] = owned;
	other = apple_dart_test_t8110(test, "apple-dart-flush-other");
	other->pgsize = SZ_16K;

	iop = kunit_kzalloc(test, sizeof(*iop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, iop);
	iop->cfg.apple_dart_cfg.n_ttbrs = 1;
	iop->cfg.apple_dart_cfg.ttbr[0] = ours;
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	domain->pgtbl_ops = &iop->ops;
	domain->stream_maps[0].dart = locked;
	atomic_long_set(&domain->stream_maps[0].sidmap[0], 1);
	domain->stream_maps[1].dart = other;
	atomic_long_set(&domain->stream_maps[1].sidmap[0], 1);

	writel(sentinel, locked->regs + DART_T8110_TLB_CMD);
	writel(sentinel, other->regs + DART_T8110_TLB_CMD);
	stream.dart = locked;
	__set_bit(0, stream.sidmap);
	KUNIT_ASSERT_EQ(test, apple_dart_hw_sync_locked(&iop->cfg, &stream, true, false),
			-EBUSY);

	/* The pages are freed after this: both DARTs must drop them. */
	apple_dart_iotlb_sync(&domain->domain, &gather);
	KUNIT_EXPECT_NE(test, readl(locked->regs + DART_T8110_TLB_CMD), sentinel);
	KUNIT_EXPECT_NE(test, readl(other->regs + DART_T8110_TLB_CMD), sentinel);
	KUNIT_EXPECT_EQ(test, live[0], 0x1001ULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&locked->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&other->dev->power.usage_count), 0);
	pm_runtime_disable(locked->dev);
	pm_runtime_disable(other->dev);
}

/*
 * A display DART whose hibernation .restore waits for its display's power-up:
 * its registers aren't touched, while the domain's other DARTs still flush.
 */
static void apple_dart_test_restore_deferred(struct kunit *test)
{
	struct iommu_iotlb_gather gather = { .start = 0, .end = SZ_16K - 1 };
	struct apple_dart_domain *domain;
	struct apple_dart *pending, *other;
	struct io_pgtable *iop;
	u64 ours[] = { 0x3001, 0, 0, 0 };
	u32 sentinel = 0x40;

	if (!IS_ENABLED(CONFIG_HIBERNATION))
		kunit_skip(test, "needs CONFIG_HIBERNATION");
	pending = apple_dart_test_t8110(test, "apple-dart-restore-pending");
	pending->pgsize = SZ_16K;
	pending->restore_pending = true;
	other = apple_dart_test_t8110(test, "apple-dart-restore-other");
	other->pgsize = SZ_16K;

	iop = kunit_kzalloc(test, sizeof(*iop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, iop);
	iop->cfg.apple_dart_cfg.n_ttbrs = 1;
	iop->cfg.apple_dart_cfg.ttbr[0] = ours;
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	domain->pgtbl_ops = &iop->ops;
	domain->stream_maps[0].dart = pending;
	atomic_long_set(&domain->stream_maps[0].sidmap[0], 1);
	domain->stream_maps[1].dart = other;
	atomic_long_set(&domain->stream_maps[1].sidmap[0], 1);

	writel(sentinel, pending->regs + DART_T8110_TLB_CMD);
	writel(sentinel, other->regs + DART_T8110_TLB_CMD);
	apple_dart_iotlb_sync(&domain->domain, &gather);
	KUNIT_EXPECT_EQ(test, readl(pending->regs + DART_T8110_TLB_CMD), sentinel);
	KUNIT_EXPECT_NE(test, readl(other->regs + DART_T8110_TLB_CMD), sentinel);

	/* A map that would need the loader's live roots fails without a read. */
	pending->fw_mirror = true;
	KUNIT_EXPECT_EQ(test, apple_dart_check_fw_map(domain, 0, 0x80000000ULL,
						      SZ_16K, IOMMU_READ),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, readl(pending->regs + DART_T8110_TLB_CMD), sentinel);

	KUNIT_EXPECT_EQ(test, atomic_read(&pending->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&other->dev->power.usage_count), 0);
	pending->restore_pending = false;
	pm_runtime_disable(pending->dev);
	pm_runtime_disable(other->dev);
}

#ifdef CONFIG_HIBERNATION
struct apple_dart_test_hib_ctx {
	struct apple_dart dart;
	unsigned int resume_calls;
	unsigned int fail_resumes;
	bool saw_deferred_in_resume;
};

static int apple_dart_test_hib_runtime_suspend(struct device *dev)
{
	return 0;
}

static int apple_dart_test_hib_runtime_resume(struct device *dev)
{
	struct apple_dart *dart = dev_get_drvdata(dev);
	struct apple_dart_test_hib_ctx *ctx =
		container_of(dart, struct apple_dart_test_hib_ctx, dart);

	ctx->resume_calls++;
	ctx->saw_deferred_in_resume = apple_dart_restore_deferred(dart);
	if (ctx->fail_resumes) {
		ctx->fail_resumes--;
		return -EIO;
	}
	return 0;
}

static const struct dev_pm_ops apple_dart_test_hib_pm_ops = {
	.runtime_suspend = apple_dart_test_hib_runtime_suspend,
	.runtime_resume = apple_dart_test_hib_runtime_resume,
};

static struct apple_dart_test_hib_ctx *
apple_dart_test_hib_create(struct kunit *test, const char *name, bool active)
{
	struct apple_dart_test_hib_ctx *ctx;
	struct device_driver *drv;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	drv = kunit_driver_create(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drv);
	drv->pm = &apple_dart_test_hib_pm_ops;
	dev = kunit_device_register_with_driver(test, name, drv);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev_set_drvdata(dev, &ctx->dart);

	ctx->dart.dev = dev;
	ctx->dart.regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dart.regs);
	ctx->dart.hw = &apple_dart_hw_t8110;
	ctx->dart.version = 0x0202;
	ctx->dart.num_streams = 1;
	ctx->dart.pgsize = SZ_16K;
	spin_lock_init(&ctx->dart.lock);
	spin_lock_init(&ctx->dart.managed_lock);

	if (active)
		pm_runtime_set_active(dev);
	else
		pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	return ctx;
}
#endif

static void apple_dart_test_display_restore_resume_retry(struct kunit *test)
{
#ifdef CONFIG_HIBERNATION
	struct apple_dart_test_hib_ctx *ctx;
	struct device *dev;

	ctx = apple_dart_test_hib_create(test, "apple-dart-hib-resume-retry", true);
	dev = ctx->dart.dev;
	/*
	 * Two references keep pm_runtime_need_not_resume() false so
	 * pm_runtime_force_suspend() marks the device needs_force_resume.
	 */
	pm_runtime_get_noresume(dev);
	pm_runtime_get_noresume(dev);

	apple_dart_display_unpowered(dev);
	KUNIT_ASSERT_EQ(test, apple_dart_system_suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_restore(dev), 0);
	KUNIT_ASSERT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));

	/* First attempt fails in apple_dart_system_resume(). */
	ctx->fail_resumes = 1;
	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->resume_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->saw_deferred_in_resume);
	KUNIT_EXPECT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/* Retry must resume via runtime PM without a second force-resume. */
	ctx->saw_deferred_in_resume = false;
	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->resume_calls, 2U);
	KUNIT_EXPECT_TRUE(test, ctx->saw_deferred_in_resume);
	KUNIT_EXPECT_FALSE(test, apple_dart_restore_deferred(&ctx->dart));
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 2);

	pm_runtime_put_noidle(dev);
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
#else
	kunit_skip(test, "needs CONFIG_HIBERNATION");
#endif
}

static void apple_dart_test_display_restore_rpm_retry(struct kunit *test)
{
#ifdef CONFIG_HIBERNATION
	struct apple_dart_test_hib_ctx *ctx;
	struct device *dev;

	ctx = apple_dart_test_hib_create(test, "apple-dart-hib-rpm-retry", false);
	ctx->dart.locked = true;
	dev = ctx->dart.dev;

	apple_dart_display_unpowered(dev);
	KUNIT_ASSERT_EQ(test, apple_dart_system_suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_restore(dev), 0);
	KUNIT_ASSERT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));

	/* First attempt passes system_resume() and fails pm_runtime_resume_and_get(). */
	ctx->fail_resumes = 1;
	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->resume_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->saw_deferred_in_resume);
	KUNIT_EXPECT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 0);

	/* Retry succeeds and clears restore_pending. */
	ctx->saw_deferred_in_resume = false;
	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->resume_calls, 2U);
	KUNIT_EXPECT_TRUE(test, ctx->saw_deferred_in_resume);
	KUNIT_EXPECT_FALSE(test, apple_dart_restore_deferred(&ctx->dart));
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);

	pm_runtime_barrier(dev);
	pm_runtime_disable(dev);
#else
	kunit_skip(test, "needs CONFIG_HIBERNATION");
#endif
}

static void apple_dart_test_display_restore_reimport_retry(struct kunit *test)
{
#ifdef CONFIG_HIBERNATION
	struct apple_dart_test_hib_ctx *ctx;
	struct device *dev;
	u64 *dummy_l1, *dummy_owned;

	ctx = apple_dart_test_hib_create(test, "apple-dart-hib-reimport-retry", false);
	ctx->dart.locked = true;
	dev = ctx->dart.dev;
	dummy_l1 = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	dummy_owned = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy_l1);
	KUNIT_ASSERT_NOT_NULL(test, dummy_owned);
	ctx->dart.locked_ttbr[0][0] = dummy_l1;
	ctx->dart.locked_owned[0][0] = dummy_owned;

	/* Invalid TTBR makes apple_dart_reimport_locked() fail with -EIO. */
	writel(0, ctx->dart.regs + DART_TTBR(&ctx->dart, 0, 0));

	apple_dart_display_unpowered(dev);
	KUNIT_ASSERT_EQ(test, apple_dart_system_suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_restore(dev), 0);
	KUNIT_ASSERT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));

	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), -EIO);
	KUNIT_EXPECT_TRUE(test, ctx->saw_deferred_in_resume);
	KUNIT_EXPECT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);

	/*
	 * Retrying must not call pm_runtime_force_resume() a second time and
	 * steal an unrelated pm_runtime_disable() reference.
	 */
	pm_runtime_barrier(dev);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(dev), 0);
	pm_runtime_disable(dev);
	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), -EACCES);
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 1U);
	KUNIT_EXPECT_TRUE(test, apple_dart_restore_deferred(&ctx->dart));
	pm_runtime_enable(dev);

	/* Once reimport can succeed, retry finishes and clears restore_pending. */
	ctx->dart.locked_ttbr[0][0] = NULL;
	ctx->dart.locked_owned[0][0] = NULL;
	KUNIT_EXPECT_EQ(test, apple_dart_display_restore(dev), 0);
	KUNIT_EXPECT_FALSE(test, apple_dart_restore_deferred(&ctx->dart));
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);

	pm_runtime_barrier(dev);
	pm_runtime_disable(dev);
#else
	kunit_skip(test, "needs CONFIG_HIBERNATION");
#endif
}

static void apple_dart_test_gated_commands(struct kunit *test)
{
	struct apple_dart_stream_map stream = {};
	struct apple_dart *dart;
	u32 sentinel = 0x40;
	int ret;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-gated-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dev_set_drvdata(dart->dev, dart);
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 1;
	dart->pgsize = SZ_16K;
	dart->version = 0x0202;
	spin_lock_init(&dart->lock);
	stream.dart = dart;
	__set_bit(0, stream.sidmap);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	writel(sentinel, dart->regs + DART_T8020_STREAM_SELECT);
	writel(sentinel, dart->regs + DART_T8020_STREAM_COMMAND);
	writel(sentinel, dart->regs + DART_T8110_TLB_CMD);
	writel(sentinel, dart->regs + DART_T8110_TLB_START);
	writel(sentinel, dart->regs + DART_T8110_TLB_END);
	apple_dart_quiesce_commands(dart->dev);

	/* Neither engine may touch its command registers after quiesce. */
	KUNIT_EXPECT_EQ(test, apple_dart_t8020_hw_invalidate_tlb(&stream), -EHOSTDOWN);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_SELECT), sentinel);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_COMMAND), sentinel);
	ret = apple_dart_t8110_hw_tlb_command_range(&stream,
						    DART_T8110_TLB_CMD_OP_FLUSH_SID,
						    true, 0, SZ_16K - 1);
	KUNIT_EXPECT_EQ(test, ret, -EHOSTDOWN);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), sentinel);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_START), sentinel);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_END), sentinel);

	/* A restored port may submit commands again. */
	apple_dart_resume_commands(dart->dev);
	KUNIT_EXPECT_EQ(test, apple_dart_t8020_hw_invalidate_tlb(&stream), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_COMMAND),
			(u32)DART_T8020_STREAM_COMMAND_INVALIDATE);
	KUNIT_EXPECT_EQ(test, apple_dart_t8110_hw_invalidate_tlb(&stream), 0);
	KUNIT_EXPECT_NE(test, readl(dart->regs + DART_T8110_TLB_CMD), sentinel);
	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_resume_commands_failure(struct kunit *test)
{
	struct apple_dart *dart;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-resume-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dev_set_drvdata(dart->dev, dart);
	spin_lock_init(&dart->lock);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);
	apple_dart_quiesce_commands(dart->dev);

	/* A prior runtime-PM error must leave commands gated and report failure. */
	scoped_guard(spinlock_irqsave, &dart->dev->power.lock)
		dart->dev->power.runtime_error = -EIO;
	KUNIT_EXPECT_EQ(test, apple_dart_resume_commands(dart->dev), -EINVAL);
	KUNIT_EXPECT_TRUE(test, dart->commands_gated);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	/* Clearing the PM error permits a later retry without leaking a reference. */
	KUNIT_EXPECT_EQ(test, pm_runtime_set_active(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_resume_commands(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->commands_gated);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
	pm_runtime_disable(dart->dev);
}

/*
 * Large enough for the T8110 layout, whose exception records reach up to SID
 * 255 below 0xc000. The page after it is vmalloc's guard, so an access beyond
 * any layout faults instead of reaching other memory.
 */
#define APPLE_DART_TEST_REGS_SIZE SZ_64K

KUNIT_DEFINE_ACTION_WRAPPER(apple_dart_test_vfree, vfree, const void *);

static struct apple_dart *apple_dart_test_tunnel(struct kunit *test)
{
	struct apple_dart *dart;
	void *regs;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-tunnel-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &apple_dart_hw_t8103_usb4;
	dart->num_streams = dart->hw->max_sid_count;
	dart->tunneled = true;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	dev_set_drvdata(dart->dev, dart);
	return dart;
}

static void apple_dart_test_remap_target(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	struct apple_dart_stream_map map = { .dart = dart };
	u32 remap = DART_T8110_TCR_REMAP_ENABLE | FIELD_PREP(DART_T8110_TCR_REMAP, 15);
	u32 root = DART_T8110_TTBR_VALID | BIT(8);

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = DART_MAX_STREAMS;

	/* A high source can still use the last encodable target. */
	__set_bit(15, map.sidmap);
	__set_bit(255, map.sidmap);
	apple_dart_hw_set_ttbr(&map, 0, SZ_1M);
	apple_dart_hw_enable_translation(&map, 3);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 15, 0)), root);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 15)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 255, 0)), 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 255)), remap);

	/* Target 16 must not wrap to stream 0. Both streams need roots. */
	__clear_bit(15, map.sidmap);
	__set_bit(16, map.sidmap);
	apple_dart_hw_set_ttbr(&map, 0, SZ_1M);
	apple_dart_hw_enable_translation(&map, 3);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 16, 0)), root);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 16)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 255, 0)), root);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 255)), dart->hw->tcr_enabled);

	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 255, 0)), root);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 255)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0U);
}

static void apple_dart_test_tunnel_restore(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	unsigned int sid, idx;
	u32 sentinel = 0x40;

	/* M1 tunnel DART nodes have no retained power-domain attachment. */
	KUNIT_ASSERT_FALSE(test, dart->power_retained);
	for (sid = 0; sid < dart->num_streams; sid++) {
		writel(0x80 + sid, dart->regs + DART_TCR(dart, sid));
		for (idx = 0; idx < dart->hw->ttbr_count; idx++)
			writel(0x1000 + 0x10 * sid + idx,
			       dart->regs + DART_TTBR(dart, sid, idx));
	}
	KUNIT_ASSERT_EQ(test, apple_dart_save_tunnel_state(dart->dev), 0);
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_EQ(test, apple_dart_restore_tunnel_state(dart->dev), 0);
	for (sid = 0; sid < dart->num_streams; sid++) {
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				0x80 + sid);
		for (idx = 0; idx < dart->hw->ttbr_count; idx++)
			KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, sid, idx)),
					0x1000 + 0x10 * sid + idx);
	}
	KUNIT_EXPECT_FALSE(test, dart->tunnel_state_saved);
	KUNIT_EXPECT_TRUE(test, dart->tunnel_state_restored);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_SELECT), U32_MAX);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_SELECT + 4), U32_MAX);

	/* Normal resume must not reset translations after the link is live. */
	writel(sentinel, dart->regs + DART_T8020_STREAM_COMMAND);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_COMMAND), sentinel);
	KUNIT_EXPECT_FALSE(test, dart->tunnel_state_restored);
	KUNIT_EXPECT_EQ(test, apple_dart_restore_tunnel_state(dart->dev), -EINVAL);
}

static void apple_dart_test_tunnel_reject_unsafe(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	u32 sentinel = 0x40;

	writel(sentinel, dart->regs + DART_T8020_STREAM_COMMAND);
	KUNIT_EXPECT_EQ(test, apple_dart_restore_tunnel_state(dart->dev), -EINVAL);
	dart->locked = true;
	KUNIT_EXPECT_EQ(test, apple_dart_save_tunnel_state(dart->dev), -EOPNOTSUPP);
	dart->locked = false;
	dart->commands_gated = true;
	KUNIT_EXPECT_EQ(test, apple_dart_save_tunnel_state(dart->dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, dart->tunnel_state_saved);
	dart->commands_gated = false;
	dart->hw = &apple_dart_hw_t8110;
	KUNIT_EXPECT_EQ(test, apple_dart_save_tunnel_state(dart->dev), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_COMMAND), sentinel);
}

static int apple_dart_test_tlb_failure(struct apple_dart_stream_map *stream_map)
{
	return -EIO;
}

static void apple_dart_test_tunnel_reset_failure(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	struct apple_dart_hw hw = apple_dart_hw_t8103_usb4;

	hw.invalidate_tlb = apple_dart_test_tlb_failure;
	dart->hw = &hw;
	KUNIT_ASSERT_EQ(test, apple_dart_save_tunnel_state(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_restore_tunnel_state(dart->dev), -EIO);
	KUNIT_EXPECT_FALSE(test, dart->tunnel_state_restored);
	KUNIT_EXPECT_TRUE(test, dart->tunnel_state_saved);

	/* A later successful reset can still restore the saved mappings. */
	dart->hw = &apple_dart_hw_t8103_usb4;
	KUNIT_EXPECT_EQ(test, apple_dart_restore_tunnel_state(dart->dev), 0);
	KUNIT_EXPECT_TRUE(test, dart->tunnel_state_restored);
	KUNIT_EXPECT_EQ(test, apple_dart_suspend(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->tunnel_state_restored);
}

static void apple_dart_test_failed_host_pm(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	u32 sentinel = 0x40;

	writel(0x80, dart->regs + DART_TCR(dart, 0));
	KUNIT_ASSERT_EQ(test, apple_dart_save_tunnel_state(dart->dev), 0);
	apple_dart_quiesce_commands(dart->dev);
	writel(sentinel, dart->regs + DART_T8020_STREAM_COMMAND);
	writel(sentinel, dart->regs + DART_TCR(dart, 0));

	/* PM still resumes dependents after the host's noirq callback fails. */
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_STREAM_COMMAND), sentinel);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), sentinel);
	KUNIT_EXPECT_TRUE(test, dart->commands_gated);

	/* Another sleep must neither access the failed port nor lose its snapshot. */
	KUNIT_EXPECT_EQ(test, apple_dart_suspend(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, dart->save_tcr[0], 0x80U);
	KUNIT_EXPECT_EQ(test, apple_dart_save_tunnel_state(dart->dev), -EBUSY);
	KUNIT_EXPECT_TRUE(test, dart->tunnel_state_saved);
	KUNIT_EXPECT_EQ(test, dart->save_tcr[0], 0x80U);
}

static irqreturn_t apple_dart_test_irq_handler(int irq, void *data)
{
	struct apple_dart *dart = data;

	writel(0x1234, dart->regs + DART_TCR(dart, 0));
	return IRQ_HANDLED;
}

static void apple_dart_test_gated_irq(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	struct apple_dart_hw hw = apple_dart_hw_t8103_usb4;

	hw.irq_handler = apple_dart_test_irq_handler;
	dart->hw = &hw;
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);
	apple_dart_quiesce_commands(dart->dev);
	KUNIT_EXPECT_EQ(test, apple_dart_irq(0, dart), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	KUNIT_ASSERT_EQ(test, apple_dart_resume_commands(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_irq(0, dart), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0x1234U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	/* Drain the work queued by the successful IRQ's pm_runtime_put(). */
	pm_runtime_barrier(dart->dev);

	/* Failed runtime resume must not run the handler or leak its reference. */
	writel(0, dart->regs + DART_TCR(dart, 0));
	scoped_guard(spinlock_irqsave, &dart->dev->power.lock)
		dart->dev->power.runtime_error = -EIO;
	KUNIT_EXPECT_EQ(test, apple_dart_irq(0, dart), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, pm_runtime_set_active(dart->dev), 0);
	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_deferred_restore_irq(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	struct apple_dart_hw hw = apple_dart_hw_t8103_usb4;

	hw.irq_handler = apple_dart_test_irq_handler;
	dart->hw = &hw;
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	/* display_unpowered gates the fault handler without touching hardware. */
	apple_dart_display_unpowered(dart->dev);
	KUNIT_EXPECT_TRUE(test, dart->display_unpowered);
	KUNIT_EXPECT_EQ(test, apple_dart_irq(0, dart), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	/* Thaw / consumer restore clears display_unpowered and re-opens IRQ handling. */
	KUNIT_ASSERT_EQ(test, apple_dart_display_restore(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->display_unpowered);
	KUNIT_EXPECT_EQ(test, apple_dart_irq(0, dart), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0x1234U);
	pm_runtime_barrier(dart->dev);

	if (IS_ENABLED(CONFIG_HIBERNATION)) {
		writel(0, dart->regs + DART_TCR(dart, 0));
		dart->restore_pending = true;
		KUNIT_EXPECT_EQ(test, apple_dart_irq(0, dart), IRQ_NONE);
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), 0U);
		dart->restore_pending = false;
	}

	pm_runtime_disable(dart->dev);
}

struct apple_dart_test_commands {
	DECLARE_BITMAP(sids, DART_MAX_STREAMS);
	unsigned int count;
};

static void apple_dart_test_record_write(struct apple_dart *dart, u32 value,
					 u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_dart_test_commands *commands = test->priv;

	if (offset == DART_T8110_TLB_CMD) {
		__set_bit(FIELD_GET(DART_T8110_TLB_CMD_STREAM, value), commands->sids);
		commands->count++;
	}
	writel(value, dart->regs + offset);
}

/* Separate masters on one DART need not share a remap target. */
static void apple_dart_test_independent_remap_roots(struct kunit *test)
{
	struct apple_dart_master_cfg masters[2] = {};
	struct apple_dart_test_commands commands = {};
	struct iommu_iotlb_gather gather;
	struct apple_dart_domain *domain;
	struct apple_dart *dart;
	size_t mapped = 0;
	unsigned int i;

	/* T8110 table pointers must be aligned to its 16 KiB granule. */
	if (PAGE_SIZE < SZ_16K) {
		kunit_skip(test, "T8110 needs kernel pages of at least 16 KiB");
		return;
	}

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	dart->dev = kunit_device_register(test, "apple-dart-remap-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	dart->pgsize = SZ_16K;
	dart->ias = 32;
	dart->oas = 42;
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	mutex_init(&domain->init_lock);
	domain->domain.type = IOMMU_DOMAIN_UNMANAGED;
	test->priv = &commands;
	kunit_activate_static_stub(test, apple_dart_writel, apple_dart_test_record_write);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	for (i = 0; i < ARRAY_SIZE(masters); i++) {
		struct device *dev;
		unsigned int sid = 3 + 2 * i;
		int ret;

		dev = kunit_device_register(test, i ? "dart-master-5" : "dart-master-3");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
		dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dev->iommu);
		masters[i].dma_max = DMA_BIT_MASK(32);
		masters[i].stream_maps[0].dart = dart;
		__set_bit(sid, masters[i].stream_maps[0].sidmap);
		dev->iommu->priv = &masters[i];
		ret = apple_dart_attach_dev_paging(&domain->domain, dev, NULL);
		dev->iommu = NULL;
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				dart->hw->tcr_enabled);
	}

	KUNIT_ASSERT_EQ(test, apple_dart_map_pages(&domain->domain, 0, SZ_1M,
						   SZ_16K, 1, IOMMU_READ | IOMMU_WRITE,
						   GFP_KERNEL, &mapped), 0);
	KUNIT_ASSERT_EQ(test, mapped, (size_t)SZ_16K);
	KUNIT_ASSERT_EQ(test, apple_dart_iotlb_sync_map(&domain->domain, 0, SZ_16K), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&domain->domain, 0), (phys_addr_t)SZ_1M);

	bitmap_zero(commands.sids, DART_MAX_STREAMS);
	commands.count = 0;
	iommu_iotlb_gather_init(&gather);
	KUNIT_EXPECT_EQ(test, apple_dart_unmap_pages(&domain->domain, 0, SZ_16K, 1,
						     &gather), (size_t)SZ_16K);
	apple_dart_iotlb_sync(&domain->domain, &gather);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&domain->domain, 0), (phys_addr_t)0);
	KUNIT_EXPECT_EQ(test, commands.count, 2U);
	KUNIT_EXPECT_EQ(test, commands.sids[0], BIT(3) | BIT(5));

	pm_runtime_disable(dart->dev);
	free_io_pgtable_ops(domain->pgtbl_ops);
	kunit_deactivate_static_stub(test, apple_dart_writel);
	test->priv = NULL;
}

static struct apple_dart *apple_dart_test_sleeping(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	unsigned int sid;

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8103;
	dart->num_streams = 16;
	for (sid = 0; sid < dart->num_streams; sid++)
		writel(0x80 + sid, dart->regs + DART_TCR(dart, sid));
	writel(dart->hw->ttbr_valid | 0x1000, dart->regs + DART_TTBR(dart, 2, 0));
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);
	return dart;
}

static void apple_dart_test_resume_retained(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_sleeping(test);
	u32 enable = dart->hw->enable_streams;

	/* The domain stayed on and a consumer may still be doing DMA: no reset. */
	writel(0, dart->regs + enable);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), 0x82U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)),
			dart->hw->ttbr_valid | 0x1000);
}

static void apple_dart_test_resume_lost(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_sleeping(test);

	/* Power was cut: reset and restore the saved translations. */
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams), U32_MAX);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), 0x82U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)),
			dart->hw->ttbr_valid | 0x1000);
}

static void apple_dart_test_resume_unused(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);

	/* Matching registers without any page table prove nothing: reset. */
	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8103;
	dart->num_streams = 16;
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams), U32_MAX);
}

/*
 * A DART that kept its state is flushed stream by stream. Where the streams of
 * a map are remapped onto its first stream, as on DARTs that program only that
 * stream, a single flush of all streams would reach stream 0 and nothing else.
 */
static void apple_dart_test_resume_retained_each_stream(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	unsigned int sid;
	u32 cmd;

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	for (sid = 0; sid < dart->num_streams; sid++)
		writel(dart->hw->tcr_enabled, dart->regs + DART_TCR(dart, sid));
	writel(dart->hw->ttbr_valid | 0x1000, dart->regs + DART_TTBR(dart, 0, 0));
	writel(dart->hw->ttbr_valid | 0x2000, dart->regs + DART_TTBR(dart, 5, 0));
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);

	writel(0, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	/* Commands go out in stream order: the last one names the last stream. */
	cmd = readl(dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, FIELD_GET(DART_T8110_TLB_CMD_STREAM, cmd), dart->num_streams - 1);
	KUNIT_EXPECT_EQ(test, FIELD_GET(DART_T8110_TLB_CMD_OP, cmd),
			(u32)DART_T8110_TLB_CMD_OP_FLUSH_SID);
	/* Nothing was reset. */
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 5, 0)),
			dart->hw->ttbr_valid | 0x2000);
}

/*
 * A stream of an identity domain bypasses the DART without a page table. Its
 * consumer may still be doing DMA, so a DART that kept that state is not reset.
 */
static void apple_dart_test_resume_retained_bypass_hw(struct kunit *test,
						      const struct apple_dart_hw *hw)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	u32 enable;

	dart->tunneled = false;
	dart->hw = hw;
	dart->num_streams = 16;
	dart->supports_bypass = true;
	enable = dart->hw->enable_streams;
	writel(dart->hw->tcr_bypass, dart->regs + DART_TCR(dart, 3));
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);

	writel(0, dart->regs + enable);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 3)), dart->hw->tcr_bypass);
}

static void apple_dart_test_resume_retained_bypass_t8103(struct kunit *test)
{
	apple_dart_test_resume_retained_bypass_hw(test, &apple_dart_hw_t8103);
}

static void apple_dart_test_resume_retained_bypass_t8110(struct kunit *test)
{
	apple_dart_test_resume_retained_bypass_hw(test, &apple_dart_hw_t8110);
}

/*
 * The PCIe DART of the J700 radio: two streams translating for a function
 * that keeps running in suspend-to-idle.
 */
static struct apple_dart *apple_dart_test_radio(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	unsigned int sid;

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	dart->version = 0x0202;
	for (sid = 1; sid <= 2; sid++) {
		writel(dart->hw->tcr_enabled, dart->regs + DART_TCR(dart, sid));
		writel(dart->hw->ttbr_valid | (0x1000 * sid),
		       dart->regs + DART_TTBR(dart, sid, 0));
	}
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);
	return dart;
}

static void apple_dart_test_radio_flush_timeout(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_radio(test);
	u32 busy = DART_T8110_TLB_CMD_BUSY |
		   FIELD_PREP(DART_T8110_TLB_CMD_OP, DART_T8110_TLB_CMD_OP_FLUSH_SID);

	/* A flush that never completes must not cost the streams their tables. */
	writel(busy, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 1)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)),
			dart->hw->ttbr_valid | 0x2000);

	/* The same after a power loss, where the DART is reset first. */
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	writel(busy, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 1, 0)),
			dart->hw->ttbr_valid | 0x1000);
}

/* The radio DART after a power loss, set to lock on errors. */
static struct apple_dart *apple_dart_test_radio_lost(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_radio(test);

	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	writel(DART_T8110_DIAG_LOCK_ON_ERR, dart->regs + DART_T8110_DIAG_LOCK);
	/* The reset unmasks the error interrupt only after the unlock. */
	writel(0x55, dart->regs + DART_T8110_ERROR_MASK);
	return dart;
}

/* The last command flushed the last stream, and nothing is pending. */
static void apple_dart_test_expect_flushed(struct kunit *test, struct apple_dart *dart)
{
	u32 cmd = readl(dart->regs + DART_T8110_TLB_CMD);

	KUNIT_EXPECT_FALSE(test, cmd & DART_T8110_TLB_CMD_BUSY);
	KUNIT_EXPECT_EQ(test, FIELD_GET(DART_T8110_TLB_CMD_OP, cmd),
			(u32)DART_T8110_TLB_CMD_OP_FLUSH_SID);
	KUNIT_EXPECT_EQ(test, FIELD_GET(DART_T8110_TLB_CMD_STREAM, cmd), dart->num_streams - 1);
}

static int apple_dart_test_unlocks;

/*
 * The command engine is still busy when the reset unlocks the DART, and goes
 * idle just after the unlock gave up waiting for it.
 */
static int apple_dart_test_unlock_late(struct apple_dart *dart)
{
	struct kunit *test = kunit_get_current_test();
	bool first = !apple_dart_test_unlocks++;
	int ret;

	if (first)
		writel(DART_T8110_TLB_CMD_BUSY, dart->regs + DART_T8110_TLB_CMD);
	kunit_deactivate_static_stub(test, apple_dart_t8110_v2_unlock);
	ret = apple_dart_t8110_v2_unlock(dart);
	kunit_activate_static_stub(test, apple_dart_t8110_v2_unlock,
				   apple_dart_test_unlock_late);
	if (first)
		writel(0, dart->regs + DART_T8110_TLB_CMD);
	return ret;
}

static void apple_dart_test_radio_unlock_timeout(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_radio_lost(test);

	apple_dart_test_unlocks = 0;
	kunit_activate_static_stub(test, apple_dart_t8110_v2_unlock,
				   apple_dart_test_unlock_late);

	/* The stream flushes after the failed unlock complete... */
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	apple_dart_test_expect_flushed(test, dart);
	/* ...but the reset only ends once the unlock and the error mask are done. */
	KUNIT_EXPECT_EQ(test, apple_dart_test_unlocks, 2);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_ERROR_MASK), 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 1)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)),
			dart->hw->ttbr_valid | 0x2000);
}

static void apple_dart_test_radio_unlock_stuck(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_radio_lost(test);

	/* An unlock that never gets through fails resume, with the tables back. */
	writel(DART_T8110_TLB_CMD_BUSY, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_ERROR_MASK), 0x55U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 1, 0)),
			dart->hw->ttbr_valid | 0x1000);

	/*
	 * The next resume finds the tables as they were saved, and must still
	 * unlock the DART and unmask its errors, not only flush the TLBs.
	 */
	writel(0, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	apple_dart_test_expect_flushed(test, dart);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_ERROR_MASK), 0U);
}

static int apple_dart_test_flush_calls;

static int apple_dart_test_flush_once_late(struct apple_dart_stream_map *stream_map)
{
	return apple_dart_test_flush_calls++ ? 0 : -ETIMEDOUT;
}

static void apple_dart_test_resume_reset_retry(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_sleeping(test);
	struct apple_dart_hw hw = apple_dart_hw_t8103;

	/* The reset's flush times out once; the second flush completes. */
	hw.invalidate_tlb = apple_dart_test_flush_once_late;
	dart->hw = &hw;
	apple_dart_test_flush_calls = 0;
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_GT(test, apple_dart_test_flush_calls, 1);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), 0x82U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)),
			dart->hw->ttbr_valid | 0x1000);
}

static void apple_dart_test_strict_engines(struct kunit *test)
{
	static const char * const strict[] = {
		"apple,t8103-avd", "apple,t6000-avd", "apple,t8112-avd", "apple,t6041-avd",
		"apple,t8132-avd", "apple,t8140-avd", "apple,t6000-ave", "apple,t8112-ave",
		"apple,t6041-ave", "apple,t8103-ane", "apple,t6021-ane", "apple,t6041-ane",
		"apple,t8112-isp", "apple,t6041-isp", "apple,isp",
	};
	static const char * const lazy[] = {
		"apple,t6021-ane-mailbox", "apple,asc-mailbox-v4", "apple,t8103-display-pipe",
		"apple,nvme-ans2", "apple,t8103-dart", "apple,t6000-display-crossbar",
		"brcm,bcm4378-fmac", "apple,", "avd", "foo,t8112-avd", "apple,t8112-avdx",
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(strict); i++)
		KUNIT_EXPECT_TRUE_MSG(test, apple_dart_compat_is_strict_engine(strict[i]),
				      "%s", strict[i]);
	for (i = 0; i < ARRAY_SIZE(lazy); i++)
		KUNIT_EXPECT_FALSE_MSG(test, apple_dart_compat_is_strict_engine(lazy[i]),
				       "%s", lazy[i]);
}

static void apple_dart_test_prores_rpm_link(struct kunit *test)
{
	static const char prores_compat[] = "apple,t6041-prores\0apple,prores";
	static const char t8140_compat[] = "apple,t8140-prores";
	static const char other_compat[] = "apple,t6041-sep";
	struct property prores_prop = {
		.name = "compatible",
		.length = sizeof(prores_compat),
		.value = (void *)prores_compat,
	};
	struct property t8140_prop = {
		.name = "compatible",
		.length = sizeof(t8140_compat),
		.value = (void *)t8140_compat,
	};
	struct property other_prop = {
		.name = "compatible",
		.length = sizeof(other_compat),
		.value = (void *)other_compat,
	};
	struct device_node prores_node = { .properties = &prores_prop };
	struct device_node t8140_node = { .properties = &t8140_prop };
	struct device_node other_node = { .properties = &other_prop };
	struct of_phandle_args args = { .args_count = 1 };
	struct iommu_fwspec prores_fwspec = {};
	struct iommu_fwspec other_fwspec = {};
	struct apple_dart *prores_dart, *other_dart;
	struct device *prores_dev, *other_dev;
	struct iommu_device *iommu;
	int ret;

	prores_dart = apple_dart_test_t8110(test, "apple-dart-prores-rpm");
	prores_dart->ias = 36;
	prores_dart->pgsize = SZ_16K;
	prores_dart->dma_max = DMA_BIT_MASK(36);
	other_dart = apple_dart_test_t8110(test, "apple-dart-other-rpm");
	other_dart->ias = 36;
	other_dart->pgsize = SZ_16K;
	other_dart->dma_max = DMA_BIT_MASK(36);

	prores_dev = kunit_device_register(test, "apple-dart-prores-consumer");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, prores_dev);
	other_dev = kunit_device_register(test, "apple-dart-other-consumer");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other_dev);

	prores_dev->iommu = kunit_kzalloc(test, sizeof(*prores_dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, prores_dev->iommu);
	prores_dev->iommu->fwspec = &prores_fwspec;
	other_dev->iommu = kunit_kzalloc(test, sizeof(*other_dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other_dev->iommu);
	other_dev->iommu->fwspec = &other_fwspec;

	/* No OF node keeps DL_FLAG_RPM_ACTIVE. */
	KUNIT_EXPECT_EQ(test, apple_dart_consumer_link_flags(other_dev, other_dart),
			(u32)(DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_SUPPLIER |
			      DL_FLAG_RPM_ACTIVE));

	prores_dev->of_node = &t8140_node;
	KUNIT_EXPECT_EQ(test, apple_dart_consumer_link_flags(prores_dev, prores_dart),
			(u32)(DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_SUPPLIER));

	prores_dev->of_node = &prores_node;
	other_dev->of_node = &other_node;

	KUNIT_EXPECT_EQ(test, apple_dart_consumer_link_flags(prores_dev, prores_dart),
			(u32)(DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_SUPPLIER));
	KUNIT_EXPECT_EQ(test, apple_dart_consumer_link_flags(other_dev, other_dart),
			(u32)(DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_SUPPLIER |
			      DL_FLAG_RPM_ACTIVE));
	other_dart->isp_host = true;
	KUNIT_EXPECT_EQ(test, apple_dart_consumer_link_flags(other_dev, other_dart),
			(u32)DL_FLAG_PM_RUNTIME);
	other_dart->isp_host = false;

	scoped_guard(mutex, &iommu_probe_device_lock) {
		ret = apple_dart_configure_stream(prores_dev, prores_dart, &args);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (!ret) {
			iommu = apple_dart_probe_device(prores_dev);
			KUNIT_EXPECT_PTR_EQ(test, iommu, &prores_dart->iommu);
		}
		ret = apple_dart_configure_stream(other_dev, other_dart, &args);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (!ret) {
			iommu = apple_dart_probe_device(other_dev);
			KUNIT_EXPECT_PTR_EQ(test, iommu, &other_dart->iommu);
		}
	}

	/*
	 * ProRes omits DL_FLAG_RPM_ACTIVE so IOMMU probe does not pin its DART
	 * active, while non-RPM consumers keep DL_FLAG_RPM_ACTIVE.
	 */
	KUNIT_EXPECT_EQ(test, atomic_read(&prores_dart->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&other_dart->dev->power.usage_count), 1);

	/* Driver core supplier get/put around a failed probe returns usage to 0. */
	pm_runtime_get_suppliers(prores_dev);
	KUNIT_EXPECT_EQ(test, atomic_read(&prores_dart->dev->power.usage_count), 1);
	pm_runtime_put_suppliers(prores_dev);
	KUNIT_EXPECT_EQ(test, atomic_read(&prores_dart->dev->power.usage_count), 0);

	if (dev_iommu_priv_get(prores_dev))
		apple_dart_release_device(prores_dev);
	if (dev_iommu_priv_get(other_dev))
		apple_dart_release_device(other_dev);
	prores_dev->iommu = NULL;
	other_dev->iommu = NULL;
	prores_dev->of_node = NULL;
	other_dev->of_node = NULL;
	kunit_device_unregister(test, prores_dev);
	kunit_device_unregister(test, other_dev);
	KUNIT_EXPECT_EQ(test, atomic_read(&other_dart->dev->power.usage_count), 0);
	pm_runtime_disable(prores_dart->dev);
	pm_runtime_disable(other_dart->dev);
}

static void apple_dart_test_cio_owner(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_t8110(test, "apple-dart-cio");
	struct apple_dart_cio *state = NULL;
	struct device *nhi, *other;

	nhi = kunit_device_register(test, "apple-dart-nhi");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nhi);
	other = kunit_device_register(test, "apple-dart-other-nhi");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);

	/* No clock protection, no ownership. */
	KUNIT_EXPECT_EQ(test, apple_dart_cio_claim(nhi, dart, &state), -EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, apple_dart_cio_is_owner(nhi));

	dart->cio = devm_kzalloc(dart->dev, sizeof(*dart->cio), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->cio);
	dart->cio->dart = dart;
	KUNIT_ASSERT_EQ(test, apple_dart_cio_claim(nhi, dart, &state), 0);
	KUNIT_EXPECT_PTR_EQ(test, state, dart->cio);
	KUNIT_EXPECT_TRUE(test, apple_dart_cio_is_owner(nhi));
	KUNIT_EXPECT_EQ(test, apple_dart_cio_claim(other, dart, &state), -EBUSY);
	KUNIT_EXPECT_FALSE(test, apple_dart_cio_is_owner(other));

	/* Unplug drops the binding before the next NHI probes. */
	kunit_device_unregister(test, nhi);
	KUNIT_EXPECT_NULL(test, dart->cio->owner);
	KUNIT_ASSERT_EQ(test, apple_dart_cio_claim(other, dart, &state), 0);
	KUNIT_EXPECT_TRUE(test, apple_dart_cio_is_owner(other));
	kunit_device_unregister(test, other);
	pm_runtime_disable(dart->dev);
}

struct apple_dart_test_cio_gapf_ctx {
	u32 slice_val;
	bool fail_clear;
};

static int apple_dart_test_cio_gapf_read(void *context, unsigned int reg,
					 unsigned int *val)
{
	struct apple_dart_test_cio_gapf_ctx *ctx = context;

	*val = ctx->slice_val;
	return 0;
}

static int apple_dart_test_cio_gapf_write(void *context, unsigned int reg,
					  unsigned int val)
{
	struct apple_dart_test_cio_gapf_ctx *ctx = context;

	if (ctx->fail_clear && !(val & APPLE_PS_PROT_SLICE_ON))
		return -EIO;
	ctx->slice_val = val;
	return 0;
}

static void apple_dart_test_cio_regmap_exit(void *map)
{
	regmap_exit(map);
}

static void apple_dart_test_cio_off_capture_rollback(struct kunit *test)
{
	static const struct regmap_config cfg = {
		.reg_bits = 32,
		.val_bits = 32,
		.reg_stride = 4,
		.max_register = APPLE_PS_PROT_SLICE(APPLE_PS_PROT_SLICES - 1),
		.reg_read = apple_dart_test_cio_gapf_read,
		.reg_write = apple_dart_test_cio_gapf_write,
	};
	struct apple_dart_test_cio_gapf_ctx ctx = { .slice_val = 0x2 };
	struct apple_dart *dart = apple_dart_test_t8110(test, "apple-dart-cio-off");
	struct apple_dart_cio *s;
	struct regmap *gapf;
	struct device *owner;

	dev_set_drvdata(dart->dev, dart);
	dart->num_streams = 2;
	/* Admit a v2.3 DART with 1 port and 2 streams; error mask forces capture -EBUSY. */
	writel(0, dart->regs + 0x0);
	writel(1U << 16, dart->regs + 0x4);
	writel(0x203, dart->regs + 0x8);
	writel(2, dart->regs + 0xc);
	writel(1, dart->regs + DART_POWER_ERROR_MASK);

	gapf = regmap_init(NULL, NULL, &ctx, &cfg);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, gapf);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_cio_regmap_exit,
							gapf), 0);

	owner = kunit_device_register(test, "apple-dart-cio-off-owner");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, owner);

	s = devm_kzalloc(dart->dev, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dart = dart;
	s->gapf = gapf;
	s->slice = 42;
	dart->cio = s;
	KUNIT_ASSERT_EQ(test, apple_dart_cio_claim(owner, dart, &s), 0);

	/*
	 * PS_PROT starts off (0x2): off() raises BIT(4) before capture, and
	 * must drop BIT(4) back to 0x2 when capture fails instead of leaking it.
	 */
	KUNIT_ASSERT_EQ(test, apple_dart_cio_prepare_runtime(s), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_cio_off(s), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx.slice_val, 0x2U);
	KUNIT_EXPECT_FALSE(test, s->dead);
	KUNIT_EXPECT_FALSE(test, s->changed);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->sleep_closed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->commands_gated));
	KUNIT_EXPECT_EQ(test, apple_dart_cio_finish(s), 0);

	/* PS_PROT already on (0x12): capture failure leaves it untouched at 0x12. */
	ctx.slice_val = 0x12;
	KUNIT_ASSERT_EQ(test, apple_dart_cio_prepare_runtime(s), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_cio_off(s), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx.slice_val, 0x12U);
	KUNIT_EXPECT_FALSE(test, s->dead);
	KUNIT_EXPECT_EQ(test, apple_dart_cio_finish(s), 0);

	/* If releasing raised PS_PROT fails, keep the DART closed and mark dead. */
	ctx.slice_val = 0x2;
	ctx.fail_clear = true;
	KUNIT_ASSERT_EQ(test, apple_dart_cio_prepare_runtime(s), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_cio_off(s), -EBUSY);
	KUNIT_EXPECT_TRUE(test, s->dead);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->sleep_closed));
	KUNIT_EXPECT_EQ(test, apple_dart_cio_finish(s), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_cio_prepare_runtime(s), -EIO);

	kunit_device_unregister(test, owner);
	pm_runtime_disable(dart->dev);
}

#if IS_ENABLED(CONFIG_APPLE_DART_J713_DCP)
#define APPLE_DART_TEST_PS_SLICE 42

static void apple_dart_test_regmap_exit(void *map)
{
	regmap_exit(map);
}

/* An internal display DART with one live stream and a PS_PROT bank in RAM. */
static struct apple_dart *apple_dart_test_host_dart(struct kunit *test)
{
	static const struct regmap_config cfg = {
		.reg_bits = 32, .val_bits = 32, .reg_stride = 4,
		.max_register = APPLE_PS_PROT_SLICE(APPLE_PS_PROT_SLICES - 1),
	};
	static atomic_t instance = ATOMIC_INIT(0);
	struct apple_dart *dart;
	char name[40];
	void *bank;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	/* Device names must be unique: a test may set up several. */
	snprintf(name, sizeof(name), "apple-dart-host-power-%d", atomic_inc_return(&instance));
	dart->dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dev_set_drvdata(dart->dev, dart);
	/* Up to the exception registers at 0x4000, which a 0x0203 DART reads. */
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, APPLE_DART_TEST_REGS_SIZE,
							   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 2;
	dart->pgsize = SZ_16K;
	dart->version = 0x0203;
	dart->power_gated = true;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	spin_lock_init(&dart->pm_gate_lock);
	init_waitqueue_head(&dart->pm_wq);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	bank = kunit_kzalloc(test, APPLE_PS_PROT_SLICE(APPLE_PS_PROT_SLICES), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bank);
	dart->ps_prot = regmap_init_mmio(NULL, (__force void __iomem *)bank, &cfg);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->ps_prot);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_regmap_exit,
							dart->ps_prot), 0);
	dart->ps_prot_slice = APPLE_DART_TEST_PS_SLICE;
	regmap_write(dart->ps_prot, APPLE_PS_PROT_ENABLE, 1);
	regmap_write(dart->ps_prot, APPLE_PS_PROT_SLICE(APPLE_DART_TEST_PS_SLICE), 0x12);

	writel(1 << 16, dart->regs + DART_PARAMS2);	/* one port */
	writel(DART_T8110_TCR_TRANSLATE_ENABLE, dart->regs + DART_TCR(dart, 1));
	writel(dart->hw->ttbr_valid | 0x1234, dart->regs + DART_TTBR(dart, 1, 0));
	writel(DART_T8110_PROTECT_TTBR_TCR, dart->regs + DART_T8110_PROTECT);
	writel(DART_T8110_PROTECT_TTBR_TCR, dart->regs + DART_T8110_PROTECT_LOCK);
	return dart;
}

static u32 apple_dart_test_slice(struct apple_dart *dart)
{
	u32 value = 0;

	regmap_read(dart->ps_prot, APPLE_PS_PROT_SLICE(dart->ps_prot_slice), &value);
	return value;
}

/*
 * A CIO DART removed by its host, which then powers its domain down: the clock
 * protection a wake set is cleared, one that is off stays off.
 */
static void apple_dart_test_cio_release(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_host_dart(test);
	struct apple_dart_cio *s;

	/* No slice of its own to release. */
	apple_dart_cio_release(dart);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dart = dart;
	s->gapf = dart->ps_prot;
	s->slice = APPLE_DART_TEST_PS_SLICE;
	dart->cio = s;

	/* Off, as before the first sleep: left alone. */
	regmap_write(dart->ps_prot, APPLE_PS_PROT_SLICE(s->slice), 0x2);
	apple_dart_cio_release(dart);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x2U);

	/* On, as a wake leaves it. */
	KUNIT_ASSERT_EQ(test, apple_dart_cio_gapf(s, true), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);
	apple_dart_cio_release(dart);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x2U);
}

static void apple_dart_test_host_power_cycle(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_host_dart(test);

	KUNIT_ASSERT_EQ(test, apple_dart_host_power_off(dart), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->commands_gated));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), DART_T8110_TLB_CMD_POWERDOWN);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x2U);
	/* Its registers are not used until power-up. */
	KUNIT_EXPECT_FALSE(test, apple_dart_pm_get(dart));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_off(dart), -EALREADY);

	KUNIT_ASSERT_EQ(test, apple_dart_host_power_on(dart), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->commands_gated));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), DART_T8110_TLB_CMD_V2);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);
	KUNIT_EXPECT_TRUE(test, apple_dart_pm_get(dart));
	apple_dart_pm_put(dart);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), -EALREADY);
}

static void apple_dart_test_host_power_lost(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_host_dart(test);

	KUNIT_ASSERT_EQ(test, apple_dart_host_power_off(dart), 0);
	/* Power came back with a reset DART: not rebuilt, not used. */
	writel(0, dart->regs + DART_TTBR(dart, 1, 0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), -EIO);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_FALSE(test, apple_dart_pm_get(dart));
}

static void apple_dart_test_host_power_refused(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_host_dart(test);

	regmap_write(dart->ps_prot, APPLE_PS_PROT_LOCK, 1);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_off(dart), -EPERM);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), 0U);

	dart = apple_dart_test_host_dart(test);
	/* A stream that stays enabled: the flush and the slice are left alone. */
	writel(BIT(1), dart->regs + DART_T8110_ENABLE_STREAMS);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_off(dart), -EIO);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_DISABLE_STREAMS), BIT(1));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), 0U);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);

	/* An outstanding transaction that does not drain in time. */
	dart = apple_dart_test_host_dart(test);
	writel(1, dart->regs + DART_T8110_OUTSTANDING(0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_off(dart), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);

	/* A pending fault is not waited for. */
	dart = apple_dart_test_host_dart(test);
	writel(1, dart->regs + DART_T8110_EXCEPTION(0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_off(dart), -EIO);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), 0U);
	KUNIT_EXPECT_EQ(test, apple_dart_test_slice(dart), 0x12U);
}

/*
 * Power-up after a real sleep, with the values a J604 read (1.926 boot 57fd7070, 1.928 boot
 * ed446d35): the wake left SID6 TTBR0 0x03200000 (0x01200000 on 1.923 boot 87d1369e) where the
 * power-down state had 0. The internal display DART is TTBR/TCR protected and locked.
 */
static const u32 apple_dart_test_wake_ttbr[] = { 0x03200000, 0x01200000 };

struct apple_dart_test_sleep {
	u32 drop_offset;	/* a register write the DART does not take, 0 for none */
};

static void apple_dart_test_sleep_writel(struct apple_dart *dart, u32 value, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_dart_test_sleep *sleep = test ? test->priv : NULL;

	if (sleep && sleep->drop_offset && offset == sleep->drop_offset)
		return;
	/* DISABLE_STREAMS clears ENABLE_STREAMS bits, as the hardware does. */
	if (offset == DART_T8110_DISABLE_STREAMS)
		writel(readl(dart->regs + DART_T8110_ENABLE_STREAMS) & ~value,
		       dart->regs + DART_T8110_ENABLE_STREAMS);
	writel(value, dart->regs + offset);
}

static struct apple_dart *apple_dart_test_slept_dart(struct kunit *test, bool locked, u32 tcr6,
						     bool on6, u32 wake_ttbr6)
{
	struct apple_dart *dart = apple_dart_test_host_dart(test);
	struct apple_dart_test_sleep *sleep;

	sleep = kunit_kzalloc(test, sizeof(*sleep), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sleep);
	test->priv = sleep;
	kunit_activate_static_stub(test, apple_dart_writel, apple_dart_test_sleep_writel);
	dart->num_streams = 8;
	if (!locked) {
		writel(0, dart->regs + DART_T8110_PROTECT);
		writel(0, dart->regs + DART_T8110_PROTECT_LOCK);
	}
	writel(tcr6, dart->regs + DART_TCR(dart, 6));
	KUNIT_ASSERT_EQ(test, apple_dart_host_power_off(dart), 0);
	/* SID6 on at power-down with nothing in it. */
	if (on6)
		dart->off_streams |= BIT(6);
	/* The wake, as the J604 read it. */
	dart->host_off_slept = true;
	writel(wake_ttbr6, dart->regs + DART_TTBR(dart, 6, 0));
	return dart;
}

/* The J604 case: a TTBR without its valid bit is no loss, on or off, TCR 0 or not. */
static void apple_dart_test_host_power_slept_invalid_ttbr(struct kunit *test)
{
	unsigned int i, variant;

	for (i = 0; i < ARRAY_SIZE(apple_dart_test_wake_ttbr); i++) {
		for (variant = 0; variant < 4; variant++) {
			u32 tcr6 = variant & 1 ? DART_T8110_TCR_TRANSLATE_ENABLE : 0;
			bool on6 = variant & 2;
			struct apple_dart *dart;

			dart = apple_dart_test_slept_dart(test, true, tcr6, on6,
							  apple_dart_test_wake_ttbr[i]);
			KUNIT_EXPECT_EQ_MSG(test, apple_dart_host_power_on(dart), 0,
					    "TTBR0 %08x tcr %08x on %d",
					    apple_dart_test_wake_ttbr[i], tcr6, on6);
			KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
			/* Locked: nothing written. */
			KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 6, 0)),
					apple_dart_test_wake_ttbr[i]);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_ENABLE_STREAMS),
					on6 ? BIT(6) : 0U);
		}
	}
}

/* Unlocked, the saved state goes back, and a stream the wake turned on goes off. */
static void apple_dart_test_host_power_slept_write_back(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_slept_dart(test, false, 0, false, 0x03200000);

	writel(BIT(6), dart->regs + DART_T8110_ENABLE_STREAMS);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 6, 0)), 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_ENABLE_STREAMS), 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
}

/* A valid saved TTBR that comes back different: restored if the DART takes it, else lost. */
static void apple_dart_test_host_power_slept_valid_ttbr(struct kunit *test)
{
	const u32 saved = apple_dart_hw_t8110.ttbr_valid | 0x1234;
	const u32 other = apple_dart_hw_t8110.ttbr_valid | 0x5678;
	struct apple_dart_test_sleep *sleep;
	struct apple_dart *dart;

	dart = apple_dart_test_slept_dart(test, true, 0, false, 0);
	writel(other, dart->regs + DART_TTBR(dart, 1, 0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), -EIO);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 1, 0)), other);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));

	dart = apple_dart_test_slept_dart(test, false, 0, false, 0);
	writel(other, dart->regs + DART_TTBR(dart, 1, 0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 1, 0)), saved);

	dart = apple_dart_test_slept_dart(test, false, 0, false, 0);
	sleep = test->priv;
	sleep->drop_offset = DART_TTBR(dart, 1, 0);
	writel(other, dart->regs + DART_TTBR(dart, 1, 0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), -EIO);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
}

/*
 * A valid TTBR the wake gave a stream with no table of ours (J604 1.929 boot 4554d16a: SID6 TCR
 * 0x1 kept, TTBR0 0x01000000, saved 0): on the locked DART it is iBoot's and stays, not written;
 * on an unlocked one it is put back to the saved state. Either way the power-up goes on, unless
 * the stream was on at power-down on the locked DART: power-up would enable it through that
 * table.
 */
static void apple_dart_test_host_power_slept_foreign_valid(struct kunit *test)
{
	const u32 wake = apple_dart_hw_t8110.ttbr_valid | 0x01000000;
	struct apple_dart *dart;

	dart = apple_dart_test_slept_dart(test, true, DART_T8110_TCR_TRANSLATE_ENABLE, false,
					  wake);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 6, 0)), wake);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));

	dart = apple_dart_test_slept_dart(test, false, DART_T8110_TCR_TRANSLATE_ENABLE, false,
					  wake);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 6, 0)), 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));

	dart = apple_dart_test_slept_dart(test, true, DART_T8110_TCR_TRANSLATE_ENABLE, true, wake);
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), -EIO);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
}

/* Without a sleep an invalid TTBR that differs is no loss either (a valid one: host_power_lost). */
static void apple_dart_test_host_power_invalid_ttbr_no_sleep(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_host_dart(test);

	dart->num_streams = 8;
	KUNIT_ASSERT_EQ(test, apple_dart_host_power_off(dart), 0);
	writel(0x03200000, dart->regs + DART_TTBR(dart, 6, 0));
	KUNIT_EXPECT_EQ(test, apple_dart_host_power_on(dart), 0);
}

/*
 * Generic SID0 DMA while the DCP has the DART powered down: translations,
 * flushes and unmaps use the page tables only, and the power-up flushes.
 */
static void apple_dart_test_host_power_tables(struct kunit *test)
{
	const u64 iova = DCP_DART_ALIAS + 3 * DCP_DART_SLICE + 5 * DCP_DART_PAGE;
	const unsigned int root = (iova >> 25) & 2047, leaf = (iova >> 14) & 2047;
	const u64 pte = (0x12340000ULL >> 4) | 1 | (0xfffULL << 40);
	struct apple_dart *dart = apple_dart_test_host_dart(test);
	struct iommu_iotlb_gather gather;
	struct apple_dart_domain *domain;
	struct apple_dart_dcp *dcp;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	dcp->dart = dart;
	spin_lock_init(&dcp->lock);
	dcp->root = kunit_kzalloc(test, DCP_DART_ENTRIES * sizeof(u64), GFP_KERNEL);
	dcp->table[root] = kunit_kzalloc(test, DCP_DART_ENTRIES * sizeof(u64), GFP_KERNEL);
	dcp->expected[root] = kunit_kzalloc(test, DCP_DART_ENTRIES * sizeof(u64), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->root);
	KUNIT_ASSERT_NOT_NULL(test, dcp->table[root]);
	KUNIT_ASSERT_NOT_NULL(test, dcp->expected[root]);
	dcp->root[root] = 0x5670001;
	dcp->entry[root] = dcp->root[root];
	dcp->table[root][leaf] = pte;
	dcp->expected[root][leaf] = pte;
	dart->frontend[0] = dcp;
	domain->dcp = dcp;

	KUNIT_ASSERT_EQ(test, apple_dart_host_power_off(dart), 0);
	writel(0, dart->regs + DART_T8110_TLB_CMD);	/* Any later command shows here. */

	KUNIT_EXPECT_EQ(test, apple_dart_dcp_translate(dcp, iova + 0x123),
			dcp_dart_pte_phys(pte) | 0x123);
	KUNIT_EXPECT_EQ(test, apple_dart_dcp_domain_flush(domain), 0);
	iommu_iotlb_gather_init(&gather);
	KUNIT_EXPECT_EQ(test, apple_dart_dcp_unmap(dcp, iova, DCP_DART_PAGE, 1, &gather),
			(size_t)DCP_DART_PAGE);
	KUNIT_EXPECT_EQ(test, dcp->table[root][leaf], 0ULL);
	KUNIT_EXPECT_EQ(test, dcp->expected[root][leaf], 0ULL);
	KUNIT_EXPECT_EQ(test, apple_dart_dcp_translate(dcp, iova), (phys_addr_t)0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->failed));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), 0U);

	KUNIT_ASSERT_EQ(test, apple_dart_host_power_on(dart), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), DART_T8110_TLB_CMD_V2);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
}
#endif

static void apple_dart_test_cache_coherency(struct kunit *test)
{
	struct apple_dart_master_cfg cfg = {};
	struct apple_dart *primary, *secondary;
	struct apple_dart_dcp *dummy_dcp;
	struct device *dev;

	dev = kunit_device_register(test, "apple-dart-coherency-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->iommu);

	primary = kunit_kzalloc(test, sizeof(*primary), GFP_KERNEL);
	secondary = kunit_kzalloc(test, sizeof(*secondary), GFP_KERNEL);
	dummy_dcp = kunit_kzalloc(test, sizeof(*dummy_dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, primary);
	KUNIT_ASSERT_NOT_NULL(test, secondary);
	KUNIT_ASSERT_NOT_NULL(test, dummy_dcp);
	primary->pgsize = PAGE_SIZE;
	secondary->pgsize = PAGE_SIZE;

	dev_assign_dma_coherent(dev, true);

	/* Missing or empty master config cannot advertise cache coherency. */
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	dev->iommu->priv = &cfg;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));

	/* Coherent device behind ordinary unlocked DARTs (including per_stream/tunneled). */
	cfg.stream_maps[0].dart = primary;
	cfg.stream_maps[1].dart = secondary;
	KUNIT_EXPECT_TRUE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	primary->per_stream = true;
	secondary->tunneled = true;
	KUNIT_EXPECT_TRUE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_capable(dev, IOMMU_CAP_ENFORCE_CACHE_COHERENCY));

	/* Non-coherent devices must never advertise cache coherency. */
	dev_assign_dma_coherent(dev, false);
	if (!dev_is_dma_coherent(dev))
		KUNIT_EXPECT_FALSE(test,
				   apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	dev_assign_dma_coherent(dev, true);

	/* Any ineligible DART in a multi-DART stream map must reject the device. */
	secondary->pgsize = PAGE_SIZE * 2;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->pgsize = PAGE_SIZE;

	secondary->locked = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->locked = false;

	secondary->managed_sids = BIT(1) | BIT(2);
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->managed_sids = 0;

	secondary->retained = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->retained = false;

	secondary->retained_mtp = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->retained_mtp = false;

	secondary->live_mtp = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->live_mtp = false;

	secondary->cold_ane = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->cold_ane = false;

	secondary->isp_host = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->isp_host = false;

	secondary->preserve_display = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->preserve_display = false;

	secondary->v27_provider = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->v27_provider = false;

	secondary->dcp = dummy_dcp;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->dcp = NULL;

	secondary->frontend[0] = dummy_dcp;
	KUNIT_EXPECT_FALSE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	secondary->frontend[0] = NULL;

	KUNIT_EXPECT_TRUE(test, apple_dart_capable(dev, IOMMU_CAP_CACHE_COHERENCY));
	dev->iommu = NULL;
}

/*
 * Unmap retirement. Each source of a failed flush leaves the domain refusing
 * mappings. A DART that can be reached has the domain's streams stopped; one
 * that cannot, or whose streams do not stop, is stuck.
 */
struct apple_dart_test_retire {
	struct apple_dart *stuck;
	int err;
	unsigned int calls;
};

static void apple_dart_test_stuck(struct apple_dart *dart, int err)
{
	struct apple_dart_test_retire *retire = kunit_get_current_test()->priv;

	retire->stuck = dart;
	retire->err = err;
	retire->calls++;
}

static int apple_dart_test_tlb_timeout(struct apple_dart_stream_map *stream_map)
{
	return -ETIMEDOUT;
}

static int apple_dart_test_fw_invalidate_failure(struct apple_dart_stream_map *stream_map,
						 u64 lo, u64 hi)
{
	return -EIO;
}

/* Writes reach everything but the TCRs, as on a DART that does not take them. */
static void apple_dart_test_keep_tcr(struct apple_dart *dart, u32 value, u32 offset)
{
	if (offset >= DART_TCR(dart, 0) && offset <= DART_TCR(dart, dart->num_streams - 1))
		return;
	writel(value, dart->regs + offset);
}

/* A T8110 DART whose streams 0 and 1 translate for a strict domain. */
static struct apple_dart_domain *
apple_dart_test_retire_domain(struct kunit *test, struct apple_dart_test_retire *retire,
			      struct apple_dart **dartp)
{
	struct apple_dart_domain *domain;
	struct apple_dart *dart;
	struct io_pgtable *iop;
	int sid;

	dart = apple_dart_test_t8110(test, "apple-dart-retire");
	dart->num_streams = 2;
	dart->pgsize = SZ_16K;
	dev_set_drvdata(dart->dev, dart);
	for (sid = 0; sid < 2; sid++)
		writel(dart->hw->tcr_enabled, dart->regs + DART_TCR(dart, sid));

	iop = kunit_kzalloc(test, sizeof(*iop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, iop);
	iop->cfg.apple_dart_cfg.n_ttbrs = 1;
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	domain->pgtbl_ops = &iop->ops;
	domain->domain.type = IOMMU_DOMAIN_DMA;
	domain->stream_maps[0].dart = dart;
	atomic_long_set(&domain->stream_maps[0].sidmap[0], BIT(0) | BIT(1));

	test->priv = retire;
	kunit_activate_static_stub(test, apple_dart_retire_stuck, apple_dart_test_stuck);
	*dartp = dart;
	return domain;
}

/* An unmap of the domain's first 16 KiB: the pages are freed after this. */
static void apple_dart_test_unmap_sync(struct apple_dart_domain *domain)
{
	struct iommu_iotlb_gather gather = { .start = 0, .end = SZ_16K - 1 };

	apple_dart_iotlb_sync(&domain->domain, &gather);
}

static int apple_dart_test_map(struct apple_dart_domain *domain)
{
	size_t mapped = 0;

	return apple_dart_map_pages_unguarded(&domain->domain, 0, 0x10000, SZ_16K, 1,
					      IOMMU_READ | IOMMU_WRITE, GFP_KERNEL, &mapped);
}

/* The domain's streams were stopped, and it takes no mapping any more. */
static void apple_dart_test_expect_fenced(struct kunit *test, struct apple_dart_domain *domain,
					  struct apple_dart *dart,
					  struct apple_dart_test_retire *retire)
{
	KUNIT_EXPECT_EQ(test, retire->calls, 0U);
	KUNIT_EXPECT_TRUE(test, domain->retire_failed);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), dart->hw->tcr_disabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 1)), dart->hw->tcr_disabled);
	KUNIT_EXPECT_EQ(test, apple_dart_test_map(domain), -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
}

/* A hardware TLB invalidate that times out */
static void apple_dart_test_retire_tlb_timeout(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_hw hw = apple_dart_hw_t8110;
	struct apple_dart_domain *domain;
	struct apple_dart *dart;

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	hw.invalidate_tlb = apple_dart_test_tlb_timeout;
	dart->hw = &hw;
	apple_dart_test_unmap_sync(domain);
	apple_dart_test_expect_fenced(test, domain, dart, &retire);
	pm_runtime_disable(dart->dev);
}

/* A firmware-coordinated range invalidate that fails */
static void apple_dart_test_retire_fw_invalidate(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_domain *domain;
	struct apple_dart *dart;

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	dart->fw_mirror = true;
	kunit_activate_static_stub(test, apple_dart_fw_invalidate,
				   apple_dart_test_fw_invalidate_failure);
	apple_dart_test_unmap_sync(domain);
	apple_dart_test_expect_fenced(test, domain, dart, &retire);
	pm_runtime_disable(dart->dev);
}

/*
 * A locked root that cannot be published: live, the streams are stopped; dark,
 * the tables its power-up walks still map the pages, and the DART is stuck.
 */
static void apple_dart_test_retire_publish(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_domain *domain;
	struct apple_dart *dart;
	struct io_pgtable *iop;
	u64 live[] = { 0x1001, 0, 0, 0 };
	u64 owned[ARRAY_SIZE(live)] = {};
	u64 ours[] = { 0x3001, 0, 0, 0 };

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	iop = io_pgtable_ops_to_pgtable(domain->pgtbl_ops);
	iop->cfg.apple_dart_cfg.ttbr[0] = ours;
	dart->locked = true;
	dart->pgsize = sizeof(live);
	dart->locked_ttbr[0][0] = live;
	dart->locked_owned[0][0] = owned;

	apple_dart_test_unmap_sync(domain);
	apple_dart_test_expect_fenced(test, domain, dart, &retire);
	KUNIT_EXPECT_EQ(test, live[0], 0x1001ULL);

	domain->retire_failed = false;
	dart->display_dark = true;
	apple_dart_test_unmap_sync(domain);
	KUNIT_EXPECT_EQ(test, retire.calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, retire.stuck, dart);
	KUNIT_EXPECT_EQ(test, retire.err, -EBUSY);
	KUNIT_EXPECT_TRUE(test, domain->retire_failed);
	pm_runtime_disable(dart->dev);
}

/* A DART runtime PM cannot resume: its registers are not touched, and it is stuck. */
static void apple_dart_test_retire_pm(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_domain *domain;
	struct apple_dart *dart;

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	scoped_guard(spinlock_irqsave, &dart->dev->power.lock)
		dart->dev->power.runtime_error = -EIO;
	apple_dart_test_unmap_sync(domain);
	KUNIT_EXPECT_EQ(test, retire.calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, retire.stuck, dart);
	KUNIT_EXPECT_LT(test, retire.err, 0);
	KUNIT_EXPECT_TRUE(test, domain->retire_failed);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, apple_dart_test_map(domain), -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, pm_runtime_set_active(dart->dev), 0);
	pm_runtime_disable(dart->dev);
}

/* Streams that do not take the disable: the DART is stuck. */
static void apple_dart_test_retire_unfenced(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_hw hw = apple_dart_hw_t8110;
	struct apple_dart_domain *domain;
	struct apple_dart *dart;

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	hw.invalidate_tlb = apple_dart_test_tlb_timeout;
	dart->hw = &hw;
	kunit_activate_static_stub(test, apple_dart_writel, apple_dart_test_keep_tcr);
	apple_dart_test_unmap_sync(domain);
	KUNIT_EXPECT_EQ(test, retire.calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, retire.stuck, dart);
	KUNIT_EXPECT_EQ(test, retire.err, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, domain->retire_failed);
	pm_runtime_disable(dart->dev);
}

/*
 * Gated commands: the sleep list stopped the streams and flushed the TLB, so
 * nothing fails, and the DART is not touched. A working flush changes
 * nothing either.
 */
static void apple_dart_test_retire_gated_and_clean(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_domain *domain;
	struct apple_dart *dart;

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	apple_dart_quiesce_commands(dart->dev);
	apple_dart_test_unmap_sync(domain);
	KUNIT_EXPECT_EQ(test, retire.calls, 0U);
	KUNIT_EXPECT_FALSE(test, domain->retire_failed);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), dart->hw->tcr_enabled);

	KUNIT_EXPECT_EQ(test, apple_dart_resume_commands(dart->dev), 0);
	apple_dart_test_unmap_sync(domain);
	KUNIT_EXPECT_EQ(test, retire.calls, 0U);
	KUNIT_EXPECT_FALSE(test, domain->retire_failed);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 1)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
	pm_runtime_disable(dart->dev);
}

/*
 * A full flush retires the queued unmaps of a flush-queue domain only: there a
 * failure stops the streams; in a strict domain it does not.
 */
static void apple_dart_test_retire_flush_queue(struct kunit *test)
{
	struct apple_dart_test_retire retire = {};
	struct apple_dart_hw hw = apple_dart_hw_t8110;
	struct apple_dart_domain *domain;
	struct apple_dart *dart;

	domain = apple_dart_test_retire_domain(test, &retire, &dart);
	hw.invalidate_tlb = apple_dart_test_tlb_timeout;
	dart->hw = &hw;
	apple_dart_flush_iotlb_all(&domain->domain);
	KUNIT_EXPECT_FALSE(test, domain->retire_failed);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), dart->hw->tcr_enabled);

	domain->domain.type = IOMMU_DOMAIN_DMA_FQ;
	apple_dart_flush_iotlb_all(&domain->domain);
	apple_dart_test_expect_fenced(test, domain, dart, &retire);
	pm_runtime_disable(dart->dev);
}

enum {
	APPLE_DART_TEST_DARK,
	APPLE_DART_TEST_PM_FAIL,
	APPLE_DART_TEST_CLOSED,
	APPLE_DART_TEST_LIVE,
	APPLE_DART_TEST_WRITERS,
};

struct apple_dart_test_writers {
	unsigned int flushes;
	int ret;
};

/* A live flush runs with its gate, its display count and its power all held. */
static int apple_dart_test_held_flush(struct apple_dart_stream_map *stream_map)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_dart_test_writers *w = test->priv;
	struct apple_dart *dart = stream_map->dart;

	KUNIT_EXPECT_EQ(test, dart->display_writers, 1U);
	KUNIT_EXPECT_EQ(test, dart->sleep_writers, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 1);
	w->flushes++;
	return w->ret;
}

static void apple_dart_test_no_writers(struct kunit *test, struct apple_dart *dart)
{
	KUNIT_EXPECT_EQ(test, dart->display_writers, 0U);
	KUNIT_EXPECT_EQ(test, dart->display_dark_writers, 0U);
	KUNIT_EXPECT_EQ(test, dart->sleep_writers, 0U);
	KUNIT_EXPECT_EQ(test, dart->cio->closed_writers, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);
}

/*
 * One domain whose DARTs leave the flush by each of its exits: dark, not
 * resumed, closed for a power cycle, and live. Whatever their order, the first
 * error and the first stuck DART are the ones kept, only the live DART is
 * touched, and every reference is dropped.
 */
static void apple_dart_test_flush_writer_exits(struct kunit *test)
{
	static const char * const names[] = {
		"apple-dart-exit-dark", "apple-dart-exit-pm",
		"apple-dart-exit-closed", "apple-dart-exit-live",
	};
	struct apple_dart_test_writers w = { .ret = -ETIMEDOUT };
	struct apple_dart *darts[APPLE_DART_TEST_WRITERS];
	struct apple_dart_hw hw = apple_dart_hw_t8110;
	struct apple_dart_retire retire;
	struct apple_dart_domain *domain;
	u64 live[] = { 0x1001, 0, 0, 0 };
	u64 owned[ARRAY_SIZE(live)] = {};
	u64 ours[] = { 0x3001, 0, 0, 0 };
	int errs[APPLE_DART_TEST_WRITERS];
	struct io_pgtable *iop;
	u32 sentinel = 0x40;
	int i, first;

	hw.invalidate_tlb = apple_dart_test_held_flush;
	for (i = 0; i < APPLE_DART_TEST_WRITERS; i++) {
		darts[i] = apple_dart_test_t8110(test, names[i]);
		darts[i]->hw = &hw;
		darts[i]->pgsize = SZ_16K;
		darts[i]->cio = kunit_kzalloc(test, sizeof(*darts[i]->cio), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, darts[i]->cio);
		darts[i]->cio->dart = darts[i];
		darts[i]->cio->owner = darts[i]->dev;
		writel(sentinel, darts[i]->regs + DART_T8110_TLB_CMD);
	}
	darts[APPLE_DART_TEST_DARK]->display_dark = true;
	darts[APPLE_DART_TEST_CLOSED]->sleep_closed = true;
	/* Both publish to memory only, into a root slot firmware holds: that fails. */
	for (i = APPLE_DART_TEST_DARK; i <= APPLE_DART_TEST_CLOSED; i += 2) {
		darts[i]->locked = true;
		darts[i]->pgsize = sizeof(live);
		darts[i]->locked_ttbr[0][0] = live;
		darts[i]->locked_owned[0][0] = owned;
	}
	scoped_guard(spinlock_irqsave, &darts[APPLE_DART_TEST_PM_FAIL]->dev->power.lock)
		darts[APPLE_DART_TEST_PM_FAIL]->dev->power.runtime_error = -EIO;

	errs[APPLE_DART_TEST_DARK] = -EBUSY;
	errs[APPLE_DART_TEST_PM_FAIL] =
		pm_runtime_resume_and_get(darts[APPLE_DART_TEST_PM_FAIL]->dev);
	KUNIT_ASSERT_LT(test, errs[APPLE_DART_TEST_PM_FAIL], 0);
	KUNIT_ASSERT_NE(test, errs[APPLE_DART_TEST_PM_FAIL], -EBUSY);
	errs[APPLE_DART_TEST_CLOSED] = -EBUSY;
	errs[APPLE_DART_TEST_LIVE] = w.ret;

	iop = kunit_kzalloc(test, sizeof(*iop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, iop);
	iop->cfg.apple_dart_cfg.n_ttbrs = 1;
	iop->cfg.apple_dart_cfg.ttbr[0] = ours;
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	domain->pgtbl_ops = &iop->ops;
	test->priv = &w;

	for (first = 0; first < APPLE_DART_TEST_WRITERS; first++) {
		struct apple_dart *stuck = darts[first];

		/* The live DART's streams stop, so the one after it is the first stuck. */
		if (first == APPLE_DART_TEST_LIVE)
			stuck = darts[(first + 1) % APPLE_DART_TEST_WRITERS];
		for (i = 0; i < APPLE_DART_TEST_WRITERS; i++) {
			domain->stream_maps[i].dart = darts[(first + i) % APPLE_DART_TEST_WRITERS];
			atomic_long_set(&domain->stream_maps[i].sidmap[0], 1);
		}
		darts[APPLE_DART_TEST_DARK]->display_tlb_stale = false;
		darts[APPLE_DART_TEST_CLOSED]->cio->tlb_stale = false;
		retire = (struct apple_dart_retire){};
		w.flushes = 0;

		KUNIT_EXPECT_EQ(test, apple_dart_domain_flush_tlb_range(domain, false, 0, 0,
									&retire, false),
				errs[first]);
		KUNIT_EXPECT_EQ(test, retire.err, errs[first]);
		KUNIT_EXPECT_PTR_EQ(test, retire.stuck, stuck);
		KUNIT_EXPECT_EQ(test, w.flushes, 1U);
		/* The two that were not flushed owe a flush when they come back. */
		KUNIT_EXPECT_TRUE(test, darts[APPLE_DART_TEST_DARK]->display_tlb_stale);
		KUNIT_EXPECT_TRUE(test, darts[APPLE_DART_TEST_CLOSED]->cio->tlb_stale);
		for (i = 0; i < APPLE_DART_TEST_WRITERS; i++) {
			KUNIT_EXPECT_EQ(test, readl(darts[i]->regs + DART_T8110_TLB_CMD),
					sentinel);
			apple_dart_test_no_writers(test, darts[i]);
		}
	}

	/* Nothing fails: the same exits, no error and nothing stuck. */
	darts[APPLE_DART_TEST_DARK]->locked = false;
	darts[APPLE_DART_TEST_CLOSED]->locked = false;
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(darts[APPLE_DART_TEST_PM_FAIL]->dev), 0);
	retire = (struct apple_dart_retire){};
	w = (struct apple_dart_test_writers){};
	KUNIT_EXPECT_EQ(test, apple_dart_domain_flush_tlb_range(domain, false, 0, 0, &retire,
								false), 0);
	KUNIT_EXPECT_EQ(test, retire.err, 0);
	KUNIT_EXPECT_PTR_EQ(test, retire.stuck, NULL);
	KUNIT_EXPECT_EQ(test, w.flushes, 2U);
	for (i = 0; i < APPLE_DART_TEST_WRITERS; i++) {
		apple_dart_test_no_writers(test, darts[i]);
		pm_runtime_disable(darts[i]->dev);
	}
}

/*
 * The J313 encoder CPU DART's filter as its loader programs it: TEXT at its physical
 * address (control 0x11) and the window into the DART (0x33). After a deep sleep the
 * ranges read back unchanged and the control words as 0x10 and 0x30.
 */
static const struct apple_dart_dapf_entry apple_dart_test_m1_dapf[] = {
	{ .ctrl = 0x11, .r4 = 1, .start = 0x800a20000ULL, .end = 0x800b33ffcULL },
	{ .ctrl = 0x33, .r4 = 1, .start = 0xf00000000ULL, .end = 0xffffffffcULL },
};

static void apple_dart_test_dapf_t8020_used(struct kunit *test)
{
	struct apple_dart_dapf_entry e[DART_T8020_DAPF_ENTRIES] = {};

	KUNIT_EXPECT_EQ(test, apple_dart_dapf_t8020_used(e, ARRAY_SIZE(e)), 0U);
	memcpy(e, apple_dart_test_m1_dapf, sizeof(apple_dart_test_m1_dapf));
	KUNIT_EXPECT_EQ(test, apple_dart_dapf_t8020_used(e, ARRAY_SIZE(e)), 2U);
	/* A sleep's leftovers: ranges without enable bits keep nothing. */
	e[0].ctrl = 0x10;
	e[1].ctrl = 0x30;
	KUNIT_EXPECT_EQ(test, apple_dart_dapf_t8020_used(e, ARRAY_SIZE(e)), 0U);
	/* A hole before the last enabled entry is kept, so slots stay where they were. */
	e[3] = apple_dart_test_m1_dapf[1];
	KUNIT_EXPECT_EQ(test, apple_dart_dapf_t8020_used(e, ARRAY_SIZE(e)), 4U);
}

static void apple_dart_test_dapf_t8020_same(struct kunit *test)
{
	struct apple_dart_dapf_entry live[2];

	memcpy(live, apple_dart_test_m1_dapf, sizeof(live));
	KUNIT_EXPECT_TRUE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
	/* Ends whose low two bits read back set are the same end. */
	live[0].end |= 3;
	KUNIT_EXPECT_TRUE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
	/* Control bits above the low byte do not read back. */
	live[1].ctrl |= 0x100;
	KUNIT_EXPECT_TRUE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
	/* After a sleep: the same ranges, the enable bits gone. Not the same filter. */
	live[0].ctrl = 0x10;
	KUNIT_EXPECT_FALSE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
	memcpy(live, apple_dart_test_m1_dapf, sizeof(live));
	live[1].start = 0;
	KUNIT_EXPECT_FALSE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
	memcpy(live, apple_dart_test_m1_dapf, sizeof(live));
	live[0].r4 = 0;
	KUNIT_EXPECT_FALSE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
}

/* The write-back on a memory-backed filter window, as a sleep leaves it. */
static void apple_dart_test_dapf_t8020_replay(struct kunit *test)
{
	struct apple_dart_dapf_entry live[2];
	struct apple_dart *dart;
	u8 *win;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	win = kunit_kzalloc(test, DART_T8020_DAPF_ENTRIES * DART_DAPF_STRIDE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	KUNIT_ASSERT_NOT_NULL(test, win);
	dart->dev = kunit_device_register(test, "apple-dart-dapf-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dart->dapf = (__force void __iomem *)win;

	for (unsigned int i = 0; i < 2; i++) {
		u8 *entry = win + i * DART_DAPF_STRIDE;

		put_unaligned_le32(apple_dart_test_m1_dapf[i].ctrl & 0xf0, entry + 0x00);
		put_unaligned_le32(apple_dart_test_m1_dapf[i].r4, entry + 0x04);
		put_unaligned_le64(apple_dart_test_m1_dapf[i].start, entry + 0x08);
		put_unaligned_le64(apple_dart_test_m1_dapf[i].end, entry + 0x10);
	}
	/* Nothing kept: the filter stays as it is. */
	apple_dart_dapf_replay(dart, false);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(win), 0x10U);

	dart->dapf_saved = kunit_kzalloc(test, sizeof(apple_dart_test_m1_dapf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->dapf_saved);
	memcpy(dart->dapf_saved, apple_dart_test_m1_dapf, sizeof(apple_dart_test_m1_dapf));
	dart->dapf_saved_count = ARRAY_SIZE(apple_dart_test_m1_dapf);
	apple_dart_dapf_replay(dart, false);
	apple_dart_dapf_t8020_read(dart, live, 2);
	KUNIT_EXPECT_TRUE(test, apple_dart_dapf_t8020_same(apple_dart_test_m1_dapf, live, 2));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(win), 0x11U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(win + DART_DAPF_STRIDE), 0x33U);

	/*
	 * An intact filter is left alone. Control bits above the low byte are not compared,
	 * so a write would show as them gone.
	 */
	put_unaligned_le32(0x111, win);
	apple_dart_dapf_replay(dart, false);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(win), 0x111U);
	/* Unless asked to always write it. */
	apple_dart_dapf_replay(dart, true);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(win), 0x11U);
}

/* A zeroed 16 KiB page marked reserved, as the firmware's tables are. */
static void apple_dart_test_free_reserved(void *data)
{
	struct page *page = data;

	ClearPageReserved(page);
	__free_pages(page, get_order(SZ_16K));
}

static u64 *apple_dart_test_reserved_table(struct kunit *test)
{
	struct page *page = alloc_pages(GFP_KERNEL | __GFP_ZERO, get_order(SZ_16K));

	KUNIT_ASSERT_NOT_NULL(test, page);
	SetPageReserved(page);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_free_reserved, page),
			0);
	return page_address(page);
}

/*
 * fw_mirror from the DART's own state: a T8132 DART its handed-over internal
 * DCP names mirrors when locked without reserved tables and not borrowed; any
 * other locked T8132 DART (the PMP's) keeps the retained-root path.
 */
static void apple_dart_test_t8132_fw_mirror_selection(struct kunit *test)
{
	/* struct apple_dart is larger than a kernel stack: allocate it. */
	struct apple_dart *dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->locked = true;
	KUNIT_EXPECT_TRUE(test, apple_dart_selects_fw_mirror(dart, NULL, true));
	/* A locked T8132 DART no display processor names: the PMP's. */
	KUNIT_EXPECT_FALSE(test, apple_dart_selects_fw_mirror(dart, NULL, false));

	dart->locked = false;
	KUNIT_EXPECT_FALSE(test, apple_dart_selects_fw_mirror(dart, NULL, true));
	dart->locked = true;
	dart->fw_handoff = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_selects_fw_mirror(dart, NULL, true));
	dart->fw_handoff = false;
	dart->preserve_display = true;
	KUNIT_EXPECT_FALSE(test, apple_dart_selects_fw_mirror(dart, NULL, true));
}

/*
 * Per-DCP handoff classification for T8132 display DARTs: keyed on the owning
 * DCP node's own properties (apple,clock-ids, apple,t8132-dcp-firmware-ready,
 * apple,t8132-dcpext-firmware-ready, apple,dcp-index, and the 26.6.2 fallback
 * when the internal marker is absent), never on MMIO addresses or board checks.
 */
static void apple_dart_test_t8132_dcp_handoff(struct kunit *test)
{
	static const char dcp_compat[] = "apple,t8132-dcp";
	static const char ext_compat[] = "apple,t8132-dcpext";
	static const char status_ok[] = "okay";
	static const char status_dis[] = "disabled";
	__be32 fw_26_5_1[] = { cpu_to_be32(26), cpu_to_be32(5), cpu_to_be32(1) };
	__be32 fw_26_6_2[] = { cpu_to_be32(26), cpu_to_be32(6), cpu_to_be32(2) };
	__be32 fw_27_2[] = { cpu_to_be32(27), cpu_to_be32(2), 0 };
	__be32 ready_1 = cpu_to_be32(1);
	__be32 ready_0 = cpu_to_be32(0);
	__be32 clk_ids[] = { cpu_to_be32(1), cpu_to_be32(2) };
	__be32 idx_0 = cpu_to_be32(0);
	__be32 idx_1 = cpu_to_be32(1);
	__be32 idx_2 = cpu_to_be32(2);
	__be32 idx_3 = cpu_to_be32(3);
	struct property prop_compat = { .name = "compatible" };
	struct property prop_status = { .name = "status" };
	struct property prop_fw = { .name = "apple,firmware-version" };
	struct property prop_ready = { .name = "apple,t8132-dcp-firmware-ready" };
	struct property prop_clocks = { .name = "apple,clock-ids",
					.length = sizeof(clk_ids),
					.value = clk_ids };
	struct property prop_idx = { .name = "apple,dcp-index",
				     .length = sizeof(idx_1) };
	struct device_node np = {};

	/* Non-DCP DARTs are unaffected. */
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_NONE, NULL),
			APPLE_DART_T8132_DCP_MODE_NONE);

	/* Internal DCP: explicit ready=1 without clocks -> borrowed M4 path. */
	prop_compat.value = (void *)dcp_compat;
	prop_compat.length = sizeof(dcp_compat);
	prop_status.value = (void *)status_ok;
	prop_status.length = sizeof(status_ok);
	prop_fw.value = fw_26_6_2;
	prop_fw.length = sizeof(fw_26_6_2);
	prop_ready.name = "apple,t8132-dcp-firmware-ready";
	prop_ready.value = &ready_1;
	prop_ready.length = sizeof(ready_1);
	prop_compat.next = &prop_status;
	prop_status.next = &prop_fw;
	prop_fw.next = &prop_ready;
	prop_ready.next = NULL;
	np.properties = &prop_compat;

	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_M4_BORROWED);
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_DISP, &np),
			APPLE_DART_T8132_DCP_MODE_M4_BORROWED);
	KUNIT_EXPECT_TRUE(test, apple_dart_dcp_firmware(&np));

	/* Internal DCP: explicit ready=0 refuses even with 26.6.2 firmware. */
	prop_ready.value = &ready_0;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));

	/*
	 * Internal DCP: clockless non-26.6.2 firmware (e.g. 26.5.1 or 27.2)
	 * with ready=1 must still be refused so it never enters the borrowed
	 * 26.6.2 DART path that iomfb_m4_init() rejects.
	 */
	prop_ready.value = &ready_1;
	prop_fw.value = fw_26_5_1;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_DISP, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));
	prop_fw.value = fw_27_2;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));
	prop_fw.value = fw_26_6_2;

	/* Internal DCP: absent marker falls back to 26.6.2 (older loader). */
	prop_fw.next = NULL;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_M4_BORROWED);
	KUNIT_EXPECT_TRUE(test, apple_dart_dcp_firmware(&np));

	/* Internal DCP: absent marker with 27.2 and no clocks is refused. */
	prop_fw.value = fw_27_2;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));

	/* Internal DCP: v27 clocks with ready=1 (Aura #562) selects fw_mirror. */
	prop_ready.value = &ready_1;
	prop_fw.next = &prop_ready;
	prop_ready.next = &prop_clocks;
	prop_clocks.next = NULL;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_V27_MIRROR);
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_DISP, &np),
			APPLE_DART_T8132_DCP_MODE_V27_MIRROR);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));

	/* Internal DCP: v27 clocks without marker (older loader) selects fw_mirror. */
	prop_fw.next = &prop_clocks;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_V27_MIRROR);

	/* Internal DCP: v27 clocks with explicit ready=0 is refused. */
	prop_ready.value = &ready_0;
	prop_fw.next = &prop_ready;
	prop_ready.next = &prop_clocks;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);

	/* Disabled internal DCP is always refused. */
	prop_ready.value = &ready_1;
	prop_status.value = (void *)status_dis;
	prop_status.length = sizeof(status_dis);
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_INT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);

	/* External DCP: dcpext-firmware-ready=1 without clocks -> borrowed M4 path. */
	prop_compat.value = (void *)ext_compat;
	prop_compat.length = sizeof(ext_compat);
	prop_status.value = (void *)status_ok;
	prop_status.length = sizeof(status_ok);
	prop_fw.value = fw_26_6_2;
	prop_ready.name = "apple,t8132-dcpext-firmware-ready";
	prop_ready.value = &ready_1;
	prop_fw.next = &prop_ready;
	prop_ready.next = &prop_idx;
	prop_idx.next = NULL;
	prop_idx.value = &idx_1;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_M4_BORROWED);
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_DISP, &np),
			APPLE_DART_T8132_DCP_MODE_M4_BORROWED);
	KUNIT_EXPECT_TRUE(test, apple_dart_dcp_firmware(&np));
	KUNIT_EXPECT_PTR_EQ(test, apple_dart_t8132_ext_instance(&np), &dcp_adt_external[0]);

	prop_idx.value = &idx_2;
	KUNIT_EXPECT_PTR_EQ(test, apple_dart_t8132_ext_instance(&np), &dcp_adt_external[1]);
	prop_idx.value = &idx_0;
	KUNIT_EXPECT_NULL(test, apple_dart_t8132_ext_instance(&np));
	prop_idx.value = &idx_3;
	KUNIT_EXPECT_NULL(test, apple_dart_t8132_ext_instance(&np));

	/* External DCP: clockless 26.5.1 with ready=1 is refused. */
	prop_fw.value = fw_26_5_1;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_DISP, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));
	prop_fw.value = fw_26_6_2;

	/* External DCP: missing or zero marker is refused even on 26.6.2. */
	prop_ready.value = &ready_0;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);
	prop_fw.next = NULL;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_REFUSED);

	/* External DCP: v27 clocks select fw_mirror even if ready=1 is present. */
	prop_ready.value = &ready_1;
	prop_fw.next = &prop_ready;
	prop_ready.next = &prop_clocks;
	prop_clocks.next = NULL;
	KUNIT_EXPECT_EQ(test,
			apple_dart_classify_t8132_dcp(APPLE_DART_T8132_DCP_EXT_FW, &np),
			APPLE_DART_T8132_DCP_MODE_V27_MIRROR);
	KUNIT_EXPECT_FALSE(test, apple_dart_dcp_firmware(&np));
}

/*
 * A fw_mirror DART (here a T8132 internal display DART's layout): re-exported
 * firmware segments take the protection of the live leaves that map them
 * (read-only text, cacheable data); a region whose leaf maps another page
 * keeps what it asked for. Any DART that is not fw_mirror is left alone.
 */
static void apple_dart_test_fw_mirror_prot(struct kunit *test)
{
	const u64 fields = GENMASK_ULL(51, 40) | BIT_ULL(0);
	const phys_addr_t text_pa = 0x80000000ULL, data_pa = 0x80100000ULL;
	const u64 dva = 0x10000000000ULL + (3ULL << 25);
	struct iommu_resv_region text = {}, data = {}, moved = {}, mixed = {}, outside = {};
	struct apple_dart_master_cfg master = {};
	struct apple_dart *dart;
	LIST_HEAD(head);
	u64 *root, *leaf;
	void *regs;

	if (PAGE_SIZE < SZ_16K)
		kunit_skip(test, "needs kernel pages of at least 16 KiB");
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	spin_lock_init(&dart->lock);
	dart->dev = kunit_device_register(test, "apple-dart-fw-mirror-prot-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &apple_dart_hw_t8110;
	dart->pgsize = SZ_16K;
	dart->num_streams = 32;
	dart->oas = 42;
	dart->locked = true;
	dart->fw_mirror = true;
	/* The display DARTs' window: 64 GiB at 1 TiB. */
	dart->locked_window[23] = 0x10000000000ULL;
	root = apple_dart_test_reserved_table(test);
	leaf = apple_dart_test_reserved_table(test);
	KUNIT_ASSERT_TRUE(test, IS_ALIGNED(virt_to_phys(root) | virt_to_phys(leaf), SZ_16K));
	writel(((virt_to_phys(root) >> dart->hw->ttbr_shift) << dart->hw->ttbr_addr_field_shift) |
	       dart->hw->ttbr_valid, dart->regs + DART_TTBR(dart, 23, 0));
	root[3] = (virt_to_phys(leaf) >> 4) | BIT_ULL(0);
	/* Text: two read-only pages; data: one read-write page; all cacheable. */
	leaf[0] = fields | (text_pa >> 4) | BIT_ULL(2);
	leaf[1] = fields | ((text_pa + SZ_16K) >> 4) | BIT_ULL(2);
	leaf[2] = fields | (data_pa >> 4);
	/* Two pages that disagree: one read-only, one read-write. */
	leaf[4] = fields | ((data_pa + SZ_32K) >> 4) | BIT_ULL(2);
	leaf[5] = fields | ((data_pa + SZ_32K + SZ_16K) >> 4);
	text = (struct iommu_resv_region){ .start = text_pa, .dva = dva, .length = SZ_32K,
		.prot = IOMMU_READ | IOMMU_WRITE, .type = IOMMU_RESV_TRANSLATED };
	data = (struct iommu_resv_region){ .start = data_pa, .dva = dva + SZ_32K, .length = SZ_16K,
		.prot = IOMMU_READ | IOMMU_WRITE, .type = IOMMU_RESV_TRANSLATED };
	moved = (struct iommu_resv_region){ .start = data_pa + SZ_16K, .dva = dva + SZ_32K,
		.length = SZ_16K, .prot = IOMMU_READ | IOMMU_WRITE, .type = IOMMU_RESV_TRANSLATED };
	mixed = (struct iommu_resv_region){ .start = data_pa + SZ_32K, .dva = dva + SZ_64K,
		.length = SZ_32K, .prot = IOMMU_READ | IOMMU_WRITE, .type = IOMMU_RESV_TRANSLATED };
	/* 64 GiB higher: the same slot bits, outside the window. */
	outside = (struct iommu_resv_region){ .start = text_pa, .dva = dva + SZ_64G,
		.length = SZ_32K, .prot = IOMMU_READ | IOMMU_WRITE, .type = IOMMU_RESV_TRANSLATED };
	list_add_tail(&text.list, &head);
	list_add_tail(&data.list, &head);
	list_add_tail(&moved.list, &head);
	list_add_tail(&mixed.list, &head);
	list_add_tail(&outside.list, &head);
	master.stream_maps[0].dart = dart;
	__set_bit(23, master.stream_maps[0].sidmap);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);
	pm_runtime_get_noresume(dart->dev);

	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_CACHE);
	KUNIT_EXPECT_EQ(test, data.prot, IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE);
	KUNIT_EXPECT_EQ(test, moved.prot, IOMMU_READ | IOMMU_WRITE);
	KUNIT_EXPECT_EQ(test, mixed.prot, IOMMU_READ | IOMMU_WRITE);
	KUNIT_EXPECT_EQ(test, outside.prot, IOMMU_READ | IOMMU_WRITE);

	/* A leaf table outside reserved RAM is never mapped: nothing changes. */
	text.prot = IOMMU_READ | IOMMU_WRITE;
	ClearPageReserved(virt_to_page(leaf));
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	SetPageReserved(virt_to_page(leaf));
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	/* A four-level root is not walked: nothing changes. */
	text.prot = IOMMU_READ | IOMMU_WRITE;
	writel(dart->hw->tcr_4level, dart->regs + DART_TCR(dart, 23));
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	writel(0, dart->regs + DART_TCR(dart, 23));
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	/*
	 * Not fw_mirror (a locked DART on the retained-root path, such as the
	 * T8132 PMP's), with reserved tables, or unlocked: nothing changes.
	 */
	text.prot = IOMMU_READ | IOMMU_WRITE;
	dart->fw_mirror = false;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);
	dart->fw_mirror = true;
	dart->fw_handoff = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);
	dart->fw_handoff = false;
	dart->locked = false;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);
	dart->locked = true;

	/* The same DART back on fw_mirror takes the leaves' protection again. */
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_CACHE);

	/*
	 * Gated or runtime-suspended DARTs must never touch MMIO when neither
	 * the locked root physical address nor TCR_4LEVEL is cached.
	 */
	text.prot = IOMMU_READ | IOMMU_WRITE;
	dart->commands_gated = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	dart->commands_gated = false;
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	dart->pmp_wake_gated = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	dart->pmp_wake_gated = false;
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	dart->host_off = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	dart->host_off = false;
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	dart->display_dark = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	dart->display_dark = false;
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	dart->display_unpowered = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	dart->display_unpowered = false;
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	dart->m5_sleep_owner = dart->dev;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	dart->m5_sleep_owner = NULL;
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	pm_runtime_put_noidle(dart->dev);
	pm_runtime_disable(dart->dev);
	pm_runtime_set_suspended(dart->dev);
	pm_runtime_enable(dart->dev);
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	/*
	 * Once locked_phys and display_tcr_cached are populated, reconciliation
	 * uses cached RAM state without touching MMIO even while suspended and gated.
	 */
	dart->regs = NULL;
	dart->host_off = true;
	dart->locked_phys[23][0] = virt_to_phys(root);
	dart->display_tcr_cached = true;
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_CACHE);

	/* A cached four-level stream returns early without MMIO. */
	text.prot = IOMMU_READ | IOMMU_WRITE;
	__set_bit(23, dart->display_tcr_four);
	__apple_dart_fw_mirror_prot(&master, dart->dev, &head);
	KUNIT_EXPECT_EQ(test, text.prot, IOMMU_READ | IOMMU_WRITE);

	pm_runtime_disable(dart->dev);
}

static size_t apple_dart_test_count_and_free_resv(struct list_head *head)
{
	struct iommu_resv_region *r, *tmp;
	size_t count = 0;

	list_for_each_entry_safe(r, tmp, head, list) {
		list_del(&r->list);
		kfree(r);
		count++;
	}
	return count;
}

static void apple_dart_test_fw_resv_regions_pm_guard(struct kunit *test)
{
	struct apple_dart_master_cfg master = {};
	struct dev_iommu iommu = { .priv = &master };
	struct apple_dart *dart;
	struct device *client;
	LIST_HEAD(head);
	u64 *live, *owned;
	void *regs;

	if (PAGE_SIZE < SZ_16K)
		kunit_skip(test, "needs kernel pages of at least 16 KiB");

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	spin_lock_init(&dart->lock);
	dart->dev = kunit_device_register(test, "apple-dart-fw-resv-pm-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	client = kunit_kzalloc(test, sizeof(*client), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, client);
	client->iommu = &iommu;

	dart->hw = &apple_dart_hw_t8110;
	dart->pgsize = SZ_16K;
	dart->num_streams = 32;
	dart->ias = 42;
	dart->oas = 42;
	dart->locked = true;
	dart->fw_mirror = true;
	dart->fw_tree = true;
	dart->locked_window[0] = 0x10000000000ULL;

	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);

	/*
	 * Stream with locked_ttbr == NULL and NULL regs (unattached / idle DART):
	 * must never touch MMIO and must return cleanly with zero regions.
	 */
	pm_runtime_set_suspended(dart->dev);
	pm_runtime_enable(dart->dev);
	apple_dart_get_fw_resv_regions(client, &head);
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 0UL);

	live = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	owned = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, live);
	KUNIT_ASSERT_NOT_NULL(test, owned);
	/* Foreign firmware slot at root index 1 (second 64 GiB slot). */
	live[1] = BIT_ULL(0) | (0x80000000ULL >> 4);
	dart->locked_ttbr[0][0] = live;
	dart->locked_owned[0][0] = owned;

	/*
	 * Cached TCR_4LEVEL returns the exact firmware-reserved slot with zero
	 * MMIO even when the DART is runtime-suspended and all gating flags are set.
	 */
	__set_bit(0, dart->display_tcr_four);
	dart->display_tcr_cached = true;
	dart->commands_gated = true;
	dart->pmp_wake_gated = true;
	dart->host_off = true;
	dart->display_dark = true;
	dart->display_unpowered = true;
	dart->m5_sleep_owner = dart->dev;
	apple_dart_get_fw_resv_regions(client, &head);
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 1UL);

	/*
	 * Uncached TCR_4LEVEL path: must never read MMIO while runtime-suspended
	 * or while any MMIO gating flag is set.
	 */
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);
	dart->regs = (__force void __iomem *)regs;
	writel(dart->hw->tcr_4level, dart->regs + DART_TCR(dart, 0));

	dart->display_tcr_cached = false;
	__clear_bit(0, dart->display_tcr_four);
	dart->commands_gated = false;
	dart->pmp_wake_gated = false;
	dart->host_off = false;
	dart->display_dark = false;
	dart->display_unpowered = false;
	dart->m5_sleep_owner = NULL;

	/* Still runtime-suspended -> zero MMIO, zero regions. */
	apple_dart_get_fw_resv_regions(client, &head);
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 0UL);

	/* Runtime-active but gated -> zero MMIO, zero regions. */
	pm_runtime_disable(dart->dev);
	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);
	pm_runtime_get_noresume(dart->dev);

	dart->commands_gated = true;
	apple_dart_get_fw_resv_regions(client, &head);
	dart->commands_gated = false;
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 0UL);

	dart->pmp_wake_gated = true;
	apple_dart_get_fw_resv_regions(client, &head);
	dart->pmp_wake_gated = false;
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 0UL);

	dart->display_dark = true;
	apple_dart_get_fw_resv_regions(client, &head);
	dart->display_dark = false;
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 0UL);

	dart->host_off = true;
	apple_dart_get_fw_resv_regions(client, &head);
	dart->host_off = false;
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 0UL);

	/* Runtime-active and ungated -> reads DART_TCR safely outside lock-with-PM. */
	apple_dart_get_fw_resv_regions(client, &head);
	KUNIT_EXPECT_EQ(test, apple_dart_test_count_and_free_resv(&head), 1UL);

	pm_runtime_put_noidle(dart->dev);
	pm_runtime_disable(dart->dev);
}

struct apple_dart_test_t8020_inv {
	bool dark;
	u32 tcr0;
	u32 ttbr0;
};

struct apple_dart_test_t8020_ctx {
	struct apple_dart_test_t8020_inv inv[8];
	unsigned int count;
};

static int apple_dart_test_t8020_record_inv(struct apple_dart_stream_map *stream_map)
{
	struct apple_dart *dart = stream_map->dart;
	struct kunit *test = kunit_get_current_test();
	struct apple_dart_test_t8020_ctx *ctx = test ? test->priv : NULL;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_LT(test, ctx->count, (unsigned int)ARRAY_SIZE(ctx->inv));
	ctx->inv[ctx->count++] = (struct apple_dart_test_t8020_inv){
		.dark = READ_ONCE(dart->display_dark),
		.tcr0 = readl(dart->regs + DART_TCR(dart, 0)),
		.ttbr0 = readl(dart->regs + DART_TTBR(dart, 0, 0)),
	};
	return 0;
}

/*
 * T8020 display DARTs marked dark before stream stop (dcp_ext_idle_off_work())
 * must still save TTBR/TCR/enable state, and on wake must restore TTBR/TCR
 * before display_dark exits so the post-restore TLB invalidation runs.
 */
static void apple_dart_test_t8020_display_streams_dark_order(struct kunit *test)
{
	const u32 streams = BIT(0) | BIT(4);
	const u32 saved_tcr = DART_T8020_TCR_TRANSLATE_ENABLE;
	const u32 saved_ttbr = DART_T8020_TTBR_VALID | 0x4200;
	struct apple_dart_test_t8020_ctx *ctx;
	struct apple_dart_hw hw = apple_dart_hw_t8103;
	struct apple_dart *dart;
	void *regs;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-t8020-dark-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);

	hw.invalidate_tlb = apple_dart_test_t8020_record_inv;
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &hw;
	dart->num_streams = 8;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	dev_set_drvdata(dart->dev, dart);
	test->priv = ctx;

	writel(saved_tcr, dart->regs + DART_TCR(dart, 0));
	writel(saved_ttbr, dart->regs + DART_TTBR(dart, 0, 0));
	writel(saved_tcr, dart->regs + DART_TCR(dart, 4));
	writel(saved_ttbr | 0x10, dart->regs + DART_TTBR(dart, 4, 0));
	writel(streams, dart->regs + dart->hw->enable_streams);

	/* Mark dark before stopping streams (as dcp_ext_idle_off_work() does). */
	KUNIT_ASSERT_EQ(test, apple_dart_power_dark(dart->dev, true), 0);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(dart->display_dark));
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, false, true), 0);
	KUNIT_EXPECT_TRUE(test, dart->display_saved);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_EQ(test, dart->display_enable, streams);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams), 0U);
	KUNIT_EXPECT_EQ(test, ctx->count, 1U);

	/* Power loss clears registers; wake must restore TTBR/TCR before dark exit. */
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	ctx->count = 0;
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, true, false), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->display_dark));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->display_tlb_stale));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_FALSE(test, dart->display_saved);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), saved_tcr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)), saved_ttbr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams) & streams, streams);
	/* First invalidation is hw_reset() (pre-restore); second is dark exit (post-restore). */
	KUNIT_ASSERT_EQ(test, ctx->count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->inv[0].tcr0, 0U);
	KUNIT_EXPECT_EQ(test, ctx->inv[0].ttbr0, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->inv[1].dark);
	KUNIT_EXPECT_EQ(test, ctx->inv[1].tcr0, saved_tcr);
	KUNIT_EXPECT_EQ(test, ctx->inv[1].ttbr0, saved_ttbr);

	/*
	 * Clearing display_dark prematurely before display_streams(..., true, false)
	 * would skip the post-restore invalidation and leave display_tlb_stale set.
	 */
	KUNIT_ASSERT_EQ(test, apple_dart_power_dark(dart->dev, true), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, false, true), 0);
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	ctx->count = 0;
	KUNIT_ASSERT_EQ(test, apple_dart_power_dark(dart->dev, false), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->display_dark));
	KUNIT_EXPECT_EQ(test, ctx->count, 0U);
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, true, false), 0);
	KUNIT_EXPECT_EQ(test, ctx->count, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->display_tlb_stale));
}

/*
 * T6000 display DARTs share the T8020 register layout (42-bit OAS) and must
 * route through apple_dart_t8020_display_streams() so stream 0 (scanout) and
 * stream 4 (PIODMA) TTBR/TCR/enable state are saved before power-down and
 * restored on wake instead of writing T8110 offsets.
 */
static void apple_dart_test_t6000_display_streams_restore(struct kunit *test)
{
	const u32 streams = BIT(0) | BIT(4);
	const u32 saved_tcr = DART_T8020_TCR_TRANSLATE_ENABLE;
	const u32 saved_ttbr0 = DART_T8020_TTBR_VALID | 0x4200;
	const u32 saved_ttbr4 = DART_T8020_TTBR_VALID | 0x4300;
	struct apple_dart_test_t8020_ctx *ctx;
	struct apple_dart_hw hw = apple_dart_hw_t6000;
	struct apple_dart *dart;
	void *regs;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-t6000-disp-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);

	hw.invalidate_tlb = apple_dart_test_t8020_record_inv;
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &hw;
	dart->num_streams = 16;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	dev_set_drvdata(dart->dev, dart);
	test->priv = ctx;

	writel(saved_tcr, dart->regs + DART_TCR(dart, 0));
	writel(saved_ttbr0, dart->regs + DART_TTBR(dart, 0, 0));
	writel(saved_tcr, dart->regs + DART_TCR(dart, 4));
	writel(saved_ttbr4, dart->regs + DART_TTBR(dart, 4, 0));
	writel(streams, dart->regs + dart->hw->enable_streams);

	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, false, true), 0);
	KUNIT_EXPECT_TRUE(test, dart->display_saved);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->display_dark));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams), 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), saved_tcr);
	KUNIT_EXPECT_EQ(test, ctx->count, 1U);

	/* Power loss clears registers; wake must restore both stream 0 and stream 4. */
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	ctx->count = 0;
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, true, false), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->display_dark));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_FALSE(test, dart->display_saved);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), saved_tcr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)), saved_ttbr0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 4)), saved_tcr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 4, 0)), saved_ttbr4);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams) & streams, streams);
	KUNIT_ASSERT_EQ(test, ctx->count, 2U);
	KUNIT_EXPECT_TRUE(test, ctx->inv[1].dark);
	KUNIT_EXPECT_EQ(test, ctx->inv[1].tcr0, saved_tcr);
	KUNIT_EXPECT_EQ(test, ctx->inv[1].ttbr0, saved_ttbr0);
}

/*
 * A locked T6000 DCP DART whose wake boot object keeps the requested active
 * stream (stream 0) intact while an unused stream differs must resume cleanly,
 * whereas a locked DART whose requested active stream lost its translations
 * must still fail with -EIO and keep the stream off.
 */
static void apple_dart_test_t6000_locked_display_streams(struct kunit *test)
{
	const u32 streams = BIT(0);
	const u32 saved_tcr = DART_T8020_TCR_TRANSLATE_ENABLE;
	const u32 saved_ttbr0 = DART_T8020_TTBR_VALID | 0x5100;
	struct apple_dart_test_t8020_ctx *ctx;
	struct apple_dart_hw hw = apple_dart_hw_t6000;
	struct apple_dart *dart;
	void *regs;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-t6000-locked-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);

	hw.invalidate_tlb = apple_dart_test_t8020_record_inv;
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &hw;
	dart->num_streams = 16;
	dart->locked = true;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	dev_set_drvdata(dart->dev, dart);
	test->priv = ctx;

	writel(DART_T8020_CONFIG_LOCK, dart->regs + DART_T8020_CONFIG);
	writel(saved_tcr, dart->regs + DART_TCR(dart, 0));
	writel(saved_ttbr0, dart->regs + DART_TTBR(dart, 0, 0));
	writel(saved_tcr, dart->regs + DART_TCR(dart, 1));
	writel(streams, dart->regs + dart->hw->enable_streams);

	/* Unused stream 1 changes across power-down while stream 0 stays intact. */
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, false, true), 0);
	writel(0, dart->regs + DART_TCR(dart, 1));
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, true, false), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dart->display_dark));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams) & streams, streams);

	/* Active stream 0 itself losing its TTBR while locked must still fail with -EIO. */
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, false, true), 0);
	writel(0, dart->regs + DART_TTBR(dart, 0, 0));
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, streams, true, false), -EIO);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dart->host_off));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams) & streams, 0U);
}

/* A locked four-level stream with one firmware page, as a T6050 boot loader hands it over. */
struct apple_dart_test_four {
	struct apple_dart_master_cfg master;
	struct apple_dart *dart;
	u64 *root;
};

static const u64 apple_dart_test_four_dva = 0x10000000000ULL + SZ_16K;
static const phys_addr_t apple_dart_test_four_pa = 0x80200000ULL;

static void apple_dart_test_four_setup(struct kunit *test, struct apple_dart_test_four *four)
{
	const u64 fields = GENMASK_ULL(51, 40) | BIT_ULL(0);
	struct apple_dart *dart;
	u64 *mid, *leaf;
	void *regs;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-four-level-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &apple_dart_hw_t8110;
	dart->version = 0x0204;
	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->num_streams = 32;
	dart->locked = true;
	dart->fw_mirror = true;
	dart->fw_tree = true;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);

	/* Root entry 16 (1 TiB) -> table entry 0 -> page 1: the firmware's buffer. */
	four->root = apple_dart_test_reserved_table(test);
	mid = apple_dart_test_reserved_table(test);
	leaf = apple_dart_test_reserved_table(test);
	four->root[16] = (virt_to_phys(mid) >> 4) | BIT_ULL(0);
	mid[0] = (virt_to_phys(leaf) >> 4) | BIT_ULL(0);
	leaf[1] = fields | (apple_dart_test_four_pa >> 4);
	writel(((virt_to_phys(four->root) >> dart->hw->ttbr_shift) <<
		dart->hw->ttbr_addr_field_shift) | dart->hw->ttbr_valid,
	       dart->regs + DART_TTBR(dart, 23, 0));
	writel(dart->hw->tcr_4level, dart->regs + DART_TCR(dart, 23));

	four->dart = dart;
	four->master.stream_maps[0].dart = dart;
	__set_bit(23, four->master.stream_maps[0].sidmap);
	/* The display DCPs' window: 3 TiB at 1 TiB. */
	four->master.dma_min = 0x10000000000ULL;
	four->master.dma_max = 0x3ffffffffffULL;
}

static void apple_dart_test_four_teardown(struct apple_dart_test_four *four,
					  struct apple_dart_domain *domain)
{
	apple_dart_free_fw_tree(four->dart, four->dart->locked_fw_tree[23]);
	four->dart->locked_fw_tree[23] = NULL;
	free_io_pgtable_ops(domain->pgtbl_ops);
}

/*
 * A running co-processor handed over on a locked four-level stream (a T6050
 * external DCP with its live RTKit session): the boot loader re-exports the
 * firmware's buffers as iommu-addresses inside the root slot firmware holds.
 * The domain imports that root when it is finalized, so the firmware's page
 * already resolves and the core does not copy it into Linux's table, and the
 * attach then publishes nothing into the firmware slot. A copy there is what
 * the attach refuses with -EBUSY.
 */
static void apple_dart_test_four_level_live_import(struct kunit *test)
{
	struct apple_dart_test_four four = {};
	struct apple_dart_domain *domain;
	struct io_pgtable_cfg *cfg;
	struct apple_dart_stream_map stream = {};
	size_t mapped = 0;
	u64 slot;
	int ret;

	if (PAGE_SIZE < SZ_16K)
		kunit_skip(test, "needs kernel pages of at least 16 KiB");
	apple_dart_test_four_setup(test, &four);
	slot = four.root[16];
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	mutex_init(&domain->init_lock);

	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(domain, &four.master), 0);
	cfg = &io_pgtable_ops_to_pgtable(domain->pgtbl_ops)->cfg;
	KUNIT_EXPECT_EQ(test, cfg->apple_dart_cfg.n_levels, 4U);
	KUNIT_EXPECT_NOT_NULL(test, four.dart->locked_ttbr[23][0]);
	KUNIT_EXPECT_NOT_NULL(test, four.dart->locked_fw_tree[23]);
	KUNIT_EXPECT_TRUE(test, test_bit(23, domain->fw_sidmap[0]));
	/* What iommu_create_device_fw_mappings() asks before it maps a region. */
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&domain->domain, apple_dart_test_four_dva),
			apple_dart_test_four_pa);

	/* The attach publishes nothing into the slot firmware holds. */
	stream.dart = four.dart;
	__set_bit(23, stream.sidmap);
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(cfg, &stream, false, false), 0);
	KUNIT_EXPECT_EQ(test, four.root[16], slot);

	/* A Linux copy of the same page in that slot is refused, the slot kept. */
	ret = domain->pgtbl_ops->map_pages(domain->pgtbl_ops, apple_dart_test_four_dva,
					   apple_dart_test_four_pa, SZ_16K, 1,
					   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL, &mapped);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_dart_hw_sync_locked(cfg, &stream, false, false), -EBUSY);
	KUNIT_EXPECT_EQ(test, four.root[16], slot);

	apple_dart_test_four_teardown(&four, domain);
}

/* A four-level stream whose firmware subtrees are not recorded keeps its root until attach. */
static void apple_dart_test_four_level_no_tree(struct kunit *test)
{
	struct apple_dart_test_four four = {};
	struct apple_dart_domain *domain;

	if (PAGE_SIZE < SZ_16K)
		kunit_skip(test, "needs kernel pages of at least 16 KiB");
	apple_dart_test_four_setup(test, &four);
	four.dart->fw_tree = false;
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	mutex_init(&domain->init_lock);

	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(domain, &four.master), 0);
	KUNIT_EXPECT_NULL(test, four.dart->locked_ttbr[23][0]);
	KUNIT_EXPECT_FALSE(test, test_bit(23, domain->fw_sidmap[0]));
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&domain->domain, apple_dart_test_four_dva),
			(phys_addr_t)0);
	apple_dart_test_four_teardown(&four, domain);
}

static void apple_dart_test_alloc_paging_locked_pm(struct kunit *test)
{
	struct apple_dart_master_cfg master = {};
	struct dev_iommu iommu = { .priv = &master };
	struct iommu_domain *paging;
	struct apple_dart *dart;
	struct device *client;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-alloc-locked-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dart->hw = &apple_dart_hw_t8103;
	dart->pgsize = SZ_4K;
	dart->ias = 32;
	dart->oas = 36;
	dart->dma_max = DMA_BIT_MASK(32);
	dart->num_streams = 16;
	dart->locked = true;
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);

	client = kunit_kzalloc(test, sizeof(*client), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, client);
	client->iommu = &iommu;

	master.locked = 1;
	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);
	master.dma_min = 0;
	master.dma_max = dart->dma_max;
	writel(dart->hw->ttbr_valid, dart->regs + DART_TTBR(dart, 0, 0));

	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	/* A locked DART whose runtime PM resume fails must abort before MMIO. */
	scoped_guard(spinlock_irqsave, &dart->dev->power.lock)
		dart->dev->power.runtime_error = -EIO;
	paging = apple_dart_domain_alloc_paging(client);
	KUNIT_EXPECT_TRUE(test, IS_ERR(paging));
	KUNIT_EXPECT_EQ(test, PTR_ERR(paging), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	/* Once powered, domain allocation succeeds and releases its PM reference. */
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(dart->dev), 0);
	paging = apple_dart_domain_alloc_paging(client);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(paging));
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	apple_dart_domain_free(paging);
	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_finalize_locked_rollback(struct kunit *test)
{
	struct apple_dart_master_cfg master = {};
	struct dev_iommu iommu = { .priv = &master };
	struct apple_dart_domain *domain;
	struct iommu_domain *paging, *other;
	struct apple_dart *dart;
	struct device *client;
	u64 *root;
	int idx;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-finalize-rollback");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dart->hw = &apple_dart_hw_t8103;
	dart->pgsize = SZ_4K;
	dart->ias = 32;
	dart->oas = 36;
	dart->dma_max = DMA_BIT_MASK(32);
	dart->num_streams = 16;
	dart->locked = true;
	dart->fw_mirror = true;
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);

	client = kunit_kzalloc(test, sizeof(*client), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, client);
	client->iommu = &iommu;

	master.locked = 1;
	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);
	master.dma_min = 0;
	master.dma_max = dart->dma_max;

	root = apple_dart_test_reserved_table(test);
	/* Valid TTBR[0], invalid TTBR[1]: 4-TTBR 3-level finalize must unwind TTBR[0]. */
	writel(((virt_to_phys(root) >> dart->hw->ttbr_shift) <<
		dart->hw->ttbr_addr_field_shift) | dart->hw->ttbr_valid,
	       dart->regs + DART_TTBR(dart, 0, 0));
	writel(0, dart->regs + DART_TTBR(dart, 0, 1));

	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	mutex_init(&domain->init_lock);

	KUNIT_EXPECT_EQ(test, apple_dart_finalize_domain(domain, &master), -EIO);
	KUNIT_EXPECT_NULL(test, domain->pgtbl_ops);
	KUNIT_EXPECT_NULL(test, dart->locked_ttbr[0][0]);
	KUNIT_EXPECT_NULL(test, dart->locked_owned[0][0]);
	KUNIT_EXPECT_NULL(test, dart->locked_fw[0][0]);
	KUNIT_EXPECT_EQ(test, domain->fw_mapped_ttbrs[0], (u8)0);
	KUNIT_EXPECT_FALSE(test, test_bit(0, domain->fw_sidmap[0]));

	/* Populate all 4 TTBRs: finalized-but-unattached domain_free() must unmap them. */
	for (idx = 0; idx < DART_MAX_TTBR; idx++)
		writel(((virt_to_phys(root) >> dart->hw->ttbr_shift) <<
			dart->hw->ttbr_addr_field_shift) | dart->hw->ttbr_valid,
		       dart->regs + DART_TTBR(dart, 0, idx));

	paging = apple_dart_domain_alloc_paging(client);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(paging));
	for (idx = 0; idx < DART_MAX_TTBR; idx++)
		KUNIT_EXPECT_NOT_NULL(test, dart->locked_ttbr[0][idx]);

	/* A second domain sharing pre-existing roots must not tear them down on free. */
	other = apple_dart_domain_alloc_paging(client);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(other));
	KUNIT_EXPECT_EQ(test, to_dart_domain(other)->fw_mapped_ttbrs[0], (u8)0);
	apple_dart_domain_free(other);
	for (idx = 0; idx < DART_MAX_TTBR; idx++)
		KUNIT_EXPECT_NOT_NULL(test, dart->locked_ttbr[0][idx]);

	/* Freeing the owning unattached domain releases all newly mapped roots. */
	apple_dart_domain_free(paging);
	for (idx = 0; idx < DART_MAX_TTBR; idx++) {
		KUNIT_EXPECT_NULL(test, dart->locked_ttbr[0][idx]);
		KUNIT_EXPECT_NULL(test, dart->locked_owned[0][idx]);
		KUNIT_EXPECT_NULL(test, dart->locked_fw[0][idx]);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_unattached_free_keeps_attached_roots(struct kunit *test)
{
	struct apple_dart_master_cfg master = {};
	struct dev_iommu iommu = { .priv = &master };
	struct io_pgtable_cfg *attached_cfg;
	struct iommu_domain *paging, *other;
	struct apple_dart *dart;
	struct device *client;
	u64 *root;
	int idx;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-unattached-free-attached");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dart->hw = &apple_dart_hw_t8103;
	dart->pgsize = SZ_4K;
	dart->ias = 32;
	dart->oas = 36;
	dart->dma_max = DMA_BIT_MASK(32);
	dart->num_streams = 16;
	dart->locked = true;
	dart->fw_mirror = true;
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);

	client = kunit_kzalloc(test, sizeof(*client), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, client);
	client->iommu = &iommu;

	master.locked = 1;
	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);
	master.dma_min = 0;
	master.dma_max = dart->dma_max;

	root = apple_dart_test_reserved_table(test);
	for (idx = 0; idx < DART_MAX_TTBR; idx++)
		writel(((virt_to_phys(root) >> dart->hw->ttbr_shift) <<
			dart->hw->ttbr_addr_field_shift) | dart->hw->ttbr_valid,
		       dart->regs + DART_TTBR(dart, 0, idx));

	pm_runtime_set_active(dart->dev);
	pm_runtime_enable(dart->dev);

	/* Finalize paging unattached so it records fw_mapped_ttbrs for stream 0. */
	paging = apple_dart_domain_alloc_paging(client);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(paging));
	KUNIT_EXPECT_EQ(test, to_dart_domain(paging)->fw_mapped_ttbrs[0],
			(u8)GENMASK(DART_MAX_TTBR - 1, 0));
	KUNIT_EXPECT_NULL(test, dart->locked_cfg[0]);

	/* Another domain attaches and publishes into the shared locked roots. */
	other = apple_dart_domain_alloc_paging(client);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(other));
	KUNIT_ASSERT_EQ(test, apple_dart_attach_dev_paging(other, client, NULL), 0);
	attached_cfg = &io_pgtable_ops_to_pgtable(to_dart_domain(other)->pgtbl_ops)->cfg;
	KUNIT_EXPECT_PTR_EQ(test, dart->locked_cfg[0], attached_cfg);

	/* Freeing the unattached domain must not disturb the attached domain's roots. */
	apple_dart_domain_free(paging);
	KUNIT_EXPECT_PTR_EQ(test, dart->locked_cfg[0], attached_cfg);
	for (idx = 0; idx < DART_MAX_TTBR; idx++) {
		KUNIT_EXPECT_NOT_NULL(test, dart->locked_ttbr[0][idx]);
		KUNIT_EXPECT_NOT_NULL(test, dart->locked_owned[0][idx]);
	}

	/* Freeing the attached owner retires and unmaps the roots cleanly. */
	apple_dart_domain_free(other);
	KUNIT_EXPECT_NULL(test, dart->locked_cfg[0]);
	for (idx = 0; idx < DART_MAX_TTBR; idx++) {
		KUNIT_EXPECT_NULL(test, dart->locked_ttbr[0][idx]);
		KUNIT_EXPECT_NULL(test, dart->locked_owned[0][idx]);
		KUNIT_EXPECT_NULL(test, dart->locked_fw[0][idx]);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&dart->dev->power.usage_count), 0);

	pm_runtime_disable(dart->dev);
}

static struct apple_dart *apple_dart_test_keep_dart(struct kunit *test, const char *name)
{
	struct apple_dart *dart;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	dev_set_drvdata(dart->dev, dart);
	dart->regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart->regs);
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 2;
	return dart;
}

static void apple_dart_test_display_keep(struct kunit *test)
{
	struct device *no_data;
	struct apple_dart *unsaved;
	struct apple_dart *darts[11];
	char name[32];
	unsigned int i;

	no_data = kunit_device_register(test, "apple-dart-keep-none");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, no_data);
	KUNIT_EXPECT_EQ(test, apple_dart_display_keep(no_data, BIT(1), true), -ENODEV);

	unsaved = apple_dart_test_keep_dart(test, "apple-dart-keep-unsaved");
	KUNIT_EXPECT_EQ(test, apple_dart_display_keep(unsaved->dev, BIT(1), false), -ENOENT);

	for (i = 0; i < ARRAY_SIZE(darts); i++) {
		snprintf(name, sizeof(name), "apple-dart-keep-%u", i);
		darts[i] = apple_dart_test_keep_dart(test, name);
		writel(DART_T8110_TCR_TRANSLATE_ENABLE,
		       darts[i]->regs + DART_TCR(darts[i], 1));
		writel(darts[i]->hw->ttbr_valid | (0x1000 + i),
		       darts[i]->regs + DART_TTBR(darts[i], 1, 0));
	}

	/* All 10 display DARTs (5 display processors x 2 DARTs) fit in keep[]. */
	for (i = 0; i < 10; i++)
		KUNIT_ASSERT_EQ(test, apple_dart_display_keep(darts[i]->dev, BIT(1), true), 0);

	/* An 11th DART exceeds the table. */
	KUNIT_EXPECT_EQ(test, apple_dart_display_keep(darts[10]->dev, BIT(1), true), -ENOSPC);

	/* Clobber saved words and confirm every slot restores them cleanly. */
	for (i = 0; i < 10; i++) {
		writel(0, darts[i]->regs + DART_TCR(darts[i], 1));
		writel(0, darts[i]->regs + DART_TTBR(darts[i], 1, 0));
		KUNIT_EXPECT_EQ(test, apple_dart_display_keep(darts[i]->dev, BIT(1), false), 2);
		KUNIT_EXPECT_EQ(test, readl(darts[i]->regs + DART_TCR(darts[i], 1)),
				DART_T8110_TCR_TRANSLATE_ENABLE);
		KUNIT_EXPECT_EQ(test, readl(darts[i]->regs + DART_TTBR(darts[i], 1, 0)),
				darts[i]->hw->ttbr_valid | (0x1000 + i));
		KUNIT_EXPECT_EQ(test, apple_dart_display_keep(darts[i]->dev, BIT(1), false), 0);
	}
}

struct apple_dart_test_dark_writer_ctx {
	struct delayed_work work;
	struct apple_dart *dart;
	bool published;
};

static struct apple_dart_test_dark_writer_ctx *apple_dart_test_v27_writer_ctx;
static unsigned int apple_dart_test_v27_flush_calls;
static bool apple_dart_test_v27_flush_saw_published;
static unsigned int apple_dart_test_v27_flush_saw_dark_writers;

static void apple_dart_test_dark_writer_fn(struct work_struct *work)
{
	struct apple_dart_test_dark_writer_ctx *ctx =
		container_of(to_delayed_work(work), struct apple_dart_test_dark_writer_ctx, work);
	unsigned long flags;

	WRITE_ONCE(ctx->published, true);
	spin_lock_irqsave(&ctx->dart->managed_lock, flags);
	WRITE_ONCE(ctx->dart->display_tlb_stale, true);
	ctx->dart->display_dark_writers--;
	spin_unlock_irqrestore(&ctx->dart->managed_lock, flags);
}

static int apple_dart_test_v27_cycle_flush_record(struct apple_dart *d)
{
	unsigned long flags;

	spin_lock_irqsave(&d->managed_lock, flags);
	apple_dart_test_v27_flush_saw_dark_writers = d->display_dark_writers;
	spin_unlock_irqrestore(&d->managed_lock, flags);
	apple_dart_test_v27_flush_saw_published =
		apple_dart_test_v27_writer_ctx &&
		READ_ONCE(apple_dart_test_v27_writer_ctx->published);
	apple_dart_test_v27_flush_calls++;
	return 0;
}

static int apple_dart_test_v27_cycle_flush_timeout(struct apple_dart *d)
{
	return -ETIMEDOUT;
}

static int apple_dart_test_v27_cycle_off(struct apple_dart *dart,
					 struct device *owner,
					 struct apple_dart_v27_cycle **cycle)
{
	struct device *dev = dart->dev;
	struct device_driver *driver;
	int ret;

	guard(device)(dev);
	driver = dev->driver;
	dev->driver = &apple_dart_driver.driver;
	ret = apple_dart_v27_cycle_off(dev, owner, cycle);
	dev->driver = driver;

	return ret;
}

static void apple_dart_test_v27_cycle_errors(struct kunit *test)
{
	struct apple_dart_test_dark_writer_ctx *writer_ctx;
	struct apple_dart_v27_cycle *cycle = NULL;
	struct apple_dart *dart;
	struct device *owner;
	const u32 busy_cmd = DART_T8110_TLB_CMD_BUSY |
			     FIELD_PREP(DART_T8110_TLB_CMD_OP, DART_T8110_TLB_CMD_OP_FLUSH_SID);

	owner = kunit_device_register(test, "apple-dart-v27-cycle-owner");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, owner);

	dart = apple_dart_test_keep_dart(test, "apple-dart-v27-cycle-test");
	dart->version = 0x0200;
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);

	writer_ctx = kunit_kzalloc(test, sizeof(*writer_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, writer_ctx);

	/* Failed dark-mode entry must abort before gating commands. */
	dart->display_writers = 1;
	KUNIT_EXPECT_EQ(test, apple_dart_test_v27_cycle_off(dart, owner, &cycle), -EBUSY);
	KUNIT_EXPECT_NULL(test, cycle);
	KUNIT_EXPECT_FALSE(test, dart->display_dark);
	KUNIT_EXPECT_FALSE(test, dart->commands_gated);
	dart->display_writers = 0;

	/*
	 * Busy TLB command port during cycle_off() rollback must wait for idle
	 * before issuing FLUSH_ALL, leave the busy command register untouched,
	 * and keep the DART dark, gated, and marked stale.
	 */
	writel(FIELD_PREP(DART_T8110_PARAMS2_READ_PORTS, 1), dart->regs + DART_PARAMS2);
	writel(busy_cmd, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_test_v27_cycle_off(dart, owner, &cycle), -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, cycle);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), busy_cmd);
	KUNIT_EXPECT_TRUE(test, dart->display_dark);
	KUNIT_EXPECT_TRUE(test, dart->commands_gated);
	KUNIT_EXPECT_TRUE(test, dart->display_tlb_stale);

	/*
	 * In-flight dark writer during cycle_on() release must drain before the
	 * final TLB flush runs and before display_dark/commands_gated clear.
	 */
	writel(0, dart->regs + DART_T8110_TLB_CMD);
	dart->display_dark = false;
	dart->commands_gated = false;
	dart->display_tlb_stale = false;
	KUNIT_ASSERT_EQ(test, apple_dart_test_v27_cycle_off(dart, owner, &cycle), 0);
	KUNIT_ASSERT_NOT_NULL(test, cycle);
	writer_ctx->dart = dart;
	writer_ctx->published = false;
	INIT_DELAYED_WORK(&writer_ctx->work, apple_dart_test_dark_writer_fn);
	apple_dart_test_v27_writer_ctx = writer_ctx;
	apple_dart_test_v27_flush_calls = 0;
	apple_dart_test_v27_flush_saw_published = false;
	apple_dart_test_v27_flush_saw_dark_writers = 99;
	dart->display_dark_writers = 1;
	dart->display_tlb_stale = true;
	kunit_activate_static_stub(test, apple_dart_v27_cycle_flush,
				   apple_dart_test_v27_cycle_flush_record);
	schedule_delayed_work(&writer_ctx->work, usecs_to_jiffies(2000));
	KUNIT_EXPECT_EQ(test, apple_dart_v27_cycle_on(cycle), 0);
	flush_delayed_work(&writer_ctx->work);
	apple_dart_test_v27_writer_ctx = NULL;
	KUNIT_EXPECT_EQ(test, apple_dart_test_v27_flush_calls, 1U);
	KUNIT_EXPECT_TRUE(test, apple_dart_test_v27_flush_saw_published);
	KUNIT_EXPECT_EQ(test, apple_dart_test_v27_flush_saw_dark_writers, 0U);
	KUNIT_EXPECT_FALSE(test, dart->display_dark);
	KUNIT_EXPECT_FALSE(test, dart->commands_gated);
	KUNIT_EXPECT_FALSE(test, dart->display_tlb_stale);

	/*
	 * A dark writer that fails to drain must leave the DART dark, gated,
	 * and stale without running the final flush.
	 */
	apple_dart_test_v27_flush_calls = 0;
	KUNIT_ASSERT_EQ(test, apple_dart_test_v27_cycle_off(dart, owner, &cycle), 0);
	KUNIT_ASSERT_NOT_NULL(test, cycle);
	dart->display_dark_writers = 1;
	KUNIT_EXPECT_EQ(test, apple_dart_v27_cycle_on(cycle), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_dart_test_v27_flush_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dart->display_dark);
	KUNIT_EXPECT_TRUE(test, dart->commands_gated);
	KUNIT_EXPECT_TRUE(test, dart->display_tlb_stale);
	dart->display_dark_writers = 0;

	/*
	 * Idle-check rollback whose TLB flush times out must leave the DART
	 * dark, gated, and marked stale rather than live with a dirty TLB.
	 */
	dart->display_dark = false;
	dart->commands_gated = false;
	dart->display_tlb_stale = false;
	kunit_activate_static_stub(test, apple_dart_v27_cycle_flush,
				   apple_dart_test_v27_cycle_flush_timeout);
	writel(0, dart->regs + DART_PARAMS2);
	KUNIT_EXPECT_EQ(test, apple_dart_test_v27_cycle_off(dart, owner, &cycle), -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, cycle);
	KUNIT_EXPECT_TRUE(test, dart->display_dark);
	KUNIT_EXPECT_TRUE(test, dart->commands_gated);
	KUNIT_EXPECT_TRUE(test, dart->display_tlb_stale);

	/*
	 * Same invariant on cycle_on(): if the post-lit TLB flush fails, the
	 * DART returns to dark and gated with display_tlb_stale set.
	 */
	dart->display_dark = false;
	dart->commands_gated = false;
	dart->display_tlb_stale = false;
	writel(FIELD_PREP(DART_T8110_PARAMS2_READ_PORTS, 1), dart->regs + DART_PARAMS2);
	KUNIT_ASSERT_EQ(test, apple_dart_test_v27_cycle_off(dart, owner, &cycle), 0);
	KUNIT_ASSERT_NOT_NULL(test, cycle);
	KUNIT_EXPECT_EQ(test, apple_dart_v27_cycle_on(cycle), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dart->display_dark);
	KUNIT_EXPECT_TRUE(test, dart->commands_gated);
	KUNIT_EXPECT_TRUE(test, dart->display_tlb_stale);
}

/* No machine match, MMIO addresses or live-session inventory in this tree. */
static void apple_dart_test_client_links(struct kunit *test)
{
	struct device_node *input __free(device_node) = NULL;
	struct device_node *radio __free(device_node) = NULL;
	struct device_node *other __free(device_node) = NULL;

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, apple_dart_clients_test), 0);
	input = of_find_node_by_path("/kunit-dart-clients/input-iommu");
	radio = of_find_node_by_path("/kunit-dart-clients/radio-iommu");
	other = of_find_node_by_path("/kunit-dart-clients/other-iommu");
	KUNIT_ASSERT_NOT_NULL(test, input);
	KUNIT_ASSERT_NOT_NULL(test, radio);
	KUNIT_ASSERT_NOT_NULL(test, other);

	KUNIT_EXPECT_TRUE(test, apple_dart_serves_t8132_mtp(input));
	KUNIT_EXPECT_FALSE(test, apple_dart_serves_t8132_mtp(radio));
	KUNIT_EXPECT_FALSE(test, apple_dart_serves_t8132_mtp(other));

	/* Port zero is on bus 3 and appears second in both lists. */
	if (IS_ENABLED(CONFIG_PCI)) {
		KUNIT_EXPECT_TRUE(test, apple_dart_serves_radio(radio));
		KUNIT_EXPECT_FALSE(test, apple_dart_serves_radio(input));
		KUNIT_EXPECT_FALSE(test, apple_dart_serves_radio(other));
	}
}

/* A crash kernel leaves alone the DARTs that serve only display processors. */
static void apple_dart_test_display_only(struct kunit *test)
{
	static const struct {
		const char *path;
		bool display_only;
	} darts[] = {
		{ "/kunit-dart-crash-display/fw-iommu", true },
		{ "/kunit-dart-crash-display/disp-iommu", true },
		{ "/kunit-dart-crash-display/ext-fw-iommu", true },
		{ "/kunit-dart-crash-display/ext-disp-iommu", true },
		{ "/kunit-dart-crash-display/shared-iommu", false },
		{ "/kunit-dart-crash-display/storage-iommu", false },
		{ "/kunit-dart-crash-display/unused-iommu", false },
	};

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, apple_dart_crash_display_test), 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(darts); i++) {
		struct device_node *np __free(device_node) = of_find_node_by_path(darts[i].path);

		KUNIT_ASSERT_NOT_NULL_MSG(test, np, "%s", darts[i].path);
		KUNIT_EXPECT_EQ_MSG(test, apple_dart_display_only(np), darts[i].display_only,
				    "%s", darts[i].path);
	}
}

/*
 * The DARTs a display subsystem scans out through. A probing DART also counts
 * a subsystem the staged display gate still holds back as disabled; the
 * hibernation restore counts only an available one.
 */
static void apple_dart_test_display_scanout(struct kunit *test)
{
	static const struct {
		const char *path;
		bool probe;
		bool available;
	} darts[] = {
		{ "/kunit-dart-scanout/disp-iommu", true, true },
		{ "/kunit-dart-scanout/ext-disp-iommu", true, true },
		{ "/kunit-dart-scanout/held-disp-iommu", true, false },
		{ "/kunit-dart-scanout/t6030-iommu", true, true },
		{ "/kunit-dart-scanout/t6031-iommu", true, true },
		{ "/kunit-dart-scanout/t6034-iommu", true, false },
		{ "/kunit-dart-scanout/t8122-iommu", true, true },
		{ "/kunit-dart-scanout/t8132-iommu", true, true },
		{ "/kunit-dart-scanout/native-iommu", true, true },
		{ "/kunit-dart-scanout/legacy-iommu", true, true },
		{ "/kunit-dart-scanout/fw-iommu", false, false },
		{ "/kunit-dart-scanout/storage-iommu", false, false },
	};

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, apple_dart_scanout_test), 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(darts); i++) {
		struct device_node *np __free(device_node) = of_find_node_by_path(darts[i].path);

		KUNIT_ASSERT_NOT_NULL_MSG(test, np, "%s", darts[i].path);
		if (darts[i].probe)
			KUNIT_EXPECT_TRUE_MSG(test, apple_dart_display_only(np),
					      "%s", darts[i].path);
		KUNIT_EXPECT_EQ_MSG(test, apple_dart_display_scanout(np, false), darts[i].probe,
				    "%s", darts[i].path);
		KUNIT_EXPECT_EQ_MSG(test, apple_dart_display_scanout(np, true),
				    darts[i].available, "%s", darts[i].path);
	}
}

/* Exercise the firmware-reservation callback, including the OF default prot. */
static void apple_dart_test_ave_text_prot(struct kunit *test)
{
	struct iommu_fwspec fwspec = {};
	struct dev_iommu iommu = { .fwspec = &fwspec };
	struct device_node *np __free(device_node) = NULL;
	struct iommu_resv_region *region;
	struct device *dev;
	LIST_HEAD(regions);
	unsigned int count = 0;
	u32 na, ns;

	/* The fixture describes a 64-bit root bus like the AVE's. */
	if (of_property_read_u32(of_root, "#address-cells", &na) || na != 2 ||
	    of_property_read_u32(of_root, "#size-cells", &ns) || ns != 2)
		kunit_skip(test, "requires a root bus with 64-bit address and size cells");

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, apple_dart_ave_text_test), 0);
	np = of_find_node_by_path("/kunit-ave-bus/encoder");
	KUNIT_ASSERT_NOT_NULL(test, np);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	dev->of_node = np;
	dev->iommu = &iommu;
	fwspec.iommu_fwnode = of_fwnode_handle(np);

	apple_dart_get_resv_regions(dev, &regions);
	list_for_each_entry(region, &regions, list) {
		int prot = IOMMU_READ | IOMMU_CACHE;

		if (region->dva == 0x10000000000ULL) {
			KUNIT_EXPECT_EQ(test, region->start, 0x120000000ULL);
			KUNIT_EXPECT_EQ(test, region->length, 0x154000);
		} else {
			KUNIT_EXPECT_EQ(test, region->dva, 0x10000154000ULL);
			KUNIT_EXPECT_EQ(test, region->start, 0x120154000ULL);
			KUNIT_EXPECT_EQ(test, region->length, 0x134000);
			prot |= IOMMU_WRITE;
		}
		KUNIT_EXPECT_EQ(test, region->type, IOMMU_RESV_TRANSLATED);
		KUNIT_EXPECT_EQ(test, region->prot, prot);
		count++;
	}
	KUNIT_EXPECT_EQ(test, count, 2);
	iommu_put_resv_regions(dev, &regions);

	/* Shared multi-tuple TEXT reservation narrows both encoders to read-only. */
	{
		static const struct {
			const char *path;
			u64 text_dva;
			u64 data_phys;
			u64 data_dva;
		} shared[] = {
			{ "/kunit-ave-bus/encoder-shared0", 0x10000000000ULL,
			  0x121154000ULL, 0x10000154000ULL },
			{ "/kunit-ave-bus/encoder-shared1", 0x10100000000ULL,
			  0x121288000ULL, 0x10100154000ULL },
		};

		for (unsigned int i = 0; i < ARRAY_SIZE(shared); i++) {
			struct device_node *snp __free(device_node) =
				of_find_node_by_path(shared[i].path);

			KUNIT_ASSERT_NOT_NULL(test, snp);
			dev->of_node = snp;
			fwspec.iommu_fwnode = of_fwnode_handle(snp);
			INIT_LIST_HEAD(&regions);
			count = 0;

			apple_dart_get_resv_regions(dev, &regions);
			list_for_each_entry(region, &regions, list) {
				int prot = IOMMU_READ | IOMMU_CACHE;

				if (region->dva == shared[i].text_dva) {
					KUNIT_EXPECT_EQ(test, region->start, 0x121000000ULL);
					KUNIT_EXPECT_EQ(test, region->length, 0x154000);
				} else {
					KUNIT_EXPECT_EQ(test, region->dva, shared[i].data_dva);
					KUNIT_EXPECT_EQ(test, region->start, shared[i].data_phys);
					KUNIT_EXPECT_EQ(test, region->length, 0x134000);
					prot |= IOMMU_WRITE;
				}
				KUNIT_EXPECT_EQ(test, region->type, IOMMU_RESV_TRANSLATED);
				KUNIT_EXPECT_EQ(test, region->prot, prot);
				count++;
			}
			KUNIT_EXPECT_EQ(test, count, 2);
			iommu_put_resv_regions(dev, &regions);
		}
	}

	/* Duplicate phandle tuples in iommu-addresses are rejected (prot stays RW). */
	{
		struct device_node *dnp __free(device_node) =
			of_find_node_by_path("/kunit-ave-bus/encoder-dup");

		KUNIT_ASSERT_NOT_NULL(test, dnp);
		dev->of_node = dnp;
		fwspec.iommu_fwnode = of_fwnode_handle(dnp);
		INIT_LIST_HEAD(&regions);
		count = 0;

		apple_dart_get_resv_regions(dev, &regions);
		list_for_each_entry(region, &regions, list) {
			KUNIT_EXPECT_EQ(test, region->type, IOMMU_RESV_TRANSLATED);
			KUNIT_EXPECT_EQ(test, region->prot,
					IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE);
			count++;
		}
		KUNIT_EXPECT_EQ(test, count, 2);
		iommu_put_resv_regions(dev, &regions);
	}
}

static void apple_dart_test_hib_defer_probe(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, apple_dart_hib_defer_probe(false, false));
	KUNIT_EXPECT_FALSE(test, apple_dart_hib_defer_probe(false, true));
	KUNIT_EXPECT_FALSE(test, apple_dart_hib_defer_probe(true, false));
	KUNIT_EXPECT_TRUE(test, apple_dart_hib_defer_probe(true, true));
}

static void apple_dart_test_streams_translated(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	u32 tcr_4l = DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL;
	unsigned int sid;

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	dart->four_level = true;
	dart->version = 0x0204;

	/* Zeroed registers (or non-readback bypass) must not match translated. */
	KUNIT_EXPECT_FALSE(test, apple_dart_streams_translated(dart));

	/* All streams in 4-level translation with valid TTBR must match. */
	for (sid = 0; sid < dart->num_streams; sid++) {
		writel(tcr_4l, dart->regs + DART_TCR(dart, sid));
		writel(DART_T8110_TTBR_VALID | 0x10000004U,
		       dart->regs + DART_TTBR(dart, sid, 0));
	}
	KUNIT_EXPECT_TRUE(test, apple_dart_streams_translated(dart));

	/* Missing FOUR_LEVEL bit on a four-level DART must not match. */
	writel(DART_T8110_TCR_TRANSLATE_ENABLE, dart->regs + DART_TCR(dart, 1));
	KUNIT_EXPECT_FALSE(test, apple_dart_streams_translated(dart));
	writel(tcr_4l, dart->regs + DART_TCR(dart, 1));

	/* Invalid TTBR on any stream must not match. */
	writel(0, dart->regs + DART_TTBR(dart, 0, 0));
	KUNIT_EXPECT_FALSE(test, apple_dart_streams_translated(dart));
}

static void apple_dart_test_cold_sep_handoff(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_gen3;
	dart->cold_gen3 = true;
	dart->cold_gen3_sids = BIT(0);
	dart->cold_gen3_4level = true;
	dart->num_streams = 3;
	dart->four_level = true;
	dart->version = 0x300;

	/* Stage 2 enabled SID 0 with TRANSLATE_ENABLE and valid TTBR. */
	writel(BIT(0), dart->regs + dart->hw->enable_streams);
	writel(DART_T8110_TCR_TRANSLATE_ENABLE, dart->regs + DART_TCR(dart, 0));
	writel(DART_T8110_TTBR_VALID | 0x10000004U,
	       dart->regs + DART_TTBR(dart, 0, 0));

	/* Without /chosen/aurora,sep-handoff, enabled SID 0 must be rejected. */
	KUNIT_EXPECT_FALSE(test, apple_dart_cold_sep_handoff_valid(dart, false));

	/* With /chosen/aurora,sep-handoff, both 3-level and 4-level TCR match. */
	KUNIT_EXPECT_TRUE(test, apple_dart_cold_sep_handoff_valid(dart, true));
	writel(DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL,
	       dart->regs + DART_TCR(dart, 0));
	KUNIT_EXPECT_TRUE(test, apple_dart_cold_sep_handoff_valid(dart, true));

	/* Bypass TCR must be rejected. */
	writel(DART_T8110_TCR_BYPASS_DART | DART_T8110_TCR_BYPASS_DAPF,
	       dart->regs + DART_TCR(dart, 0));
	KUNIT_EXPECT_FALSE(test, apple_dart_cold_sep_handoff_valid(dart, true));
	writel(DART_T8110_TCR_TRANSLATE_ENABLE, dart->regs + DART_TCR(dart, 0));

	/* Invalid TTBR must be rejected. */
	writel(0, dart->regs + DART_TTBR(dart, 0, 0));
	KUNIT_EXPECT_FALSE(test, apple_dart_cold_sep_handoff_valid(dart, true));
	writel(DART_T8110_TTBR_VALID | 0x10000004U,
	       dart->regs + DART_TTBR(dart, 0, 0));

	/* Unenabled SID 0 does not match handoff (normal cold path applies). */
	writel(0, dart->regs + dart->hw->enable_streams);
	KUNIT_EXPECT_FALSE(test, apple_dart_cold_sep_handoff_valid(dart, true));
	writel(BIT(0), dart->regs + dart->hw->enable_streams);

	/* Non-SEP cold_gen3 instances (e.g. AVD) must never match. */
	dart->cold_gen3_sids = 0x7;
	KUNIT_EXPECT_FALSE(test, apple_dart_cold_sep_handoff_valid(dart, true));
}

static void apple_dart_test_retained_mtp_translated_ias(struct kunit *test)
{
	struct apple_dart *dart;
	struct apple_dart_domain *domain, *ctrl;
	struct apple_dart_master_cfg master = {};
	struct io_pgtable_cfg *pgtbl_cfg;
	const dma_addr_t high_dva = 0x1059a138000ULL;
	const dma_addr_t low_alias = high_dva & DMA_BIT_MASK(29);
	size_t mapped = 0;
	int ret;

	if (PAGE_SIZE < SZ_16K)
		kunit_skip(test, "needs kernel pages of at least 16 KiB");

	dart = apple_dart_test_t8110(test, "apple-dart-mtp-trans-ias");
	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->four_level = true;
	dart->version = 0x0204;
	dart->num_streams = 16;
	dart->supports_bypass = true;
	/* The T8142 laptops' MTP DART: apple,dma-range = <0 0x02000000 0 0x10000000>. */
	dart->dma_min = 0x02000000;
	dart->dma_max = 0x11ffffff;
	dart->retained_mtp_translated = true;

	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);
	master.dma_min = dart->dma_min;
	master.dma_max = dart->dma_max;
	master.supports_bypass = true;

	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	mutex_init(&domain->init_lock);

	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(domain, &master), 0);
	pgtbl_cfg = &io_pgtable_ops_to_pgtable(domain->pgtbl_ops)->cfg;
	KUNIT_EXPECT_EQ(test, pgtbl_cfg->ias, 42U);
	KUNIT_EXPECT_EQ(test, pgtbl_cfg->apple_dart_cfg.n_levels, 4);
	KUNIT_EXPECT_EQ(test, domain->mask, DMA_BIT_MASK(42));
	KUNIT_EXPECT_EQ(test, domain->domain.geometry.aperture_start, dart->dma_min);
	KUNIT_EXPECT_EQ(test, domain->domain.geometry.aperture_end, dart->dma_max);

	/* Direct-mapping a 41-bit RTKit buffer must not truncate to the 29-bit alias. */
	ret = apple_dart_map_pages(&domain->domain, high_dva, high_dva, SZ_16K, 1,
				   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL, &mapped);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, mapped, (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&domain->domain, high_dva),
			(phys_addr_t)high_dva);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&domain->domain, low_alias),
			(phys_addr_t)0);

	/* Programming the stream keeps 4-level translation enabled and valid TTBR. */
	KUNIT_EXPECT_EQ(test, apple_dart_setup_translation(domain, &master.stream_maps[0]), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)),
			(u32)(DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL));
	KUNIT_EXPECT_NE(test, readl(dart->regs + DART_TTBR(dart, 0, 0)) & DART_T8110_TTBR_VALID,
			0U);

	/* Control: without retained_mtp_translated, the narrow window keeps 3-level/29-bit. */
	dart->retained_mtp_translated = false;
	ctrl = kunit_kzalloc(test, sizeof(*ctrl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl);
	mutex_init(&ctrl->init_lock);
	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(ctrl, &master), 0);
	pgtbl_cfg = &io_pgtable_ops_to_pgtable(ctrl->pgtbl_ops)->cfg;
	KUNIT_EXPECT_EQ(test, pgtbl_cfg->ias, 29U);
	KUNIT_EXPECT_EQ(test, pgtbl_cfg->apple_dart_cfg.n_levels, 3);
	KUNIT_EXPECT_EQ(test, ctrl->mask, DMA_BIT_MASK(29));

	free_io_pgtable_ops(ctrl->pgtbl_ops);
	free_io_pgtable_ops(domain->pgtbl_ops);
	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_piodma_window(struct kunit *test)
{
	static const char * const paths[] = {
		"/kunit-dart-clients/dcp/piodma",
		"/kunit-dart-clients/legacy/dcp/piodma",
	};
	const u64 iova = 0x10fffd80000ULL;
	struct apple_dart *dart;
	int i;

	if (PAGE_SIZE < SZ_16K)
		kunit_skip(test, "needs kernel pages of at least 16 KiB");

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, apple_dart_clients_test), 0);
	dart = apple_dart_test_t8110(test, "apple-dart-piodma");
	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->locked = true;
	dart->num_streams = 32;
	writel(dart->hw->ttbr_valid, dart->regs + DART_TTBR(dart, 16, 0));

	for (i = 0; i < ARRAY_SIZE(paths); i++) {
		struct device_node *np __free(device_node) = of_find_node_by_path(paths[i]);
		struct apple_dart_master_cfg master = {};
		struct apple_dart_domain *dd;
		struct of_phandle_args args;
		struct device dev = { .of_node = np };
		struct iommu_iotlb_gather gather;
		size_t mapped = 0;
		u64 range[2], dva;
		int ret;

		KUNIT_ASSERT_NOT_NULL(test, np);
		KUNIT_ASSERT_EQ(test, of_parse_phandle_with_args(np, "iommus", "#iommu-cells",
								 0, &args), 0);
		dart->dma_min = 0;
		dart->dma_max = DMA_BIT_MASK(dart->ias);
		ret = of_property_read_u64_array(args.np, "apple,dma-range", range, 2);
		KUNIT_EXPECT_EQ(test, ret, i ? -EINVAL : 0);
		if (!ret) {
			dart->dma_min = range[0];
			dart->dma_max = range[0] + range[1] - 1;
		}
		/* An explicit zero-based stream must keep its own window. */
		if (ret == -EINVAL) {
			struct of_phandle_args stream = {
				.np = args.np, .args_count = 5, .args = { 16, 0, 0, 0x10, 0 },
			};

			ret = apple_dart_parse_dma_window(&dev, dart, &stream,
							  &master.dma_min, &master.dma_max);
			KUNIT_EXPECT_EQ(test, ret, 0);
			KUNIT_EXPECT_EQ(test, master.dma_min, 0);
			KUNIT_EXPECT_EQ(test, master.dma_max, SZ_64G - 1);
		}
		ret = apple_dart_parse_dma_window(&dev, dart, &args, &master.dma_min,
						  &master.dma_max);
		of_node_put(args.np);
		KUNIT_ASSERT_EQ(test, ret, 0);
		master.stream_maps[0].dart = dart;
		__set_bit(args.args[0], master.stream_maps[0].sidmap);

		dd = kunit_kzalloc(test, sizeof(*dd), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dd);
		mutex_init(&dd->init_lock);
		dd->domain.type = IOMMU_DOMAIN_DMA;
		KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(dd, &master), 0);
		KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_start, BIT_ULL(40));
		KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_end, BIT_ULL(40) + SZ_64G - 1);
		KUNIT_EXPECT_EQ(test, dd->mask, DMA_BIT_MASK(36));
		ret = apple_dart_map_pages(&dd->domain, iova, SZ_1M, SZ_16K, 1,
					   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL, &mapped);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, mapped, (size_t)SZ_16K);
		KUNIT_EXPECT_EQ(test, dd->pgtbl_ops->iova_to_phys(dd->pgtbl_ops, 0xfffd80000ULL),
				(phys_addr_t)SZ_1M);
		/* J700 and T602x low firmware IOVAs stay valid alongside the 1 TiB window. */
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, 0x1ea0000ULL, &dva), 0);
		KUNIT_EXPECT_EQ(test, dva, 0x1ea0000ULL);
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, 0x75f8000ULL, &dva), 0);
		KUNIT_EXPECT_EQ(test, dva, 0x75f8000ULL);
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, 0x40000000ULL, &dva), 0);
		KUNIT_EXPECT_EQ(test, dva, 0x40000000ULL);
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, 0x19ac000ULL, &dva), 0);
		KUNIT_EXPECT_EQ(test, dva, 0x19ac000ULL);
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, iova ^ BIT_ULL(41), &dva),
				-ERANGE);
		iommu_iotlb_gather_init(&gather);
		KUNIT_EXPECT_EQ(test, apple_dart_unmap_pages(&dd->domain, iova, SZ_16K, 1,
							     &gather), (size_t)SZ_16K);
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&dd->domain, iova), 0);
		dd->dma_offset = SZ_16K;
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, 0x1ea0000ULL, &dva), -ERANGE);
		KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, U64_MAX, &dva), -ERANGE);
		free_io_pgtable_ops(dd->pgtbl_ops);
	}
	pm_runtime_disable(dart->dev);
}

/*
 * apple_dart_iova_to_dva() must reject upper IOVA bits that fall within
 * dart->ias but outside a narrowed page table (catching silent table
 * aliasing), while allowing bits above dart->ias that hardware truncates
 * (such as 36-bit asc-firmware direct mappings on 32-bit T8020/T8103 AOP
 * DARTs).
 */
static void apple_dart_test_iova_to_dva_hw_ias(struct kunit *test)
{
	struct apple_dart *dart;
	struct apple_dart_domain dd = { };
	u64 dva = 0;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dd.domain.type = IOMMU_DOMAIN_DMA;
	dd.stream_maps[0].dart = dart;

	/* T8103 32-bit AOP DART with full 32-bit table: 36-bit direct IOVA truncates to 32-bit. */
	dart->ias = 32;
	dd.mask = DMA_BIT_MASK(32);
	dd.domain.geometry.aperture_start = 0;
	dd.dma_offset = 0;
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x805834000ULL, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x05834000ULL);

	/* T8142 42-bit DART narrowed to 29-bit table: 41-bit DVA inside hw IAS is rejected. */
	dart->ias = 42;
	dd.mask = DMA_BIT_MASK(29);
	dd.domain.geometry.aperture_start = 0x02000000ULL;
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x1059a138000ULL, &dva),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x04000000ULL, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x04000000ULL);

	/* 32-bit DART narrowed to 28-bit: bit in IAS fails, bit above truncates. */
	dart->ias = 32;
	dd.mask = DMA_BIT_MASK(28);
	dd.domain.geometry.aperture_start = 0;
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x20000000ULL, &dva),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x805834000ULL, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x05834000ULL);

	/* J700 DCPEXT reuses its buffer IOVA on 416300000.iommu SID16. */
	dart->ias = 42;
	dd.mask = DMA_BIT_MASK(36);
	dd.domain.geometry.aperture_start = 0;
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x10fffd80000ULL, &dva), -ERANGE);
	dd.domain.geometry.aperture_start = BIT_ULL(40);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x10fffd80000ULL, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0xfffd80000ULL);
	KUNIT_EXPECT_EQ(test,
			apple_dart_iova_to_dva(&dd, BIT_ULL(40) + 0x100000ULL, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x100000ULL);
	KUNIT_EXPECT_EQ(test,
			apple_dart_iova_to_dva(&dd, BIT_ULL(41) + 0x100000ULL, &dva),
			-ERANGE);

	/* J700 DCP firmware uses low IOVAs alongside the 1 TiB DMA window. */
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x1ea0000, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x1ea0000ULL);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x75f8000, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x75f8000ULL);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, dd.mask, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, dd.mask);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, dd.mask + 1, &dva), -ERANGE);

	dd.domain.type = IOMMU_DOMAIN_DMA_FQ;
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x10fffd80000ULL, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0xfffd80000ULL);
	dd.domain.geometry.aperture_start = BIT_ULL(36);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x1ea0000, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x1ea0000ULL);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x75f8000, &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0x75f8000ULL);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, BIT_ULL(36), &dva), 0);
	KUNIT_EXPECT_EQ(test, dva, 0ULL);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, BIT_ULL(37), &dva), -ERANGE);

	/* Offset domains still require the translated prefix and reject overflow. */
	dd.dma_offset = 0x1000;
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, 0x1ea0000, &dva), -ERANGE);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(&dd, U64_MAX, &dva), -ERANGE);
}

/*
 * Unlocked 42-bit T8122 dcpext_dart keeps a 36-bit low allocator window on
 * OS 14.7 while boot-loader firmware direct mappings live at 0x10040000000
 * (1 TiB + 1 GiB). Without direct_max, the finalized 3-level domain rejects
 * 0x10040000000 with -ERANGE; when direct_max covers the firmware segment,
 * the domain widens to 41 bits (4-level) while keeping the low DMA aperture
 * and rejecting unrelated bit-41 prefixes.
 */
static void apple_dart_test_t8122_dcpext_window(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_t8110(test, "apple-dart-t8122-dcpext");
	struct apple_dart_master_cfg master = {};
	struct apple_dart_domain *dd;
	struct iommu_iotlb_gather gather;
	const u64 fw_iova = 0x10040000000ULL;
	const u64 dma_iova = 0x800000000ULL;
	size_t mapped = 0;
	u64 dva = 0;

	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->four_level = true;
	dart->locked = false;
	dart->num_streams = 32;
	master.stream_maps[0].dart = dart;
	__set_bit(5, master.stream_maps[0].sidmap);

	/* Without high direct mappings, the low 36-bit window stays 3-level and rejects bit 40. */
	master.dma_min = dma_iova;
	master.dma_max = dma_iova + 0x7ffff0000ULL - 1;
	dd = kunit_kzalloc(test, sizeof(*dd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dd);
	mutex_init(&dd->init_lock);
	dd->domain.type = IOMMU_DOMAIN_DMA;
	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(dd, &master), 0);
	KUNIT_EXPECT_EQ(test, dd->mask, DMA_BIT_MASK(36));
	KUNIT_EXPECT_EQ(test, apple_dart_map_pages(&dd->domain, fw_iova, SZ_1M, SZ_16K, 1,
						   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL,
						   &mapped), -ERANGE);
	free_io_pgtable_ops(dd->pgtbl_ops);

	/* High firmware direct mapping widens the table to 41 bits with low aperture. */
	master.direct_max = fw_iova + SZ_16K - 1;
	dd = kunit_kzalloc(test, sizeof(*dd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dd);
	mutex_init(&dd->init_lock);
	dd->domain.type = IOMMU_DOMAIN_DMA;
	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(dd, &master), 0);
	KUNIT_EXPECT_EQ(test, dd->mask, DMA_BIT_MASK(41));
	KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_start, dma_iova);
	KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_end, dma_iova + 0x7ffff0000ULL - 1);
	mapped = 0;
	KUNIT_EXPECT_EQ(test, apple_dart_map_pages(&dd->domain, fw_iova, SZ_1M, SZ_16K, 1,
						   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL,
						   &mapped), 0);
	KUNIT_EXPECT_EQ(test, mapped, (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&dd->domain, fw_iova),
			(phys_addr_t)SZ_1M);
	mapped = 0;
	KUNIT_EXPECT_EQ(test, apple_dart_map_pages(&dd->domain, dma_iova, SZ_2M, SZ_16K, 1,
						   IOMMU_READ | IOMMU_WRITE, GFP_KERNEL,
						   &mapped), 0);
	KUNIT_EXPECT_EQ(test, mapped, (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&dd->domain, dma_iova),
			(phys_addr_t)SZ_2M);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_dva(dd, fw_iova ^ BIT_ULL(41), &dva),
			-ERANGE);
	iommu_iotlb_gather_init(&gather);
	KUNIT_EXPECT_EQ(test, apple_dart_unmap_pages(&dd->domain, fw_iova, SZ_16K, 1,
						     &gather), (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, apple_dart_unmap_pages(&dd->domain, dma_iova, SZ_16K, 1,
						     &gather), (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, apple_dart_iova_to_phys(&dd->domain, fw_iova), 0);
	free_io_pgtable_ops(dd->pgtbl_ops);
	pm_runtime_disable(dart->dev);
}

/*
 * IOMMU_RESV_TRANSLATED stores the physical address in region->start and the
 * IOVA/DVA in region->dva. High-PA / low-DVA translated regions (such as
 * J813/T8142 ISP firmware carveouts above 1 TiB DRAM mapped at low DVAs) must
 * NOT widen an unlocked 4-level DART out of its 3-level window, while high-DVA
 * translated regions (>1 TiB region->dva) and high IOMMU_RESV_DIRECT regions
 * must widen it.
 */
static void apple_dart_test_direct_resv_max(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_t8110(test, "apple-dart-resv-max");
	struct apple_dart_master_cfg master = {};
	struct apple_dart_domain *dd;
	struct iommu_resv_region isp_fw0 = {
		.start = 0x10000ef0000ULL,
		.dva = 0x0,
		.length = 0xd68000,
		.type = IOMMU_RESV_TRANSLATED,
	};
	struct iommu_resv_region isp_fw1 = {
		.start = 0x100025dc000ULL,
		.dva = 0xd68000,
		.length = 0x984000,
		.type = IOMMU_RESV_TRANSLATED,
	};
	struct iommu_resv_region isp_heap = {
		.start = 0x103dc4e4000ULL,
		.dva = 0x16ec000,
		.length = 0x114000,
		.type = IOMMU_RESV_TRANSLATED,
	};
	struct iommu_resv_region high_resv = {
		.start = 0x20000000000ULL,
		.length = SZ_16K,
		.type = IOMMU_RESV_RESERVED,
	};
	struct iommu_resv_region zero_direct = {
		.start = 0x20000000000ULL,
		.length = 0,
		.type = IOMMU_RESV_DIRECT,
	};
	struct iommu_resv_region wrap_tr = {
		.start = 0x100000000ULL,
		.dva = U64_MAX - SZ_16K + 1,
		.length = SZ_32K,
		.type = IOMMU_RESV_TRANSLATED,
	};
	struct iommu_resv_region high_tr = {
		.start = 0x120000000ULL,
		.dva = 0x10040000000ULL,
		.length = SZ_16K,
		.type = IOMMU_RESV_TRANSLATED,
	};
	struct iommu_resv_region high_direct = {
		.start = 0x10080000000ULL,
		.length = SZ_16K,
		.type = IOMMU_RESV_DIRECT,
	};
	struct iommu_resv_region high_relax = {
		.start = 0x100c0000000ULL,
		.length = SZ_16K,
		.type = IOMMU_RESV_DIRECT_RELAXABLE,
	};
	LIST_HEAD(regions);
	u32 na, ns;

	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->four_level = true;
	dart->locked = false;
	dart->num_streams = 32;
	master.stream_maps[0].dart = dart;
	__set_bit(0, master.stream_maps[0].sidmap);

	/* High-PA / low-DVA translated regions must keep a 35-bit DART 3-level. */
	list_add_tail(&isp_fw0.list, &regions);
	list_add_tail(&isp_fw1.list, &regions);
	list_add_tail(&isp_heap.list, &regions);
	list_add_tail(&high_resv.list, &regions);
	list_add_tail(&zero_direct.list, &regions);
	list_add_tail(&wrap_tr.list, &regions);

	master.dma_min = 0;
	master.dma_max = DMA_BIT_MASK(35);
	master.direct_max = apple_dart_resv_regions_direct_max(&regions);
	KUNIT_EXPECT_EQ(test, master.direct_max, (dma_addr_t)0x17fffffULL);

	dd = kunit_kzalloc(test, sizeof(*dd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dd);
	mutex_init(&dd->init_lock);
	dd->domain.type = IOMMU_DOMAIN_DMA;
	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(dd, &master), 0);
	KUNIT_EXPECT_EQ(test, dd->mask, DMA_BIT_MASK(35));
	KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_start, 0);
	KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_end, DMA_BIT_MASK(35));
	free_io_pgtable_ops(dd->pgtbl_ops);

	/* High-DVA (>1 TiB) translated region widens an unlocked 4-level DART. */
	INIT_LIST_HEAD(&regions);
	list_add_tail(&high_tr.list, &regions);
	master.dma_min = 0x800000000ULL;
	master.dma_max = 0x800000000ULL + 0x7ffff0000ULL - 1;
	master.direct_max = apple_dart_resv_regions_direct_max(&regions);
	KUNIT_EXPECT_EQ(test, master.direct_max, (dma_addr_t)(0x10040000000ULL + SZ_16K - 1));

	dd = kunit_kzalloc(test, sizeof(*dd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dd);
	mutex_init(&dd->init_lock);
	dd->domain.type = IOMMU_DOMAIN_DMA;
	KUNIT_ASSERT_EQ(test, apple_dart_finalize_domain(dd, &master), 0);
	KUNIT_EXPECT_EQ(test, dd->mask, DMA_BIT_MASK(41));
	KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_start, 0x800000000ULL);
	KUNIT_EXPECT_EQ(test, dd->domain.geometry.aperture_end,
			0x800000000ULL + 0x7ffff0000ULL - 1);
	free_io_pgtable_ops(dd->pgtbl_ops);

	/* Direct and direct-relaxable regions use region->start. */
	list_add_tail(&high_direct.list, &regions);
	KUNIT_EXPECT_EQ(test, apple_dart_resv_regions_direct_max(&regions),
			(dma_addr_t)(0x10080000000ULL + SZ_16K - 1));
	list_add_tail(&high_relax.list, &regions);
	KUNIT_EXPECT_EQ(test, apple_dart_resv_regions_direct_max(&regions),
			(dma_addr_t)(0x100c0000000ULL + SZ_16K - 1));

	/* End-to-end OF path picks the translated DVA end rather than phys. */
	if (!of_property_read_u32(of_root, "#address-cells", &na) && na == 2 &&
	    !of_property_read_u32(of_root, "#size-cells", &ns) && ns == 2) {
		struct device_node *np __free(device_node) = NULL;
		struct device *dev;

		KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, apple_dart_ave_text_test), 0);
		np = of_find_node_by_path("/kunit-ave-bus/encoder");
		KUNIT_ASSERT_NOT_NULL(test, np);
		dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dev);
		dev->of_node = np;
		KUNIT_EXPECT_EQ(test, apple_dart_direct_resv_max(dev),
				(dma_addr_t)0x10000287fffULL);
	}

	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_mtp_narrow_validation(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	struct apple_dart_master_cfg cfg = {};
	struct dev_iommu iommu = { .priv = &cfg };
	struct device dev = { .iommu = &iommu };

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	dart->pgsize = PAGE_SIZE;
	dart->ias = 42;
	dart->four_level = true;
	dart->dma_min = 0x10000004000ULL;
	dart->dma_max = 0x100ffff3fffULL;
	dart->dma_offset = 0;

	/* Valid J616s-shaped 16 KiB-aligned no-map carveouts inside window. */
	KUNIT_EXPECT_TRUE(test, apple_dart_mtp_region_valid(dart, 0x100fffe0000ULL, 0x8000));
	KUNIT_EXPECT_TRUE(test, apple_dart_mtp_region_valid(dart, 0x100fffe8000ULL, 0x4000));
	KUNIT_EXPECT_TRUE(test, apple_dart_mtp_region_valid(dart, 0x100fffec000ULL, 0x4000));

	/* Stream binding validation: stream 0 required, remap targets must be bound. */
	{
		DECLARE_BITMAP(dt_sids, DART_MAX_STREAMS) = {};

		dart->num_streams = 16;
		/* Stale J713 DTB: binds stream 1 without stream 0 -> refuse narrowing. */
		__set_bit(1, dt_sids);
		KUNIT_EXPECT_FALSE(test, apple_dart_mtp_streams_valid(dart, dt_sids));

		/* Updated T8132/T604x DTB: stream 0 bound, streams 1..3 remapped to 0 -> allow. */
		bitmap_zero(dt_sids, DART_MAX_STREAMS);
		__set_bit(0, dt_sids);
		for (unsigned int s = 1; s <= 3; s++) {
			__set_bit(s, dart->remapped);
			dart->remap_target[s] = 0;
		}
		KUNIT_EXPECT_TRUE(test, apple_dart_mtp_streams_valid(dart, dt_sids));

		/* Remap pointing to an unbound stream must be refused. */
		dart->remap_target[3] = 2;
		KUNIT_EXPECT_FALSE(test, apple_dart_mtp_streams_valid(dart, dt_sids));
		bitmap_zero(dart->remapped, DART_MAX_STREAMS);
	}

	/* Unaligned, zero-size, out-of-window, non-zero offset, or too narrow IAS refused. */
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x100fffe0000ULL, 0));
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x100fffe1000ULL, 0x4000));
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x100fffe0000ULL, 0x2000));
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x10000000000ULL, 0x4000));
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x100ffff0000ULL, 0x8000));
	dart->dma_offset = 0x4000;
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x100fffe0000ULL, 0x4000));
	dart->dma_offset = 0;
	dart->ias = 36;
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_region_valid(dart, 0x100fffe0000ULL, 0x4000));
	dart->ias = 42;

	/* Default domain type selects strict DMA once retained_mtp_narrow is set. */
	cfg.stream_maps[0].dart = dart;
	dart->retained_mtp_narrow = true;
	KUNIT_EXPECT_EQ(test, apple_dart_def_domain_type(&dev), IOMMU_DOMAIN_DMA);
	KUNIT_EXPECT_FALSE(test, apple_dart_supports_cache_coherency(dart));
}

static void apple_dart_test_mtp_narrow_transition(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	struct apple_dart_stream_map stream_map = { .dart = dart };
	u32 tcr_4l = DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL;
	unsigned int sid;

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	dart->four_level = true;
	dart->version = 0x0202;
	dart->retained_mtp_narrow = true;

	/* Pre-seed all 16 streams in bypass, plus stale TTBRs on unused streams. */
	for (sid = 0; sid < dart->num_streams; sid++) {
		writel(DART_T8110_TCR_BYPASS_DART, dart->regs + DART_TCR(dart, sid));
		writel(DART_T8110_TTBR_VALID | 0x1234U, dart->regs + DART_TTBR(dart, sid, 0));
	}
	/* Mirror T6040/T6041 dart-mtp static remaps: SID 1..3 -> SID 0. */
	for (sid = 1; sid <= 3; sid++) {
		__set_bit(sid, dart->remapped);
		dart->remap_target[sid] = 0;
	}
	__set_bit(0, stream_map.sidmap);

	KUNIT_ASSERT_EQ(test, apple_dart_narrow_live_mtp_streams(dart, &stream_map, 4), 0);
	KUNIT_EXPECT_TRUE(test, dart->retained_mtp_narrowed);

	/* SID 0 translates in 4-level mode; SID 1..3 remap to SID 0; SID 4..15 disabled. */
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), tcr_4l);
	for (sid = 1; sid <= 3; sid++) {
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				DART_T8110_TCR_REMAP_ENABLE | FIELD_PREP(DART_T8110_TCR_REMAP, 0));
	}
	for (sid = 4; sid < dart->num_streams; sid++) {
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				dart->hw->tcr_disabled);
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, sid, 0)), 0U);
	}

	/*
	 * Verify deep-sleep S2R restore: save narrowed registers, clobber hardware
	 * back to boot-loader bypass, and confirm apple_dart_resume() restores
	 * translation, remaps, and disabled unused streams cleanly.
	 */
	dev_set_drvdata(dart->dev, dart);
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);
	for (sid = 0; sid < dart->num_streams; sid++) {
		writel(DART_T8110_TCR_BYPASS_DART, dart->regs + DART_TCR(dart, sid));
		writel(0, dart->regs + DART_TTBR(dart, sid, 0));
	}
	KUNIT_ASSERT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)),
			DART_T8110_TTBR_VALID | 0x1234U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)),
			DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL);
	for (sid = 1; sid <= 3; sid++) {
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				DART_T8110_TCR_REMAP_ENABLE | FIELD_PREP(DART_T8110_TCR_REMAP, 0));
	}
	for (sid = 4; sid < dart->num_streams; sid++) {
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				dart->hw->tcr_disabled);
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, sid, 0)), 0U);
	}
}

#ifdef CONFIG_APPLE_GL2_DMA_MEDIATION
struct apple_dart_gl2_mock {
	unsigned int mmio_writes;
	void __iomem *last_addr;
	u32 last_val;
	int inject_mmio_err;
	int inject_register_err;
	bool eagain_once;
	unsigned int check_pa_calls;
	phys_addr_t blocked_pa;
};

static struct apple_dart_gl2_mock *apple_dart_gl2_active_mock;

static int apple_dart_mock_write_mmio32(void __iomem *addr, u32 val)
{
	struct apple_dart_gl2_mock *m = apple_dart_gl2_active_mock;

	if (!m)
		return -EINVAL;
	m->mmio_writes++;
	m->last_addr = addr;
	m->last_val = val;
	if (m->eagain_once) {
		m->eagain_once = false;
		return -EAGAIN;
	}
	if (m->inject_mmio_err)
		return m->inject_mmio_err;
	writel(val, addr);
	return 0;
}

static int apple_dart_mock_check_pa(phys_addr_t pa, size_t size)
{
	struct apple_dart_gl2_mock *m = apple_dart_gl2_active_mock;

	if (!m)
		return -EINVAL;
	m->check_pa_calls++;
	if (pa == m->blocked_pa)
		return -EACCES;
	return 0;
}

static int apple_dart_mock_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				     bool is_dart2)
{
	return 0;
}

static int apple_dart_mock_untype_pt(phys_addr_t pa)
{
	return 0;
}

static int apple_dart_mock_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				       u32 level, bool allow_mmio)
{
	return 0;
}

static int apple_dart_mock_cmpxchg_entry(phys_addr_t table_pa, u32 index,
					 u64 expected_old, u64 new_pte,
					 u32 level, bool allow_mmio,
					 u64 *actual_old_out)
{
	return 0;
}

static int apple_dart_mock_write_range(phys_addr_t table_pa, u32 start_idx,
				       u32 count, u64 first_pte, u64 pa_step,
				       bool clear, bool allow_mmio,
				       u64 *fail_idx_out)
{
	return 0;
}

static int apple_dart_mock_register_mmio(phys_addr_t pa_base, size_t size,
					 u32 flags)
{
	struct apple_dart_gl2_mock *m = apple_dart_gl2_active_mock;

	if (!m)
		return -EINVAL;
	return m->inject_register_err;
}

static const struct apple_gl2_dma_ops apple_dart_mock_gl2_ops = {
	.dart_retype_pt		= apple_dart_mock_retype_pt,
	.dart_untype_pt		= apple_dart_mock_untype_pt,
	.dart_write_entry	= apple_dart_mock_write_entry,
	.dart_cmpxchg_entry	= apple_dart_mock_cmpxchg_entry,
	.dart_write_range	= apple_dart_mock_write_range,
	.dart_register_mmio	= apple_dart_mock_register_mmio,
	.dart_write_mmio32	= apple_dart_mock_write_mmio32,
	.dma_check_pa		= apple_dart_mock_check_pa,
};

static void apple_dart_gl2_unregister_action(void *ctx)
{
	apple_gl2_dma_ops_unregister(&apple_dart_mock_gl2_ops);
	apple_dart_gl2_active_mock = NULL;
}

static int apple_dart_gl2_stub_map_pages(struct io_pgtable_ops *ops,
					 unsigned long iova, phys_addr_t paddr,
					 size_t pgsize, size_t pgcount,
					 int prot, gfp_t gfp, size_t *mapped)
{
	if (mapped)
		*mapped = pgsize * pgcount;
	return 0;
}

static void apple_dart_test_gl2_dma_mediation(struct kunit *test)
{
	struct apple_dart_gl2_mock mock = { .blocked_pa = 0x100080000ULL };
	struct apple_dart *dart;
	struct apple_dart_domain *dd;
	struct io_pgtable_ops stub_ops = {
		.map_pages = apple_dart_gl2_stub_map_pages,
	};
	u32 *regs;
	size_t mapped = 0;

	if (apple_gl2_dma_dart_active() || apple_gl2_dma_sart_active())
		kunit_skip(test, "live GL2 DMA mediation active");

	regs = kunit_kzalloc(test, SZ_32K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->regs = (void __iomem __force *)regs;

	/* Inactive pass-through writes straight to regs without ops. */
	apple_dart_writel(dart, 0x11223344U, 0x100);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x100), 0x11223344U);

	/* When mediation is inactive, T8110 lock check stays PROTECT-only. */
	dart->hw = &apple_dart_hw_t8110;
	writel(DART_T8110_PROTECT_TTBR_TCR, dart->regs + DART_T8110_PROTECT);
	writel(0, dart->regs + DART_T8110_PROTECT_LOCK);
	KUNIT_EXPECT_TRUE(test, apple_dart_is_hw_locked(dart));
	writel(0, dart->regs + DART_T8110_PROTECT);

	apple_dart_gl2_active_mock = &mock;
	KUNIT_ASSERT_EQ(test,
			apple_gl2_dma_ops_register(&apple_dart_mock_gl2_ops,
						   true, false), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_dart_gl2_unregister_action,
						  NULL), 0);

	/* Active mediation routes DART MMIO writes through dart_write_mmio32. */
	apple_dart_writel(dart, 0xdeadbeefU, 0x200);
	KUNIT_EXPECT_EQ(test, mock.mmio_writes, 1U);
	KUNIT_EXPECT_PTR_EQ(test, mock.last_addr, dart->regs + 0x200);
	KUNIT_EXPECT_EQ(test, mock.last_val, 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x200), 0xdeadbeefU);

	/* Unmediated DARTs write directly to regs without calling dart_write_mmio32. */
	dart->gl2_unmediated = true;
	apple_dart_writel(dart, 0x55aa55aaU, 0x204);
	KUNIT_EXPECT_EQ(test, mock.mmio_writes, 1U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x204), 0x55aa55aaU);
	dart->gl2_unmediated = false;

	/* Checked TLB command propagates monitor MMIO refusal instead of returning 0. */
	{
		struct apple_dart_stream_map sm = { .dart = dart };

		spin_lock_init(&dart->lock);
		dart->num_streams = 16;
		__set_bit(0, sm.sidmap);
		mock.inject_mmio_err = -EACCES;
		KUNIT_EXPECT_EQ(test,
				apple_dart_t8110_hw_tlb_command_range(
					&sm, DART_T8110_TLB_CMD_OP_FLUSH_SID,
					false, 0, 0),
				-EACCES);

		/* TTBR and TCR writers propagate monitor refusals instead of dropping them. */
		dart->hw = &apple_dart_hw_t8110;
		KUNIT_EXPECT_EQ(test, apple_dart_hw_set_ttbr(&sm, 0, 0x100000000ULL), -EACCES);
		KUNIT_EXPECT_EQ(test, apple_dart_hw_clear_all_ttbrs(&sm), -EACCES);
		KUNIT_EXPECT_EQ(test, apple_dart_hw_enable_translation(&sm, 3), -EACCES);
		KUNIT_EXPECT_EQ(test, apple_dart_hw_disable_dma(&sm), -EACCES);
		mock.inject_mmio_err = 0;

		/* TTBR writers flush each stream and retry once on -EAGAIN. */
		mock.eagain_once = true;
		KUNIT_EXPECT_EQ(test, apple_dart_hw_set_ttbr(&sm, 0, 0x100000000ULL), 0);
		KUNIT_EXPECT_FALSE(test, mock.eagain_once);
		mock.eagain_once = true;
		KUNIT_EXPECT_EQ(test, apple_dart_hw_clear_all_ttbrs(&sm), 0);
		KUNIT_EXPECT_FALSE(test, mock.eagain_once);

		/* T8110 hardware lock requires both PROTECT and PROTECT_LOCK bit 0. */
		writel(DART_T8110_PROTECT_TTBR_TCR, dart->regs + DART_T8110_PROTECT);
		writel(0, dart->regs + DART_T8110_PROTECT_LOCK);
		KUNIT_EXPECT_FALSE(test, apple_dart_is_hw_locked(dart));
		writel(0, dart->regs + DART_T8110_PROTECT);
		writel(DART_T8110_PROTECT_TTBR_TCR, dart->regs + DART_T8110_PROTECT_LOCK);
		KUNIT_EXPECT_FALSE(test, apple_dart_is_hw_locked(dart));
		writel(DART_T8110_PROTECT_TTBR_TCR, dart->regs + DART_T8110_PROTECT);
		KUNIT_EXPECT_TRUE(test, apple_dart_is_hw_locked(dart));
		writel(0, dart->regs + DART_T8110_PROTECT);
		writel(0, dart->regs + DART_T8110_PROTECT_LOCK);

		/* Sleep/CIO power helpers honor the mediated flag and propagate errors. */
		{
			u32 before = mock.mmio_writes;

			dart_power_mask_errors(dart->regs, true, false);
			KUNIT_EXPECT_EQ(test, mock.mmio_writes, before);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_POWER_ERROR_MASK), ~0U);
			KUNIT_EXPECT_EQ(test, dart_power_write(dart->regs, 0x210, 0x1234U, false),
					0);
			KUNIT_EXPECT_EQ(test, mock.mmio_writes, before);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x210), 0x1234U);

			writel(0, dart->regs + 0x80);
			writel(0, dart->regs + 0x604);
			KUNIT_EXPECT_EQ(test, dart_power_flush(dart->regs, true, false), 0);
			KUNIT_EXPECT_EQ(test, mock.mmio_writes, before);

			KUNIT_EXPECT_EQ(test, dart_power_write(dart->regs, 0x210, 0x5678U, true),
					0);
			KUNIT_EXPECT_EQ(test, mock.mmio_writes, before + 1U);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x210), 0x5678U);

			mock.inject_mmio_err = -EACCES;
			KUNIT_EXPECT_EQ(test, dart_power_write(dart->regs, 0x210, 0x9999U, true),
					-EACCES);
			KUNIT_EXPECT_EQ(test, dart_power_flush(dart->regs, false, true), -EACCES);
			mock.inject_mmio_err = 0;

			/* Sleep passthrough bypass must fail closed on a mediated DART. */
			dart->retained_mtp_narrowed = true;
			dart->supports_bypass = true;
			dart->sleep_passthrough_active = false;
			dart->sleep_passthrough_entry_err = false;
			dart->sleep_passthrough_gl2_refused = false;
			dart->sleep_passthrough_failed = false;
			apple_dart_sleep_passthrough_enter_one(dart);
			KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_active);
			KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_gl2_refused);
			KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_entry_err);
			KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_failed);
			dart->retained_mtp_narrowed = false;
			dart->supports_bypass = false;
			dart->sleep_passthrough_gl2_refused = false;
			dart->sleep_passthrough_failed = false;

			/* register_mmio preserves -EACCES distinct from -EOPNOTSUPP. */
			mock.inject_register_err = -EACCES;
			KUNIT_EXPECT_EQ(test,
					apple_gl2_dma_dart_register_mmio(0x390000000ULL,
									 SZ_16K, 0),
					-EACCES);
			mock.inject_register_err = -EOPNOTSUPP;
			KUNIT_EXPECT_EQ(test,
					apple_gl2_dma_dart_register_mmio(0x390000000ULL,
									 SZ_16K, 0),
					-EOPNOTSUPP);
			mock.inject_register_err = 0;

			/* apple_dart_writel_addr() routes by gl2_unmediated and returns rc. */
			dart->gl2_unmediated = true;
			mock.inject_mmio_err = -EACCES;
			before = mock.mmio_writes;
			KUNIT_EXPECT_EQ(test,
					apple_dart_writel_addr(dart, 0x13572468U,
							       dart->regs + 0x208),
					0);
			KUNIT_EXPECT_EQ(test, mock.mmio_writes, before);
			KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x208), 0x13572468U);
			dart->gl2_unmediated = false;
			KUNIT_EXPECT_EQ(test,
					apple_dart_writel_addr(dart, 0x24681357U,
							       dart->regs + 0x208),
					-EACCES);
			KUNIT_EXPECT_EQ(test, mock.mmio_writes, before + 1U);
			mock.inject_mmio_err = 0;
			/* Refuse mixing mediated and unmediated DARTs in one domain. */
			{
				struct apple_dart *d_unmed;
				struct apple_dart_domain *mix_dom;
				struct apple_dart_master_cfg mix_cfg = {
					.dma_min = 0,
					.dma_max = DMA_BIT_MASK(36),
				};

				d_unmed = kunit_kzalloc(test, sizeof(*d_unmed), GFP_KERNEL);
				mix_dom = kunit_kzalloc(test, sizeof(*mix_dom), GFP_KERNEL);
				KUNIT_ASSERT_NOT_NULL(test, d_unmed);
				KUNIT_ASSERT_NOT_NULL(test, mix_dom);
				mutex_init(&mix_dom->init_lock);
				dart->pgsize = SZ_16K;
				dart->ias = 36;
				dart->oas = 36;
				d_unmed->gl2_unmediated = true;
				d_unmed->pgsize = SZ_16K;
				d_unmed->ias = 36;
				d_unmed->oas = 36;
				mix_cfg.stream_maps[0].dart = dart;
				mix_cfg.stream_maps[1].dart = d_unmed;
				KUNIT_EXPECT_EQ(test,
						__apple_dart_finalize_domain(mix_dom, &mix_cfg),
						-EACCES);
				KUNIT_EXPECT_FALSE(test, mix_dom->finalized);
				KUNIT_EXPECT_NULL(test, mix_dom->stream_maps[0].dart);

				/* Also refuse attaching unmediated DART to finalized domain. */
				mix_dom->finalized = true;
				mix_dom->stream_maps[0].dart = dart;
				mix_cfg.stream_maps[0].dart = d_unmed;
				mix_cfg.stream_maps[1].dart = NULL;
				KUNIT_EXPECT_EQ(test,
						__apple_dart_finalize_domain(mix_dom, &mix_cfg),
						-EACCES);

				/* Unmediated DART keeps PROTECT-only when mediation is active. */
				dart->hw = &apple_dart_hw_t8110;
				dart->gl2_unmediated = true;
				writel(DART_T8110_PROTECT_TTBR_TCR,
				       dart->regs + DART_T8110_PROTECT);
				writel(0, dart->regs + DART_T8110_PROTECT_LOCK);
				KUNIT_EXPECT_TRUE(test, apple_dart_is_hw_locked(dart));
				dart->gl2_unmediated = false;
				KUNIT_EXPECT_FALSE(test, apple_dart_is_hw_locked(dart));
				writel(0, dart->regs + DART_T8110_PROTECT);
			}
		}
	}

	/*
	 * map_pages skips the redundant dma_check_pa pre-check because
	 * io-pgtable-dart's dart_init_pte() already validates every entry
	 * atomically inside GL2_PT_OP_DART_WRITE_RANGE.
	 */
	dd = kunit_kzalloc(test, sizeof(*dd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dd);
	dd->pgtbl_ops = &stub_ops;
	dd->mask = DMA_BIT_MASK(36);

	/* Zero pgcount returns 0 without calling dma_check_pa. */
	KUNIT_EXPECT_EQ(test,
			apple_dart_map_pages_unguarded(&dd->domain, 0,
						       mock.blocked_pa,
						       SZ_16K, 0,
						       IOMMU_READ | IOMMU_WRITE,
						       GFP_KERNEL, &mapped),
			0);
	KUNIT_EXPECT_EQ(test, mock.check_pa_calls, 0U);

	/* Non-MMIO map_pages delegates validation to ops->map_pages (0 pre-check calls). */
	KUNIT_EXPECT_EQ(test,
			apple_dart_map_pages_unguarded(&dd->domain, 0,
						       0x200000000ULL,
						       SZ_16K, 1,
						       IOMMU_READ | IOMMU_WRITE,
						       GFP_KERNEL, &mapped),
			0);
	KUNIT_EXPECT_EQ(test, mapped, (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, mock.check_pa_calls, 0U);

	/* IOMMU_MMIO also performs 0 pre-check calls (enforced in write_range). */
	mapped = 0;
	KUNIT_EXPECT_EQ(test,
			apple_dart_map_pages_unguarded(&dd->domain, SZ_16K,
						       mock.blocked_pa,
						       SZ_16K, 1,
						       IOMMU_READ | IOMMU_WRITE | IOMMU_MMIO,
						       GFP_KERNEL, &mapped),
			0);
	KUNIT_EXPECT_EQ(test, mapped, (size_t)SZ_16K);
	KUNIT_EXPECT_EQ(test, mock.check_pa_calls, 0U);

	/* Mediated DARTs refuse identity/bypass attach with -EPERM and default to DMA. */
	{
		struct device *dev = kunit_device_register(test, "gl2-dart-id");
		struct apple_dart_master_cfg *cfg;

		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
		dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dev->iommu);
		cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, cfg);
		cfg->supports_bypass = 1;
		cfg->stream_maps[0].dart = dart;
		dart->pgsize = PAGE_SIZE * 4;
		dev->iommu->priv = cfg;

		KUNIT_EXPECT_EQ(test, apple_dart_def_domain_type(dev), IOMMU_DOMAIN_DMA);
		KUNIT_EXPECT_EQ(test,
				apple_dart_attach_dev_identity_unguarded(
					&apple_dart_identity_domain, dev, NULL),
				-EPERM);
		dev->iommu = NULL;
	}
}
static struct device *apple_dart_test_gl2_master(struct kunit *test,
						 const char *name,
						 struct apple_dart *dart,
						 unsigned long sidmask)
{
	struct apple_dart_master_cfg *cfg;
	struct device *dev;

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->iommu = kunit_kzalloc(test, sizeof(*dev->iommu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->iommu);
	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	cfg->stream_maps[0].dart = dart;
	cfg->stream_maps[0].sidmap[0] = sidmask;
	dev->iommu->priv = cfg;
	return dev;
}

static void apple_dart_test_gl2_release_shared_sid(struct kunit *test)
{
	struct apple_dart_gl2_mock mock = {};
	struct device *dev_a, *dev_b, *dev_c, *dev_d, *dev_err;
	struct iommu_group *g_a, *g_b, *g_c, *g_d;
	struct apple_dart *dart;
	const u32 ttbr2 = DART_T8110_TTBR_VALID | 0x100U;
	const u32 ttbr3 = DART_T8110_TTBR_VALID | 0x200U;
	u32 before;

	if (apple_gl2_dma_dart_active() || apple_gl2_dma_sart_active())
		kunit_skip(test, "live GL2 DMA mediation active");

	dart = apple_dart_test_t8110(test, "apple-dart-gl2-rel");
	dart->num_streams = 4;
	spin_lock_init(&dart->pm_gate_lock);
	init_waitqueue_head(&dart->pm_wq);
	sema_init(&dart->v27_lifecycle, 1);
	INIT_LIST_HEAD(&dart->v27_clients);

	apple_dart_gl2_active_mock = &mock;
	KUNIT_ASSERT_EQ(test,
			apple_gl2_dma_ops_register(&apple_dart_mock_gl2_ops,
						   true, false), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_dart_gl2_unregister_action,
						  NULL), 0);

	writel(dart->hw->tcr_enabled, dart->regs + DART_TCR(dart, 2));
	writel(ttbr2, dart->regs + DART_TTBR(dart, 2, 0));
	writel(dart->hw->tcr_enabled, dart->regs + DART_TCR(dart, 3));
	writel(ttbr3, dart->regs + DART_TTBR(dart, 3, 0));

	/* err_release before group assignment leaves counts and MMIO untouched. */
	dev_err = apple_dart_test_gl2_master(test, "gl2-rel-err0", dart, BIT(2));
	apple_dart_release_device(dev_err);
	dev_err->iommu = NULL;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 0U);
	KUNIT_EXPECT_EQ(test, mock.mmio_writes, 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)), ttbr2);

	/* dev_a creates the group with shared SID 2 and exclusive SID 3; dev_b joins it. */
	dev_a = apple_dart_test_gl2_master(test, "gl2-rel-a", dart, BIT(2) | BIT(3));
	g_a = apple_dart_device_group(dev_a);
	KUNIT_ASSERT_FALSE(test, IS_ERR(g_a));
	dev_a->iommu_group = g_a;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 1U);
	KUNIT_EXPECT_EQ(test, dart->sid_users[3], 1U);

	dev_b = apple_dart_test_gl2_master(test, "gl2-rel-b", dart, BIT(2));
	g_b = apple_dart_device_group(dev_b);
	KUNIT_ASSERT_PTR_EQ(test, g_b, g_a);
	dev_b->iommu_group = g_b;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 2U);
	KUNIT_EXPECT_EQ(test, dart->sid_users[3], 1U);

	dev_d = apple_dart_test_gl2_master(test, "gl2-rel-d", dart, BIT(2));
	g_d = apple_dart_device_group(dev_d);
	KUNIT_ASSERT_PTR_EQ(test, g_d, g_a);
	dev_d->iommu_group = g_d;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 3U);

	/* Releasing dev_d when SID 2 still has other users writes no MMIO at all. */
	apple_dart_release_device(dev_d);
	dev_d->iommu_group = NULL;
	dev_d->iommu = NULL;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 2U);
	KUNIT_EXPECT_EQ(test, mock.mmio_writes, 0U);
	iommu_group_put(g_d);

	/* An ungrouped err_release while SID 2 is active must not decrement or touch HW. */
	dev_err = apple_dart_test_gl2_master(test, "gl2-rel-err1", dart, BIT(2));
	apple_dart_release_device(dev_err);
	dev_err->iommu = NULL;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 2U);
	KUNIT_EXPECT_EQ(test, mock.mmio_writes, 0U);

	/* Releasing dev_a tears down exclusive SID 3 only; shared SID 2 stays live. */
	apple_dart_release_device(dev_a);
	dev_a->iommu_group = NULL;
	dev_a->iommu = NULL;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 1U);
	KUNIT_EXPECT_EQ(test, dart->sid_users[3], 0U);
	KUNIT_EXPECT_GT(test, mock.mmio_writes, 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), dart->hw->tcr_enabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)), ttbr2);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 3)), dart->hw->tcr_disabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 3, 0)), 0U);

	/* Releasing dev_b drops SID 2 to zero and clears its TCR and TTBR. */
	before = mock.mmio_writes;
	apple_dart_release_device(dev_b);
	dev_b->iommu_group = NULL;
	dev_b->iommu = NULL;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 0U);
	KUNIT_EXPECT_GT(test, mock.mmio_writes, before);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 2)), dart->hw->tcr_disabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)), 0U);

	iommu_group_put(g_b);
	iommu_group_put(g_a);

	/* Re-probing after removal restores count to 1 and cleanly tears down again. */
	writel(dart->hw->tcr_enabled, dart->regs + DART_TCR(dart, 2));
	writel(ttbr2, dart->regs + DART_TTBR(dart, 2, 0));
	dev_c = apple_dart_test_gl2_master(test, "gl2-rel-c", dart, BIT(2));
	g_c = apple_dart_device_group(dev_c);
	KUNIT_ASSERT_FALSE(test, IS_ERR(g_c));
	dev_c->iommu_group = g_c;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 1U);
	apple_dart_release_device(dev_c);
	dev_c->iommu_group = NULL;
	dev_c->iommu = NULL;
	KUNIT_EXPECT_EQ(test, dart->sid_users[2], 0U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 2, 0)), 0U);
	iommu_group_put(g_c);

	pm_runtime_disable(dart->dev);
}
#endif

static void apple_dart_test_mtp_narrow_dapf_range(struct kunit *test)
{
	const struct resource dram[] = {
		{ .start = 0x100fffe4000ULL, .end = 0x100fffe7fffULL },
		{ .start = 0x100fffe8000ULL, .end = 0x100fffeffffULL },
	};
	struct apple_dart *dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	phys_addr_t pstart = 0;
	size_t plen = 0;

	if (PAGE_SIZE != SZ_16K)
		kunit_skip(test, "needs 16 KiB kernel pages");
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->four_level = true;
	dart->dma_min = 0x10000004000ULL;
	dart->dma_max = 0x100ffff3fffULL;

	/* Single-page MMIO window below dma_min rounds outward to one 16 KiB page. */
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_page_range(dart, 0x3882d0018ULL, 0x3882d0113ULL,
							 dram, ARRAY_SIZE(dram), &pstart, &plen));
	KUNIT_EXPECT_EQ(test, pstart, (phys_addr_t)0x3882d0000ULL);
	KUNIT_EXPECT_EQ(test, plen, (size_t)SZ_16K);

	/* Window ending inside the same 16 KiB page stays 16 KiB; crossing becomes 32 KiB. */
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_page_range(dart, 0x390eec000ULL, 0x390eee000ULL,
							 dram, ARRAY_SIZE(dram), &pstart, &plen));
	KUNIT_EXPECT_EQ(test, plen, (size_t)SZ_16K);
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_page_range(dart, 0x390eec000ULL, 0x390ef0000ULL,
							 dram, ARRAY_SIZE(dram), &pstart, &plen));
	KUNIT_EXPECT_EQ(test, plen, (size_t)(2 * SZ_16K));

	/* Reversed order and ranges rounding down to page 0 are rejected. */
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x3882d0100ULL, 0x3882d00ffULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x0ULL, 0x3ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x1000ULL, 0x2000ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));

	/* Overlap with reserved DRAM (even after page rounding) is rejected. */
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x100fffe4000ULL, 0x100fffe4003ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x100fffe0000ULL, 0x100fffe4000ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x100fffefffcULL, 0x100ffff0003ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));

	/* Outside [dma_min, dma_max] requires a 4-level table. */
	dart->four_level = false;
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x3882d0018ULL, 0x3882d0113ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_page_range(dart, 0x10000008000ULL, 0x10000008003ULL,
							 dram, ARRAY_SIZE(dram), NULL, NULL));
	dart->four_level = true;

	/* Address-width, offset, and zero dma_max bounds are enforced. */
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, BIT_ULL(41), BIT_ULL(41) + 3,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	/*
	 * Top-of-u64-space window: rejected by the IAS/OAS width check (not
	 * overflow, because raw_end | mask cannot overflow and pstart >= pgsize).
	 */
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, U64_MAX - 3, U64_MAX,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	dart->oas = 36;
	dart->dma_min = 0;
	dart->dma_max = DMA_BIT_MASK(42);
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, BIT_ULL(36), BIT_ULL(36) + 3,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	dart->oas = 42;
	dart->dma_offset = SZ_16K;
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x3882d0018ULL, 0x3882d0113ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
	dart->dma_offset = 0;
	dart->dma_max = 0;
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_page_range(dart, 0x3882d0018ULL, 0x3882d0113ULL,
							  dram, ARRAY_SIZE(dram), NULL, NULL));
}

static void apple_dart_test_mtp_narrow_dapf_policy(struct kunit *test)
{
	static const __be64 valid_j713[] = {
		cpu_to_be64(0x38828c000ULL), cpu_to_be64(0x38828c06fULL),
		cpu_to_be64(0x38829c800ULL), cpu_to_be64(0x38829c9a7ULL),
		cpu_to_be64(0x3882d0018ULL), cpu_to_be64(0x3882d0113ULL),
		cpu_to_be64(0x3882bc020ULL), cpu_to_be64(0x3882bc023ULL),
		cpu_to_be64(0x388240324ULL), cpu_to_be64(0x388240327ULL),
		cpu_to_be64(0x39060c110ULL), cpu_to_be64(0x39060c81fULL),
		cpu_to_be64(0x390668000ULL), cpu_to_be64(0x390668003ULL),
		cpu_to_be64(0x390eec000ULL), cpu_to_be64(0x390eee000ULL),
		cpu_to_be64(0x3881f006cULL), cpu_to_be64(0x3881f007bULL),
	};
	static const __be64 odd[] = { cpu_to_be64(0x3882d0018ULL) };
	static const __be64 reversed[] = {
		cpu_to_be64(0x3882d0113ULL), cpu_to_be64(0x3882d0018ULL),
	};
	static const char handoff_mtp[] = "/arm-io/aop\0/arm-io/mtp\0/arm-io/pmp";
	static const char handoff_other[] = "/arm-io/aop\0/arm-io/pmp";
	static const char compat_mtp[] = "apple,mtp";
	static const char compat_other[] = "apple,aop";
	static const __be32 ctrl[] = { cpu_to_be32(0x31) };
	struct resource dram = { .start = 0x100fffe4000ULL, .end = 0x100fffe7fffULL };
	struct property prop_ranges = { .name = "apple,dapf-ranges" };
	struct property prop_ctrl = {
		.name = "apple,dapf-ctrl",
		.length = sizeof(ctrl),
		.value = (void *)ctrl,
	};
	struct property prop_handoff = {
		.name = "linux-enablement-mac,dapf-handoff",
		.length = sizeof(handoff_mtp),
		.value = (void *)handoff_mtp,
	};
	struct property prop_compat = {
		.name = "compatible",
		.length = sizeof(compat_mtp),
		.value = (void *)compat_mtp,
	};
	struct device_node dart_np = {};
	struct device_node client_np = { .properties = &prop_compat };
	struct device_node chosen_np = { .properties = &prop_handoff };
	struct platform_device *pdev;
	struct apple_dart *dart;
	const char *reason = NULL;
	__be64 *too_many;

	if (PAGE_SIZE != SZ_16K)
		kunit_skip(test, "needs 16 KiB kernel pages");
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	pdev->dev.init_name = "apple-dart-mtp-dapf-test";
	pdev->dev.of_node = &dart_np;
	dart->dev = &pdev->dev;
	dart->pgsize = SZ_16K;
	dart->ias = 42;
	dart->oas = 42;
	dart->four_level = true;
	dart->dma_min = 0x10000004000ULL;
	dart->dma_max = 0x100ffff3fffULL;

	/* No DAPF handoff and no ranges: narrowing allowed (unchanged). */
	prop_handoff.value = (void *)handoff_other;
	prop_handoff.length = sizeof(handoff_other);
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_needs_dapf(dart, &client_np, &chosen_np));
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						    &dram, 1, &reason));

	/* Active MTP DAPF handoff without apple,dapf-ranges: refuse and name property. */
	prop_handoff.value = (void *)handoff_mtp;
	prop_handoff.length = sizeof(handoff_mtp);
	KUNIT_EXPECT_TRUE(test, apple_dart_mtp_needs_dapf(dart, &client_np, &chosen_np));
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						     &dram, 1, &reason));
	KUNIT_ASSERT_NOT_NULL(test, reason);
	KUNIT_EXPECT_NOT_NULL(test, strstr(reason, "apple,dapf-ranges"));

	/* Non-MTP client ignores /arm-io/mtp handoff; mapped dart->dapf requires ranges. */
	prop_compat.value = (void *)compat_other;
	prop_compat.length = sizeof(compat_other);
	KUNIT_EXPECT_FALSE(test, apple_dart_mtp_needs_dapf(dart, &client_np, &chosen_np));
	dart->dapf = (__force void __iomem *)0x1000;
	KUNIT_EXPECT_TRUE(test, apple_dart_mtp_needs_dapf(dart, &client_np, NULL));
	dart->dapf = NULL;
	prop_compat.value = (void *)compat_mtp;
	prop_compat.length = sizeof(compat_mtp);

	/* Valid nine J713 ranges satisfy both narrowing validation and mapping-only parse. */
	prop_ranges.value = (void *)valid_j713;
	prop_ranges.length = sizeof(valid_j713);
	dart_np.properties = &prop_ranges;
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						    &dram, 1, &reason));
	KUNIT_EXPECT_EQ(test, apple_dart_dapf_parse(pdev, dart), 0);
	KUNIT_EXPECT_NULL(test, dart->dapf);
	KUNIT_EXPECT_EQ(test, dart->dapf_count, 0U);

	/* Replay properties without a "dapf" register window are still rejected. */
	prop_ranges.next = &prop_ctrl;
	KUNIT_EXPECT_EQ(test, apple_dart_dapf_parse(pdev, dart), -EINVAL);
	prop_ranges.next = NULL;

	/* Empty, odd, oversized, and malformed properties are rejected with or without handoff. */
	reason = NULL;
	prop_ranges.length = 0;
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						     &dram, 1, &reason));
	KUNIT_ASSERT_NOT_NULL(test, reason);
	KUNIT_EXPECT_NOT_NULL(test, strstr(reason, "count"));

	reason = NULL;
	prop_ranges.value = (void *)odd;
	prop_ranges.length = sizeof(odd);
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						     &dram, 1, &reason));
	KUNIT_ASSERT_NOT_NULL(test, reason);
	KUNIT_EXPECT_NOT_NULL(test, strstr(reason, "count"));

	reason = NULL;
	prop_ranges.value = (void *)reversed;
	prop_ranges.length = sizeof(reversed);
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_valid(dart, &client_np, NULL, &dram, 1, &reason));
	KUNIT_ASSERT_NOT_NULL(test, reason);
	KUNIT_EXPECT_NOT_NULL(test, strstr(reason, "window"));

	/* Fill with distinct, valid non-zero ranges so only the count bound rejects it. */
	too_many = kunit_kcalloc(test, 2 * (DART_MTP_MAX_DAPF_RANGES + 1),
				 sizeof(*too_many), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, too_many);
	for (unsigned int i = 0; i <= DART_MTP_MAX_DAPF_RANGES; i++) {
		u64 base = 0x388000000ULL + (u64)i * SZ_16K;

		too_many[2 * i] = cpu_to_be64(base);
		too_many[2 * i + 1] = cpu_to_be64(base + 3);
	}
	prop_ranges.value = too_many;
	prop_ranges.length = 2 * DART_MTP_MAX_DAPF_RANGES * sizeof(*too_many);
	KUNIT_EXPECT_TRUE(test,
			  apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						    &dram, 1, &reason));
	reason = NULL;
	prop_ranges.length = 2 * (DART_MTP_MAX_DAPF_RANGES + 1) * sizeof(*too_many);
	KUNIT_EXPECT_FALSE(test,
			   apple_dart_mtp_dapf_valid(dart, &client_np, &chosen_np,
						     &dram, 1, &reason));
	KUNIT_ASSERT_NOT_NULL(test, reason);
	KUNIT_EXPECT_NOT_NULL(test, strstr(reason, "count"));

	/* Direct reserved-region helper records DRAM/MMIO prot and collapses same-page pairs. */
	{
		struct iommu_resv_region *region;
		LIST_HEAD(regions);
		phys_addr_t pstart;
		size_t plen;
		unsigned int count = 0;

		KUNIT_ASSERT_EQ(test,
				apple_dart_mtp_add_resv_region(&regions, dram.start,
							       resource_size(&dram),
							       IOMMU_READ | IOMMU_WRITE),
				0);
		KUNIT_ASSERT_TRUE(test,
				  apple_dart_mtp_dapf_page_range(dart, 0x3882d0018ULL,
								 0x3882d001bULL, &dram, 1,
								 &pstart, &plen));
		KUNIT_ASSERT_EQ(test,
				apple_dart_mtp_add_resv_region(&regions, pstart, plen,
							       IOMMU_READ | IOMMU_WRITE |
							       IOMMU_MMIO),
				0);
		KUNIT_ASSERT_TRUE(test,
				  apple_dart_mtp_dapf_page_range(dart, 0x3882d0100ULL,
								 0x3882d0113ULL, &dram, 1,
								 &pstart, &plen));
		KUNIT_ASSERT_EQ(test,
				apple_dart_mtp_add_resv_region(&regions, pstart, plen,
							       IOMMU_READ | IOMMU_WRITE |
							       IOMMU_MMIO),
				0);
		KUNIT_ASSERT_TRUE(test,
				  apple_dart_mtp_dapf_page_range(dart, 0x390668000ULL,
								 0x390668003ULL, &dram, 1,
								 &pstart, &plen));
		KUNIT_ASSERT_EQ(test,
				apple_dart_mtp_add_resv_region(&regions, pstart, plen,
							       IOMMU_READ | IOMMU_WRITE |
							       IOMMU_MMIO),
				0);
		list_for_each_entry(region, &regions, list) {
			KUNIT_EXPECT_EQ(test, region->type, IOMMU_RESV_DIRECT);
			KUNIT_EXPECT_EQ(test, region->length, (size_t)SZ_16K);
			if (region->start == dram.start)
				KUNIT_EXPECT_EQ(test, region->prot, IOMMU_READ | IOMMU_WRITE);
			else
				KUNIT_EXPECT_EQ(test, region->prot,
						IOMMU_READ | IOMMU_WRITE | IOMMU_MMIO);
			count++;
		}
		KUNIT_EXPECT_EQ(test, count, 3U);
		iommu_put_resv_regions(dart->dev, &regions);
	}
}

static int apple_dart_test_unlock_etimedout(struct apple_dart *dart)
{
	return -ETIMEDOUT;
}

static void apple_dart_test_sleep_passthrough_cleanup(void *data)
{
	apple_dart_sleep_passthrough_unregister(data);
}

static struct apple_dart *apple_dart_test_mtp_narrowed_dart(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_tunnel(test);
	u32 tcr_4l = DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL;
	unsigned int sid;

	dart->tunneled = false;
	dart->hw = &apple_dart_hw_t8110;
	dart->num_streams = 16;
	dart->four_level = true;
	dart->supports_bypass = true;
	dart->version = 0x0202;
	dart->retained_mtp_narrow = true;
	dart->retained_mtp_narrowed = true;
	dev_set_drvdata(dart->dev, dart);

	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	writel(tcr_4l, dart->regs + DART_TCR(dart, 0));
	writel(DART_T8110_TTBR_VALID | 0x1234U, dart->regs + DART_TTBR(dart, 0, 0));
	for (sid = 1; sid <= 3; sid++) {
		__set_bit(sid, dart->remapped);
		dart->remap_target[sid] = 0;
		writel(DART_T8110_TCR_REMAP_ENABLE | FIELD_PREP(DART_T8110_TCR_REMAP, 0),
		       dart->regs + DART_TCR(dart, sid));
	}
	return dart;
}

static void apple_dart_test_sleep_passthrough_balance(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_mtp_narrowed_dart(test);
	struct apple_dart *extras[DART_MAX_SLEEP_PASSTHROUGH] = {};
	u32 tcr_4l = DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL;
	u32 remap0 = DART_T8110_TCR_REMAP_ENABLE | FIELD_PREP(DART_T8110_TCR_REMAP, 0);
	u32 busy = DART_T8110_TLB_CMD_BUSY |
		   FIELD_PREP(DART_T8110_TLB_CMD_OP, DART_T8110_TLB_CMD_OP_FLUSH_SID);
	unsigned int i, sid, filled = 0;

	/* Registration is idempotent and bounded by DART_MAX_SLEEP_PASSTHROUGH. */
	KUNIT_ASSERT_EQ(test, apple_dart_sleep_passthrough_register(dart), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_dart_test_sleep_passthrough_cleanup,
							dart), 0);
	KUNIT_EXPECT_EQ(test, apple_dart_sleep_passthrough_register(dart), 0);

	for (i = 0; i < DART_MAX_SLEEP_PASSTHROUGH; i++) {
		extras[i] = kunit_kzalloc(test, sizeof(*extras[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, extras[i]);
	}
	/*
	 * Register only after every allocation succeeded: a fatal assertion
	 * above would skip the unregister loop and leave the registry pointing
	 * at test-managed memory.
	 */
	for (i = 0; i < DART_MAX_SLEEP_PASSTHROUGH; i++) {
		if (apple_dart_sleep_passthrough_register(extras[i]) == 0)
			filled++;
		else
			break;
	}
	if (filled < DART_MAX_SLEEP_PASSTHROUGH)
		KUNIT_EXPECT_EQ(test,
				apple_dart_sleep_passthrough_register(extras[filled]),
				-ENOSPC);
	KUNIT_EXPECT_LT(test, filled, (unsigned int)DART_MAX_SLEEP_PASSTHROUGH);
	for (i = 0; i < filled; i++)
		apple_dart_sleep_passthrough_unregister(extras[i]);

	/*
	 * Exercise the per-DART helpers directly instead of the global
	 * enter()/exit() entry points so booting with KUnit built in can never
	 * toggle a live DART in the real registry.
	 */

	/* Exit without enter and enter before narrowing are no-ops. */
	apple_dart_sleep_passthrough_exit_one(dart);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_active);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), tcr_4l);

	dart->retained_mtp_narrowed = false;
	apple_dart_sleep_passthrough_enter_one(dart);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_active);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), tcr_4l);
	dart->retained_mtp_narrowed = true;

	/* Enter switches translating and remapped streams to pass-through without BYPASS_DAPF. */
	writel(tcr_4l, dart->regs + DART_TCR(dart, 5));
	apple_dart_sleep_passthrough_enter_one(dart);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_active);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_entry_err);
	for (sid = 0; sid <= 3; sid++)
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				DART_T8110_TCR_BYPASS_DART);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 4)), dart->hw->tcr_disabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 5)),
			DART_T8110_TCR_BYPASS_DART);
	for (sid = 6; sid < dart->num_streams; sid++)
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				dart->hw->tcr_disabled);

	/* Duplicate enter is a no-op and preserves the saved translating TCR. */
	apple_dart_sleep_passthrough_enter_one(dart);
	KUNIT_EXPECT_EQ(test, dart->save_tcr[0], tcr_4l);

	/* Exit restores exact narrowed state and verifies readback. */
	apple_dart_sleep_passthrough_exit_one(dart);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_active);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_failed);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_lost);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), tcr_4l);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)),
			DART_T8110_TTBR_VALID | 0x1234U);
	for (sid = 1; sid <= 3; sid++)
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)), remap0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 4)), dart->hw->tcr_disabled);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 5)), tcr_4l);
	for (sid = 6; sid < dart->num_streams; sid++)
		KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, sid)),
				dart->hw->tcr_disabled);
	writel(dart->hw->tcr_disabled, dart->regs + DART_TCR(dart, 5));
	dart->save_tcr[5] = dart->hw->tcr_disabled;

	/* Retained resume skips TLB flush on a narrowed live DART even if BUSY is set. */
	writel(busy, dart->regs + DART_T8110_TLB_CMD);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_TLB_CMD), busy);

	/* If pass-through state was lost across sleep, exit flags it for non-retained resume. */
	writel(0, dart->regs + DART_T8110_TLB_CMD);
	apple_dart_sleep_passthrough_enter_one(dart);
	writel(0, dart->regs + DART_TCR(dart, 0));
	writel(0, dart->regs + DART_TTBR(dart, 0, 0));
	apple_dart_sleep_passthrough_exit_one(dart);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_lost);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_failed);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), tcr_4l);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_lost);

	/* On v2.4+ (TCR bypass does not read back), TTBR(0,0) change still flags state loss. */
	dart->version = 0x0204;
	apple_dart_sleep_passthrough_enter_one(dart);
	writel(0, dart->regs + DART_TTBR(dart, 0, 0));
	apple_dart_sleep_passthrough_exit_one(dart);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_lost);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_lost);
}

static void apple_dart_test_sleep_passthrough_failure(struct kunit *test)
{
	struct apple_dart *dart = apple_dart_test_mtp_narrowed_dart(test);
	u32 tcr_4l = DART_T8110_TCR_TRANSLATE_ENABLE | DART_T8110_TCR_FOUR_LEVEL;
	u32 busy = DART_T8110_TLB_CMD_BUSY |
		   FIELD_PREP(DART_T8110_TLB_CMD_OP, DART_T8110_TLB_CMD_OP_FLUSH_SID);

	KUNIT_ASSERT_EQ(test, apple_dart_sleep_passthrough_register(dart), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_dart_test_sleep_passthrough_cleanup,
							dart), 0);
	apple_dart_save_state(dart);

	/* Invalid-to-invalid TTBR differences on unused streams are ignored. */
	writel(0x5554U, dart->regs + DART_TTBR(dart, 4, 0));
	KUNIT_EXPECT_TRUE(test, apple_dart_sleep_passthrough_verify(dart));
	writel(0, dart->regs + DART_TTBR(dart, 4, 0));

	/* Valid TTBR mismatch marks failure with TTBR diagnostics. */
	writel(DART_T8110_TTBR_VALID | 0x9998U, dart->regs + DART_TTBR(dart, 0, 0));
	KUNIT_EXPECT_FALSE(test, apple_dart_sleep_passthrough_verify(dart));
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_failed);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_err_ttbr);
	KUNIT_EXPECT_EQ(test, dart->sleep_passthrough_err_sid, (u16)0);
	writel(DART_T8110_TTBR_VALID | 0x1234U, dart->regs + DART_TTBR(dart, 0, 0));
	dart->sleep_passthrough_failed = false;
	dart->sleep_passthrough_log_err = false;

	/*
	 * End-to-end exit_one() readback failure: drop TCR writes during exit
	 * and verify failure latching, left-as-is TCR0, and -EIO on next sleep.
	 */
	apple_dart_sleep_passthrough_enter_one(dart);
	KUNIT_ASSERT_TRUE(test, dart->sleep_passthrough_active);
	kunit_activate_static_stub(test, apple_dart_writel, apple_dart_test_keep_tcr);
	apple_dart_sleep_passthrough_exit_one(dart);
	kunit_deactivate_static_stub(test, apple_dart_writel);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_active);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_failed);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_log_err);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_err_ttbr);
	KUNIT_EXPECT_EQ(test, dart->sleep_passthrough_err_sid, (u16)0);
	KUNIT_EXPECT_EQ(test, dart->sleep_passthrough_err_got, DART_T8110_TCR_BYPASS_DART);
	KUNIT_EXPECT_EQ(test, dart->sleep_passthrough_err_want, tcr_4l);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)),
			DART_T8110_TCR_BYPASS_DART);

	if (pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		KUNIT_EXPECT_EQ(test, apple_dart_system_suspend(dart->dev), -EIO);

	/* Failed DART is skipped by subsequent enter calls (never touches global registry). */
	writel(tcr_4l, dart->regs + DART_TCR(dart, 0));
	apple_dart_sleep_passthrough_enter_one(dart);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_active);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), tcr_4l);

	/* Resume reports once (clearing log_err) while keeping failed set. */
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->sleep_passthrough_log_err);
	KUNIT_EXPECT_TRUE(test, dart->sleep_passthrough_failed);

	/* An unlock timeout must still propagate even if TLB_CMD_BUSY is set. */
	dart->reset_incomplete = true;
	writel(busy, dart->regs + DART_T8110_TLB_CMD);
	kunit_activate_static_stub(test, apple_dart_t8110_v2_unlock,
				   apple_dart_test_unlock_etimedout);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dart->reset_incomplete);
	kunit_deactivate_static_stub(test, apple_dart_t8110_v2_unlock);

	/* A post-unlock stuck TLB_CMD does not leave resume returning -ETIMEDOUT. */
	KUNIT_EXPECT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_FALSE(test, dart->reset_incomplete);
}

static int apple_dart_test_fault_unlock(struct apple_dart *dart)
{
	return 0;
}

/* A fault message names the device behind the stream while it is there. */
static void apple_dart_test_fault(struct kunit *test)
{
	static const u32 streams[] = { 3, 5, 5 };
	static const char * const names[] = { "wifi", "bluetooth", "shared" };
	struct iommu_fwspec fwspec = {};
	char name[DART_CLIENT_NAME_LEN];
	struct device *devs[ARRAY_SIZE(names)];
	struct apple_dart *dart;
	int i, ret;

	dart = apple_dart_test_t8110(test, "apple-dart-fault");
	dart->ias = 36;
	dart->pgsize = SZ_16K;
	dart->dma_max = DMA_BIT_MASK(36);
	dart->num_streams = 16;

	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, 3, name), "none");
	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, DART_MAX_STREAMS, name), "none");

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct of_phandle_args args = { .args_count = 1, .args[0] = streams[i] };

		devs[i] = kunit_device_register(test, names[i]);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, devs[i]);
		devs[i]->iommu = kunit_kzalloc(test, sizeof(*devs[i]->iommu), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, devs[i]->iommu);
		devs[i]->iommu->fwspec = &fwspec;
		scoped_guard(mutex, &iommu_probe_device_lock) {
			ret = apple_dart_configure_stream(devs[i], dart, &args);
			KUNIT_EXPECT_EQ(test, ret, 0);
			if (!ret)
				KUNIT_EXPECT_PTR_EQ(test, apple_dart_probe_device(devs[i]),
						    &dart->iommu);
		}
	}
	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, 3, name), dev_name(devs[0]));
	/* The first of two devices on one stream stands for both. */
	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, 5, name), dev_name(devs[1]));
	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, 4, name), "none");

	/* Streams 3 and 5 fault, and 4, which has no device: see the log for the text. */
	writel(BIT(3) | BIT(4) | BIT(5), dart->regs + DART_T8110_EXCEPTION(0));
	writel(DART_T8110_ERR_SID_STATUS_WRITE | FIELD_PREP(DART_T8110_EXCEPTION_LEVEL, 3),
	       dart->regs + DART_T8110_ERR_SID_STATUS(3));
	writel(0xdead0000, dart->regs + DART_T8110_EXCEPTION_ADDR_LO(3));
	kunit_activate_static_stub(test, apple_dart_t8110_v2_unlock,
				   apple_dart_test_fault_unlock);
	KUNIT_EXPECT_EQ(test, apple_dart_t8110_v2_irq(0, dart), IRQ_HANDLED);
	kunit_deactivate_static_stub(test, apple_dart_t8110_v2_unlock);

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (dev_iommu_priv_get(devs[i]))
			apple_dart_release_device(devs[i]);
		devs[i]->iommu = NULL;
	}
	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, 3, name), "none");
	KUNIT_EXPECT_STREQ(test, apple_dart_client_name(dart, 5, name), "none");
	for (i = 0; i < ARRAY_SIZE(names); i++)
		kunit_device_unregister(test, devs[i]);
	pm_runtime_disable(dart->dev);
}

static void apple_dart_test_v27_banks(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, apple_dart_v27_id(0x48a340000ULL, false, false));
	KUNIT_EXPECT_FALSE(test, apple_dart_v27_id(0x48a340000ULL, false, true));
	KUNIT_EXPECT_TRUE(test, apple_dart_v27_id(0x2b2300000ULL, true, true));
	KUNIT_EXPECT_TRUE(test, apple_dart_v27_id(0x42b2340000ULL, false, true));
	KUNIT_EXPECT_TRUE(test, apple_dart_v27_id(0x4306300000ULL, true, true));
	KUNIT_EXPECT_FALSE(test, apple_dart_v27_id(0x42b2340000ULL, false, false));
	KUNIT_EXPECT_FALSE(test, apple_dart_v27_id(0x42b2340000ULL, true, true));
	KUNIT_EXPECT_FALSE(test, apple_dart_v27_id(0x42b2180000ULL, true, true));
	KUNIT_EXPECT_FALSE(test, apple_dart_v27_id(0x82b2340000ULL, false, true));
}

#ifdef CONFIG_SUSPEND
struct apple_dart_test_managed_pm_ctx {
	struct apple_dart dart;
	unsigned int suspend_calls;
	unsigned int resume_calls;
};

static bool apple_dart_test_managed_pm_active;

static bool apple_dart_test_managed_device_pm_stub(void)
{
	return apple_dart_test_managed_pm_active;
}

static int apple_dart_test_managed_runtime_suspend(struct device *dev)
{
	struct apple_dart *dart = dev_get_drvdata(dev);
	struct apple_dart_test_managed_pm_ctx *ctx =
		container_of(dart, struct apple_dart_test_managed_pm_ctx, dart);

	ctx->suspend_calls++;
	return 0;
}

static int apple_dart_test_managed_runtime_resume(struct device *dev)
{
	struct apple_dart *dart = dev_get_drvdata(dev);
	struct apple_dart_test_managed_pm_ctx *ctx =
		container_of(dart, struct apple_dart_test_managed_pm_ctx, dart);

	ctx->resume_calls++;
	return 0;
}

static const struct dev_pm_ops apple_dart_test_managed_pm_ops = {
	.runtime_suspend = apple_dart_test_managed_runtime_suspend,
	.runtime_resume = apple_dart_test_managed_runtime_resume,
};

struct apple_dart_test_pm_env {
	suspend_state_t saved_target;
};

static void apple_dart_test_pm_env_cleanup(void *data)
{
	struct apple_dart_test_pm_env *env = data;

	apple_dart_test_managed_pm_active = false;
	pm_suspend_clear_flags();
	pm_suspend_target_state = env->saved_target;
}

static void apple_dart_test_pm_env_init(struct kunit *test, bool managed,
					suspend_state_t target)
{
	struct apple_dart_test_pm_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	env->saved_target = pm_suspend_target_state;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_pm_env_cleanup, env),
			0);

	pm_suspend_clear_flags();
	pm_suspend_target_state = target;
	apple_dart_test_managed_pm_active = managed;
	kunit_activate_static_stub(test, apple_dart_managed_device_pm,
				   apple_dart_test_managed_device_pm_stub);
}

static void apple_dart_test_managed_pm_dev_cleanup(void *data)
{
	struct device *dev = data;

	pm_runtime_put_noidle(dev);
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
}

static struct apple_dart_test_managed_pm_ctx *
apple_dart_test_managed_pm_create(struct kunit *test, const char *name)
{
	struct apple_dart_test_managed_pm_ctx *ctx;
	struct device_driver *drv;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	drv = kunit_driver_create(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drv);
	drv->pm = &apple_dart_test_managed_pm_ops;
	dev = kunit_device_register_with_driver(test, name, drv);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev_set_drvdata(dev, &ctx->dart);

	ctx->dart.dev = dev;
	ctx->dart.regs = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dart.regs);
	ctx->dart.hw = &apple_dart_hw_t8110;
	ctx->dart.version = 0x0204;
	ctx->dart.num_streams = 1;
	ctx->dart.pgsize = SZ_16K;
	spin_lock_init(&ctx->dart.lock);
	spin_lock_init(&ctx->dart.managed_lock);

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	/* Keep usage_count > 1 so pm_runtime_force_suspend() invokes runtime_suspend. */
	pm_runtime_get_noresume(dev);
	pm_runtime_get_noresume(dev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_dart_test_managed_pm_dev_cleanup, dev),
			0);
	return ctx;
}

static void apple_dart_test_expect_rpm_usable(struct kunit *test, struct device *dev)
{
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);
	KUNIT_EXPECT_FALSE(test, dev->power.needs_force_resume);
	KUNIT_EXPECT_EQ(test, pm_runtime_resume_and_get(dev), 0);
	pm_runtime_put_noidle(dev);
}
#endif

static void apple_dart_test_managed_pm_failed_restore(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_dart_test_managed_pm_ctx *ctx;
	struct device *dev;

	apple_dart_test_pm_env_init(test, false, PM_SUSPEND_TO_IDLE);
	ctx = apple_dart_test_managed_pm_create(test, "apple-dart-failed-restore");
	dev = ctx->dart.dev;
	ctx->dart.sleep_passthrough_failed = true;

	/* An already suspended DART gets no runtime suspend callback. */
	pm_runtime_disable(dev);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_suspended(dev), 0);
	pm_runtime_enable(dev);

	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(dev), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_suspended(dev));

	/* Managed deep sleep uses the same target, but must refuse the handoff. */
	apple_dart_test_managed_pm_active = true;
	KUNIT_EXPECT_EQ(test, apple_dart_pm_suspend(dev), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

static void apple_dart_test_managed_pm_display_sleep(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_dart_test_managed_pm_ctx *ctx;
	struct device *dev;
	unsigned int cycle;

	apple_dart_test_pm_env_init(test, true, PM_SUSPEND_TO_IDLE);
	ctx = apple_dart_test_managed_pm_create(test, "apple-dart-managed-display");
	dev = ctx->dart.dev;

	for (cycle = 0; cycle < 2; cycle++) {
		pm_suspend_clear_flags();

		/* dpm_suspend: managed=true, via_fw=false, display still live. */
		KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(dev), 0);
		KUNIT_EXPECT_EQ(test, ctx->suspend_calls, 0U);
		KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);
		KUNIT_EXPECT_FALSE(test, dev->power.needs_force_resume);

		/* s2idle_ops.prepare powers displays down and marks DART dark. */
		WRITE_ONCE(ctx->dart.display_dark, true);

		/* dpm_suspend_noirq skips dark display DART without forcing RPM down. */
		KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(dev), 0);
		KUNIT_EXPECT_TRUE(test, ctx->dart.v27_noirq_skip);
		KUNIT_EXPECT_EQ(test, ctx->suspend_calls, 0U);
		KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);

		/* s2idle_ops.prepare_late commits to firmware and wakes. */
		pm_set_suspend_via_firmware();
		pm_set_resume_via_firmware();

		/* dpm_resume_noirq consumes v27_noirq_skip without touching RPM. */
		KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(dev), 0);
		KUNIT_EXPECT_FALSE(test, ctx->dart.v27_noirq_skip);
		KUNIT_EXPECT_EQ(test, ctx->resume_calls, 0U);
		KUNIT_EXPECT_EQ(test, (unsigned int)dev->power.disable_depth, 0U);

		/* s2idle_ops.restore brings displays back and clears display_dark. */
		WRITE_ONCE(ctx->dart.display_dark, false);

		/* dpm_resume must stay balanced and leave runtime PM enabled. */
		KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(dev), 0);
		KUNIT_EXPECT_EQ(test, ctx->resume_calls, 0U);
		apple_dart_test_expect_rpm_usable(test, dev);
	}
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

static void apple_dart_test_managed_pm_nondisplay_and_keep_live(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_dart_test_managed_pm_ctx *sep, *usb, *cio;

	apple_dart_test_pm_env_init(test, true, PM_SUSPEND_TO_IDLE);
	sep = apple_dart_test_managed_pm_create(test, "apple-dart-managed-sep");
	usb = apple_dart_test_managed_pm_create(test, "apple-dart-managed-usb");
	cio = apple_dart_test_managed_pm_create(test, "apple-dart-managed-cio");
	usb->dart.keep_live = true;
	usb->dart.dev->power.wakeup_path = false;
	cio->dart.cio_sleep = true;
	cio->dart.cio_active = true;

	/* dpm_suspend keeps live coprocessors and stopped USB/CIO DARTs until noirq. */
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(sep->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(usb->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(cio->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, device_awake_path(usb->dart.dev));
	KUNIT_EXPECT_EQ(test, sep->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, usb->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, cio->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)sep->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)cio->dart.dev->power.disable_depth, 0U);

	/* dpm_suspend_noirq forces all three down symmetrically. */
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(sep->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(usb->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(cio->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, sep->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, usb->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, cio->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)sep->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)cio->dart.dev->power.disable_depth, 1U);

	pm_set_suspend_via_firmware();
	pm_set_resume_via_firmware();

	/* dpm_resume_noirq restores all three before early resume. */
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(sep->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(usb->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(cio->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, sep->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, usb->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, cio->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)sep->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)cio->dart.dev->power.disable_depth, 0U);

	/* dpm_resume is a no-op with runtime PM enabled and usable. */
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(sep->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(usb->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(cio->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, sep->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, usb->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, cio->resume_calls, 1U);
	apple_dart_test_expect_rpm_usable(test, sep->dart.dev);
	apple_dart_test_expect_rpm_usable(test, usb->dart.dev);
	apple_dart_test_expect_rpm_usable(test, cio->dart.dev);
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

static void apple_dart_test_managed_pm_aborts(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_dart_test_managed_pm_ctx *disp, *other;

	apple_dart_test_pm_env_init(test, true, PM_SUSPEND_TO_IDLE);
	disp = apple_dart_test_managed_pm_create(test, "apple-dart-managed-abort-disp");
	other = apple_dart_test_managed_pm_create(test, "apple-dart-managed-abort-other");

	/* Stage 1: abort in dpm_suspend / dpm_suspend_late / s2idle_ops.prepare (no noirq). */
	pm_suspend_clear_flags();
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(other->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(other->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, disp->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, disp->resume_calls, 0U);
	KUNIT_EXPECT_EQ(test, other->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, other->resume_calls, 0U);
	apple_dart_test_expect_rpm_usable(test, disp->dart.dev);
	apple_dart_test_expect_rpm_usable(test, other->dart.dev);

	/* Stage 2: abort in dpm_suspend_noirq or prepare_late before pm_set_suspend_via_firmware. */
	pm_suspend_clear_flags();
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(other->dart.dev), 0);
	WRITE_ONCE(disp->dart.display_dark, true);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(other->dart.dev), 0);
	KUNIT_EXPECT_TRUE(test, disp->dart.v27_noirq_skip);
	KUNIT_EXPECT_EQ(test, (unsigned int)disp->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)other->dart.dev->power.disable_depth, 1U);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(other->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, disp->dart.v27_noirq_skip);
	WRITE_ONCE(disp->dart.display_dark, false);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(other->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, disp->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, disp->resume_calls, 0U);
	KUNIT_EXPECT_EQ(test, other->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, other->resume_calls, 1U);
	apple_dart_test_expect_rpm_usable(test, disp->dart.dev);
	apple_dart_test_expect_rpm_usable(test, other->dart.dev);

	/* Stage 3: abort in prepare_late after pm_set_suspend_via_firmware (no firmware wake). */
	pm_suspend_clear_flags();
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(other->dart.dev), 0);
	WRITE_ONCE(disp->dart.display_dark, true);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(other->dart.dev), 0);
	pm_set_suspend_via_firmware();
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(other->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, disp->dart.v27_noirq_skip);
	WRITE_ONCE(disp->dart.display_dark, false);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(other->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, disp->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, disp->resume_calls, 0U);
	KUNIT_EXPECT_EQ(test, other->suspend_calls, 2U);
	KUNIT_EXPECT_EQ(test, other->resume_calls, 2U);
	apple_dart_test_expect_rpm_usable(test, disp->dart.dev);
	apple_dart_test_expect_rpm_usable(test, other->dart.dev);

	/* Stage 4: display_dark set after noirq forced suspend still balances disable_depth. */
	pm_suspend_clear_flags();
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(disp->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(disp->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, disp->dart.v27_noirq_skip);
	KUNIT_EXPECT_EQ(test, (unsigned int)disp->dart.dev->power.disable_depth, 1U);
	WRITE_ONCE(disp->dart.display_dark, true);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(disp->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, (unsigned int)disp->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, apple_dart_resume(disp->dart.dev), 0);
	WRITE_ONCE(disp->dart.display_dark, false);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(disp->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, disp->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, disp->resume_calls, 1U);
	apple_dart_test_expect_rpm_usable(test, disp->dart.dev);
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

static void apple_dart_test_s2idle_and_single_die_pm_symmetry(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_dart_test_managed_pm_ctx *norm, *dark, *usb;

	/* Ordinary s2idle: managed=false, via_fw=false. */
	apple_dart_test_pm_env_init(test, false, PM_SUSPEND_TO_IDLE);
	norm = apple_dart_test_managed_pm_create(test, "apple-dart-s2idle-norm");
	dark = apple_dart_test_managed_pm_create(test, "apple-dart-s2idle-dark");
	usb = apple_dart_test_managed_pm_create(test, "apple-dart-s2idle-usb");
	WRITE_ONCE(dark->dart.display_dark, true);
	usb->dart.keep_live = true;
	usb->dart.dev->power.wakeup_path = false;

	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(usb->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, (unsigned int)norm->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)dark->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_TRUE(test, device_awake_path(usb->dart.dev));

	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(usb->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, dark->dart.v27_noirq_skip);
	KUNIT_EXPECT_EQ(test, (unsigned int)norm->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)dark->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 0U);

	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(usb->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, (unsigned int)norm->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)dark->dart.dev->power.disable_depth, 1U);

	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(usb->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, norm->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, norm->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, dark->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, dark->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, usb->suspend_calls, 0U);
	KUNIT_EXPECT_EQ(test, usb->resume_calls, 0U);
	apple_dart_test_expect_rpm_usable(test, norm->dart.dev);
	apple_dart_test_expect_rpm_usable(test, dark->dart.dev);
	apple_dart_test_expect_rpm_usable(test, usb->dart.dev);

	/* Single-die PM_SUSPEND_MEM: managed=false, via_fw=true from .begin. */
	pm_suspend_clear_flags();
	pm_suspend_target_state = PM_SUSPEND_MEM;
	pm_set_suspend_via_firmware();
	usb->dart.dev->power.wakeup_path = false;

	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend(usb->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, device_awake_path(usb->dart.dev));
	KUNIT_EXPECT_EQ(test, (unsigned int)norm->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)dark->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 0U);

	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_suspend_noirq(usb->dart.dev), 0);
	KUNIT_EXPECT_TRUE(test, dark->dart.v27_noirq_skip);
	KUNIT_EXPECT_EQ(test, (unsigned int)norm->dart.dev->power.disable_depth, 1U);
	KUNIT_EXPECT_EQ(test, (unsigned int)dark->dart.dev->power.disable_depth, 0U);
	KUNIT_EXPECT_EQ(test, (unsigned int)usb->dart.dev->power.disable_depth, 1U);

	pm_set_resume_via_firmware();
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume_noirq(usb->dart.dev), 0);
	KUNIT_EXPECT_FALSE(test, dark->dart.v27_noirq_skip);

	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(norm->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(dark->dart.dev), 0);
	KUNIT_ASSERT_EQ(test, apple_dart_pm_resume(usb->dart.dev), 0);
	KUNIT_EXPECT_EQ(test, norm->suspend_calls, 2U);
	KUNIT_EXPECT_EQ(test, norm->resume_calls, 2U);
	KUNIT_EXPECT_EQ(test, dark->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, dark->resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, usb->suspend_calls, 1U);
	KUNIT_EXPECT_EQ(test, usb->resume_calls, 1U);
	apple_dart_test_expect_rpm_usable(test, norm->dart.dev);
	apple_dart_test_expect_rpm_usable(test, dark->dart.dev);
	apple_dart_test_expect_rpm_usable(test, usb->dart.dev);
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

struct apple_dart_test_tunable_spec {
	u32 offset;
	u32 mask;
	u32 value;
};

static struct apple_tunable *
apple_dart_test_make_tunables(struct kunit *test,
			      const struct apple_dart_test_tunable_spec *specs,
			      size_t count)
{
	struct apple_tunable *t;
	size_t i;

	t = kunit_kzalloc(test, struct_size(t, values, count), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	t->sz = count;
	for (i = 0; i < count; i++) {
		t->values[i].offset = specs[i].offset;
		t->values[i].mask = specs[i].mask;
		t->values[i].value = specs[i].value;
	}
	return t;
}

static void apple_dart_test_parse_own_tunables(struct kunit *test)
{
	__be32 valid[] = {
		cpu_to_be32(0x60), cpu_to_be32(0x80006100), cpu_to_be32(0x80006100),
		cpu_to_be32(0x68), cpu_to_be32(0x000f0f0f), cpu_to_be32(0x000f0f0f),
		cpu_to_be32(0x6c), cpu_to_be32(0x00ffffff), cpu_to_be32(0x00080808),
	};
	__be32 bad_len[] = { cpu_to_be32(0x60), cpu_to_be32(0x1) };
	__be32 oob[] = { cpu_to_be32(0x4000), cpu_to_be32(0x1), cpu_to_be32(0x1) };
	struct resource res = { .start = 0x26b800000ULL, .end = 0x26b803fffULL };
	struct property prop = { .name = "apple,tunable" };
	struct device_node np = {};
	struct apple_dart *dart;
	struct device *dev;

	dev = kunit_device_register(test, "apple-dart-parse-tunables-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = dev;
	dev->of_node = &np;

	/* Absent property is optional and leaves dart->tunables NULL. */
	KUNIT_EXPECT_EQ(test, apple_dart_parse_own_tunables(dart, &res), 0);
	KUNIT_EXPECT_NULL(test, dart->tunables);

	/* Valid T8020 tunable tuples parse cleanly. */
	prop.value = valid;
	prop.length = sizeof(valid);
	np.properties = &prop;
	KUNIT_ASSERT_EQ(test, apple_dart_parse_own_tunables(dart, &res), 0);
	KUNIT_ASSERT_NOT_NULL(test, dart->tunables);
	KUNIT_EXPECT_EQ(test, dart->tunables->sz, (size_t)3);
	KUNIT_EXPECT_EQ(test, dart->tunables->values[0].offset, 0x60U);
	KUNIT_EXPECT_EQ(test, dart->tunables->values[0].mask, 0x80006100U);
	KUNIT_EXPECT_EQ(test, dart->tunables->values[0].value, 0x80006100U);
	KUNIT_EXPECT_EQ(test, dart->tunables->values[2].offset, 0x6cU);
	KUNIT_EXPECT_EQ(test, dart->tunables->values[2].value, 0x00080808U);

	/* Empty apple,tunable is accepted as a zero-entry sequence. */
	dart->tunables = NULL;
	prop.value = NULL;
	prop.length = 0;
	KUNIT_ASSERT_EQ(test, apple_dart_parse_own_tunables(dart, &res), 0);
	KUNIT_ASSERT_NOT_NULL(test, dart->tunables);
	KUNIT_EXPECT_EQ(test, dart->tunables->sz, (size_t)0);

	/* Malformed tuple length and out-of-range offsets fail with -EINVAL. */
	dart->tunables = NULL;
	prop.value = bad_len;
	prop.length = sizeof(bad_len);
	KUNIT_EXPECT_EQ(test, apple_dart_parse_own_tunables(dart, &res), -EINVAL);

	dart->tunables = NULL;
	prop.value = oob;
	prop.length = sizeof(oob);
	KUNIT_EXPECT_EQ(test, apple_dart_parse_own_tunables(dart, &res), -EINVAL);

	dev->of_node = NULL;
}

/*
 * Non-tunneled T8020 DARTs (M1) apply apple,tunable at reset, across resume
 * after power loss, and across display-domain power-on, preserving unmasked
 * hardware reset bits and without skipping 0x800..0xfff via T8110's
 * client_partitions flag.
 */
static void apple_dart_test_t8020_own_tunables_reset_and_resume(struct kunit *test)
{
	static const struct apple_dart_test_tunable_spec specs[] = {
		{ 0x60,  0x80006100, 0x80006100 },
		{ 0x68,  0x000f0f0f, 0x000f0f0f },
		{ 0x6c,  0x00ffffff, 0x00080808 },
		{ 0x70,  0x003f0000, 0x00000000 },
		{ 0x180, 0x0fff0f00, 0x00000100 },
		{ 0x800, 0x000000ff, 0x0000005a },
	};
	const u32 saved_tcr = DART_T8020_TCR_TRANSLATE_ENABLE;
	const u32 saved_ttbr = DART_T8020_TTBR_VALID | 0x2400;
	struct apple_dart_test_t8020_ctx *ctx;
	struct apple_dart_hw hw = apple_dart_hw_t8103;
	struct apple_dart *dart;
	void *regs;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-t8020-tunables-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);

	hw.invalidate_tlb = apple_dart_test_t8020_record_inv;
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &hw;
	dart->num_streams = 16;
	dart->tunables = apple_dart_test_make_tunables(test, specs, ARRAY_SIZE(specs));
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	dev_set_drvdata(dart->dev, dart);
	test->priv = ctx;

	/* Seed hardware reset defaults before probe reset. */
	writel(0x00010000, dart->regs + 0x60);
	writel(0x00020202, dart->regs + 0x68);
	writel(0x00000000, dart->regs + 0x6c);
	writel(0x3f3f3f3f, dart->regs + 0x70);
	writel(0x00000f0c, dart->regs + 0x180);
	writel(0x00000000, dart->regs + 0x800);

	KUNIT_ASSERT_EQ(test, apple_dart_hw_reset(dart), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x60), 0x80016100U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x68), 0x000f0f0fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x6c), 0x00080808U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x70), 0x3f003f3fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x180), 0x0000010cU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x800), 0x0000005aU);

	/* Suspend, simulate deep-sleep power wipe, then resume. */
	writel(saved_tcr, dart->regs + DART_TCR(dart, 0));
	writel(saved_ttbr, dart->regs + DART_TTBR(dart, 0, 0));
	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);

	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	writel(0x00010000, dart->regs + 0x60);
	writel(0x00020202, dart->regs + 0x68);
	writel(0x3f3f3f3f, dart->regs + 0x70);
	writel(0x00000f0c, dart->regs + 0x180);

	KUNIT_ASSERT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x60), 0x80016100U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x68), 0x000f0f0fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x6c), 0x00080808U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x70), 0x3f003f3fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x180), 0x0000010cU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x800), 0x0000005aU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), saved_tcr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)), saved_ttbr);

	/* Display-domain power-down/power-on also restores tunables on power loss. */
	writel(BIT(0), dart->regs + dart->hw->enable_streams);
	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, BIT(0), false, true), 0);
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	writel(0x00010000, dart->regs + 0x60);
	writel(0x00020202, dart->regs + 0x68);
	writel(0x3f3f3f3f, dart->regs + 0x70);
	writel(0x00000f0c, dart->regs + 0x180);

	KUNIT_ASSERT_EQ(test, apple_dart_display_streams(dart->dev, BIT(0), true, false), 0);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x60), 0x80016100U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x68), 0x000f0f0fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x6c), 0x00080808U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x70), 0x3f003f3fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x180), 0x0000010cU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), saved_tcr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)), saved_ttbr);
}

/*
 * apple_dart_apply_own_tunables() must never assert the hardware lock bit
 * before stream programming, and on T8110 must keep gating client-partition
 * offsets (0x800..0xfff) on PARAMS1.
 */
static void apple_dart_test_own_tunables_lock_and_t8110_partitions(struct kunit *test)
{
	static const struct apple_dart_test_tunable_spec t8020_specs[] = {
		{ DART_T8020_CONFIG, 0x80006100 | DART_T8020_CONFIG_LOCK,
		  0x80006100 | DART_T8020_CONFIG_LOCK },
		{ DART_T8020_CONFIG, DART_T8020_CONFIG_LOCK, DART_T8020_CONFIG_LOCK },
	};
	static const struct apple_dart_test_tunable_spec t8110_specs[] = {
		{ DART_T8110_PROTECT, DART_T8110_PROTECT_TTBR_TCR | BIT(2),
		  DART_T8110_PROTECT_TTBR_TCR | BIT(2) },
		{ DART_T8110_CLIENT_PARTITION_BASE, 0xff, 0x33 },
	};
	struct apple_dart *dart;
	void *regs;

	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);
	dart->regs = (__force void __iomem *)regs;

	/* T8020: non-lock bits applied, DART_T8020_CONFIG_LOCK stripped. */
	dart->hw = &apple_dart_hw_t8103;
	dart->tunables = apple_dart_test_make_tunables(test, t8020_specs,
						       ARRAY_SIZE(t8020_specs));
	writel(0x00010000, dart->regs + DART_T8020_CONFIG);
	apple_dart_apply_own_tunables(dart);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_CONFIG), 0x80016100U);

	/* T8110 without client partitions: lock bit stripped, 0x800 skipped. */
	dart->hw = &apple_dart_hw_t8110;
	dart->client_partitions = false;
	dart->tunables = apple_dart_test_make_tunables(test, t8110_specs,
						       ARRAY_SIZE(t8110_specs));
	writel(0, dart->regs + DART_T8110_PROTECT);
	writel(0, dart->regs + DART_T8110_CLIENT_PARTITION_BASE);
	apple_dart_apply_own_tunables(dart);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_PROTECT), (u32)BIT(2));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_CLIENT_PARTITION_BASE), 0U);

	/* T8110 with client partitions: 0x800 applied, lock bit still stripped. */
	dart->client_partitions = true;
	apple_dart_apply_own_tunables(dart);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_PROTECT), (u32)BIT(2));
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8110_CLIENT_PARTITION_BASE), 0x33U);
}

/*
 * A locked T6000 DART whose deep sleep clears the lock restores its ADT
 * tunables before rewriting TTBR/TCR/ENABLE_STREAMS and re-locking CONFIG.
 */
static void apple_dart_test_t6000_locked_sleep_restores_tunables(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	static const struct apple_dart_test_tunable_spec specs[] = {
		{ DART_T8020_CONFIG, 0x80006100 | DART_T8020_CONFIG_LOCK,
		  0x80006100 | DART_T8020_CONFIG_LOCK },
		{ 0x64,  0x0fffffff, 0x0023d0d4 },
		{ 0x68,  0x000f0f0f, 0x000f0f0f },
		{ 0x6c,  0x00ffffff, 0x00080808 },
		{ 0x180, 0x0fff0f00, 0x00020300 },
	};
	const u32 saved_lock = 0x80016100 | DART_T8020_CONFIG_LOCK;
	const u32 saved_tcr = DART_T8020_TCR_TRANSLATE_ENABLE;
	const u32 saved_ttbr = DART_T8020_TTBR_VALID | 0x3100;
	struct apple_dart_test_t8020_ctx *ctx;
	struct apple_dart_hw hw = apple_dart_hw_t6000;
	struct apple_dart *dart;
	void *regs;

	apple_dart_test_pm_env_init(test, false, PM_SUSPEND_MEM);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dart = kunit_kzalloc(test, sizeof(*dart), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dart);
	dart->dev = kunit_device_register(test, "apple-dart-t6000-locked-tunables-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dart->dev);
	regs = vzalloc(APPLE_DART_TEST_REGS_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_dart_test_vfree, regs), 0);

	hw.invalidate_tlb = apple_dart_test_t8020_record_inv;
	dart->regs = (__force void __iomem *)regs;
	dart->hw = &hw;
	dart->num_streams = 4;
	dart->locked = true;
	dart->sleep_clears_lock = hw.sleep_clears_lock;
	dart->tunables = apple_dart_test_make_tunables(test, specs, ARRAY_SIZE(specs));
	spin_lock_init(&dart->lock);
	spin_lock_init(&dart->managed_lock);
	dev_set_drvdata(dart->dev, dart);
	test->priv = ctx;

	writel(saved_lock, dart->regs + DART_T8020_CONFIG);
	writel(0x0023d0d4, dart->regs + 0x64);
	writel(0x000f0f0f, dart->regs + 0x68);
	writel(0x00080808, dart->regs + 0x6c);
	writel(0x0002030c, dart->regs + 0x180);
	writel(saved_tcr, dart->regs + DART_TCR(dart, 0));
	writel(saved_ttbr, dart->regs + DART_TTBR(dart, 0, 0));
	writel(BIT(0), dart->regs + dart->hw->enable_streams);

	KUNIT_ASSERT_EQ(test, apple_dart_suspend(dart->dev), 0);
	KUNIT_EXPECT_TRUE(test, dart->locked_saved);

	/* Simulate deep-sleep wipe clearing the lock and all tunables. */
	memset_io(dart->regs, 0, APPLE_DART_TEST_REGS_SIZE);
	writel(0x00010000, dart->regs + DART_T8020_CONFIG);
	writel(0x0023cffc, dart->regs + 0x64);
	writel(0x00020202, dart->regs + 0x68);
	writel(0x00000f0c, dart->regs + 0x180);

	pm_set_resume_via_firmware();
	KUNIT_ASSERT_EQ(test, apple_dart_resume(dart->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->count, dart->num_streams);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_T8020_CONFIG), saved_lock);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x64), 0x0023d0d4U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x68), 0x000f0f0fU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x6c), 0x00080808U);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + 0x180), 0x0002030cU);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TCR(dart, 0)), saved_tcr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + DART_TTBR(dart, 0, 0)), saved_ttbr);
	KUNIT_EXPECT_EQ(test, readl(dart->regs + dart->hw->enable_streams), (u32)BIT(0));
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

static struct kunit_case apple_dart_test_cases[] = {
	KUNIT_CASE(apple_dart_test_v27_banks),
	KUNIT_CASE(apple_dart_test_parse_own_tunables),
	KUNIT_CASE(apple_dart_test_t8020_own_tunables_reset_and_resume),
	KUNIT_CASE(apple_dart_test_own_tunables_lock_and_t8110_partitions),
	KUNIT_CASE(apple_dart_test_t6000_locked_sleep_restores_tunables),
	KUNIT_CASE(apple_dart_test_managed_pm_failed_restore),
	KUNIT_CASE(apple_dart_test_managed_pm_display_sleep),
	KUNIT_CASE(apple_dart_test_managed_pm_nondisplay_and_keep_live),
	KUNIT_CASE(apple_dart_test_managed_pm_aborts),
	KUNIT_CASE(apple_dart_test_s2idle_and_single_die_pm_symmetry),
	KUNIT_CASE(apple_dart_test_dcp_adt_target),
	KUNIT_CASE(apple_dart_test_client_links),
	KUNIT_CASE(apple_dart_test_display_only),
	KUNIT_CASE(apple_dart_test_display_scanout),
	KUNIT_CASE(apple_dart_test_ave_text_prot),
	KUNIT_CASE(apple_dart_test_cache_coherency),
	KUNIT_CASE(apple_dart_test_dapf_t8020_used),
	KUNIT_CASE(apple_dart_test_dapf_t8020_same),
	KUNIT_CASE(apple_dart_test_dapf_t8020_replay),
	KUNIT_CASE(apple_dart_test_strict_engines),
	KUNIT_CASE(apple_dart_test_prores_rpm_link),
	KUNIT_CASE(apple_dart_test_topology),
	KUNIT_CASE(apple_dart_test_iommu_specifiers),
	KUNIT_CASE(apple_dart_test_stream_bounds),
	KUNIT_CASE(apple_dart_test_paired_groups),
	KUNIT_CASE(apple_dart_test_multi_dart_pm),
	KUNIT_CASE(apple_dart_test_consumer_window),
	KUNIT_CASE(apple_dart_test_t8122_consumer_window),
	KUNIT_CASE(apple_dart_test_disjoint_consumer_window),
	KUNIT_CASE(apple_dart_test_invalid_consumer_window),
	KUNIT_CASE(apple_dart_test_remap_target),
	KUNIT_CASE(apple_dart_test_independent_remap_roots),
	KUNIT_CASE(apple_dart_test_before_attach),
	KUNIT_CASE(apple_dart_test_boot_slot),
	KUNIT_CASE(apple_dart_test_locked_handoff),
	KUNIT_CASE(apple_dart_test_sync_unknown_roots),
	KUNIT_CASE(apple_dart_test_firmware_roots),
	KUNIT_CASE(apple_dart_test_t8132_fw_mirror_selection),
	KUNIT_CASE(apple_dart_test_t8132_dcp_handoff),
	KUNIT_CASE(apple_dart_test_fw_mirror_prot),
	KUNIT_CASE(apple_dart_test_fw_resv_regions_pm_guard),
	KUNIT_CASE(apple_dart_test_four_level_live_import),
	KUNIT_CASE(apple_dart_test_four_level_no_tree),
	KUNIT_CASE(apple_dart_test_alloc_paging_locked_pm),
	KUNIT_CASE(apple_dart_test_finalize_locked_rollback),
	KUNIT_CASE(apple_dart_test_unattached_free_keeps_attached_roots),
	KUNIT_CASE(apple_dart_test_display_keep),
	KUNIT_CASE(apple_dart_test_v27_cycle_errors),
	KUNIT_CASE(apple_dart_test_unmap_flush_after_publish_failure),
	KUNIT_CASE(apple_dart_test_restore_deferred),
	KUNIT_CASE(apple_dart_test_display_restore_resume_retry),
	KUNIT_CASE(apple_dart_test_display_restore_rpm_retry),
	KUNIT_CASE(apple_dart_test_display_restore_reimport_retry),
	KUNIT_CASE(apple_dart_test_hib_defer_probe),
	KUNIT_CASE(apple_dart_test_retire_tlb_timeout),
	KUNIT_CASE(apple_dart_test_retire_fw_invalidate),
	KUNIT_CASE(apple_dart_test_retire_publish),
	KUNIT_CASE(apple_dart_test_retire_pm),
	KUNIT_CASE(apple_dart_test_retire_unfenced),
	KUNIT_CASE(apple_dart_test_retire_gated_and_clean),
	KUNIT_CASE(apple_dart_test_retire_flush_queue),
	KUNIT_CASE(apple_dart_test_flush_writer_exits),
	KUNIT_CASE(apple_dart_test_gated_commands),
	KUNIT_CASE(apple_dart_test_resume_commands_failure),
	KUNIT_CASE(apple_dart_test_tunnel_restore),
	KUNIT_CASE(apple_dart_test_tunnel_reject_unsafe),
	KUNIT_CASE(apple_dart_test_tunnel_reset_failure),
	KUNIT_CASE(apple_dart_test_failed_host_pm),
	KUNIT_CASE(apple_dart_test_gated_irq),
	KUNIT_CASE(apple_dart_test_fault),
	KUNIT_CASE(apple_dart_test_deferred_restore_irq),
	KUNIT_CASE(apple_dart_test_resume_retained),
	KUNIT_CASE(apple_dart_test_resume_lost),
	KUNIT_CASE(apple_dart_test_resume_unused),
	KUNIT_CASE(apple_dart_test_resume_retained_each_stream),
	KUNIT_CASE(apple_dart_test_radio_flush_timeout),
	KUNIT_CASE(apple_dart_test_radio_unlock_timeout),
	KUNIT_CASE(apple_dart_test_radio_unlock_stuck),
	KUNIT_CASE(apple_dart_test_resume_reset_retry),
	KUNIT_CASE(apple_dart_test_resume_retained_bypass_t8103),
	KUNIT_CASE(apple_dart_test_resume_retained_bypass_t8110),
	KUNIT_CASE(apple_dart_test_t8020_display_streams_dark_order),
	KUNIT_CASE(apple_dart_test_t6000_display_streams_restore),
	KUNIT_CASE(apple_dart_test_t6000_locked_display_streams),
	KUNIT_CASE(apple_dart_test_streams_translated),
	KUNIT_CASE(apple_dart_test_cold_sep_handoff),
	KUNIT_CASE(apple_dart_test_retained_mtp_translated_ias),
	KUNIT_CASE(apple_dart_test_piodma_window),
	KUNIT_CASE(apple_dart_test_iova_to_dva_hw_ias),
	KUNIT_CASE(apple_dart_test_t8122_dcpext_window),
	KUNIT_CASE(apple_dart_test_direct_resv_max),
	KUNIT_CASE(apple_dart_test_mtp_narrow_validation),
	KUNIT_CASE(apple_dart_test_mtp_narrow_transition),
#ifdef CONFIG_APPLE_GL2_DMA_MEDIATION
	KUNIT_CASE(apple_dart_test_gl2_dma_mediation),
	KUNIT_CASE(apple_dart_test_gl2_release_shared_sid),
#endif
	KUNIT_CASE(apple_dart_test_mtp_narrow_dapf_range),
	KUNIT_CASE(apple_dart_test_mtp_narrow_dapf_policy),
	KUNIT_CASE(apple_dart_test_sleep_passthrough_balance),
	KUNIT_CASE(apple_dart_test_sleep_passthrough_failure),
	KUNIT_CASE(apple_dart_test_cio_owner),
	KUNIT_CASE(apple_dart_test_cio_off_capture_rollback),
#if IS_ENABLED(CONFIG_APPLE_DART_J713_DCP)
	KUNIT_CASE(apple_dart_test_cio_release),
	KUNIT_CASE(apple_dart_test_host_power_cycle),
	KUNIT_CASE(apple_dart_test_host_power_lost),
	KUNIT_CASE(apple_dart_test_host_power_refused),
	KUNIT_CASE(apple_dart_test_host_power_tables),
	KUNIT_CASE(apple_dart_test_host_power_slept_invalid_ttbr),
	KUNIT_CASE(apple_dart_test_host_power_slept_write_back),
	KUNIT_CASE(apple_dart_test_host_power_slept_valid_ttbr),
	KUNIT_CASE(apple_dart_test_host_power_slept_foreign_valid),
	KUNIT_CASE(apple_dart_test_host_power_invalid_ttbr_no_sleep),
#endif
	{}
};

static struct kunit_suite apple_dart_test_suite = {
	.name = "apple-dart",
	.test_cases = apple_dart_test_cases,
};

kunit_test_suite(apple_dart_test_suite);
