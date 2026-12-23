// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by dcp-fabric.c to exercise its connector publication paths. */
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/platform_device.h>
#include <kunit/test.h>

OF_OVERLAY_DECLARE(dcp_route_supplier_test);

struct dcp_topology_test {
	struct apple_dcp_typec_port port[3];
	struct apple_dcp_typec_route route[3][2];
	struct apple_connector connector[3][2];
	struct drm_encoder encoder[3][2];
	struct apple_dcp dcp[2];
	struct apple_crtc crtc[2];
	struct platform_device *pdev[2];
	struct drm_device drm;
};

static bool topology_fixed_crtcs(void)
{
	return true;
}

static void topology_noop(struct work_struct *work)
{
}

static void topology_cleanup(void *data)
{
	struct dcp_topology_test *t = data;
	unsigned int p, i;

	for (i = 0; i < 2; i++)
		cancel_work_sync(&t->dcp[i].tb_event_work);
	for (p = 0; p < 3; p++)
		for (i = 0; i < 2; i++)
			cancel_work_sync(&t->connector[p][i].bl_sync_wq);
}

static struct dcp_topology_test *topology_init(struct kunit *test)
{
	struct dcp_topology_test *t;
	unsigned int p, i;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	kunit_activate_static_stub(test, dcp_typec_fixed_crtcs, topology_fixed_crtcs);
	for (i = 0; i < 2; i++) {
		struct apple_dcp *dcp = &t->dcp[i];

		t->pdev[i] = kunit_platform_device_alloc(test, "dcp-topology",
							 PLATFORM_DEVID_AUTO);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev[i]);
		KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, t->pdev[i]), 0);
		platform_set_drvdata(t->pdev[i], dcp);
		dcp->dev = &t->pdev[i]->dev;
		dcp->crtc = &t->crtc[i];
		t->crtc[i].base.index = 1 + 2 * i;
		t->crtc[i].base.dev = &t->drm;
		dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
		mutex_init(&dcp->tb_event_lock);
		mutex_init(&dcp->tb_lock);
		mutex_init(&dcp->external_lock);
		mutex_init(&dcp->modes_lock);
		spin_lock_init(&dcp->metadata.lock);
		INIT_WORK(&dcp->tb_event_work, topology_noop);
	}
	for (p = 0; p < 3; p++) {
		INIT_LIST_HEAD(&t->port[p].routes);
		for (i = 0; i < 2; i++) {
			struct apple_connector *connector = &t->connector[p][i];
			struct apple_dcp_typec_route *route = &t->route[p][i];

			route->dcp = &t->dcp[i];
			route->port = &t->port[p];
			list_add_tail(&route->port_link, &t->port[p].routes);
			connector->base.dev = &t->drm;
			connector->port_encoder = &t->encoder[p][i];
			connector->candidate_crtcs = drm_crtc_mask(&t->crtc[i].base);
			t->encoder[p][i].possible_crtcs = connector->candidate_crtcs;
			apple_connector_edid_init(connector);
			INIT_WORK(&connector->bl_sync_wq, topology_noop);
		}
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, topology_cleanup, t), 0);
	return t;
}

/* The DP IN ordinal must never choose the connector on fixed-CRTC ports. */
static void topology_pipeline_identity_test(struct kunit *test)
{
	struct dcp_topology_test *t = topology_init(test);
	unsigned int p, i, dpin;

	guard(mutex)(&dcp_typec_fabric_lock);
	for (p = 0; p < 3; p++) {
		for (i = 0; i < 2; i++) {
			struct apple_dcp_typec_route *route = &t->route[p][i];
			struct apple_connector *connector = &t->connector[p][i];

			dcp_typec_port_bind_connector(&t->port[p], false, connector, t->pdev[i]);
			KUNIT_EXPECT_PTR_EQ(test, connector->dcp, NULL);
			/* Even a different tunnel owner must leave this fixed mask alone. */
			dcp_typec_publish_owner(&t->route[p][i ^ 1], connector, true);
			KUNIT_EXPECT_EQ(test, connector->port_encoder->possible_crtcs,
					drm_crtc_mask(&t->crtc[i].base));
			for (dpin = 0; dpin < DCP_FABRIC_DPIN_MAX; dpin++) {
				route->tunnel_dpin = dpin;
				KUNIT_EXPECT_PTR_EQ(test,
						    dcp_typec_route_connector(route, true),
						    connector);
				KUNIT_EXPECT_PTR_EQ(test,
						    dcp_typec_route_connector(route, false),
						    connector);
			}
		}
	}
}

/* Boot adoption and replug can put either tunnel slot on either processor. */
static void topology_adopt_release_test(struct kunit *test)
{
	struct dcp_topology_test *t = topology_init(test);
	unsigned int p, i;

	guard(mutex)(&dcp_typec_fabric_lock);
	for (p = 0; p < 3; p++) {
		for (i = 0; i < 2; i++) {
			struct apple_dcp_typec_route *route = &t->route[p][i];
			struct apple_connector *connector = &t->connector[p][i];
			u32 mask = connector->port_encoder->possible_crtcs;

			/* Opposite of the connector creation order, as after replug. */
			t->port[p].owner = &t->route[p][1];
			t->port[p].secondary_owner = &t->route[p][0];
			t->dcp[i].active_typec_route = route;
			dcp_typec_port_bind_connector(&t->port[p], false, connector, t->pdev[i]);
			KUNIT_EXPECT_PTR_EQ(test, t->dcp[i].typec_connector, connector);
			KUNIT_EXPECT_PTR_EQ(test, connector->dcp, t->pdev[i]);
			KUNIT_EXPECT_EQ(test, connector->port_encoder->possible_crtcs, mask);
			connector->connected = true;
			/* The hardware has acknowledged release before this retry. */
			route->deactivate_xbar_done = true;
			KUNIT_ASSERT_EQ(test, dcp_typec_route_deactivate(route), 0);
			KUNIT_EXPECT_FALSE(test, connector->connected);
			KUNIT_EXPECT_PTR_EQ(test, connector->dcp, NULL);
			KUNIT_EXPECT_PTR_EQ(test, t->dcp[i].typec_connector, NULL);
			KUNIT_EXPECT_EQ(test, connector->port_encoder->possible_crtcs, mask);
			KUNIT_EXPECT_PTR_EQ(test, route->connector, connector);
		}
		t->port[p].owner = NULL;
		t->port[p].secondary_owner = NULL;
	}
}

static void topology_unbind_test(struct kunit *test)
{
	struct dcp_topology_test *t = topology_init(test);
	unsigned int p, i;

	guard(mutex)(&dcp_typec_fabric_lock);
	for (p = 0; p < 3; p++) {
		for (i = 0; i < 2; i++)
			dcp_typec_port_bind_connector(&t->port[p], false,
						      &t->connector[p][i], t->pdev[i]);
		dcp_typec_port_unlink(&t->port[p], &t->drm);
		for (i = 0; i < 2; i++)
			KUNIT_EXPECT_PTR_EQ(test, t->route[p][i].connector, NULL);
	}
}

/* The J714s's display fabric: three ports, three pipelines, the second tunnel-only */
enum { TOPO_RIGHT, TOPO_LEFT_FRONT, TOPO_LEFT_BACK, TOPO_PORTS };
enum { TOPO_DCPEXT0, TOPO_DCPEXT1, TOPO_DCPEXT2, TOPO_PIPES };
#define TOPO_PAIR(port, pipe)	((port) * TOPO_PIPES + (pipe))

struct topology_j714s {
	struct apple_dcp_typec_port port[TOPO_PORTS];
	struct apple_dcp_typec_route route[TOPO_PORTS][TOPO_PIPES];
	struct apple_dcp dcp[TOPO_PIPES];
	struct platform_device *pdev[TOPO_PIPES];
	unsigned int first;
	/* The passes the ports already registered (a real J714s's) take */
	unsigned int passes;
};

static void topology_j714s_unlist(void *data)
{
	struct topology_j714s *t = data;
	unsigned int p;

	guard(mutex)(&dcp_typec_fabric_lock);
	for (p = 0; p < TOPO_PORTS; p++)
		list_del(&t->port[p].link);
}

static struct topology_j714s *topology_j714s_init(struct kunit *test)
{
	struct topology_j714s *t;
	unsigned int p, i;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	kunit_activate_static_stub(test, dcp_typec_fixed_crtcs, topology_fixed_crtcs);
	for (i = 0; i < TOPO_PIPES; i++) {
		t->pdev[i] = kunit_platform_device_alloc(test, "dcp-j714s", PLATFORM_DEVID_AUTO);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev[i]);
		t->dcp[i].dev = &t->pdev[i]->dev;
	}
	t->first = dcp_typec_nr_ports();
	t->passes = dcp_typec_nr_passes();
	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		for (p = 0; p < TOPO_PORTS; p++) {
			INIT_LIST_HEAD(&t->port[p].routes);
			for (i = 0; i < TOPO_PIPES; i++) {
				struct apple_dcp_typec_route *route = &t->route[p][i];

				route->dcp = &t->dcp[i];
				route->port = &t->port[p];
				route->core.tunnel_only = i == TOPO_DCPEXT1;
				list_add_tail(&route->port_link, &t->port[p].routes);
			}
			list_add_tail(&t->port[p].link, &dcp_typec_ports);
		}
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, topology_j714s_unlist, t), 0);
	return t;
}

/*
 * Lists the connectors of the first @nr_ports ports in
 * apple_probe_typec_ports()'s order, as TOPO_PAIR(port, pipeline), and
 * returns how many. It mirrors that loop: passes outermost, then pipelines
 * (dcp[idx / nr_ports]), then ports (idx % nr_ports).
 */
static unsigned int topology_connector_order(struct topology_j714s *t, unsigned int nr_ports,
					     unsigned int *order)
{
	unsigned int pass, i, p, n = 0;

	for (pass = 0; pass < dcp_typec_nr_passes(); pass++)
		for (i = 0; i < TOPO_PIPES; i++)
			for (p = 0; p < nr_ports; p++)
				if (dcp_typec_port_has_candidate(t->first + p, t->pdev[i]) &&
				    dcp_typec_port_pass(t->first + p, t->pdev[i]) == pass)
					order[n++] = TOPO_PAIR(p, i);
	return n;
}

/* The passes with @passes needed by the fixture's own routes */
static unsigned int topology_passes(struct topology_j714s *t, unsigned int passes)
{
	return max(t->passes, passes);
}

/*
 * The J714s's connector names: DP-1..DP-6 for the right and left-front ports
 * as before the left-back port was added, whose routes are in connector group
 * 1 and get DP-7..DP-9. In group 0 they would take DP-3 and push the rest on.
 */
static void topology_connector_group_test(struct kunit *test)
{
	static const unsigned int two_ports[] = {
		TOPO_PAIR(TOPO_RIGHT, TOPO_DCPEXT0),		/* DP-1 */
		TOPO_PAIR(TOPO_LEFT_FRONT, TOPO_DCPEXT0),	/* DP-2 */
		TOPO_PAIR(TOPO_RIGHT, TOPO_DCPEXT2),		/* DP-3 */
		TOPO_PAIR(TOPO_LEFT_FRONT, TOPO_DCPEXT2),	/* DP-4 */
		TOPO_PAIR(TOPO_RIGHT, TOPO_DCPEXT1),		/* DP-5 */
		TOPO_PAIR(TOPO_LEFT_FRONT, TOPO_DCPEXT1),	/* DP-6 */
	};
	static const unsigned int three_ports[] = {
		TOPO_PAIR(TOPO_RIGHT, TOPO_DCPEXT0),
		TOPO_PAIR(TOPO_LEFT_FRONT, TOPO_DCPEXT0),
		TOPO_PAIR(TOPO_RIGHT, TOPO_DCPEXT2),
		TOPO_PAIR(TOPO_LEFT_FRONT, TOPO_DCPEXT2),
		TOPO_PAIR(TOPO_RIGHT, TOPO_DCPEXT1),
		TOPO_PAIR(TOPO_LEFT_FRONT, TOPO_DCPEXT1),
		TOPO_PAIR(TOPO_LEFT_BACK, TOPO_DCPEXT0),	/* DP-7 */
		TOPO_PAIR(TOPO_LEFT_BACK, TOPO_DCPEXT2),	/* DP-8 */
		TOPO_PAIR(TOPO_LEFT_BACK, TOPO_DCPEXT1),	/* DP-9 */
	};
	struct topology_j714s *t = topology_j714s_init(test);
	unsigned int order[TOPO_PORTS * TOPO_PIPES], i, n;

	/* Everything in group 0: two passes */
	KUNIT_EXPECT_EQ(test, dcp_typec_nr_passes(), topology_passes(t, 2));
	n = topology_connector_order(t, 2, order);
	KUNIT_ASSERT_EQ(test, n, ARRAY_SIZE(two_ports));
	KUNIT_EXPECT_MEMEQ(test, order, two_ports, sizeof(two_ports));

	/* The left-back port in group 0 too: its first pair would be DP-3 */
	n = topology_connector_order(t, 3, order);
	KUNIT_ASSERT_EQ(test, n, ARRAY_SIZE(three_ports));
	KUNIT_EXPECT_EQ(test, order[2], TOPO_PAIR(TOPO_LEFT_BACK, TOPO_DCPEXT0));

	/* In group 1, as the J714s DT has it */
	for (i = 0; i < TOPO_PIPES; i++)
		t->route[TOPO_LEFT_BACK][i].connector_group = 1;
	KUNIT_EXPECT_EQ(test, dcp_typec_nr_passes(), topology_passes(t, 4));
	KUNIT_EXPECT_EQ(test, dcp_typec_port_pass(t->first + TOPO_LEFT_BACK,
						  t->pdev[TOPO_DCPEXT0]), 2);
	KUNIT_EXPECT_EQ(test, dcp_typec_port_pass(t->first + TOPO_LEFT_BACK,
						  t->pdev[TOPO_DCPEXT1]), 3);
	/* A port's shared connector (no fixed CRTCs) takes its group's first pass */
	KUNIT_EXPECT_EQ(test, dcp_typec_port_pass(t->first + TOPO_LEFT_BACK, NULL), 2);
	KUNIT_EXPECT_EQ(test, dcp_typec_port_pass(t->first + TOPO_RIGHT, NULL), 0);
	n = topology_connector_order(t, 3, order);
	KUNIT_ASSERT_EQ(test, n, ARRAY_SIZE(three_ports));
	KUNIT_EXPECT_MEMEQ(test, order, three_ports, sizeof(three_ports));

	/* A later group adds passes; the order is the same */
	for (i = 0; i < TOPO_PIPES; i++)
		t->route[TOPO_LEFT_BACK][i].connector_group = 3;
	KUNIT_EXPECT_EQ(test, dcp_typec_nr_passes(), topology_passes(t, 8));
	n = topology_connector_order(t, 3, order);
	KUNIT_ASSERT_EQ(test, n, ARRAY_SIZE(three_ports));
	KUNIT_EXPECT_MEMEQ(test, order, three_ports, sizeof(three_ports));
}

static void topology_route_supplier_put(void *data)
{
	struct device *dev = data;

	of_node_put(dev->of_node);
	dev->of_node = NULL;
}

/*
 * Only a route whose PHY or crossbar node is disabled is skipped. A missing
 * or malformed entry counts as available, so that its lookup fails the probe.
 */
static void topology_route_supplier_test(struct kunit *test)
{
	struct device *dev;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, dcp_route_supplier_test));
	dev = kunit_device_register(test, "dcp-route-supplier");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = of_find_node_by_path("/dcp-route-supplier-test/dcp");
	KUNIT_ASSERT_NOT_NULL(test, dev->of_node);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, topology_route_supplier_put, dev), 0);

	KUNIT_EXPECT_TRUE(test, dcp_typec_route_supplier_available(dev, "phys", "#phy-cells",
								   "phy-names", "typec0"));
	KUNIT_EXPECT_FALSE(test, dcp_typec_route_supplier_available(dev, "phys", "#phy-cells",
								    "phy-names", "typec1"));
	/* No such name, and no crossbar entry for typec2: the lookups report those */
	KUNIT_EXPECT_TRUE(test, dcp_typec_route_supplier_available(dev, "phys", "#phy-cells",
								   "phy-names", "typec4"));
	KUNIT_EXPECT_TRUE(test, dcp_typec_route_supplier_available(dev, "mux-controls",
								   "#mux-control-cells",
								   "mux-control-names", "typec2"));
	KUNIT_EXPECT_TRUE(test, dcp_typec_route_supplier_available(dev, "mux-controls",
								   "#mux-control-cells",
								   "mux-control-names", "typec1"));

	/*
	 * The per-route decision a failsafe dcpext's supplier preflight
	 * (dcp_ext_route_suppliers()) and route registration share
	 */
	KUNIT_EXPECT_NULL(test, dcp_typec_route_supplier_disabled(dev, "typec0"));
	KUNIT_EXPECT_STREQ(test, dcp_typec_route_supplier_disabled(dev, "typec1") ?: "",
			   "DP PHY");
	KUNIT_EXPECT_NULL(test, dcp_typec_route_supplier_disabled(dev, "typec2"));
	KUNIT_EXPECT_STREQ(test, dcp_typec_route_supplier_disabled(dev, "typec3") ?: "",
			   "display crossbar");

	/* Available suppliers: the route is not skipped, and nothing is changed */
	KUNIT_EXPECT_NULL(test, dcp_typec_route_skip(dev, dev->of_node, "typec0"));
	KUNIT_EXPECT_NULL(test, dcp_typec_route_skip(dev, dev->of_node, "typec2"));
	KUNIT_EXPECT_TRUE(test, of_device_is_available(dev->of_node));
}

static void topology_route_node_put(void *data)
{
	of_node_put(data);
}

/*
 * A route whose PHY is disabled is skipped and disabled itself, so its port
 * stops waiting for it. The changeset is reverted, for the overlay's removal.
 */
static void topology_route_skip_test(struct kunit *test)
{
	struct device_node *route_np;
	struct of_changeset *cs;
	struct device *dev;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, dcp_route_supplier_test));
	dev = kunit_device_register(test, "dcp-route-skip");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = of_find_node_by_path("/dcp-route-supplier-test/dcp");
	KUNIT_ASSERT_NOT_NULL(test, dev->of_node);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, topology_route_supplier_put, dev), 0);
	route_np = of_find_node_by_path("/dcp-route-supplier-test/dcp/typec-routes/route@1");
	KUNIT_ASSERT_NOT_NULL(test, route_np);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, topology_route_node_put, route_np), 0);
	KUNIT_ASSERT_TRUE(test, of_device_is_available(route_np));

	cs = dcp_typec_route_skip(dev, route_np, "typec1");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cs);
	KUNIT_EXPECT_FALSE(test, of_device_is_available(route_np));

	/* A repeated refusal neither allocates a changeset nor replaces status. */
	KUNIT_EXPECT_NULL(test, dcp_typec_routes_disable_nodes(dev, NULL, route_np));
	KUNIT_EXPECT_NULL(test, dcp_typec_routes_disable_nodes(dev, route_np->parent, NULL));
	KUNIT_EXPECT_EQ(test, PTR_ERR(dcp_typec_route_skip(dev, route_np, "typec1")),
			-ENODEV);
	KUNIT_EXPECT_FALSE(test, of_device_is_available(route_np));

	/*
	 * A changeset still applied must not be destroyed here: retain it so
	 * the test can revert before overlay removal.
	 */
	KUNIT_ASSERT_EQ(test, of_changeset_revert(cs), 0);
	dcp_typec_routes_disable_free(cs);
	KUNIT_EXPECT_TRUE(test, of_device_is_available(route_np));
}

/* Permanent changes retain their properties, but not changeset node refs. */
static void topology_route_disable_cleanup_test(struct kunit *test)
{
	struct device_node *route_np;
	struct property *status;
	struct device *dev;
	unsigned int refs;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, dcp_route_supplier_test));
	dev = kunit_device_register(test, "dcp-route-disable");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = of_find_node_by_path("/dcp-route-supplier-test/dcp");
	KUNIT_ASSERT_NOT_NULL(test, dev->of_node);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, topology_route_supplier_put, dev), 0);
	route_np = of_find_node_by_path("/dcp-route-supplier-test/dcp/typec-routes/route@1");
	KUNIT_ASSERT_NOT_NULL(test, route_np);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, topology_route_node_put, route_np), 0);
	refs = kref_read(&route_np->kobj.kref);

	KUNIT_ASSERT_FALSE(test, of_property_present(route_np, "status"));
	dcp_typec_routes_disable_dev(dev);
	KUNIT_EXPECT_FALSE(test, of_device_is_available(route_np));
	KUNIT_EXPECT_EQ(test, kref_read(&route_np->kobj.kref), refs);
	status = of_find_property(route_np, "status", NULL);
	KUNIT_ASSERT_NOT_NULL(test, status);
	KUNIT_EXPECT_STREQ(test, status->value, "disabled");

	dcp_typec_routes_disable_dev(dev);
	KUNIT_EXPECT_PTR_EQ(test, of_find_property(route_np, "status", NULL), status);
	KUNIT_EXPECT_EQ(test, kref_read(&route_np->kobj.kref), refs);

	/* The permanent disable outlives its changeset, but not the test overlay. */
	KUNIT_EXPECT_EQ(test, of_remove_property(route_np, status), 0);
	KUNIT_EXPECT_TRUE(test, of_device_is_available(route_np));
}

/*
 * apple_typec_port_rgb8_only(): a Type-C port is 8-bit RGB only if one of
 * the pipelines in scope (all of them, or only @pipeline) is a candidate for
 * the port and runs the native26 (ext26) IOMFB method set or is a 14.7
 * external pipe.
 */
enum { RGB8_PLAIN, RGB8_EXT26, RGB8_NODATA, RGB8_PIPES };
enum { RGB8_BOTH, RGB8_PLAIN_ONLY, RGB8_NODATA_EXT26, RGB8_NONE, RGB8_PORTS };

struct topology_rgb8 {
	struct apple_dcp_typec_port port[RGB8_PORTS];
	struct apple_dcp_typec_route route[RGB8_PORTS][2];
	struct apple_dcp dcp[RGB8_PIPES];
	struct platform_device *pdev[RGB8_PIPES];
	unsigned int first;
};

static void topology_rgb8_unlist(void *data)
{
	struct topology_rgb8 *t = data;
	unsigned int p;

	guard(mutex)(&dcp_typec_fabric_lock);
	for (p = 0; p < RGB8_PORTS; p++)
		list_del(&t->port[p].link);
}

static void topology_rgb8_route(struct topology_rgb8 *t, unsigned int p,
				unsigned int slot, unsigned int pipe)
{
	struct apple_dcp_typec_route *route = &t->route[p][slot];

	route->dcp = &t->dcp[pipe];
	route->port = &t->port[p];
	list_add_tail(&route->port_link, &t->port[p].routes);
}

static struct topology_rgb8 *topology_rgb8_init(struct kunit *test)
{
	struct topology_rgb8 *t;
	unsigned int p, i;

	if (!IS_ENABLED(CONFIG_APPLE_T8122_FW26))
		kunit_skip(test, "needs CONFIG_APPLE_T8122_FW26");

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	for (i = 0; i < RGB8_PIPES; i++) {
		t->pdev[i] = kunit_platform_device_alloc(test, "dcp-rgb8",
							 PLATFORM_DEVID_AUTO);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev[i]);
		KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, t->pdev[i]), 0);
		t->dcp[i].dev = &t->pdev[i]->dev;
		if (i != RGB8_NODATA)
			platform_set_drvdata(t->pdev[i], &t->dcp[i]);
	}
	/* A 10-bit pipeline that is not on the default method set */
	t->dcp[RGB8_PLAIN].hw.iomfb_method_profile = DCP_IOMFB_METHODS_H17G;
	t->dcp[RGB8_EXT26].hw.iomfb_method_profile = DCP_IOMFB_METHODS_J613_EXT26;
	/* An ext26 method set that cannot be reached: no drvdata */
	t->dcp[RGB8_NODATA].hw.iomfb_method_profile = DCP_IOMFB_METHODS_J613_EXT26;

	t->first = dcp_typec_nr_ports();
	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		for (p = 0; p < RGB8_PORTS; p++)
			INIT_LIST_HEAD(&t->port[p].routes);
		topology_rgb8_route(t, RGB8_BOTH, 0, RGB8_PLAIN);
		topology_rgb8_route(t, RGB8_BOTH, 1, RGB8_EXT26);
		topology_rgb8_route(t, RGB8_PLAIN_ONLY, 0, RGB8_PLAIN);
		topology_rgb8_route(t, RGB8_NODATA_EXT26, 0, RGB8_NODATA);
		topology_rgb8_route(t, RGB8_NODATA_EXT26, 1, RGB8_EXT26);
		for (p = 0; p < RGB8_PORTS; p++)
			list_add_tail(&t->port[p].link, &dcp_typec_ports);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, topology_rgb8_unlist, t), 0);
	return t;
}

static void topology_rgb8_only_test(struct kunit *test)
{
	struct topology_rgb8 *t = topology_rgb8_init(test);
	struct platform_device *all[] = {
		t->pdev[RGB8_PLAIN], t->pdev[RGB8_EXT26], t->pdev[RGB8_NODATA],
	};
	struct platform_device *nodata_first[] = {
		t->pdev[RGB8_NODATA], t->pdev[RGB8_PLAIN], t->pdev[RGB8_EXT26],
	};
	struct platform_device *ext26_first[] = {
		t->pdev[RGB8_EXT26], t->pdev[RGB8_PLAIN], t->pdev[RGB8_NODATA],
	};
	struct platform_device *plain = t->pdev[RGB8_PLAIN];
	struct platform_device *ext26 = t->pdev[RGB8_EXT26];
	struct platform_device *nodata = t->pdev[RGB8_NODATA];
	unsigned int both = t->first + RGB8_BOTH;
	unsigned int plain_only = t->first + RGB8_PLAIN_ONLY;
	unsigned int nodata_ext26 = t->first + RGB8_NODATA_EXT26;
	unsigned int none = t->first + RGB8_NONE;

	/* No pipelines at all */
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 0, NULL, both));

	/* Any pipeline: an ext26 candidate after a 10-bit one */
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(all, 3, NULL, both));
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(nodata_first, 3, NULL, both));
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(ext26_first, 3, NULL, both));

	/* One pipeline: only its own method set counts */
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, plain, both));
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(all, 3, ext26, both));
	/* A pipeline that is not a candidate for the port */
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, ext26, plain_only));

	/* The ext26 pipeline is not a candidate for this port */
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, NULL, plain_only));

	/* A candidate without drvdata is skipped, not dereferenced */
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, nodata, nodata_ext26));
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(nodata_first, 3, NULL,
							   nodata_ext26));

	/* A port without routes, and one past the last port */
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, NULL, none));
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, NULL,
							    t->first + RGB8_PORTS));

	/* A 14.7 external pipe has no PQ or 10-bit output either */
	t->dcp[RGB8_PLAIN].fw_compat = DCP_FIRMWARE_V_14_7;
	t->dcp[RGB8_PLAIN].external = true;
	t->dcp[RGB8_PLAIN].external_native = true;
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(all, 3, plain, both));
	KUNIT_EXPECT_TRUE(test, apple_typec_port_rgb8_only(all, 3, NULL, plain_only));
	/* Only an external one: not the 14.7 panel DCP */
	t->dcp[RGB8_PLAIN].external = false;
	t->dcp[RGB8_PLAIN].external_native = false;
	KUNIT_EXPECT_FALSE(test, apple_typec_port_rgb8_only(all, 3, NULL, plain_only));
}

struct topology_sleep_release {
	struct apple_dcp_typec_route *route;
	unsigned int calls;
	bool routed;
};

/* The real one clears the cable flag, under the route that makes the pipe a Type-C output. */
static int topology_sleep_disconnect(struct platform_device *pdev, u32 port)
{
	struct kunit *test = kunit_get_current_test();
	struct topology_sleep_release *r = test->priv;
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	r->calls++;
	r->routed = dcp->active_typec_route == r->route && dcp_is_usb4_output(dcp);
	WRITE_ONCE(dcp->typec_cable_connected, false);
	return 0;
}

/*
 * A tunnelled display whose CRTC the suspend powered off: the link is down, the
 * cable still attached. The sleep's release drops the attachment before the route,
 * so that nothing connected is left to refuse the sleep.
 */
static void topology_sleep_release_tunnel_test(struct kunit *test)
{
	struct dcp_topology_test *t = topology_init(test);
	struct apple_dcp *dcp = &t->dcp[0];
	struct apple_dcp_typec_route *route = &t->route[0][0];
	struct apple_dcp_typec_port *port = &t->port[0];
	struct topology_sleep_release r = { .route = route };
	unsigned int pass;
	s64 ms[2];

	test->priv = &r;
	INIT_DELAYED_WORK(&dcp->typec_reconnect_wq, topology_noop);
	kunit_activate_static_stub(test, dcp_dptx_disconnect_oob, topology_sleep_disconnect);
	for (pass = 0; pass < 2; pass++) {
		bool cable = !pass;

		r.calls = 0;
		r.routed = false;
		scoped_guard(mutex, &dcp_typec_fabric_lock) {
			route->tunnel = true;
			route->tunnel_dpin = 0;
			route->selected = true;
			route->deactivate_xbar_done = true;
			dcp->active_typec_route = route;
			dcp->dptxport[0].connected = false;
			dcp->typec_cable_connected = cable;
			*dcp_tb_slot(port, 0) = route;
		}
		KUNIT_EXPECT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
		KUNIT_EXPECT_EQ(test, r.calls, cable ? 1U : 0U);
		KUNIT_EXPECT_EQ(test, r.routed, cable);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->typec_cable_connected));
		KUNIT_EXPECT_PTR_EQ(test, dcp->active_typec_route, NULL);
		KUNIT_EXPECT_PTR_EQ(test, *dcp_tb_slot(port, 0), NULL);
	}

	/* A tunnelled display whose link is still up still refuses, untouched. */
	r.calls = 0;
	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		route->tunnel = true;
		route->deactivate_xbar_done = true;
		dcp->active_typec_route = route;
		dcp->dptxport[0].connected = true;
		dcp->typec_cable_connected = true;
		*dcp_tb_slot(port, 0) = route;
	}
	KUNIT_EXPECT_EQ(test, dcp_fabric_sleep_release(dcp, ms), -EBUSY);
	KUNIT_EXPECT_EQ(test, r.calls, 0U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->typec_cable_connected));
	KUNIT_EXPECT_PTR_EQ(test, dcp->active_typec_route, route);
	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		dcp->active_typec_route = NULL;
		*dcp_tb_slot(port, 0) = NULL;
	}
}

static bool topology_drm_registered;

static bool topology_awaits_drm(struct apple_dcp_typec_port *port)
{
	return !topology_drm_registered;
}

static void topology_awaited_unlist(void *data)
{
	struct dcp_topology_test *t = data;

	guard(mutex)(&dcp_typec_fabric_lock);
	list_del(&t->port[0].link);
}

/*
 * A display that waits for the DRM device to register marks the pipeline it
 * takes then, so that no wide display reserves that pipeline as its peer in
 * the meantime; the mark goes when the display stops waiting.
 */
static void topology_awaited_pipeline_test(struct kunit *test)
{
	struct dcp_topology_test *t = topology_init(test);
	struct apple_dcp_typec_port *port = &t->port[0];
	struct apple_dcp *awaited;

	topology_drm_registered = false;
	kunit_activate_static_stub(test, dcp_typec_awaits_drm, topology_awaits_drm);
	scoped_guard(mutex, &dcp_typec_fabric_lock)
		list_add_tail(&port->link, &dcp_typec_ports);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, topology_awaited_unlist, t), 0);

	guard(mutex)(&dcp_typec_fabric_lock);

	/* DP alt mode without a sink: nothing waits. */
	port->dp_wanted = true;
	dcp_typec_note_awaited();
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[0].typec_awaited));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[1].typec_awaited));

	/* The sink asserts HPD: the pipeline it will take is spoken for. */
	port->dp_hpd = true;
	dcp_typec_note_awaited();
	KUNIT_ASSERT_NE(test, READ_ONCE(t->dcp[0].typec_awaited),
			READ_ONCE(t->dcp[1].typec_awaited));
	awaited = &t->dcp[READ_ONCE(t->dcp[1].typec_awaited)];

	/* The sink goes before the DRM device registers. */
	port->dp_hpd = false;
	dcp_typec_note_awaited();
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[0].typec_awaited));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[1].typec_awaited));

	/* The cable leaves DP alt mode before the DRM device registers. */
	port->dp_hpd = true;
	dcp_typec_note_awaited();
	KUNIT_EXPECT_TRUE(test, READ_ONCE(awaited->typec_awaited));
	port->dp_wanted = false;
	dcp_typec_note_awaited();
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[0].typec_awaited));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[1].typec_awaited));
	port->dp_wanted = true;

	/* Registered: the display is routed, nothing waits. */
	dcp_typec_note_awaited();
	KUNIT_EXPECT_TRUE(test, READ_ONCE(awaited->typec_awaited));
	topology_drm_registered = true;
	dcp_typec_note_awaited();
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[0].typec_awaited));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[1].typec_awaited));

	/* A routed display waits for nothing either. */
	topology_drm_registered = false;
	port->owner = &t->route[0][awaited - t->dcp];
	dcp_typec_note_awaited();
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[0].typec_awaited));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(t->dcp[1].typec_awaited));
	port->owner = NULL;
	port->dp_wanted = false;
	port->dp_hpd = false;
}

/*
 * A hybrid processor, dcp[0]: a fixed HDMI output, and a route to each port. An HDMI display
 * is plugged in and waits, as port 0's display has the pipeline.
 */
struct topology_hdmi_wait {
	/* First: topology_sleep_disconnect() reads it through test->priv. */
	struct topology_sleep_release release;
	int hpd;
	unsigned int connects;
};

static int topology_hdmi_hpd(struct apple_dcp *dcp)
{
	struct topology_hdmi_wait *w = kunit_get_current_test()->priv;

	return w->hpd;
}

static bool topology_hdmi_connect(void *ctx)
{
	struct topology_hdmi_wait *w = kunit_get_current_test()->priv;
	struct apple_dcp *dcp = ctx;

	w->connects++;
	WRITE_ONCE(dcp->dptxport[0].connected, true);
	return false;
}

/* Port 0's display, attached directly, has the pipeline. */
static void topology_hdmi_lend(struct dcp_topology_test *t)
{
	struct apple_dcp_typec_route *route = &t->route[0][0];
	struct apple_dcp *dcp = route->dcp;

	guard(mutex)(&dcp_typec_fabric_lock);
	route->tunnel = false;
	route->selected = true;
	route->deactivate_xbar_done = true;
	dcp->active_typec_route = route;
	dcp->dptxport[0].connected = false;
	dcp->typec_cable_connected = true;
	t->port[0].owner = route;
}

/* What the port controller's state leaves on a port that drives no display. */
static void topology_port_applied(struct apple_dcp_typec_port *port, unsigned long mode)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	port->applied_alt = NULL;
	port->applied_mode = mode;
	port->applied_valid = true;
}

static bool topology_route_available(struct apple_dcp_typec_route *route)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	return dcp_typec_route_available(route);
}

static struct dcp_topology_test *topology_hdmi_wait_init(struct kunit *test,
							 struct topology_hdmi_wait *w)
{
	struct dcp_topology_test *t = topology_init(test);
	struct apple_dcp *dcp = &t->dcp[0];
	unsigned int p;

	w->release.route = &t->route[0][0];
	w->hpd = 1;
	test->priv = w;
	/* Its delayed works stay disabled, as before the pipeline starts. */
	dcp_fabric_init(dcp);
	INIT_DELAYED_WORK(&dcp->typec_reconnect_wq, topology_noop);
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	/* Never dereferenced: the HPD reads are stubbed, and the output has no crossbar. */
	dcp->fixed_phy = (struct phy *)dcp;
	dcp->hdmi_hpd = (struct gpio_desc *)dcp;
	dcp->active = true;
	dcp->hdmi_presence.state = DCP_FABRIC_PRESENT;
	dcp->nr_typec_routes = 3;
	for (p = 0; p < 3; p++)
		dcp->typec_routes[p].port = &t->port[p];
	kunit_activate_static_stub(test, dcp_dptx_disconnect_oob, topology_sleep_disconnect);
	kunit_activate_static_stub(test, dcp_hdmi_hpd_value, topology_hdmi_hpd);
	kunit_activate_static_stub(test, dcp_hdmi_connect_fixed, topology_hdmi_connect);
	return t;
}

/* The sleep releases the USB-C display and notes that the HDMI display waits, if one does. */
static void topology_sleep_hdmi_note_test(struct kunit *test)
{
	struct topology_hdmi_wait w = {};
	struct dcp_topology_test *t = topology_hdmi_wait_init(test, &w);
	struct apple_dcp *dcp = &t->dcp[0];
	static const int none[] = { 0, -EIO };
	unsigned int i;
	s64 ms[2];

	/* Nothing waits while the USB-C display has the pipeline: no sleep has released it. */
	topology_hdmi_lend(t);
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));

	KUNIT_EXPECT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
	KUNIT_EXPECT_EQ(test, w.release.calls, 1U);
	KUNIT_EXPECT_TRUE(test, t->port[0].sleep_held);
	KUNIT_EXPECT_TRUE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	/* It was never driven: there is nothing to release, and nothing to connect again. */
	KUNIT_EXPECT_EQ(test, dcp_fabric_hdmi_sleep_release(dcp, ms), 0);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27_hdmi);
	KUNIT_EXPECT_TRUE(test, dcp_fabric_sleep_hdmi_waits(dcp));

	/* An HDMI display that is driven does not wait, whatever was noted. */
	WRITE_ONCE(dcp->dptxport[0].connected, true);
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	WRITE_ONCE(dcp->dptxport[0].connected, false);

	/* A processor that stays down after the sleep drives neither display. */
	dcp_fabric_sleep_hdmi_drop(dcp);
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));

	/* No HDMI display at the release, or an HPD that cannot be read: none waits. */
	for (i = 0; i < ARRAY_SIZE(none); i++) {
		w.hpd = none[i];
		dcp_fabric_sleep_done(dcp);
		topology_hdmi_lend(t);
		KUNIT_EXPECT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
		KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	}
	KUNIT_EXPECT_EQ(test, w.connects, 0U);
}

/* The USB-C display stayed plugged in: it gets its pipeline back, and HDMI waits as before. */
static void topology_sleep_hdmi_typec_returns_test(struct kunit *test)
{
	struct topology_hdmi_wait w = {};
	struct dcp_topology_test *t = topology_hdmi_wait_init(test, &w);
	struct apple_dcp *dcp = &t->dcp[0];
	s64 ms[2];

	/* The HDMI display keeps every Type-C display from its pipeline. */
	KUNIT_EXPECT_FALSE(test, topology_route_available(&t->route[0][0]));

	topology_hdmi_lend(t);
	KUNIT_ASSERT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
	dcp_fabric_sleep_done(dcp);
	KUNIT_EXPECT_FALSE(test, t->port[0].sleep_held);

	/* After the release, all but the one that had it. */
	KUNIT_EXPECT_TRUE(test, topology_route_available(&t->route[0][0]));
	KUNIT_EXPECT_FALSE(test, topology_route_available(&t->route[1][0]));
	KUNIT_EXPECT_FALSE(test, topology_route_available(&t->route[2][0]));

	/* The HDMI converter wakes and raises HPD before the port has spoken: no connect. */
	scoped_guard(mutex, &dcp_typec_fabric_lock)
		dcp_hdmi_update_locked(dcp, true);
	KUNIT_EXPECT_EQ(test, w.connects, 0U);
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_WAITS);

	/* The port's display is routed again. */
	topology_hdmi_lend(t);
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_NONE);
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_claim(dcp));
	KUNIT_EXPECT_EQ(test, w.connects, 0U);

	/* The next sleep notes it again. */
	KUNIT_EXPECT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
	KUNIT_EXPECT_TRUE(test, dcp_fabric_sleep_hdmi_waits(dcp));
}

/* The USB-C display was unplugged in the sleep: the HDMI display gets the pipeline. */
static void topology_sleep_hdmi_typec_gone_test(struct kunit *test)
{
	struct topology_hdmi_wait w = {};
	struct dcp_topology_test *t = topology_hdmi_wait_init(test, &w);
	struct apple_dcp *dcp = &t->dcp[0];
	s64 ms[2];

	topology_hdmi_lend(t);
	/* From before the sleep, so it says nothing about the port after it. */
	topology_port_applied(&t->port[0], TYPEC_STATE_SAFE);
	KUNIT_ASSERT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
	topology_port_applied(&t->port[0], TYPEC_STATE_SAFE);
	dcp_fabric_sleep_done(dcp);
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_WAITS);

	/* A USB4 or Thunderbolt mode may still bring a display; an empty port, or USB, not. */
	topology_port_applied(&t->port[0], TYPEC_MODE_USB4);
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_WAITS);
	topology_port_applied(&t->port[0], TYPEC_STATE_USB);
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_FREE);
	topology_port_applied(&t->port[0], TYPEC_STATE_SAFE);
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_FREE);

	/* Reading the state decides nothing; the claim connects the HDMI display, once. */
	KUNIT_EXPECT_EQ(test, w.connects, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_fabric_sleep_hdmi_claim(dcp));
	KUNIT_EXPECT_EQ(test, w.connects, 1U);
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_NONE);
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_claim(dcp));
	KUNIT_EXPECT_EQ(test, w.connects, 1U);
	/* It has the pipeline now: the port that had it is refused like any other. */
	KUNIT_EXPECT_FALSE(test, topology_route_available(&t->route[0][0]));
}

/* The USB-C display took another pipeline, the HDMI display went too, or DCP crashed. */
static void topology_sleep_hdmi_claim_test(struct kunit *test)
{
	struct topology_hdmi_wait w = {};
	struct dcp_topology_test *t = topology_hdmi_wait_init(test, &w);
	struct apple_dcp *dcp = &t->dcp[0];
	s64 ms[2];

	topology_hdmi_lend(t);
	KUNIT_ASSERT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
	dcp_fabric_sleep_done(dcp);
	scoped_guard(mutex, &dcp_typec_fabric_lock)
		t->port[0].owner = &t->route[0][1];
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_FREE);
	/* A tunnel on the port may be one stream of a dock whose other had this pipeline. */
	t->route[0][1].tunnel = true;
	KUNIT_EXPECT_EQ(test, (int)dcp_fabric_sleep_hdmi_state(dcp), (int)DCP_SLEEP_HDMI_WAITS);
	t->route[0][1].tunnel = false;

	/* Unplugged as well: nothing to connect, and the pipeline is free. */
	w.hpd = 0;
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_claim(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	KUNIT_EXPECT_NE(test, (int)dcp->hdmi_presence.state, (int)DCP_FABRIC_PRESENT);

	/* A crashed processor connects nothing. */
	w.hpd = 1;
	topology_hdmi_lend(t);
	KUNIT_ASSERT_EQ(test, dcp_fabric_sleep_release(dcp, ms), 1);
	dcp->crashed = true;
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_claim(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_fabric_sleep_hdmi_waits(dcp));
	KUNIT_EXPECT_EQ(test, w.connects, 0U);
}

static struct kunit_case dcp_topology_cases[] = {
	KUNIT_CASE(topology_pipeline_identity_test),
	KUNIT_CASE(topology_adopt_release_test),
	KUNIT_CASE(topology_unbind_test),
	KUNIT_CASE(topology_connector_group_test),
	KUNIT_CASE(topology_route_supplier_test),
	KUNIT_CASE(topology_route_skip_test),
	KUNIT_CASE(topology_route_disable_cleanup_test),
	KUNIT_CASE(topology_rgb8_only_test),
	KUNIT_CASE(topology_sleep_release_tunnel_test),
	KUNIT_CASE(topology_awaited_pipeline_test),
	KUNIT_CASE(topology_sleep_hdmi_note_test),
	KUNIT_CASE(topology_sleep_hdmi_typec_returns_test),
	KUNIT_CASE(topology_sleep_hdmi_typec_gone_test),
	KUNIT_CASE(topology_sleep_hdmi_claim_test),
	{}
};

static struct kunit_suite dcp_topology_suite = {
	.name = "apple-dcp-topology",
	.test_cases = dcp_topology_cases,
};

kunit_test_suite(dcp_topology_suite);
