// SPDX-License-Identifier: GPL-2.0
/*
 * USB4 port device
 *
 * Copyright (C) 2021, Intel Corporation
 * Author: Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <linux/pm_runtime.h>
#include <linux/component.h>
#include <linux/property.h>
#include <linux/sched/signal.h>
#include <kunit/static_stub.h>

#include "tb.h"

static int usb4_port_acpi_power_on(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(usb4_port_acpi_power_on, port);
	return tb_acpi_power_on_retimers(port);
}

static int usb4_port_acpi_power_off(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(usb4_port_acpi_power_off, port);
	return tb_acpi_power_off_retimers(port);
}

static int usb4_port_sw_offline(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(usb4_port_sw_offline, port);
	return usb4_port_router_offline(port);
}

static int usb4_port_sw_online(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(usb4_port_sw_online, port);
	return usb4_port_router_online(port);
}

static int usb4_port_retimer_scan(struct tb_port *port, bool add)
{
	KUNIT_STATIC_STUB_REDIRECT(usb4_port_retimer_scan, port, add);
	return tb_retimer_scan(port, add);
}

static void usb4_port_retimer_remove_all(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(usb4_port_retimer_remove_all, port);
	tb_retimer_remove_all(port);
}

static bool usb4_port_is_host_downstream(const struct tb_port *port)
{
	return !tb_route(port->sw) && !tb_is_upstream_port(port);
}

static int connector_bind(struct device *dev, struct device *connector, void *data)
{
	int ret;

	ret = sysfs_create_link(&dev->kobj, &connector->kobj, "connector");
	if (ret)
		return ret;

	ret = sysfs_create_link(&connector->kobj, &dev->kobj, dev_name(dev));
	if (ret)
		sysfs_remove_link(&dev->kobj, "connector");

	return ret;
}

static void connector_unbind(struct device *dev, struct device *connector, void *data)
{
	sysfs_remove_link(&connector->kobj, dev_name(dev));
	sysfs_remove_link(&dev->kobj, "connector");
}

static const struct component_ops connector_ops = {
	.bind = connector_bind,
	.unbind = connector_unbind,
};

static ssize_t link_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct usb4_port *usb4 = tb_to_usb4_port_device(dev);
	struct tb_port *port = usb4->port;
	struct tb *tb = port->sw->tb;
	const char *link;

	if (!mutex_trylock(&tb->lock))
		return restart_syscall();

	if (tb_is_upstream_port(port))
		link = port->sw->link_usb4 ? "usb4" : "tbt";
	else if (tb_port_has_remote(port))
		link = port->remote->sw->link_usb4 ? "usb4" : "tbt";
	else if (port->xdomain)
		link = port->xdomain->link_usb4 ? "usb4" : "tbt";
	else
		link = "none";

	mutex_unlock(&tb->lock);

	return sysfs_emit(buf, "%s\n", link);
}
static DEVICE_ATTR_RO(link);

static struct attribute *common_attrs[] = {
	&dev_attr_link.attr,
	NULL
};

static const struct attribute_group common_group = {
	.attrs = common_attrs,
};

static int usb4_port_offline(struct usb4_port *usb4)
{
	struct tb_port *port = usb4->port;
	int ret;

	ret = usb4_port_acpi_power_on(port);
	if (ret)
		return ret;

	ret = usb4_port_sw_offline(port);
	if (ret) {
		usb4_port_acpi_power_off(port);
		return ret;
	}

	/*
	 * Mark offline before scanning so tb_retimer_scan() enables and
	 * retains inbound sideband transactions for offline retimer access.
	 */
	WRITE_ONCE(usb4->offline, true);

	ret = usb4_port_retimer_scan(port, false);
	if (ret) {
		WRITE_ONCE(usb4->offline, false);
		usb4_port_sw_online(port);
		usb4_port_acpi_power_off(port);
	} else {
		usb4->remove_retimers = false;
	}

	return ret;
}

static void usb4_port_online(struct usb4_port *usb4)
{
	struct tb_port *port = usb4->port;

	WRITE_ONCE(usb4->offline, false);
	usb4_port_sw_online(port);
	usb4_port_acpi_power_off(port);
}

/**
 * usb4_usb3_port_match() - Matches USB4 port device with USB 3.x port device
 * @usb4_port_dev: USB4 port device
 * @usb3_port_fwnode: USB 3.x port firmware node
 *
 * Checks if USB 3.x port @usb3_port_fwnode is tunneled through USB4 port @usb4_port_dev.
 * Returns true if match is found, false otherwise.
 *
 * Function is designed to be used with component framework (component_match_add).
 */
bool usb4_usb3_port_match(struct device *usb4_port_dev,
			  const struct fwnode_handle *usb3_port_fwnode)
{
	struct fwnode_handle *nhi_fwnode __free(fwnode_handle) = NULL;
	struct usb4_port *usb4;
	struct tb_switch *sw;
	struct tb_nhi *nhi;
	u8 usb4_port_num;
	int port_idx;
	struct tb *tb;

	usb4 = tb_to_usb4_port_device(usb4_port_dev);
	if (!usb4)
		return false;

	if (!usb4_port_is_host_downstream(usb4->port))
		return false;

	sw = usb4->port->sw;
	tb = sw->tb;
	nhi = tb->nhi;

	nhi_fwnode = fwnode_find_reference(usb3_port_fwnode, "usb4-host-interface", 0);
	if (IS_ERR(nhi_fwnode))
		return false;

	/* Check if USB3 fwnode references same NHI where USB4 port resides */
	if (!device_match_fwnode(nhi->dev, nhi_fwnode))
		return false;

	if (fwnode_property_read_u8(usb3_port_fwnode, "usb4-port-number", &usb4_port_num))
		return false;

	port_idx = usb4_port_index(sw, usb4->port);
	if (port_idx < 0)
		return false;

	return port_idx == usb4_port_num;
}
EXPORT_SYMBOL_GPL(usb4_usb3_port_match);

static ssize_t offline_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	struct usb4_port *usb4 = tb_to_usb4_port_device(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(usb4->offline));
}

static ssize_t offline_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	struct usb4_port *usb4 = tb_to_usb4_port_device(dev);
	struct tb_port *port = usb4->port;
	struct tb *tb = port->sw->tb;
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(&usb4->dev);
	if (ret < 0)
		return ret;

	if (!mutex_trylock(&tb->lock)) {
		ret = restart_syscall();
		goto out_rpm;
	}

	if (val == READ_ONCE(usb4->offline))
		goto out_unlock;

	/* Offline mode works only for ports that are not connected */
	if (tb_port_has_remote(port)) {
		ret = -EBUSY;
		goto out_unlock;
	}

	if (val) {
		ret = usb4_port_offline(usb4);
		if (ret)
			goto out_unlock;
	} else {
		usb4_port_online(usb4);
		usb4_port_retimer_remove_all(port);
	}

	tb_port_dbg(port, "%s offline mode\n", val ? "enter" : "exit");

out_unlock:
	mutex_unlock(&tb->lock);
out_rpm:
	pm_runtime_mark_last_busy(&usb4->dev);
	pm_runtime_put_autosuspend(&usb4->dev);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(offline);

static ssize_t rescan_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	struct usb4_port *usb4 = tb_to_usb4_port_device(dev);
	struct tb_port *port = usb4->port;
	struct tb *tb = port->sw->tb;
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	if (!val)
		return count;

	ret = pm_runtime_resume_and_get(&usb4->dev);
	if (ret < 0)
		return ret;

	if (!mutex_trylock(&tb->lock)) {
		ret = restart_syscall();
		goto out_rpm;
	}

	/* Must be in offline mode already */
	if (!READ_ONCE(usb4->offline)) {
		ret = -EINVAL;
		goto out_unlock;
	}

	usb4_port_retimer_remove_all(port);
	ret = usb4_port_retimer_scan(port, true);

out_unlock:
	mutex_unlock(&tb->lock);
out_rpm:
	pm_runtime_mark_last_busy(&usb4->dev);
	pm_runtime_put_autosuspend(&usb4->dev);

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(rescan);

static struct attribute *service_attrs[] = {
	&dev_attr_offline.attr,
	&dev_attr_rescan.attr,
	NULL
};

static umode_t service_attr_is_visible(struct kobject *kobj,
				       struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct usb4_port *usb4 = tb_to_usb4_port_device(dev);

	/*
	 * Always need some platform help to cycle the modes so that
	 * retimers can be accessed through the sideband.
	 */
	return usb4->can_offline ? attr->mode : 0;
}

static const struct attribute_group service_group = {
	.attrs = service_attrs,
	.is_visible = service_attr_is_visible,
};

static const struct attribute_group *usb4_port_device_groups[] = {
	&common_group,
	&service_group,
	NULL
};

static void usb4_port_device_release(struct device *dev)
{
	struct usb4_port *usb4 = container_of(dev, struct usb4_port, dev);

	kfree(usb4);
}

const struct device_type usb4_port_device_type = {
	.name = "usb4_port",
	.groups = usb4_port_device_groups,
	.release = usb4_port_device_release,
};

/**
 * usb4_port_device_add() - Add USB4 port device
 * @port: Lane 0 adapter port to add the USB4 port
 *
 * Creates and registers a USB4 port device for @port.
 *
 * Return: Pointer to &struct usb4_port or ERR_PTR() in case of an error.
 */
struct usb4_port *usb4_port_device_add(struct tb_port *port)
{
	struct usb4_port *usb4;
	int ret;

	usb4 = kzalloc_obj(*usb4);
	if (!usb4)
		return ERR_PTR(-ENOMEM);

	device_initialize(&usb4->dev);
	usb4->port = port;
	usb4->dev.type = &usb4_port_device_type;
	usb4->dev.parent = &port->sw->dev;
	ret = dev_set_name(&usb4->dev, "usb4_port%d", port->port);
	if (ret) {
		put_device(&usb4->dev);
		return ERR_PTR(ret);
	}

	device_enable_async_suspend(&usb4->dev);
	if (!tb_is_upstream_port(port))
		device_set_wakeup_capable(&usb4->dev, true);

	pm_runtime_no_callbacks(&usb4->dev);
	pm_runtime_set_active(&usb4->dev);
	pm_runtime_set_autosuspend_delay(&usb4->dev, TB_AUTOSUSPEND_DELAY);
	pm_runtime_mark_last_busy(&usb4->dev);
	pm_runtime_use_autosuspend(&usb4->dev);
	pm_runtime_enable(&usb4->dev);

	ret = device_add(&usb4->dev);
	if (ret) {
		pm_runtime_disable(&usb4->dev);
		pm_runtime_dont_use_autosuspend(&usb4->dev);
		pm_runtime_set_suspended(&usb4->dev);
		put_device(&usb4->dev);
		return ERR_PTR(ret);
	}

	/*
	 * Only host router downstream ports map to platform USB3/Type-C
	 * connectors; downstream dock ports share the host NHI and would
	 * otherwise collide on component links. The port works fine without
	 * the component, so don't fail here.
	 */
	if (usb4_port_is_host_downstream(port)) {
		ret = component_add(&usb4->dev, &connector_ops);
		if (ret)
			dev_err(&usb4->dev, "failed to add component: %d\n", ret);
		else
			usb4->component_added = true;
	}

	pm_request_autosuspend(&usb4->dev);

	return usb4;
}

/**
 * usb4_port_device_remove() - Removes USB4 port device
 * @usb4: USB4 port device
 *
 * Unregisters the USB4 port device from the system. The device will be
 * released when the last reference is dropped.
 */
void usb4_port_device_remove(struct usb4_port *usb4)
{
	if (usb4->component_added)
		component_del(&usb4->dev, &connector_ops);
	device_unregister(&usb4->dev);
}

/**
 * usb4_port_device_resume() - Resumes USB4 port device
 * @usb4: USB4 port device
 *
 * Used to resume USB4 port device after sleep state.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int usb4_port_device_resume(struct usb4_port *usb4)
{
	int ret;

	if (!READ_ONCE(usb4->offline))
		return 0;

	ret = usb4_port_offline(usb4);
	if (ret) {
		WRITE_ONCE(usb4->offline, false);
		/*
		 * Defer retimer removal out of resume context: runtime
		 * resume may be triggered from a retimer sysfs handler
		 * holding a kernfs active reference, where synchronous
		 * device_unregister() would self-deadlock under tb->lock.
		 */
		usb4->remove_retimers = true;
	}

	return ret;
}

/**
 * usb4_port_device_remove_retimers() - Remove stale offline retimers
 * @usb4: USB4 port device
 *
 * Removes retimers left behind when usb4_port_device_resume() failed to
 * restore offline mode. Called under domain lock outside runtime resume
 * context (from tb_remove_work() or tb_resume_cleanup()).
 */
void usb4_port_device_remove_retimers(struct usb4_port *usb4)
{
	struct tb_port *port = usb4->port;

	if (!usb4->remove_retimers)
		return;

	usb4->remove_retimers = false;

	/*
	 * If offline mode was successfully re-entered or a peer connected
	 * before deferred cleanup ran, keep the live retimers intact.
	 */
	if (READ_ONCE(usb4->offline) || tb_port_has_remote(port) ||
	    port->xdomain)
		return;

	usb4_port_retimer_remove_all(port);
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/test.h>
#include <linux/gfp.h>

static void tb_usb4_port_free_page_action(void *ptr)
{
	free_page((unsigned long)ptr);
}

static char *tb_usb4_port_alloc_sysfs_buf(struct kunit *test)
{
	char *buf = (char *)get_zeroed_page(GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  tb_usb4_port_free_page_action,
						  buf),
			0);
	return buf;
}

struct tb_usb4_port_test_ctx {
	int acpi_on_ret;
	int sw_offline_ret;
	int scan_ret;
	bool saw_offline_during_scan;
	unsigned int acpi_off_calls;
	unsigned int sw_online_calls;
	unsigned int scan_calls;
	unsigned int remove_all_calls;
};

static struct tb_usb4_port_test_ctx *tb_usb4_port_test_cur;

static int stub_acpi_power_on(struct tb_port *port)
{
	return tb_usb4_port_test_cur->acpi_on_ret;
}

static int stub_acpi_power_off(struct tb_port *port)
{
	tb_usb4_port_test_cur->acpi_off_calls++;
	return 0;
}

static int stub_sw_offline(struct tb_port *port)
{
	return tb_usb4_port_test_cur->sw_offline_ret;
}

static int stub_sw_online(struct tb_port *port)
{
	tb_usb4_port_test_cur->sw_online_calls++;
	return 0;
}

static int stub_retimer_scan(struct tb_port *port, bool add)
{
	tb_usb4_port_test_cur->scan_calls++;
	tb_usb4_port_test_cur->saw_offline_during_scan =
		READ_ONCE(port->usb4->offline);
	return tb_usb4_port_test_cur->scan_ret;
}

static void stub_retimer_remove_all(struct tb_port *port)
{
	tb_usb4_port_test_cur->remove_all_calls++;
}

static void tb_usb4_port_test_setup(struct kunit *test,
				    struct tb **tb_out,
				    struct tb_switch **sw_out,
				    struct tb_port **port_out,
				    struct usb4_port **usb4_out,
				    u64 route, bool enable_rpm)
{
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *ports;
	struct usb4_port *usb4;

	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tb);
	mutex_init(&tb->lock);

	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw);
	ports = kunit_kcalloc(test, 3, sizeof(*ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ports);

	sw->tb = tb;
	sw->config.route_lo = lower_32_bits(route);
	sw->config.route_hi = upper_32_bits(route);
	sw->config.max_port_number = 2;
	sw->ports = ports;
	ports[1].sw = sw;
	ports[1].port = 1;
	ports[1].config.type = TB_TYPE_PORT;
	ports[2].sw = sw;
	ports[2].port = 2;
	ports[2].config.type = TB_TYPE_PORT;

	usb4 = kunit_kzalloc(test, sizeof(*usb4), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, usb4);
	device_initialize(&usb4->dev);
	usb4->dev.type = &usb4_port_device_type;
	usb4->port = &ports[1];
	ports[1].usb4 = usb4;

	if (enable_rpm) {
		pm_runtime_no_callbacks(&usb4->dev);
		pm_runtime_set_active(&usb4->dev);
		pm_runtime_enable(&usb4->dev);
	}

	*tb_out = tb;
	*sw_out = sw;
	*port_out = &ports[1];
	*usb4_out = usb4;
}

static void tb_usb4_port_sysfs_trylock_test(struct kunit *test)
{
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *port;
	struct usb4_port *usb4;
	char *buf;
	ssize_t ret;

	tb_usb4_port_test_setup(test, &tb, &sw, &port, &usb4, 0, true);
	buf = tb_usb4_port_alloc_sysfs_buf(test);

	mutex_lock(&tb->lock);

	ret = link_show(&usb4->dev, &dev_attr_link, buf);
	KUNIT_EXPECT_EQ(test, ret, -ERESTARTNOINTR);
	recalc_sigpending();

	ret = offline_store(&usb4->dev, &dev_attr_offline, "1\n", 2);
	KUNIT_EXPECT_EQ(test, ret, -ERESTARTNOINTR);
	recalc_sigpending();

	ret = rescan_store(&usb4->dev, &dev_attr_rescan, "1\n", 2);
	KUNIT_EXPECT_EQ(test, ret, -ERESTARTNOINTR);
	recalc_sigpending();

	mutex_unlock(&tb->lock);

	ret = link_show(&usb4->dev, &dev_attr_link, buf);
	KUNIT_EXPECT_GT(test, ret, 0);
	KUNIT_EXPECT_STREQ(test, buf, "none\n");

	pm_runtime_disable(&usb4->dev);
}

static void tb_usb4_port_match_host_only_test(struct kunit *test)
{
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *port;
	struct usb4_port *usb4;
	struct device non_usb4_dev;

	tb_usb4_port_test_setup(test, &tb, &sw, &port, &usb4, 0, false);

	/* Host router downstream port is eligible for component matching. */
	KUNIT_EXPECT_TRUE(test, usb4_port_is_host_downstream(port));

	/* Upstream port on any router is rejected. */
	sw->config.upstream_port_number = port->port;
	KUNIT_EXPECT_FALSE(test, usb4_port_is_host_downstream(port));
	KUNIT_EXPECT_FALSE(test, usb4_usb3_port_match(&usb4->dev, NULL));

	/* Downstream port on a non-host router (route != 0) is rejected. */
	sw->config.upstream_port_number = 0;
	sw->config.route_lo = 1;
	KUNIT_EXPECT_FALSE(test, usb4_port_is_host_downstream(port));
	KUNIT_EXPECT_FALSE(test, usb4_usb3_port_match(&usb4->dev, NULL));

	/* Non-usb4_port devices are rejected. */
	memset(&non_usb4_dev, 0, sizeof(non_usb4_dev));
	KUNIT_EXPECT_FALSE(test, usb4_usb3_port_match(&non_usb4_dev, NULL));
}

static void tb_usb4_port_offline_flag_and_rollback_test(struct kunit *test)
{
	struct tb_usb4_port_test_ctx ctx = { };
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *port;
	struct usb4_port *usb4;
	char *buf;
	ssize_t ret;

	tb_usb4_port_test_setup(test, &tb, &sw, &port, &usb4, 0, true);
	buf = tb_usb4_port_alloc_sysfs_buf(test);
	tb_usb4_port_test_cur = &ctx;

	kunit_activate_static_stub(test, usb4_port_acpi_power_on,
				   stub_acpi_power_on);
	kunit_activate_static_stub(test, usb4_port_acpi_power_off,
				   stub_acpi_power_off);
	kunit_activate_static_stub(test, usb4_port_sw_offline, stub_sw_offline);
	kunit_activate_static_stub(test, usb4_port_sw_online, stub_sw_online);
	kunit_activate_static_stub(test, usb4_port_retimer_scan,
				   stub_retimer_scan);
	kunit_activate_static_stub(test, usb4_port_retimer_remove_all,
				   stub_retimer_remove_all);

	/* offline must already be true when tb_retimer_scan() runs. */
	ret = offline_store(&usb4->dev, &dev_attr_offline, "1\n", 2);
	KUNIT_EXPECT_EQ(test, ret, 2);
	KUNIT_EXPECT_TRUE(test, ctx.saw_offline_during_scan);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_GT(test, offline_show(&usb4->dev, &dev_attr_offline, buf),
			0);
	KUNIT_EXPECT_STREQ(test, buf, "1\n");

	/* Transitioning back online clears offline and removes retimers. */
	ret = offline_store(&usb4->dev, &dev_attr_offline, "0\n", 2);
	KUNIT_EXPECT_EQ(test, ret, 2);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_EQ(test, ctx.sw_online_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 1U);

	/* Scan failure rolls offline back to false and restores hardware. */
	ctx.saw_offline_during_scan = false;
	ctx.scan_ret = -EIO;
	ret = offline_store(&usb4->dev, &dev_attr_offline, "1\n", 2);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, ctx.saw_offline_during_scan);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_EQ(test, ctx.sw_online_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.acpi_off_calls, 2U);

	pm_runtime_disable(&usb4->dev);
	tb_usb4_port_test_cur = NULL;
}

static void tb_usb4_port_resume_rollback_test(struct kunit *test)
{
	struct tb_usb4_port_test_ctx ctx = { };
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *port;
	struct usb4_port *usb4;
	ssize_t ret;

	tb_usb4_port_test_setup(test, &tb, &sw, &port, &usb4, 0, true);
	tb_usb4_port_test_cur = &ctx;

	kunit_activate_static_stub(test, usb4_port_acpi_power_on,
				   stub_acpi_power_on);
	kunit_activate_static_stub(test, usb4_port_acpi_power_off,
				   stub_acpi_power_off);
	kunit_activate_static_stub(test, usb4_port_sw_offline, stub_sw_offline);
	kunit_activate_static_stub(test, usb4_port_sw_online, stub_sw_online);
	kunit_activate_static_stub(test, usb4_port_retimer_scan,
				   stub_retimer_scan);
	kunit_activate_static_stub(test, usb4_port_retimer_remove_all,
				   stub_retimer_remove_all);

	/*
	 * Failure in ACPI retimer power-on during resume clears offline and
	 * defers retimer removal (never synchronous inside resume).
	 */
	WRITE_ONCE(usb4->offline, true);
	ctx.acpi_on_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, usb4_port_device_resume(usb4), -EBUSY);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_TRUE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 0U);

	usb4_port_device_remove_retimers(usb4);
	KUNIT_EXPECT_FALSE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 1U);

	/* Repeated deferred cleanup is a no-op. */
	usb4_port_device_remove_retimers(usb4);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 1U);

	/* Failure in router_offline during resume also defers removal. */
	ctx.acpi_on_ret = 0;
	ctx.sw_offline_ret = -ETIMEDOUT;
	WRITE_ONCE(usb4->offline, true);
	KUNIT_EXPECT_EQ(test, usb4_port_device_resume(usb4), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_TRUE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 1U);

	usb4_port_device_remove_retimers(usb4);
	KUNIT_EXPECT_FALSE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 2U);

	/* Failure in tb_retimer_scan during resume also defers removal. */
	ctx.sw_offline_ret = 0;
	ctx.scan_ret = -EIO;
	WRITE_ONCE(usb4->offline, true);
	KUNIT_EXPECT_EQ(test, usb4_port_device_resume(usb4), -EIO);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_TRUE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 2U);

	usb4_port_device_remove_retimers(usb4);
	KUNIT_EXPECT_FALSE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 3U);

	/*
	 * Re-entering offline mode successfully before deferred cleanup runs
	 * clears the pending removal so live offline retimers stay intact.
	 */
	WRITE_ONCE(usb4->offline, true);
	ctx.scan_ret = -EIO;
	KUNIT_EXPECT_EQ(test, usb4_port_device_resume(usb4), -EIO);
	KUNIT_EXPECT_TRUE(test, usb4->remove_retimers);
	ctx.scan_ret = 0;
	ret = offline_store(&usb4->dev, &dev_attr_offline, "1\n", 2);
	KUNIT_EXPECT_EQ(test, ret, 2);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(usb4->offline));
	KUNIT_EXPECT_FALSE(test, usb4->remove_retimers);
	usb4_port_device_remove_retimers(usb4);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 3U);

	/*
	 * If a remote router connects before deferred cleanup runs, clear the
	 * pending flag without removing the connected link's retimers.
	 */
	ctx.acpi_on_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, usb4_port_device_resume(usb4), -EBUSY);
	KUNIT_EXPECT_TRUE(test, usb4->remove_retimers);
	port->remote = &sw->ports[2];
	usb4_port_device_remove_retimers(usb4);
	KUNIT_EXPECT_FALSE(test, usb4->remove_retimers);
	KUNIT_EXPECT_EQ(test, ctx.remove_all_calls, 3U);
	port->remote = NULL;

	/* Online ports skip offline work on resume. */
	KUNIT_EXPECT_EQ(test, usb4_port_device_resume(usb4), 0);
	KUNIT_EXPECT_FALSE(test, usb4->remove_retimers);

	pm_runtime_disable(&usb4->dev);
	tb_usb4_port_test_cur = NULL;
}

static void tb_usb4_port_test_sw_release(struct device *dev)
{
	struct tb_switch *sw = container_of(dev, struct tb_switch, dev);

	kfree(sw);
}

static void tb_usb4_port_test_sw_unreg(void *ptr)
{
	device_unregister(ptr);
}

static void tb_usb4_port_test_usb4_remove(void *ptr)
{
	usb4_port_device_remove(ptr);
}

static void tb_usb4_port_add_autosuspend_test(struct kunit *test)
{
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *ports;
	struct usb4_port *usb4;
	int ret;

	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tb);
	mutex_init(&tb->lock);

	sw = kzalloc_obj(*sw);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	ports = kunit_kcalloc(test, 3, sizeof(*ports), GFP_KERNEL);
	if (!ports) {
		kfree(sw);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate test ports");
	}

	sw->tb = tb;
	sw->config.route_lo = 1;
	sw->config.max_port_number = 2;
	sw->config.upstream_port_number = 1;
	sw->ports = ports;
	ports[1].sw = sw;
	ports[1].port = 1;
	ports[1].config.type = TB_TYPE_PORT;

	device_initialize(&sw->dev);
	sw->dev.release = tb_usb4_port_test_sw_release;
	ret = dev_set_name(&sw->dev, "tb_usb4_port_kunit_sw");
	if (ret) {
		put_device(&sw->dev);
		KUNIT_FAIL_AND_ABORT(test, "dev_set_name failed: %d", ret);
	}
	ret = device_add(&sw->dev);
	if (ret) {
		put_device(&sw->dev);
		KUNIT_FAIL_AND_ABORT(test, "device_add failed: %d", ret);
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  tb_usb4_port_test_sw_unreg,
						  &sw->dev),
			0);

	/*
	 * Simulate adding a dock's upstream USB4 port (which tb_scan_port()
	 * skips): usb4_port_device_add() must request autosuspend so the new
	 * port can go idle instead of pinning its parent router active.
	 */
	usb4 = usb4_port_device_add(&ports[1]);
	KUNIT_ASSERT_FALSE(test, IS_ERR(usb4));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  tb_usb4_port_test_usb4_remove,
						  usb4),
			0);

	KUNIT_EXPECT_FALSE(test, usb4->component_added);
#ifdef CONFIG_PM
	KUNIT_EXPECT_TRUE(test, pm_runtime_enabled(&usb4->dev));
	{
		unsigned long flags;
		bool scheduled;

		spin_lock_irqsave(&usb4->dev.power.lock, flags);
		scheduled = usb4->dev.power.runtime_status == RPM_SUSPENDED ||
			(usb4->dev.power.timer_expires != 0 &&
			 usb4->dev.power.timer_autosuspends);
		spin_unlock_irqrestore(&usb4->dev.power.lock, flags);
		KUNIT_EXPECT_TRUE(test, scheduled);
	}
#endif

	kunit_release_action(test, tb_usb4_port_test_usb4_remove, usb4);
#ifdef CONFIG_PM
	KUNIT_EXPECT_EQ(test, atomic_read(&sw->dev.power.child_count), 0);
#endif
}

static void tb_usb4_port_rpm_error_test(struct kunit *test)
{
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_port *port;
	struct usb4_port *usb4;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "requires CONFIG_PM");

	/* Leave runtime PM disabled so pm_runtime_resume_and_get() fails. */
	tb_usb4_port_test_setup(test, &tb, &sw, &port, &usb4, 0, false);

	KUNIT_EXPECT_EQ(test,
			offline_store(&usb4->dev, &dev_attr_offline, "1\n", 2),
			-EACCES);
	KUNIT_EXPECT_EQ(test,
			rescan_store(&usb4->dev, &dev_attr_rescan, "1\n", 2),
			-EACCES);
}

static struct kunit_case tb_usb4_port_test_cases[] = {
	KUNIT_CASE(tb_usb4_port_sysfs_trylock_test),
	KUNIT_CASE(tb_usb4_port_match_host_only_test),
	KUNIT_CASE(tb_usb4_port_offline_flag_and_rollback_test),
	KUNIT_CASE(tb_usb4_port_resume_rollback_test),
	KUNIT_CASE(tb_usb4_port_add_autosuspend_test),
	KUNIT_CASE(tb_usb4_port_rpm_error_test),
	{}
};

static struct kunit_suite tb_usb4_port_test_suite = {
	.name = "tb_usb4_port",
	.test_cases = tb_usb4_port_test_cases,
};

kunit_test_suite(tb_usb4_port_test_suite);
#endif /* IS_ENABLED(CONFIG_USB4_KUNIT_TEST) */
