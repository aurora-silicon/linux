// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by dcp-fabric.c to exercise its connector publication paths. */
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_dp.h>
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <drm/display/drm_dp_helper.h>
#include "dcp-dp-link.h"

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
	for (p = 0; p < 3; p++) {
		cancel_delayed_work_sync(&t->port[p].dpms_off_unplug_wq);
		for (i = 0; i < 2; i++)
			cancel_work_sync(&t->connector[p][i].bl_sync_wq);
	}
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
		INIT_DELAYED_WORK(&t->port[p].dpms_off_unplug_wq,
				  dcp_typec_off_unplug_work);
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

struct topology_dpms_hpd {
	struct dcp_topology_test *t;
	struct typec_mux_dev *mux;
	struct typec_altmode alt;
	unsigned int unplugs;
	unsigned int connects;
	unsigned int activates;
};

static int topology_dpms_unplug_stub(struct platform_device *pdev, u32 port)
{
	struct kunit *test = kunit_get_current_test();
	struct topology_dpms_hpd *ctx = test->priv;
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	ctx->unplugs++;
	WRITE_ONCE(dcp->typec_cable_connected, false);
	WRITE_ONCE(dcp->typec_crtc_off, false);
	if (dcp->typec_connector)
		WRITE_ONCE(dcp->typec_connector->connected, false);
	return 0;
}

static int topology_dpms_connect_stub(struct platform_device *pdev, u32 port)
{
	struct kunit *test = kunit_get_current_test();
	struct topology_dpms_hpd *ctx = test->priv;
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	ctx->connects++;
	WRITE_ONCE(dcp->typec_cable_connected, true);
	if (dcp->typec_connector)
		WRITE_ONCE(dcp->typec_connector->connected, true);
	return 0;
}

static int topology_dpms_activate_stub(struct apple_dcp_typec_route *route,
				       struct mux_control *xbar)
{
	struct kunit *test = kunit_get_current_test();
	struct topology_dpms_hpd *ctx = test->priv;
	struct apple_dcp *dcp = route->dcp;
	struct apple_connector *connector = route->connector ?: route->port->connector;

	ctx->activates++;
	route->selected = true;
	route->deactivate_xbar_done = true;
	dcp->active_typec_route = route;
	dcp->typec_connector = connector;
	if (connector)
		apple_connector_set_pipeline(connector, to_platform_device(dcp->dev));
	return 0;
}

static bool topology_dpms_not_awaiting_drm(struct apple_dcp_typec_port *port)
{
	return false;
}

static void topology_dpms_mux_cleanup(void *data)
{
	typec_mux_unregister(data);
}

static struct topology_dpms_hpd *topology_dpms_hpd_init(struct kunit *test,
							bool t8142_ext)
{
	struct topology_dpms_hpd *ctx;
	struct dcp_topology_test *t = topology_init(test);
	struct apple_dcp *dcp = &t->dcp[0];
	struct apple_dcp_typec_port *port = &t->port[0];
	struct apple_dcp_typec_route *route = &t->route[0][0];
	struct apple_connector *connector = &t->connector[0][0];
	struct typec_mux_desc desc = {};

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->t = t;
	ctx->alt.svid = USB_TYPEC_DP_SID;
	ctx->alt.mode = TYPEC_DP_STATE_C;
	test->priv = ctx;

	dcp->fw_compat = t8142_ext ? DCP_FIRMWARE_V_27_0 : DCP_FIRMWARE_V_13_5;
	dcp->hw.typec_route_after_phy = t8142_ext;
	dcp->typec_cable_connected = true;
	dcp->dptxport[0].connected = t8142_ext;
	dcp->active_typec_route = route;
	dcp->typec_connector = connector;
	route->connector = connector;
	route->selected = true;
	route->deactivate_xbar_done = true;
	port->connector = connector;
	port->owner = route;
	port->dp_wanted = true;
	port->dp_hpd = true;
	port->hpd = true;
	connector->connected = true;
	apple_connector_set_pipeline(connector, t->pdev[0]);

	desc.name = dev_name(&t->pdev[0]->dev);
	desc.set = dcp_typec_route_set;
	desc.prepare = dcp_typec_route_prepare;
	desc.finish = dcp_typec_route_finish;
	desc.commit = dcp_typec_route_commit;
	desc.drvdata = route;
	ctx->mux = typec_mux_register(&t->pdev[0]->dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->mux);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, topology_dpms_mux_cleanup,
						  ctx->mux), 0);

	kunit_activate_static_stub(test, dcp_dptx_unplug_oob, topology_dpms_unplug_stub);
	kunit_activate_static_stub(test, dcp_dptx_connect_oob, topology_dpms_connect_stub);
	kunit_activate_static_stub(test, dcp_typec_route_activate, topology_dpms_activate_stub);
	kunit_activate_static_stub(test, dcp_typec_awaits_drm, topology_dpms_not_awaiting_drm);
	return ctx;
}

static int topology_dpms_send_dp(struct topology_dpms_hpd *ctx, u32 status, u32 conf)
{
	struct typec_displayport_data dp = { .status = status, .conf = conf };
	struct typec_mux_state state = {
		.alt = &ctx->alt,
		.mode = TYPEC_DP_STATE_C,
		.data = &dp,
	};

	if (dcp_t8142_ext(&ctx->t->dcp[0]))
		return dcp_typec_route_finish(ctx->mux, &state);
	return dcp_typec_route_set(ctx->mux, &state);
}

/*
 * Transient DPMS-off HPD=0 -> HPD=1 bounce (< 3 s): unplug and route teardown
 * are held off, repeated HPD=0 does not move the deadline, and HPD=1 cancels
 * the delayed unplug without calling dcp_dptx_connect_oob().
 */
static void topology_dpms_off_hpd_bounce_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct apple_dcp_typec_route *route = &ctx->t->route[0][0];
	unsigned long deadline;

	WRITE_ONCE(dcp->typec_crtc_off, true);

	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_EQ(test, ctx->connects, 0U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	KUNIT_EXPECT_FALSE(test, port->dp_hpd);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->typec_connector->connected));
	deadline = port->dpms_off_unplug_deadline;

	/* Repeated HPD-low notification keeps the original deadline. */
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 1), 0);
	KUNIT_EXPECT_EQ(test, port->dpms_off_unplug_deadline, deadline);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);

	/* HPD returns before 3 s: work cancelled, no reconnect OOB. */
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, DP_STATUS_HPD_STATE, 0), 0);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	KUNIT_EXPECT_TRUE(test, port->dp_hpd);
	KUNIT_EXPECT_TRUE(test, port->hpd);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_EQ(test, ctx->connects, 0U);
}

/*
 * Sustained DPMS-off HPD=0 (> 3 s): premature firing re-arms without
 * unplugging; once the deadline expires, the worker completes unplug and
 * route deactivation on deactivating pipes (and unplug + hpd=false on others).
 */
static void topology_dpms_off_sustained_hpd_low_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct apple_dcp_typec_route *route = &ctx->t->route[0][0];

	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);

	/* Worker waking early (e.g. raced across HPD=1 -> HPD=0) must not unplug. */
	port->dpms_off_unplug_deadline = jiffies + msecs_to_jiffies(2000);
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);

	/* Once the deadline expires, unplug and route deactivation run. */
	cancel_delayed_work_sync(&port->dpms_off_unplug_wq);
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, NULL);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, port->hpd);
	KUNIT_EXPECT_FALSE(test, port->dp_hpd);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->t->connector[0][0].connected));

	/* Non-deactivating pipe (13.5): unplug runs, owner stays, port->hpd clears. */
	ctx = topology_dpms_hpd_init(test, false);
	dcp = &ctx->t->dcp[0];
	port = &ctx->t->port[0];
	route = &ctx->t->route[0][0];
	WRITE_ONCE(dcp->typec_crtc_off, true);

	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	cancel_delayed_work_sync(&port->dpms_off_unplug_wq);
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, port->hpd);
	KUNIT_EXPECT_FALSE(test, port->dp_hpd);
}

/*
 * Physical cable unplug (!is_dp or TYPEC_STATE_SAFE) while DPMS-off HPD-low is
 * held must cancel the delayed work and unplug immediately.
 */
static void topology_dpms_off_physical_unplug_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct typec_mux_state usb_state = { .mode = TYPEC_STATE_USB };
	struct typec_mux_state safe_state = { .mode = TYPEC_STATE_SAFE };

	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);

	KUNIT_ASSERT_EQ(test, dcp_typec_route_finish(ctx->mux, &usb_state), 0);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, NULL);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	/* TYPEC_STATE_SAFE prepare cancels held work and unplugs immediately. */
	ctx = topology_dpms_hpd_init(test, true);
	dcp = &ctx->t->dcp[0];
	port = &ctx->t->port[0];
	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);

	KUNIT_ASSERT_EQ(test, dcp_typec_route_prepare(ctx->mux, &safe_state), 0);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
}

/*
 * Active CRTC (!typec_crtc_off) HPD=0 -> HPD=1 keeps immediate unplug, route
 * deactivation, and reconnect behavior unchanged.
 */
static void topology_active_crtc_hpd_bounce_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct apple_dcp_typec_route *route = &ctx->t->route[0][0];

	WRITE_ONCE(dcp->typec_crtc_off, false);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, NULL);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, DP_STATUS_HPD_STATE, 0), 0);
	KUNIT_EXPECT_EQ(test, ctx->activates, 1U);
	KUNIT_EXPECT_EQ(test, ctx->connects, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_TRUE(test, port->hpd);
	KUNIT_EXPECT_TRUE(test, port->dp_hpd);
}

/*
 * CRTC wakes (dcp_poweron clears typec_crtc_off) during the 3 s grace window:
 * - if HPD returns before 3 s, the delayed work is cancelled without unplug;
 * - if HPD stays low past 3 s, the worker still completes the unplug so a
 *   genuinely powered-off monitor does not remain stuck on the route.
 */
static void topology_dpms_poweron_during_grace_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct apple_dcp_typec_route *route = &ctx->t->route[0][0];

	/* 1. Wake during grace window, then HPD returns before deadline. */
	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);

	WRITE_ONCE(dcp->typec_crtc_off, false);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, DP_STATUS_HPD_STATE, 0), 0);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_EQ(test, ctx->connects, 0U);

	/* 2. Wake during grace window, but monitor stays off past 3 s. */
	ctx = topology_dpms_hpd_init(test, true);
	dcp = &ctx->t->dcp[0];
	port = &ctx->t->port[0];
	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);

	WRITE_ONCE(dcp->typec_crtc_off, false);
	cancel_delayed_work_sync(&port->dpms_off_unplug_wq);
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, NULL);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->t->connector[0][0].connected));
}

/*
 * System suspend pauses a held DPMS-off HPD-low timer and saves its remaining
 * duration; re-suspending is idempotent; resume re-arms the remaining hold
 * without immediately expiring across a long sleep, and cancel=true (unbind)
 * drops the hold completely.
 */
static void topology_dpms_off_suspend_resume_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct apple_dcp_typec_route *route = &ctx->t->route[0][0];
	unsigned long rem, before_resume;

	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	port->dpms_off_unplug_deadline = jiffies + msecs_to_jiffies(2000);
	dcp_typec_off_unplug_suspend(dcp, false);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	rem = port->dpms_off_unplug_rem;
	KUNIT_EXPECT_GT(test, rem, 0UL);
	KUNIT_EXPECT_LE(test, rem, msecs_to_jiffies(2000));

	/* Second suspend (e.g. dark-wake re-suspend) preserves saved remaining time. */
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_suspend(dcp, false);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_EQ(test, port->dpms_off_unplug_rem, rem);

	/* Worker firing while paused does not unplug and preserves the hold. */
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);

	/* Resume re-arms on system_freezable_wq with a fresh deadline. */
	before_resume = jiffies;
	dcp_typec_off_unplug_resume(dcp);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	KUNIT_EXPECT_TRUE(test,
			  time_after_eq(port->dpms_off_unplug_deadline,
					before_resume + rem));

	/* Once the re-armed deadline expires, teardown runs normally. */
	cancel_delayed_work_sync(&port->dpms_off_unplug_wq);
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, NULL);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);

	/* Unbind (cancel=true) drops the hold completely so resume does not re-arm. */
	ctx = topology_dpms_hpd_init(test, true);
	dcp = &ctx->t->dcp[0];
	port = &ctx->t->port[0];
	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	dcp_typec_off_unplug_suspend(dcp, true);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	dcp_typec_off_unplug_resume(dcp);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
}

/*
 * Dark wake thaws freezable workqueues before the display route unparks and
 * firmware restarts: a worker reaching a parked/stopped route must leave the
 * route untouched and keep the hold pending until both unpark and firmware
 * resume complete. New HPD=0 arriving while parked also stays paused until
 * resume (and is cancelled cleanly if HPD returns before resume).
 */
static void topology_dpms_off_dark_wake_parked_test(struct kunit *test)
{
	struct topology_dpms_hpd *ctx = topology_dpms_hpd_init(test, true);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct apple_dcp_typec_route *route = &ctx->t->route[0][0];

	/* 1. Worker fires on thawed wq while route is sleep_parked & s2r_fw_down. */
	WRITE_ONCE(dcp->typec_crtc_off, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	cancel_delayed_work_sync(&port->dpms_off_unplug_wq);
	route->sleep_parked = true;
	WRITE_ONCE(dcp->s2r_fw_down, true);
	port->dpms_off_unplug_deadline = jiffies - 1;

	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, route);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_EQ(test, port->dpms_off_unplug_rem, 0UL);

	/* Resume while still parked must not re-arm. */
	dcp_typec_off_unplug_resume(dcp);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	/* Unparked but firmware still down (e.g. failed restart) must not re-arm. */
	route->sleep_parked = false;
	dcp_typec_off_unplug_resume(dcp);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	/*
	 * Once firmware is back too, resume re-arms and teardown completes.
	 * With time left: due at once, the work could run before it is looked
	 * at here, and on its own thread it would not see this test's stubs.
	 */
	port->dpms_off_unplug_rem = msecs_to_jiffies(DCP_TYPEC_OFF_UNPLUG_MS);
	WRITE_ONCE(dcp->s2r_fw_down, false);
	dcp_typec_off_unplug_resume(dcp);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	cancel_delayed_work_sync(&port->dpms_off_unplug_wq);
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 1U);
	KUNIT_EXPECT_PTR_EQ(test, port->owner, NULL);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);

	/* 2. HPD=0 arriving while parked holds paused without queueing; HPD=1 cancels. */
	ctx = topology_dpms_hpd_init(test, true);
	dcp = &ctx->t->dcp[0];
	port = &ctx->t->port[0];
	route = &ctx->t->route[0][0];
	WRITE_ONCE(dcp->typec_crtc_off, true);
	route->sleep_parked = true;
	WRITE_ONCE(dcp->s2r_fw_down, true);

	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	KUNIT_EXPECT_EQ(test, port->dpms_off_unplug_rem,
			msecs_to_jiffies(DCP_TYPEC_OFF_UNPLUG_MS));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));

	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, DP_STATUS_HPD_STATE, 0), 0);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_FALSE(test, port->dpms_off_unplug_paused);
	route->sleep_parked = false;
	WRITE_ONCE(dcp->s2r_fw_down, false);
	dcp_typec_off_unplug_resume(dcp);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&port->dpms_off_unplug_wq));
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);

	/* 3. external_suspended also defers worker without unplugging. */
	WRITE_ONCE(dcp->external_suspended, true);
	KUNIT_ASSERT_EQ(test, topology_dpms_send_dp(ctx, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
	port->dpms_off_unplug_paused = false;
	port->dpms_off_unplug_deadline = jiffies - 1;
	dcp_typec_off_unplug_work(&port->dpms_off_unplug_wq.work);
	KUNIT_EXPECT_EQ(test, ctx->unplugs, 0U);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_held);
	KUNIT_EXPECT_TRUE(test, port->dpms_off_unplug_paused);
}

struct topology_dsc {
	struct dcp_topology_test *t;
	struct dcp_display_mode mode;
	struct apple_dcp_typec_route *no_activate;
	struct apple_dcp_typec_route *no_deactivate;
	struct platform_device *no_disconnect;
	unsigned int failures;
	unsigned int disconnects;
	u8 dsc_support;
	bool hdmi_arrives;
};

static bool topology_crtcs_not_fixed(void)
{
	return false;
}

static int topology_dsc_disconnect(struct platform_device *pdev, u32 port)
{
	struct topology_dsc *ctx = kunit_get_current_test()->priv;
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	ctx->disconnects++;
	/* As the real one: reported gone before the firmware is asked. */
	WRITE_ONCE(dcp->typec_cable_connected, false);
	WRITE_ONCE(dcp->connector->connected, false);
	if (pdev == ctx->no_disconnect && ctx->failures) {
		ctx->failures--;
		return -EIO;
	}
	dcp->dptxport[0].connected = false;
	return 0;
}

static int topology_dsc_release(struct apple_dcp *dcp, u32 port)
{
	dcp->dptxport[port].connected = false;
	return 0;
}

/* As the real one: a port that is still connected is skipped. */
static int topology_dsc_connect(struct platform_device *pdev, u32 port)
{
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	if (dcp->dptxport[port].connected)
		return 0;
	dcp->dptxport[port].connected = true;
	WRITE_ONCE(dcp->connector->connected, true);
	return 0;
}

static int topology_dsc_dpcd_read(struct apple_dcp *dcp, u32 addr, void *buf, size_t len)
{
	struct topology_dsc *ctx = kunit_get_current_test()->priv;

	if (addr != DP_DSC_SUPPORT || len != 1)
		return -EINVAL;
	*(u8 *)buf = ctx->dsc_support;
	return 0;
}

static int topology_dsc_activate(struct apple_dcp_typec_route *route, struct mux_control *xbar)
{
	struct topology_dsc *ctx = kunit_get_current_test()->priv;

	if (route == ctx->no_activate && ctx->failures) {
		ctx->failures--;
		return -EIO;
	}
	if (route->dcp->active_typec_route)
		return -EBUSY;
	route->selected = true;
	route->dcp->active_typec_route = route;
	return 0;
}

static int topology_dsc_deactivate(struct apple_dcp_typec_route *route)
{
	struct topology_dsc *ctx = kunit_get_current_test()->priv;

	if (route == ctx->no_deactivate && ctx->failures) {
		ctx->failures--;
		return -EIO;
	}
	route->selected = false;
	route->dcp->active_typec_route = NULL;
	if (ctx->hdmi_arrives)
		ctx->t->dcp[0].hdmi_presence.state = DCP_FABRIC_PRESENT;
	return 0;
}

static void topology_dsc_unlist(void *data)
{
	struct topology_dsc *ctx = data;

	cancel_work_sync(&ctx->t->dcp[0].typec_dsc_wq);
	guard(mutex)(&dcp_typec_fabric_lock);
	for (unsigned int p = 0; p < 2; p++)
		list_del(&ctx->t->port[p].link);
}

/* Port 0's display on the hybrid dcp[0], port 1's on the Type-C-only dcp[1]. */
static struct topology_dsc *topology_dsc_init(struct kunit *test)
{
	struct dcp_topology_test *t = topology_init(test);
	struct topology_dsc *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->t = t;
	test->priv = ctx;
	kunit_activate_static_stub(test, dcp_typec_fixed_crtcs, topology_crtcs_not_fixed);
	kunit_activate_static_stub(test, dcp_dptx_disconnect_oob, topology_dsc_disconnect);
	kunit_activate_static_stub(test, dcp_dptx_connect_oob, topology_dsc_connect);
	kunit_activate_static_stub(test, dcp_dptx_disconnect, topology_dsc_release);
	kunit_activate_static_stub(test, dcp_typec_route_activate, topology_dsc_activate);
	kunit_activate_static_stub(test, dcp_typec_route_deactivate, topology_dsc_deactivate);
	kunit_activate_static_stub(test, dcp_dpcd_read, topology_dsc_dpcd_read);
	kunit_activate_static_stub(test, dcp_typec_awaits_drm, topology_dpms_not_awaiting_drm);

	t->dcp[0].fixed_phy = kunit_kzalloc(test, sizeof(*t->dcp[0].fixed_phy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->dcp[0].fixed_phy);
	/* Only its presence counts: the pipeline is not active. */
	t->dcp[0].hdmi_hpd = (struct gpio_desc *)t->dcp[0].fixed_phy;
	t->dcp[0].nr_typec_routes = 2;
	for (unsigned int i = 0; i < 2; i++) {
		raw_spin_lock_init(&t->dcp[i].hdmi_presence_lock);
		t->dcp[i].hdmi_presence.state = DCP_FABRIC_ABSENT;
		t->dcp[i].fw_compat = DCP_FIRMWARE_V_27_0;
		t->dcp[i].typec_work_enabled = true;
		t->dcp[i].modes = &ctx->mode;
		t->dcp[i].nr_modes = 1;
		t->dcp[i].modes_admitted = true;
	}
	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		for (unsigned int p = 0; p < 2; p++) {
			struct apple_dcp_typec_port *port = &t->port[p];

			port->owner = &t->route[p][p];
			port->owner->selected = true;
			t->dcp[p].active_typec_route = port->owner;
			port->dp_wanted = true;
			port->dp_hpd = true;
			port->hpd = true;
			t->dcp[p].typec_cable_connected = true;
			t->dcp[p].dptxport[0].connected = true;
			t->dcp[p].connector = &t->connector[p][p];
			t->dcp[p].typec_connector = &t->connector[p][p];
			t->connector[p][p].connected = true;
			INIT_WORK(&t->dcp[p].typec_dsc_wq, topology_noop);
			list_add_tail(&port->link, &dcp_typec_ports);
		}
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, topology_dsc_unlist, ctx), 0);
	return ctx;
}

static void topology_dsc_expect(struct kunit *test, struct topology_dsc *ctx, bool exchanged)
{
	struct dcp_topology_test *t = ctx->t;

	for (unsigned int p = 0; p < 2; p++) {
		struct apple_dcp_typec_route *route = &t->route[p][p ^ exchanged];

		KUNIT_EXPECT_PTR_EQ(test, t->port[p].owner, route);
		KUNIT_EXPECT_PTR_EQ(test, route->dcp->active_typec_route, route);
		KUNIT_EXPECT_TRUE(test, t->port[p].hpd);
		KUNIT_EXPECT_TRUE(test, READ_ONCE(route->dcp->typec_cable_connected));
		KUNIT_EXPECT_TRUE(test, READ_ONCE(route->dcp->connector->connected));
	}
}

static void topology_dsc_exchange_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct apple_dcp *hyb = &ctx->t->dcp[0];

	guard(mutex)(&dcp_typec_fabric_lock);
	KUNIT_EXPECT_TRUE(test, dcp_typec_dsc_move_locked(hyb));
	topology_dsc_expect(test, ctx, true);
	/* Not again while both stay plugged in. */
	ctx->disconnects = 0;
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	KUNIT_EXPECT_EQ(test, ctx->disconnects, 0U);
}

static void topology_dsc_free_pipeline_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct dcp_topology_test *t = ctx->t;

	guard(mutex)(&dcp_typec_fabric_lock);
	t->port[1].owner = NULL;
	t->port[1].dp_wanted = false;
	t->port[1].dp_hpd = false;
	t->dcp[1].active_typec_route = NULL;
	KUNIT_EXPECT_TRUE(test, dcp_typec_dsc_move_locked(&t->dcp[0]));
	KUNIT_EXPECT_PTR_EQ(test, t->port[0].owner, &t->route[0][1]);
	KUNIT_EXPECT_NULL(test, t->dcp[0].active_typec_route);
}

/* Whichever step fails once, both displays are back where they were. */
static void topology_dsc_rollback_test(struct kunit *test)
{
	for (unsigned int step = 0; step < 6; step++) {
		struct topology_dsc *ctx = topology_dsc_init(test);
		struct dcp_topology_test *t = ctx->t;

		if (step < 2)
			ctx->no_deactivate = &t->route[step][step];
		else if (step < 4)
			ctx->no_activate = &t->route[step - 2][3 - step];
		else
			ctx->no_disconnect = t->pdev[step - 4];
		ctx->failures = 1;
		scoped_guard(mutex, &dcp_typec_fabric_lock)
			KUNIT_EXPECT_TRUE(test, dcp_typec_dsc_move_locked(&t->dcp[0]));
		KUNIT_EXPECT_EQ(test, ctx->failures, 0U);
		topology_dsc_expect(test, ctx, false);
		KUNIT_EXPECT_TRUE(test, t->port[0].dsc_moved);
		kunit_release_action(test, topology_dsc_unlist, ctx);
	}
}

/* A route that stays broken costs no display its picture. */
static void topology_dsc_broken_route_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct dcp_topology_test *t = ctx->t;

	ctx->no_activate = &t->route[0][1];
	ctx->failures = UINT_MAX;
	guard(mutex)(&dcp_typec_fabric_lock);
	KUNIT_EXPECT_TRUE(test, dcp_typec_dsc_move_locked(&t->dcp[0]));
	topology_dsc_expect(test, ctx, false);
}

static void topology_dsc_left_alone_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct dcp_topology_test *t = ctx->t;
	struct apple_dcp *hyb = &t->dcp[0];

	guard(mutex)(&dcp_typec_fabric_lock);
	/* The other display uses DSC, or is not described yet. */
	ctx->mode.nr_colors = 1;
	ctx->mode.colors[0].flags = DCP_COLOR_FLAG_DSC;
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	ctx->mode.nr_colors = 0;
	t->dcp[1].modes_admitted = false;
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	t->dcp[1].modes_admitted = true;
	/* Its unplug is held back while its CRTC is off. */
	t->port[1].dp_hpd = false;
	t->port[1].dpms_off_unplug_held = true;
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	t->port[1].dp_hpd = true;
	t->port[1].dpms_off_unplug_held = false;
	/* A pair, a stopped pipeline, and a route for tunnels only. */
	WRITE_ONCE(t->dcp[1].peer_owner, hyb);
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	WRITE_ONCE(t->dcp[1].peer_owner, NULL);
	WRITE_ONCE(t->dcp[1].quiescing, true);
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	WRITE_ONCE(t->dcp[1].quiescing, false);
	/* One whose driver is being unbound. */
	WRITE_ONCE(t->dcp[1].typec_work_enabled, false);
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	WRITE_ONCE(t->dcp[1].typec_work_enabled, true);
	t->route[1][0].core.tunnel_only = true;
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	t->route[1][0].core.tunnel_only = false;
	/* An HDMI display has just left the hybrid and may come back. */
	t->dcp[0].hdmi_presence.state = DCP_FABRIC_SETTLING;
	KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(hyb));
	t->dcp[0].hdmi_presence.state = DCP_FABRIC_ABSENT;
	KUNIT_EXPECT_EQ(test, ctx->disconnects, 0U);
	KUNIT_EXPECT_FALSE(test, t->port[0].dsc_moved);
	topology_dsc_expect(test, ctx, false);
}

/* The displays of a move that brought no DSC stay, those of one that did may move again. */
static void topology_dsc_once_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct dcp_topology_test *t = ctx->t;
	bool moved;

	scoped_guard(mutex, &dcp_typec_fabric_lock)
		moved = dcp_typec_dsc_move_locked(&t->dcp[0]);
	KUNIT_ASSERT_TRUE(test, moved);
	dcp_typec_dsc_work(&t->dcp[1].typec_dsc_wq);
	KUNIT_EXPECT_TRUE(test, t->port[0].dsc_moved);
	KUNIT_EXPECT_TRUE(test, t->port[1].dsc_moved);
	scoped_guard(mutex, &dcp_typec_fabric_lock)
		KUNIT_EXPECT_FALSE(test, dcp_typec_dsc_move_locked(&t->dcp[0]));

	ctx->mode.nr_colors = 1;
	ctx->mode.colors[0].flags = DCP_COLOR_FLAG_DSC;
	dcp_typec_dsc_work(&t->dcp[1].typec_dsc_wq);
	KUNIT_EXPECT_FALSE(test, t->port[0].dsc_moved);
	KUNIT_EXPECT_FALSE(test, t->port[1].dsc_moved);
	flush_work(&t->dcp[0].typec_dsc_wq);
	topology_dsc_expect(test, ctx, true);
}

/* HDMI takes the hybrid halfway: the display that was not on it is back. */
static void topology_dsc_hdmi_arrives_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct dcp_topology_test *t = ctx->t;

	ctx->hdmi_arrives = true;
	guard(mutex)(&dcp_typec_fabric_lock);
	KUNIT_EXPECT_TRUE(test, dcp_typec_dsc_move_locked(&t->dcp[0]));
	KUNIT_EXPECT_NULL(test, t->port[0].owner);
	KUNIT_EXPECT_PTR_EQ(test, t->port[1].owner, &t->route[1][1]);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(t->dcp[1].connector->connected));
}

/* A pulled cable ends in SAFE without an HPD low: what is plugged in next may move. */
static void topology_dsc_unplug_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct apple_dcp_typec_port *port = &ctx->t->port[0];
	struct typec_mux_state safe = { .mode = TYPEC_STATE_SAFE };
	struct typec_mux_desc desc = {
		.name = dev_name(&ctx->t->pdev[0]->dev),
		.set = dcp_typec_route_set,
		.drvdata = &ctx->t->route[0][0],
	};
	struct typec_mux_dev *mux = typec_mux_register(&ctx->t->pdev[0]->dev, &desc);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, topology_dpms_mux_cleanup, mux), 0);
	port->dsc_moved = true;
	port->safe_pending = true;
	KUNIT_EXPECT_EQ(test, dcp_typec_route_set(mux, &safe), 0);
	dcp_typec_route_commit(mux, &safe);
	KUNIT_EXPECT_NULL(test, port->owner);
	KUNIT_EXPECT_FALSE(test, port->dsc_moved);
}

static void topology_dsc_mode(struct dcp_display_mode *mode, int clock, u8 depth, u8 flags)
{
	mode->mode.clock = clock;
	mode->nr_colors = 1;
	mode->colors[0] = (struct dcp_color_entry){
		.eotf = DCP_EOTF_SDR_GAMMA,
		.format = DCP_COLOR_FORMAT_RGB,
		.depth = depth,
		.flags = flags,
	};
}

static void topology_dsc_lacks_test(struct kunit *test)
{
	struct topology_dsc *ctx = topology_dsc_init(test);
	struct apple_dcp *dcp = &ctx->t->dcp[0];
	struct dcp_display_mode *modes;

	modes = kunit_kcalloc(test, 3, sizeof(*modes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, modes);
	dcp->modes = modes;
	dcp->nr_modes = 3;
	ctx->dsc_support = DP_DSC_DECOMPRESSION_IS_SUPPORTED;

	/* The fastest timing has less depth than a slower one. */
	topology_dsc_mode(&modes[0], 25175, 8, 0);
	topology_dsc_mode(&modes[1], 594000, 10, 0);
	topology_dsc_mode(&modes[2], 1188000, 8, 0);
	KUNIT_EXPECT_TRUE(test, dcp_display_lacks_dsc(dcp));
	/* The display cannot decompress. */
	ctx->dsc_support = 0;
	KUNIT_EXPECT_FALSE(test, dcp_display_lacks_dsc(dcp));
	ctx->dsc_support = DP_DSC_DECOMPRESSION_IS_SUPPORTED;
	/* Only a slow timing has less depth. */
	topology_dsc_mode(&modes[2], 1188000, 10, 0);
	KUNIT_EXPECT_FALSE(test, dcp_display_lacks_dsc(dcp));
	/* The pipeline offers DSC. */
	topology_dsc_mode(&modes[1], 594000, 10, DCP_COLOR_FLAG_DSC);
	topology_dsc_mode(&modes[2], 1188000, 8, 0);
	KUNIT_EXPECT_FALSE(test, dcp_display_lacks_dsc(dcp));
	dcp->modes = &ctx->mode;
	dcp->nr_modes = 1;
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
	KUNIT_CASE(topology_dpms_off_hpd_bounce_test),
	KUNIT_CASE(topology_dpms_off_sustained_hpd_low_test),
	KUNIT_CASE(topology_dpms_off_physical_unplug_test),
	KUNIT_CASE(topology_active_crtc_hpd_bounce_test),
	KUNIT_CASE(topology_dpms_poweron_during_grace_test),
	KUNIT_CASE(topology_dpms_off_suspend_resume_test),
	KUNIT_CASE(topology_dpms_off_dark_wake_parked_test),
	KUNIT_CASE(topology_dsc_exchange_test),
	KUNIT_CASE(topology_dsc_free_pipeline_test),
	KUNIT_CASE(topology_dsc_rollback_test),
	KUNIT_CASE(topology_dsc_broken_route_test),
	KUNIT_CASE(topology_dsc_left_alone_test),
	KUNIT_CASE(topology_dsc_once_test),
	KUNIT_CASE(topology_dsc_hdmi_arrives_test),
	KUNIT_CASE(topology_dsc_unplug_test),
	KUNIT_CASE(topology_dsc_lacks_test),
	{}
};

static struct kunit_suite dcp_topology_suite = {
	.name = "apple-dcp-topology",
	.test_cases = dcp_topology_cases,
};

kunit_test_suite(dcp_topology_suite);
