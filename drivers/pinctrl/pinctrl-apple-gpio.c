// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple SoC pinctrl+GPIO+external IRQ driver
 *
 * Copyright (C) The Asahi Linux Contributors
 * Copyright (C) 2020 Corellium LLC
 *
 * Based on: pinctrl-pistachio.c
 * Copyright (C) 2014 Imagination Technologies Ltd.
 * Copyright (C) 2014 Google, Inc.
 */

#include <dt-bindings/pinctrl/apple.h>

#include <kunit/static_stub.h>
#include <linux/bitmap.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/gpio/driver.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/soc/apple/sleep.h>

#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>

#include "pinctrl-utils.h"
#include "core.h"
#include "pinmux.h"
#include "pinctrl-apple-irq.h"

struct apple_gpio_pinctrl;

struct apple_gpio_irq_group {
	struct apple_gpio_pinctrl *pctl;
	u8 index;
};

struct apple_gpio_pinctrl {
	struct device *dev;
	struct pinctrl_dev *pctldev;

	void __iomem *base;
	struct regmap *map;

	struct pinctrl_desc pinctrl_desc;
	struct gpio_chip gpio_chip;
	u8 irq_group_base;
	/* The pins' words across a firmware-driven suspend */
	u32 *saved;
	unsigned long *saved_valid;
	/* Pins this driver has written. Others belong to someone else. */
	unsigned long *touched;
#ifdef CONFIG_PM_SLEEP
	struct list_head syscore_node;
	bool syscore_saved;
#endif
	struct apple_gpio_irq_group irqgrps[];
};

#define REG_GPIO(x)          (4 * (x))
#define REG_GPIOx_DATA       BIT(0)
#define REG_GPIOx_MODE       GENMASK(3, 1)
#define REG_GPIOx_MODE_HI    BIT(4)
#define REG_GPIOx_OUT        1
#define REG_GPIOx_IN_IRQ_HI  2
#define REG_GPIOx_IN_IRQ_LO  3
#define REG_GPIOx_IN_IRQ_UP  4
#define REG_GPIOx_IN_IRQ_DN  5
#define REG_GPIOx_IN_IRQ_ANY 6
#define REG_GPIOx_IN_IRQ_OFF 7
#define REG_GPIOx_PERIPH     GENMASK(6, 5)
#define REG_GPIOx_PULL       GENMASK(8, 7)
#define REG_GPIOx_PULL_OFF   0
#define REG_GPIOx_PULL_DOWN  1
#define REG_GPIOx_PULL_UP_STRONG 2
#define REG_GPIOx_PULL_UP    3
#define REG_GPIOx_INPUT_ENABLE BIT(9)
#define REG_GPIOx_DRIVE_STRENGTH0 GENMASK(11, 10)
#define REG_GPIOx_SCHMITT    BIT(15)
#define REG_GPIOx_GRP        GENMASK(18, 16)
#define REG_GPIOx_LOCK       BIT(21)
#define REG_GPIOx_DRIVE_STRENGTH1 GENMASK(23, 22)
#define REG_IRQ(g, x)        (0x800 + 0x40 * (g) + 4 * ((x) >> 5))

static const struct regmap_config regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.cache_type = REGCACHE_FLAT,
	.max_register = 512 * sizeof(u32),
	.num_reg_defaults_raw = 512,
	.use_relaxed_mmio = true,
	.use_raw_spinlock = true,
};

/*
 * No locking needed to mask/unmask IRQs as the interrupt mode is per
 * pin-register. Always force the MMIO write even when a flat regcache matches
 * the target value: firmware-driven sleep saves and restores pins out-of-band
 * behind the regmap, so cached banks would otherwise suppress writes (PERST#,
 * output data, IRQ mask/unmask, pinmux) after wake.
 */
static void apple_gpio_set_reg(struct apple_gpio_pinctrl *pctl,
			       unsigned int pin, u32 mask, u32 value)
{
	if (pctl->touched)
		set_bit(pin, pctl->touched);
	regmap_write_bits(pctl->map, REG_GPIO(pin), mask, value);
}

static u32 apple_gpio_get_reg(struct apple_gpio_pinctrl *pctl,
			      unsigned int pin)
{
	int ret;
	u32 val;

	ret = regmap_read(pctl->map, REG_GPIO(pin), &val);
	if (ret)
		return 0;

	return val;
}

/* Pin controller functions */

static int apple_gpio_dt_node_to_map(struct pinctrl_dev *pctldev,
				     struct device_node *node,
				     struct pinctrl_map **map,
				     unsigned int *num_maps)
{
	unsigned int reserved_maps;
	struct apple_gpio_pinctrl *pctl;
	u32 pinfunc, pin, func;
	int num_pins, i, ret;
	const char *group_name;
	const char *function_name;

	*map = NULL;
	*num_maps = 0;
	reserved_maps = 0;

	pctl = pinctrl_dev_get_drvdata(pctldev);

	ret = of_property_count_u32_elems(node, "pinmux");
	if (ret <= 0) {
		dev_err(pctl->dev,
			"missing or empty pinmux property in node %pOFn.\n",
			node);
		return ret ? ret : -EINVAL;
	}

	num_pins = ret;

	ret = pinctrl_utils_reserve_map(pctldev, map, &reserved_maps, num_maps, num_pins);
	if (ret)
		return ret;

	for (i = 0; i < num_pins; i++) {
		ret = of_property_read_u32_index(node, "pinmux", i, &pinfunc);
		if (ret)
			goto free_map;

		pin = APPLE_PIN(pinfunc);
		func = APPLE_FUNC(pinfunc);

		if (pin >= pinctrl_generic_get_group_count(pctldev) ||
		    func >= pinmux_generic_get_function_count(pctldev)) {
			ret = -EINVAL;
			goto free_map;
		}

		group_name = pinctrl_generic_get_group_name(pctldev, pin);
		function_name = pinmux_generic_get_function_name(pctl->pctldev, func);
		if (!group_name || !function_name) {
			ret = -EINVAL;
			goto free_map;
		}
		ret = pinctrl_utils_add_map_mux(pctl->pctldev, map,
						&reserved_maps, num_maps,
						group_name, function_name);
		if (ret)
			goto free_map;
	}

free_map:
	if (ret < 0) {
		pinctrl_utils_free_map(pctldev, *map, *num_maps);
		*map = NULL;
		*num_maps = 0;
	}

	return ret;
}

static const struct pinctrl_ops apple_gpio_pinctrl_ops = {
	.get_groups_count = pinctrl_generic_get_group_count,
	.get_group_name = pinctrl_generic_get_group_name,
	.get_group_pins = pinctrl_generic_get_group_pins,
	.dt_node_to_map = apple_gpio_dt_node_to_map,
	.dt_free_map = pinctrl_utils_free_map,
};

/* Pin multiplexer functions */

static bool apple_gpio_pinmux_func_is_gpio(struct pinctrl_dev *pctldev,
					   unsigned int selector)
{
	/* Function selector 0 is always the GPIO mode */
	return (selector == 0);
}

static int apple_gpio_pinmux_set(struct pinctrl_dev *pctldev, unsigned int func,
				 unsigned int group)
{
	struct apple_gpio_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	apple_gpio_set_reg(
		pctl, group, REG_GPIOx_PERIPH | REG_GPIOx_INPUT_ENABLE,
		FIELD_PREP(REG_GPIOx_PERIPH, func) | REG_GPIOx_INPUT_ENABLE);

	return 0;
}

static const struct pinmux_ops apple_gpio_pinmux_ops = {
	.get_functions_count = pinmux_generic_get_function_count,
	.get_function_name = pinmux_generic_get_function_name,
	.get_function_groups = pinmux_generic_get_function_groups,
	.function_is_gpio = apple_gpio_pinmux_func_is_gpio,
	.set_mux = apple_gpio_pinmux_set,
	.strict = true,
};

/* The mode field is bits 1-4 on every block this driver loads: iBoot leaves bit 4
 * set on pins across T6000, T6040, T6050 and T8140 (read-backs on PR #2004), and
 * while it is set the DATA bit does not latch in output mode. Clear it on every
 * mode write and include it in the direction read. */
static u32 apple_gpio_mode_mask(void)
{
	return REG_GPIOx_MODE | REG_GPIOx_MODE_HI;
}

/* GPIO chip functions */

static int apple_gpio_get_direction(struct gpio_chip *chip, unsigned int offset)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(chip);
	unsigned int reg = apple_gpio_get_reg(pctl, offset);

	if ((reg & apple_gpio_mode_mask()) == FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_OUT))
		return GPIO_LINE_DIRECTION_OUT;
	return GPIO_LINE_DIRECTION_IN;
}

static int apple_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(chip);
	unsigned int reg = apple_gpio_get_reg(pctl, offset);

	/*
	 * If this is an input GPIO, read the actual value (not the
	 * cached regmap value)
	 */
	if ((reg & apple_gpio_mode_mask()) != FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_OUT))
		reg = readl_relaxed(pctl->base + REG_GPIO(offset));

	return !!(reg & REG_GPIOx_DATA);
}

static int apple_gpio_set(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	apple_gpio_set_reg(pctl, offset, REG_GPIOx_DATA, value ? REG_GPIOx_DATA : 0);

	return 0;
}

static int apple_gpio_direction_input(struct gpio_chip *chip, unsigned int offset)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	apple_gpio_set_reg(pctl, offset,
			   REG_GPIOx_PERIPH | apple_gpio_mode_mask() | REG_GPIOx_DATA |
				   REG_GPIOx_INPUT_ENABLE,
			   FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_IN_IRQ_OFF) |
				   REG_GPIOx_INPUT_ENABLE);
	return 0;
}

static int apple_gpio_direction_output(struct gpio_chip *chip,
				       unsigned int offset, int value)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	apple_gpio_set_reg(pctl, offset,
			   REG_GPIOx_PERIPH | apple_gpio_mode_mask() | REG_GPIOx_DATA,
			   FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_OUT) |
				   (value ? REG_GPIOx_DATA : 0));
	return 0;
}

/* IRQ chip functions */

static void apple_gpio_irq_ack(struct irq_data *data)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(irq_data_get_irq_chip_data(data));
	unsigned int irqgrp = FIELD_GET(REG_GPIOx_GRP, apple_gpio_get_reg(pctl, data->hwirq));

	writel(BIT(data->hwirq % 32), pctl->base + REG_IRQ(irqgrp, data->hwirq));
}

static unsigned int apple_gpio_irq_type(unsigned int type)
{
	switch (type & IRQ_TYPE_SENSE_MASK) {
	case IRQ_TYPE_EDGE_RISING:
		return REG_GPIOx_IN_IRQ_UP;
	case IRQ_TYPE_EDGE_FALLING:
		return REG_GPIOx_IN_IRQ_DN;
	case IRQ_TYPE_EDGE_BOTH:
		return REG_GPIOx_IN_IRQ_ANY;
	case IRQ_TYPE_LEVEL_HIGH:
		return REG_GPIOx_IN_IRQ_HI;
	case IRQ_TYPE_LEVEL_LOW:
		return REG_GPIOx_IN_IRQ_LO;
	default:
		return REG_GPIOx_IN_IRQ_OFF;
	}
}

static void apple_gpio_irq_mask(struct irq_data *data)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(gc);

	apple_gpio_set_reg(pctl, data->hwirq, apple_gpio_mode_mask(),
			   FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_IN_IRQ_OFF));
	gpiochip_disable_irq(gc, data->hwirq);
}

static void apple_gpio_irq_mask_ack(struct irq_data *data)
{
	/* Resume can leave the pin enabled while the IRQ core still has it masked. */
	apple_gpio_irq_mask(data);
	apple_gpio_irq_ack(data);
}

static void apple_gpio_irq_unmask(struct irq_data *data)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(gc);
	unsigned int irqtype = apple_gpio_irq_type(irqd_get_trigger_type(data));

	gpiochip_enable_irq(gc, data->hwirq);
	apple_gpio_set_reg(pctl, data->hwirq, apple_gpio_mode_mask(),
			   FIELD_PREP(REG_GPIOx_MODE, irqtype));
	/*
	 * On T6041 a level interrupt fired again at once every time it was unmasked although its
	 * line was inactive (J616c speaker amps, pin 55: mode 3, data 1, ~140 interrupts a second
	 * from boot until the core disabled the line as unhandled). Switching the mode back from
	 * "off" leaves the status bit set. Clear it once more: a level that really is active sets
	 * it again.
	 */
	if (irqd_get_trigger_type(data) & IRQ_TYPE_LEVEL_MASK)
		apple_gpio_irq_ack(data);
}

static unsigned int apple_gpio_irq_startup(struct irq_data *data)
{
	struct gpio_chip *chip = irq_data_get_irq_chip_data(data);
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	apple_gpio_set_reg(pctl, data->hwirq, REG_GPIOx_GRP,
			   FIELD_PREP(REG_GPIOx_GRP, pctl->irq_group_base));

	apple_gpio_direction_input(chip, data->hwirq);
	apple_gpio_irq_unmask(data);

	return 0;
}

static int apple_gpio_irq_set_type(struct irq_data *data, unsigned int type)
{
	struct apple_gpio_pinctrl *pctl = gpiochip_get_data(irq_data_get_irq_chip_data(data));
	unsigned int irqtype = apple_gpio_irq_type(type);

	if (irqtype == REG_GPIOx_IN_IRQ_OFF)
		return -EINVAL;

	if (!irqd_irq_masked(data))
		apple_gpio_set_reg(pctl, data->hwirq, apple_gpio_mode_mask(),
				   FIELD_PREP(REG_GPIOx_MODE, irqtype));

	if (type & IRQ_TYPE_LEVEL_MASK)
		irq_set_handler_locked(data, handle_level_irq);
	else
		irq_set_handler_locked(data, handle_edge_irq);
	return 0;
}

static void apple_gpio_irq_handler(struct irq_desc *desc)
{
	struct irq_chip *chip = irq_desc_get_chip(desc);
	struct apple_gpio_irq_group *group = irq_desc_get_handler_data(desc);
	struct apple_gpio_pinctrl *pctl = group->pctl;
	unsigned int pinh, pinl;
	unsigned long pending;
	struct gpio_chip *gc;

	gc = &pctl->gpio_chip;

	chained_irq_enter(chip, desc);
	for (pinh = 0; pinh < gc->ngpio; pinh += 32) {
		pending = readl_relaxed(pctl->base + REG_IRQ(group->index, pinh));
		for_each_set_bit(pinl, &pending, min_t(unsigned int, 32, gc->ngpio - pinh))
			generic_handle_domain_irq(gc->irq.domain, pinh + pinl);
	}
	chained_irq_exit(chip, desc);
}

static const struct irq_chip apple_gpio_irqchip = {
	.name			= "Apple-GPIO",
	.irq_startup		= apple_gpio_irq_startup,
	.irq_ack		= apple_gpio_irq_ack,
	.irq_mask_ack		= apple_gpio_irq_mask_ack,
	.irq_mask		= apple_gpio_irq_mask,
	.irq_unmask		= apple_gpio_irq_unmask,
	.irq_set_type		= apple_gpio_irq_set_type,
	/*
	 * The group interrupts are chained handlers on the AIC, which
	 * the PM core never disables across system sleep, so a pin
	 * interrupt only has to be marked as a wakeup source here.
	 * Mask non-wakeup pins at the pin register across system
	 * suspend so always-on banks (such as AOP GPIO behind
	 * AOP.GPIO.IRQ4) cannot wake the system on edges like HDMI HPD.
	 */
	.flags			= IRQCHIP_IMMUTABLE | IRQCHIP_SET_TYPE_MASKED |
				  IRQCHIP_SKIP_SET_WAKE |
				  IRQCHIP_MASK_ON_SUSPEND,
	GPIOCHIP_IRQ_RESOURCE_HELPERS,
};

/* Probe & register */

struct apple_gpio_hw {
	/*
	 * The register block contains slots that fault when read, so the regmap
	 * cannot be cache-initialised by reading it back; access it uncached and
	 * only within the valid GPIO registers minus gpio-reserved-ranges.
	 */
	bool no_regcache;
};

/*
 * T8140 (A18 Pro) and T8132 (M4) have faulting slots in this block, and T8103
 * (M1) sleep updates pin MMIO out-of-band (PERST# and full AP pin restore).
 */
static const struct apple_gpio_hw apple_gpio_uncached_hw = {
	.no_regcache = true,
};

static int apple_gpio_pinctrl_list_add(struct apple_gpio_pinctrl *pctl);

static int apple_gpio_regmap_access(struct device *dev, unsigned int npins,
				    struct regmap_config *config)
{
	struct regmap_access_table *access;
	struct regmap_range *ranges;
	unsigned int start, count;
	int nvalues = 0, i, ret;

	if (!npins || npins > 512)
		return -EINVAL;

	if (of_property_present(dev->of_node, "gpio-reserved-ranges")) {
		nvalues = of_property_count_u32_elems(dev->of_node,
						    "gpio-reserved-ranges");
		if (nvalues < 0 || nvalues % 2)
			return -EINVAL;
	}

	access = devm_kzalloc(dev, sizeof(*access), GFP_KERNEL);
	ranges = devm_kcalloc(dev, nvalues / 2 + 1, sizeof(*ranges), GFP_KERNEL);
	if (!access || !ranges)
		return -ENOMEM;

	ranges[0].range_min = 0;
	ranges[0].range_max = REG_GPIO(npins - 1);
	for (i = 0; i < nvalues / 2; i++) {
		ret = of_property_read_u32_index(dev->of_node, "gpio-reserved-ranges",
						2 * i, &start);
		if (ret)
			return ret;
		ret = of_property_read_u32_index(dev->of_node, "gpio-reserved-ranges",
						2 * i + 1, &count);
		if (ret)
			return ret;
		if (!count || start >= npins || count > npins - start)
			return -EINVAL;
		ranges[i + 1].range_min = REG_GPIO(start);
		ranges[i + 1].range_max = REG_GPIO(start + count - 1);
	}
	access->yes_ranges = ranges;
	access->n_yes_ranges = 1;
	access->no_ranges = ranges + 1;
	access->n_no_ranges = nvalues / 2;
	config->rd_table = access;
	config->wr_table = access;
	config->max_register = REG_GPIO(npins - 1);
	return 0;
}

static int apple_gpio_register(struct apple_gpio_pinctrl *pctl)
{
	struct gpio_irq_chip *girq = &pctl->gpio_chip.irq;
	void **irq_data;
	int ret;

	pctl->gpio_chip.label = dev_name(pctl->dev);
	pctl->gpio_chip.request = gpiochip_generic_request;
	pctl->gpio_chip.free = gpiochip_generic_free;
	pctl->gpio_chip.get_direction = apple_gpio_get_direction;
	pctl->gpio_chip.direction_input = apple_gpio_direction_input;
	pctl->gpio_chip.direction_output = apple_gpio_direction_output;
	pctl->gpio_chip.get = apple_gpio_get;
	pctl->gpio_chip.set = apple_gpio_set;
	pctl->gpio_chip.base = -1;
	pctl->gpio_chip.ngpio = pctl->pinctrl_desc.npins;
	pctl->gpio_chip.parent = pctl->dev;

	if (girq->num_parents) {
		int i;

		gpio_irq_chip_set_chip(girq, &apple_gpio_irqchip);
		girq->parent_handler = apple_gpio_irq_handler;

		girq->parents = devm_kzalloc_objs(pctl->dev, *girq->parents,
						  girq->num_parents);
		irq_data = devm_kzalloc_objs(pctl->dev, *irq_data, girq->num_parents);
		if (!girq->parents || !irq_data)
			return -ENOMEM;

		for (i = 0; i < girq->num_parents; i++) {
			ret = platform_get_irq(to_platform_device(pctl->dev), i);
			if (ret < 0)
				return ret;

			girq->parents[i] = ret;
			pctl->irqgrps[i].pctl = pctl;
			pctl->irqgrps[i].index = pctl->irq_group_base + i;
			irq_data[i] = &pctl->irqgrps[i];
		}

		girq->parent_handler_data_array = irq_data;
		girq->per_parent_data = true;
		girq->default_type = IRQ_TYPE_NONE;
		girq->handler = handle_level_irq;
	}

	return devm_gpiochip_add_data(pctl->dev, &pctl->gpio_chip, pctl);
}

static int apple_gpio_pinctrl_probe(struct platform_device *pdev)
{
	struct apple_gpio_pinctrl *pctl;
	struct regmap_config pctl_regmap_config = regmap_config;
	const struct apple_gpio_hw *hw = device_get_match_data(&pdev->dev);
	struct pinctrl_pin_desc *pins;
	unsigned int npins;
	const char **pin_names;
	unsigned int *pin_nums;
	static const char *pinmux_functions[] = {
		"gpio", "periph1", "periph2", "periph3"
	};
	unsigned int i, nirqs = 0, irq_group_base = 0;
	struct resource *resource;
	int res;

	if (of_property_read_bool(pdev->dev.of_node, "interrupt-controller")) {
		res = platform_irq_count(pdev);
		if (res > 0)
			nirqs = res;
	}

	if (of_property_present(pdev->dev.of_node, "apple,irq-group-base")) {
		res = of_property_read_u32(pdev->dev.of_node, "apple,irq-group-base",
					  &irq_group_base);
		if (res)
			return res;
	}
	if (irq_group_base > 6 || nirqs > 7 - irq_group_base)
		return dev_err_probe(&pdev->dev, -EINVAL, "Invalid host IRQ groups\n");

	pctl = devm_kzalloc_flex(&pdev->dev, *pctl, irqgrps, nirqs);
	if (!pctl)
		return -ENOMEM;
	pctl->dev = &pdev->dev;
	pctl->irq_group_base = irq_group_base;
	pctl->gpio_chip.irq.num_parents = nirqs;
	dev_set_drvdata(&pdev->dev, pctl);

	if (of_property_read_u32(pdev->dev.of_node, "apple,npins", &npins))
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "apple,npins property not found\n");

	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource || apple_gpio_irq_layout(npins, irq_group_base, nirqs,
					    resource_size(resource)))
		return dev_err_probe(&pdev->dev, -EINVAL, "Invalid GPIO register aperture\n");

	pins = devm_kmalloc_objs(&pdev->dev, pins[0], npins);
	pin_names = devm_kmalloc_objs(&pdev->dev, pin_names[0], npins);
	pin_nums = devm_kmalloc_objs(&pdev->dev, pin_nums[0], npins);
	if (!pins || !pin_names || !pin_nums)
		return -ENOMEM;

	pctl->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pctl->base))
		return PTR_ERR(pctl->base);

	if (hw && hw->no_regcache) {
		pctl_regmap_config.cache_type = REGCACHE_NONE;
		pctl_regmap_config.num_reg_defaults_raw = 0;
		res = apple_gpio_regmap_access(&pdev->dev, npins, &pctl_regmap_config);
		if (res)
			return dev_err_probe(&pdev->dev, res, "invalid GPIO register ranges\n");
	} else {
		/*
		 * The flat cache is filled by reading the block back: read only
		 * the registers of the pins this bank has, not all 512 slots.
		 */
		if (!npins || npins > 512)
			return dev_err_probe(&pdev->dev, -EINVAL, "invalid apple,npins\n");
		pctl_regmap_config.max_register = REG_GPIO(npins - 1);
		pctl_regmap_config.num_reg_defaults_raw = npins;
	}

	pctl->map = devm_regmap_init_mmio(&pdev->dev, pctl->base,
					 &pctl_regmap_config);
	if (IS_ERR(pctl->map))
		return dev_err_probe(&pdev->dev, PTR_ERR(pctl->map),
				     "Failed to create regmap\n");

	/* Only with the regmap reaching the hardware: a cache would hide the loss. */
	if (hw && hw->no_regcache) {
		pctl->saved = devm_kcalloc(&pdev->dev, npins, sizeof(*pctl->saved), GFP_KERNEL);
		pctl->saved_valid = devm_bitmap_zalloc(&pdev->dev, npins, GFP_KERNEL);
		pctl->touched = devm_bitmap_zalloc(&pdev->dev, npins, GFP_KERNEL);
		if (!pctl->saved || !pctl->saved_valid || !pctl->touched)
			return -ENOMEM;
	}

	for (i = 0; i < npins; i++) {
		pins[i].number = i;
		pins[i].name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "PIN%u", i);
		if (!pins[i].name)
			return -ENOMEM;

		pins[i].drv_data = pctl;
		pin_names[i] = pins[i].name;
		pin_nums[i] = i;
	}

	pctl->pinctrl_desc.name = dev_name(pctl->dev);
	pctl->pinctrl_desc.pins = pins;
	pctl->pinctrl_desc.npins = npins;
	pctl->pinctrl_desc.pctlops = &apple_gpio_pinctrl_ops;
	pctl->pinctrl_desc.pmxops = &apple_gpio_pinmux_ops;

	pctl->pctldev =	devm_pinctrl_register(&pdev->dev, &pctl->pinctrl_desc, pctl);
	if (IS_ERR(pctl->pctldev))
		return dev_err_probe(&pdev->dev, PTR_ERR(pctl->pctldev),
				     "Failed to register pinctrl device.\n");

	for (i = 0; i < npins; i++) {
		res = pinctrl_generic_add_group(pctl->pctldev, pins[i].name,
						pin_nums + i, 1, pctl);
		if (res < 0)
			return dev_err_probe(pctl->dev, res,
					     "Failed to register group");
	}

	for (i = 0; i < ARRAY_SIZE(pinmux_functions); ++i) {
		res = pinmux_generic_add_function(pctl->pctldev, pinmux_functions[i],
						  pin_names, npins, pctl);
		if (res < 0)
			return dev_err_probe(pctl->dev, res,
					     "Failed to register function.");
	}

	res = apple_gpio_register(pctl);
	if (res)
		return res;

	res = apple_gpio_pinctrl_list_add(pctl);
	if (res)
		return res;

	device_enable_async_suspend(&pdev->dev);
	return 0;
}

static const struct of_device_id apple_gpio_pinctrl_of_match[] = {
	{ .compatible = "apple,t8140-pinctrl", .data = &apple_gpio_uncached_hw },
	{ .compatible = "apple,t8132-pinctrl", .data = &apple_gpio_uncached_hw },
	{ .compatible = "apple,t6050-pinctrl", .data = &apple_gpio_uncached_hw },
	{ .compatible = "apple,t6030-pinctrl", .data = &apple_gpio_uncached_hw },
	{ .compatible = "apple,t6031-pinctrl", .data = &apple_gpio_uncached_hw },
	{ .compatible = "apple,t8103-pinctrl", .data = &apple_gpio_uncached_hw },
	{ .compatible = "apple,pinctrl", },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_gpio_pinctrl_of_match);

/*
 * A firmware-driven suspend powers this block off, and neither the pin core nor
 * a consumer sets a pin up again. Slots that fault aren't readable in the regmap,
 * so they stay out of this.
 */
static void apple_gpio_pinctrl_save(struct apple_gpio_pinctrl *pctl)
{
	unsigned int i;

	/*
	 * Only the pins this driver configured. The others belong to the firmware or another
	 * processor, and writing one back after the wake raises an SError.
	 */
	bitmap_zero(pctl->saved_valid, pctl->pinctrl_desc.npins);
	for_each_set_bit(i, pctl->touched, pctl->pinctrl_desc.npins)
		if (!regmap_read(pctl->map, REG_GPIO(i), &pctl->saved[i]))
			set_bit(i, pctl->saved_valid);
}

static void apple_gpio_pinctrl_put_back(struct device *dev, struct apple_gpio_pinctrl *pctl)
{
	unsigned int i, val, restored = 0;

	for_each_set_bit(i, pctl->saved_valid, pctl->pinctrl_desc.npins) {
		if (!regmap_read(pctl->map, REG_GPIO(i), &val) && val == pctl->saved[i])
			continue;
		regmap_write(pctl->map, REG_GPIO(i), pctl->saved[i]);
		restored++;
	}
	dev_dbg(dev, "resume: %u of %u configured pins put back\n", restored,
		bitmap_weight(pctl->saved_valid, pctl->pinctrl_desc.npins));
	bitmap_zero(pctl->saved_valid, pctl->pinctrl_desc.npins);
}

static int apple_gpio_pinctrl_suspend_noirq(struct device *dev)
{
	struct apple_gpio_pinctrl *pctl = dev_get_drvdata(dev);

	if (!pctl->saved || pm_suspend_target_state != PM_SUSPEND_MEM ||
	    !pm_suspend_via_firmware())
		return 0;

	apple_gpio_pinctrl_save(pctl);
	return 0;
}

static int apple_gpio_pinctrl_resume_noirq(struct device *dev)
{
	struct apple_gpio_pinctrl *pctl = dev_get_drvdata(dev);
	unsigned int i;

	if (!pctl->saved || !pm_resume_via_firmware())
		return 0;

	/* The host may still be timing reset. Do not replay a saved release. */
	for_each_set_bit(i, pctl->saved_valid, pctl->pinctrl_desc.npins)
		if (apple_sleep_apcie_owns_perst(dev->of_node, i))
			clear_bit(i, pctl->saved_valid);
	apple_gpio_pinctrl_put_back(dev, pctl);
	return 0;
}

/*
 * A hibernation image is restored after a reboot, with the pins as the boot
 * firmware and the kernel that loaded the image left them: the image's own
 * setup goes back. Without a cache it is saved when the image is made, as for
 * a firmware-driven suspend; a thaw finds the block as it was and leaves it.
 */
static int apple_gpio_pinctrl_freeze_noirq(struct device *dev)
{
	struct apple_gpio_pinctrl *pctl = dev_get_drvdata(dev);

	if (pctl->saved)
		apple_gpio_pinctrl_save(pctl);
	return 0;
}

static int apple_gpio_pinctrl_thaw_noirq(struct device *dev)
{
	struct apple_gpio_pinctrl *pctl = dev_get_drvdata(dev);

	if (pctl->saved)
		bitmap_zero(pctl->saved_valid, pctl->pinctrl_desc.npins);
	return 0;
}

static int apple_gpio_pinctrl_restore_noirq(struct device *dev)
{
	struct apple_gpio_pinctrl *pctl = dev_get_drvdata(dev);

	if (pctl->saved) {
		apple_gpio_pinctrl_put_back(dev, pctl);
		return 0;
	}
	/*
	 * The cache holds the image's setup and the pins differ from it: write
	 * back what this kernel changed from the block as it found it at probe.
	 */
	regcache_mark_dirty(pctl->map);
	return regcache_sync(pctl->map);
}

#ifdef CONFIG_PM_SLEEP
/*
 * Sleep drivers mark the AP pin controller dev->power.syscore = true so its
 * power domain stays on through noirq suspend for SEP, which causes the PM
 * core to skip freeze_noirq() and restore_noirq() during hibernation. Save
 * and restore syscore-marked banks from syscore_ops scoped strictly to
 * hibernation so regular PM_SUSPEND_MEM continues to be owned by sleep.c.
 */
static LIST_HEAD(apple_gpio_pinctrl_list);
static DEFINE_MUTEX(apple_gpio_pinctrl_list_lock);
static bool apple_gpio_hibernating;

static int apple_gpio_hibernate_restored_cold(void)
{
	KUNIT_STATIC_STUB_REDIRECT(apple_gpio_hibernate_restored_cold);
	return pm_hibernate_restored_cold();
}

static int apple_gpio_pinctrl_pm_notify(struct notifier_block *nb,
					unsigned long action, void *data)
{
	if (action == PM_HIBERNATION_PREPARE)
		WRITE_ONCE(apple_gpio_hibernating, true);
	else if (action == PM_POST_HIBERNATION)
		WRITE_ONCE(apple_gpio_hibernating, false);
	return NOTIFY_DONE;
}

static struct notifier_block apple_gpio_pinctrl_pm_nb = {
	.notifier_call = apple_gpio_pinctrl_pm_notify,
};

static int __apple_gpio_syscore_suspend(struct list_head *list)
{
	struct apple_gpio_pinctrl *pctl;

	if (!READ_ONCE(apple_gpio_hibernating))
		return 0;

	list_for_each_entry(pctl, list, syscore_node) {
		if (!pctl->dev->power.syscore)
			continue;
		if (pctl->saved)
			apple_gpio_pinctrl_save(pctl);
		pctl->syscore_saved = true;
	}
	return 0;
}

static void __apple_gpio_syscore_resume(struct list_head *list)
{
	struct apple_gpio_pinctrl *pctl;
	bool hibernating = READ_ONCE(apple_gpio_hibernating);
	bool cold = hibernating && apple_gpio_hibernate_restored_cold() != 0;

	list_for_each_entry(pctl, list, syscore_node) {
		if (!pctl->syscore_saved)
			continue;
		pctl->syscore_saved = false;

		if (!pctl->dev->power.syscore) {
			if (pctl->saved)
				bitmap_zero(pctl->saved_valid, pctl->pinctrl_desc.npins);
			continue;
		}

		if (cold) {
			if (pctl->saved) {
				apple_gpio_pinctrl_put_back(pctl->dev, pctl);
			} else {
				regcache_mark_dirty(pctl->map);
				regcache_sync(pctl->map);
			}
		} else if (pctl->saved) {
			bitmap_zero(pctl->saved_valid, pctl->pinctrl_desc.npins);
		}
	}
}

static int apple_gpio_syscore_suspend(void *data)
{
	return __apple_gpio_syscore_suspend(&apple_gpio_pinctrl_list);
}

static void apple_gpio_syscore_resume(void *data)
{
	__apple_gpio_syscore_resume(&apple_gpio_pinctrl_list);
}

static const struct syscore_ops apple_gpio_syscore_ops = {
	.suspend = apple_gpio_syscore_suspend,
	.resume = apple_gpio_syscore_resume,
};

static struct syscore apple_gpio_syscore = {
	.ops = &apple_gpio_syscore_ops,
};

static void apple_gpio_pinctrl_list_del(void *data)
{
	struct apple_gpio_pinctrl *pctl = data;

	mutex_lock(&apple_gpio_pinctrl_list_lock);
	list_del(&pctl->syscore_node);
	mutex_unlock(&apple_gpio_pinctrl_list_lock);
}

static int apple_gpio_pinctrl_list_add(struct apple_gpio_pinctrl *pctl)
{
	mutex_lock(&apple_gpio_pinctrl_list_lock);
	list_add_tail(&pctl->syscore_node, &apple_gpio_pinctrl_list);
	mutex_unlock(&apple_gpio_pinctrl_list_lock);

	return devm_add_action_or_reset(pctl->dev, apple_gpio_pinctrl_list_del, pctl);
}
#else
static int apple_gpio_pinctrl_list_add(struct apple_gpio_pinctrl *pctl)
{
	return 0;
}
#endif

static const struct dev_pm_ops apple_gpio_pinctrl_pm_ops = {
	.suspend_noirq = pm_sleep_ptr(apple_gpio_pinctrl_suspend_noirq),
	.resume_noirq = pm_sleep_ptr(apple_gpio_pinctrl_resume_noirq),
	.freeze_noirq = pm_sleep_ptr(apple_gpio_pinctrl_freeze_noirq),
	.thaw_noirq = pm_sleep_ptr(apple_gpio_pinctrl_thaw_noirq),
	.restore_noirq = pm_sleep_ptr(apple_gpio_pinctrl_restore_noirq),
};

static struct platform_driver apple_gpio_pinctrl_driver = {
	.driver = {
		.name = "apple-gpio-pinctrl",
		.of_match_table = apple_gpio_pinctrl_of_match,
		.pm = pm_sleep_ptr(&apple_gpio_pinctrl_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = apple_gpio_pinctrl_probe,
};

static int __init apple_gpio_pinctrl_driver_init(void)
{
	int ret;

#ifdef CONFIG_PM_SLEEP
	if (IS_ENABLED(CONFIG_HIBERNATION)) {
		ret = register_pm_notifier(&apple_gpio_pinctrl_pm_nb);
		if (ret)
			return ret;
		register_syscore(&apple_gpio_syscore);
	}
#endif

	ret = platform_driver_register(&apple_gpio_pinctrl_driver);
	if (ret) {
#ifdef CONFIG_PM_SLEEP
		if (IS_ENABLED(CONFIG_HIBERNATION)) {
			unregister_syscore(&apple_gpio_syscore);
			unregister_pm_notifier(&apple_gpio_pinctrl_pm_nb);
		}
#endif
		return ret;
	}

	return 0;
}
fs_initcall(apple_gpio_pinctrl_driver_init);

static void __exit apple_gpio_pinctrl_driver_exit(void)
{
	platform_driver_unregister(&apple_gpio_pinctrl_driver);
#ifdef CONFIG_PM_SLEEP
	if (IS_ENABLED(CONFIG_HIBERNATION)) {
		unregister_syscore(&apple_gpio_syscore);
		unregister_pm_notifier(&apple_gpio_pinctrl_pm_nb);
	}
#endif
}
module_exit(apple_gpio_pinctrl_driver_exit);

MODULE_DESCRIPTION("Apple pinctrl/GPIO driver");
MODULE_AUTHOR("Stan Skowronek <stan@corellium.com>");
MODULE_AUTHOR("Joey Gouly <joey.gouly@arm.com>");
MODULE_LICENSE("GPL v2");

#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/irqdomain.h>

static irqreturn_t apple_gpio_test_irq_handler(int irq, void *dev_id)
{
	return IRQ_HANDLED;
}

static const struct regmap_config apple_gpio_test_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.cache_type = REGCACHE_NONE,
	.max_register = REG_GPIO(31),
	.use_relaxed_mmio = true,
	.use_raw_spinlock = true,
};

/* The same registers behind a cache, as on the SoCs that use regmap_config above. */
static const struct regmap_config apple_gpio_test_cached_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.cache_type = REGCACHE_FLAT,
	.max_register = REG_GPIO(31),
	.num_reg_defaults_raw = 32,
	.use_relaxed_mmio = true,
	.use_raw_spinlock = true,
};

static struct apple_gpio_pinctrl *
apple_gpio_test_setup_named(struct kunit *test, const char *name,
			    const struct regmap_config *config, u32 **regs_out)
{
	struct device *dev;
	struct apple_gpio_pinctrl *pctl;
	struct gpio_irq_chip *girq;
	u32 *regs;
	int ret;

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));

	regs = devm_kzalloc(dev, 0x1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	pctl = devm_kzalloc(dev, sizeof(*pctl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pctl);

	pctl->dev = dev;
	pctl->base = (__force void __iomem *)regs;
	pctl->irq_group_base = 2;

	pctl->map = devm_regmap_init_mmio(dev, pctl->base, config);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pctl->map));

	pctl->gpio_chip.label = "apple-gpio-kunit";
	pctl->gpio_chip.get_direction = apple_gpio_get_direction;
	pctl->gpio_chip.direction_input = apple_gpio_direction_input;
	pctl->gpio_chip.direction_output = apple_gpio_direction_output;
	pctl->gpio_chip.get = apple_gpio_get;
	pctl->gpio_chip.set = apple_gpio_set;
	pctl->gpio_chip.base = -1;
	pctl->gpio_chip.ngpio = 32;
	pctl->gpio_chip.parent = dev;
	pctl->pinctrl_desc.npins = 32;

	girq = &pctl->gpio_chip.irq;
	gpio_irq_chip_set_chip(girq, &apple_gpio_irqchip);
	girq->default_type = IRQ_TYPE_NONE;
	girq->handler = handle_level_irq;

	ret = devm_gpiochip_add_data(dev, &pctl->gpio_chip, pctl);
	KUNIT_ASSERT_EQ(test, ret, 0);

	*regs_out = regs;
	return pctl;
}

static struct apple_gpio_pinctrl *
apple_gpio_test_setup(struct kunit *test, const struct regmap_config *config, u32 **regs_out)
{
	return apple_gpio_test_setup_named(test, "apple-gpio-irq-test", config, regs_out);
}

static u32 apple_gpio_test_mode(const u32 *regs, unsigned int pin)
{
	return FIELD_GET(REG_GPIOx_MODE, regs[pin]);
}

static u32 apple_gpio_test_grp(const u32 *regs, unsigned int pin)
{
	return FIELD_GET(REG_GPIOx_GRP, regs[pin]);
}

static void apple_gpio_irq_no_autoen_stays_masked_test(struct kunit *test)
{
	const unsigned int pin = 5;
	struct apple_gpio_pinctrl *pctl;
	u32 *regs;
	int irq, ret;

	pctl = apple_gpio_test_setup(test, &apple_gpio_test_regmap_config, &regs);
	regs[pin] = FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_IN_IRQ_OFF) |
		    REG_GPIOx_INPUT_ENABLE;

	irq = irq_create_mapping(pctl->gpio_chip.irq.domain, pin);
	KUNIT_ASSERT_GT(test, irq, 0);

	/* IRQF_NO_AUTOEN must not arm the pin IRQ in hardware before enable_irq(). */
	ret = request_irq(irq, apple_gpio_test_irq_handler,
			  IRQF_NO_AUTOEN | IRQF_TRIGGER_LOW,
			  "apple-gpio-noautoen", NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_OFF);
	KUNIT_EXPECT_EQ(test, regs[REG_IRQ(pctl->irq_group_base, pin) / 4], 0U);

	/* enable_irq() runs startup -> unmask, programming group, mode and level ack. */
	enable_irq(irq);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_grp(regs, pin),
			(u32)pctl->irq_group_base);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_LO);
	KUNIT_EXPECT_EQ(test, regs[REG_IRQ(pctl->irq_group_base, pin) / 4],
			BIT(pin));

	free_irq(irq, NULL);
}

static void apple_gpio_irq_set_type_masked_and_active_test(struct kunit *test)
{
	const unsigned int pin = 7;
	struct apple_gpio_pinctrl *pctl;
	u32 *regs;
	int irq, ret;

	pctl = apple_gpio_test_setup(test, &apple_gpio_test_regmap_config, &regs);
	regs[pin] = FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_IN_IRQ_OFF) |
		    REG_GPIOx_INPUT_ENABLE;

	irq = irq_create_mapping(pctl->gpio_chip.irq.domain, pin);
	KUNIT_ASSERT_GT(test, irq, 0);

	ret = request_irq(irq, apple_gpio_test_irq_handler,
			  IRQF_TRIGGER_FALLING, "apple-gpio-type", NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_DN);

	/* Changing trigger type on a disabled IRQ must leave hardware masked. */
	disable_irq(irq);
	ret = irq_set_irq_type(irq, IRQ_TYPE_EDGE_RISING);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_OFF);

	/* Re-enabling programs the new trigger type into hardware. */
	enable_irq(irq);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_UP);

	/* Switching an active IRQ to level must mask/unmask and ack the level latch. */
	regs[REG_IRQ(pctl->irq_group_base, pin) / 4] = 0;
	ret = irq_set_irq_type(irq, IRQ_TYPE_LEVEL_HIGH);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_HI);
	KUNIT_EXPECT_EQ(test, regs[REG_IRQ(pctl->irq_group_base, pin) / 4],
			BIT(pin));

	/* An invalid trigger type must fail and leave the active mode restored. */
	ret = irq_set_irq_type(irq, IRQ_TYPE_NONE);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin),
			(u32)REG_GPIOx_IN_IRQ_HI);

	free_irq(irq, NULL);
}

/* A sleep puts the saved pins back behind the cache: a masked level IRQ is live again. */
static void apple_gpio_irq_mask_after_restore_test(struct kunit *test)
{
	const unsigned int pin = 9;
	struct apple_gpio_pinctrl *pctl;
	unsigned long flags;
	u32 *regs, saved;
	int irq, ret;

	pctl = apple_gpio_test_setup(test, &apple_gpio_test_cached_regmap_config, &regs);

	irq = irq_create_mapping(pctl->gpio_chip.irq.domain, pin);
	KUNIT_ASSERT_GT(test, irq, 0);

	ret = request_irq(irq, apple_gpio_test_irq_handler, IRQF_TRIGGER_LOW,
			  "apple-gpio-restore", NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin), (u32)REG_GPIOx_IN_IRQ_LO);
	saved = regs[pin];

	/* disable_irq() is lazy: only the next event masks the pin. */
	disable_irq(irq);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin), (u32)REG_GPIOx_IN_IRQ_LO);
	local_irq_save(flags);
	generic_handle_irq(irq);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin), (u32)REG_GPIOx_IN_IRQ_OFF);

	/* The sleep code restores the pin with a plain write. The next event must mask it again. */
	regs[pin] = saved;
	local_irq_save(flags);
	generic_handle_irq(irq);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin), (u32)REG_GPIOx_IN_IRQ_OFF);

	enable_irq(irq);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, pin), (u32)REG_GPIOx_IN_IRQ_LO);

	free_irq(irq, NULL);
}

/*
 * Out-of-band MMIO updates during sleep (PERST# assertion, pin restore) must
 * not cause apple_gpio_set() or IRQ programming to be suppressed by a stale
 * flat regcache, and T8103 must match the uncached hardware profile.
 */
static void apple_gpio_write_after_oob_restore_test(struct kunit *test)
{
	const unsigned int out_pin = 12;
	const unsigned int irq_pin = 13;
	const struct of_device_id *match;
	struct apple_gpio_pinctrl *pctl;
	unsigned long flags;
	u32 *regs;
	int irq, ret;

	/* Verify apple,t8103-pinctrl selects apple_gpio_uncached_hw. */
	for (match = apple_gpio_pinctrl_of_match; match->compatible[0]; match++) {
		if (!strcmp(match->compatible, "apple,t8103-pinctrl")) {
			const struct apple_gpio_hw *hw = match->data;

			KUNIT_ASSERT_NOT_NULL(test, hw);
			KUNIT_EXPECT_TRUE(test, hw->no_regcache);
			break;
		}
	}
	KUNIT_ASSERT_NE(test, match->compatible[0], '\0');

	/* 1. Cached bank: apple_gpio_set() and irq_set_type()/unmask must write MMIO. */
	pctl = apple_gpio_test_setup_named(test, "apple-gpio-oob-cached",
					   &apple_gpio_test_cached_regmap_config, &regs);

	apple_gpio_direction_output(&pctl->gpio_chip, out_pin, 1);
	KUNIT_EXPECT_EQ(test, regs[out_pin] & (REG_GPIOx_MODE | REG_GPIOx_DATA),
			(u32)(FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_OUT) | REG_GPIOx_DATA));

	/* Sleep code asserts PERST# out-of-band behind REGCACHE_FLAT. */
	regs[out_pin] &= ~REG_GPIOx_DATA;
	apple_gpio_set(&pctl->gpio_chip, out_pin, 1);
	KUNIT_EXPECT_EQ(test, regs[out_pin] & REG_GPIOx_DATA, (u32)REG_GPIOx_DATA);

	irq = irq_create_mapping(pctl->gpio_chip.irq.domain, irq_pin);
	KUNIT_ASSERT_GT(test, irq, 0);
	ret = request_irq(irq, apple_gpio_test_irq_handler, IRQF_TRIGGER_LOW,
			  "apple-gpio-oob-irq", NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, irq_pin), (u32)REG_GPIOx_IN_IRQ_LO);

	/* Sleep reset clears pin mode behind cache; re-applying type must write HW. */
	regs[irq_pin] = 0;
	ret = irq_set_irq_type(irq, IRQ_TYPE_LEVEL_LOW);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, irq_pin), (u32)REG_GPIOx_IN_IRQ_LO);

	/* Mask via lazy disable + event, clear HW behind cache, unmask via enable_irq(). */
	disable_irq(irq);
	local_irq_save(flags);
	generic_handle_irq(irq);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, irq_pin),
			(u32)REG_GPIOx_IN_IRQ_OFF);
	regs[irq_pin] = 0;
	enable_irq(irq);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, irq_pin),
			(u32)REG_GPIOx_IN_IRQ_LO);
	free_irq(irq, NULL);

	/* 2. Uncached bank (T8103): reads observe OOB MMIO and writes reach HW directly. */
	pctl = apple_gpio_test_setup_named(test, "apple-gpio-oob-uncached",
					   &apple_gpio_test_regmap_config, &regs);
	apple_gpio_direction_output(&pctl->gpio_chip, out_pin, 1);
	KUNIT_EXPECT_EQ(test, apple_gpio_get(&pctl->gpio_chip, out_pin), 1);

	regs[out_pin] &= ~REG_GPIOx_DATA;
	KUNIT_EXPECT_EQ(test, apple_gpio_get(&pctl->gpio_chip, out_pin), 0);

	apple_gpio_set(&pctl->gpio_chip, out_pin, 1);
	KUNIT_EXPECT_EQ(test, regs[out_pin] & REG_GPIOx_DATA, (u32)REG_GPIOx_DATA);
	KUNIT_EXPECT_EQ(test, apple_gpio_get(&pctl->gpio_chip, out_pin), 1);
}

#ifdef CONFIG_PM_SLEEP
struct apple_gpio_hib_test_ctx {
	int cold_restore;
	bool orig_hibernating;
};

static int apple_gpio_test_hibernate_restored_cold(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_gpio_hib_test_ctx *ctx = test->priv;

	return ctx->cold_restore;
}

static void apple_gpio_test_restore_hibernating(void *data)
{
	struct apple_gpio_hib_test_ctx *ctx = data;

	WRITE_ONCE(apple_gpio_hibernating, ctx->orig_hibernating);
}

static void apple_gpio_test_alloc_sleep_state(struct kunit *test,
					      struct apple_gpio_pinctrl *pctl)
{
	unsigned int npins = pctl->pinctrl_desc.npins;

	pctl->saved = devm_kcalloc(pctl->dev, npins, sizeof(*pctl->saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pctl->saved);
	pctl->saved_valid = devm_kcalloc(pctl->dev, BITS_TO_LONGS(npins),
					 sizeof(*pctl->saved_valid), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pctl->saved_valid);
	pctl->touched = devm_kcalloc(pctl->dev, BITS_TO_LONGS(npins),
				     sizeof(*pctl->touched), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pctl->touched);
}

static void apple_gpio_syscore_hibernation_test(struct kunit *test)
{
	struct apple_gpio_hib_test_ctx *ctx;
	struct apple_gpio_pinctrl *sys_uncached, *sys_cached, *regular;
	u32 *regs_sys_u, *regs_sys_c, *regs_reg;
	u32 expected_out = FIELD_PREP(REG_GPIOx_MODE, REG_GPIOx_OUT) | REG_GPIOx_DATA;
	LIST_HEAD(test_list);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->orig_hibernating = READ_ONCE(apple_gpio_hibernating);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_gpio_test_restore_hibernating, ctx),
			0);
	WRITE_ONCE(apple_gpio_hibernating, false);

	test->priv = ctx;
	kunit_activate_static_stub(test, apple_gpio_hibernate_restored_cold,
				   apple_gpio_test_hibernate_restored_cold);

	sys_uncached = apple_gpio_test_setup_named(test, "apple-gpio-sys-uncached",
						   &apple_gpio_test_regmap_config, &regs_sys_u);
	apple_gpio_test_alloc_sleep_state(test, sys_uncached);
	dev_pm_syscore_device(sys_uncached->dev, true);
	list_add_tail(&sys_uncached->syscore_node, &test_list);

	sys_cached = apple_gpio_test_setup_named(test, "apple-gpio-sys-cached",
						 &apple_gpio_test_cached_regmap_config,
						 &regs_sys_c);
	dev_pm_syscore_device(sys_cached->dev, true);
	list_add_tail(&sys_cached->syscore_node, &test_list);

	regular = apple_gpio_test_setup_named(test, "apple-gpio-regular",
					      &apple_gpio_test_regmap_config, &regs_reg);
	apple_gpio_test_alloc_sleep_state(test, regular);
	dev_pm_syscore_device(regular->dev, false);
	list_add_tail(&regular->syscore_node, &test_list);

	/* Configure touched pins; leave pin 5 untouched to represent firmware-owned state. */
	apple_gpio_direction_output(&sys_uncached->gpio_chip, 4, 1);
	regs_sys_u[5] = 0x1234U;
	apple_gpio_direction_output(&sys_cached->gpio_chip, 6, 1);
	apple_gpio_direction_output(&regular->gpio_chip, 8, 1);

	/*
	 * 1. Regular PM_SUSPEND_MEM (not hibernating): syscore hooks must be a
	 * no-op so they do not duplicate or fight sleep.c even if cold_restore
	 * is still sticky from an earlier hibernation.
	 */
	ctx->cold_restore = 1;
	KUNIT_EXPECT_EQ(test, __apple_gpio_syscore_suspend(&test_list), 0);
	KUNIT_EXPECT_FALSE(test, sys_uncached->syscore_saved);
	KUNIT_EXPECT_FALSE(test, sys_cached->syscore_saved);
	KUNIT_EXPECT_FALSE(test, regular->syscore_saved);
	regs_sys_u[4] = 0;
	regs_sys_c[6] = 0;
	regs_reg[8] = 0;
	__apple_gpio_syscore_resume(&test_list);
	KUNIT_EXPECT_EQ(test, regs_sys_u[4], 0U);
	KUNIT_EXPECT_EQ(test, regs_sys_c[6], 0U);
	KUNIT_EXPECT_EQ(test, regs_reg[8], 0U);

	/*
	 * 2. Hibernation cold restore (cold_restore == 1): syscore-marked banks
	 * save touched pins (or rely on flat regcache) and restore them on cold
	 * boot, while untouched pins and non-syscore banks are left alone.
	 */
	apple_gpio_direction_output(&sys_uncached->gpio_chip, 4, 1);
	regs_sys_u[5] = 0x1234U;
	apple_gpio_direction_output(&sys_cached->gpio_chip, 6, 1);
	apple_gpio_direction_output(&regular->gpio_chip, 8, 1);

	apple_gpio_pinctrl_pm_notify(&apple_gpio_pinctrl_pm_nb, PM_HIBERNATION_PREPARE, NULL);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(apple_gpio_hibernating));
	KUNIT_EXPECT_EQ(test, __apple_gpio_syscore_suspend(&test_list), 0);
	KUNIT_EXPECT_TRUE(test, sys_uncached->syscore_saved);
	KUNIT_EXPECT_TRUE(test, test_bit(4, sys_uncached->saved_valid));
	KUNIT_EXPECT_FALSE(test, test_bit(5, sys_uncached->saved_valid));
	KUNIT_EXPECT_TRUE(test, sys_cached->syscore_saved);
	KUNIT_EXPECT_FALSE(test, regular->syscore_saved);

	regs_sys_u[4] = 0;
	regs_sys_u[5] = 0x5678U;
	regs_sys_c[6] = 0;
	regs_reg[8] = 0;
	ctx->cold_restore = 1;
	__apple_gpio_syscore_resume(&test_list);
	KUNIT_EXPECT_EQ(test, regs_sys_u[4], expected_out);
	KUNIT_EXPECT_EQ(test, regs_sys_u[5], 0x5678U);
	KUNIT_EXPECT_EQ(test, regs_sys_c[6], expected_out);
	KUNIT_EXPECT_EQ(test, regs_reg[8], 0U);
	KUNIT_EXPECT_FALSE(test, sys_uncached->syscore_saved);
	KUNIT_EXPECT_FALSE(test, sys_cached->syscore_saved);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(sys_uncached->saved_valid, 32));
	apple_gpio_pinctrl_pm_notify(&apple_gpio_pinctrl_pm_nb, PM_POST_HIBERNATION, NULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(apple_gpio_hibernating));

	/* 3. Hibernation thaw / in-place test_resume (cold_restore == 0) must not write HW. */
	apple_gpio_pinctrl_pm_notify(&apple_gpio_pinctrl_pm_nb, PM_HIBERNATION_PREPARE, NULL);
	KUNIT_EXPECT_EQ(test, __apple_gpio_syscore_suspend(&test_list), 0);
	regs_sys_u[4] = 0xaaaaU;
	ctx->cold_restore = 0;
	__apple_gpio_syscore_resume(&test_list);
	KUNIT_EXPECT_EQ(test, regs_sys_u[4], 0xaaaaU);
	KUNIT_EXPECT_FALSE(test, sys_uncached->syscore_saved);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(sys_uncached->saved_valid, 32));
	apple_gpio_pinctrl_pm_notify(&apple_gpio_pinctrl_pm_nb, PM_POST_HIBERNATION, NULL);

	/* 4. Missing loading-kernel record (-ENODATA) fails safe as cold restore. */
	regs_sys_u[4] = 0;
	apple_gpio_direction_output(&sys_uncached->gpio_chip, 4, 1);
	apple_gpio_pinctrl_pm_notify(&apple_gpio_pinctrl_pm_nb, PM_HIBERNATION_PREPARE, NULL);
	KUNIT_EXPECT_EQ(test, __apple_gpio_syscore_suspend(&test_list), 0);
	regs_sys_u[4] = 0;
	ctx->cold_restore = -ENODATA;
	__apple_gpio_syscore_resume(&test_list);
	KUNIT_EXPECT_EQ(test, regs_sys_u[4], expected_out);
	apple_gpio_pinctrl_pm_notify(&apple_gpio_pinctrl_pm_nb, PM_POST_HIBERNATION, NULL);
}

/*
 * Non-wakeup pins (such as T6050 AOP GPIO 14 HDMI HPD) must be masked in
 * hardware across system suspend so always-on banks cannot assert wake
 * sources like AOP.GPIO.IRQ4, while wakeup-armed pins stay unmasked.
 */
static void apple_gpio_irq_mask_on_suspend_test(struct kunit *test)
{
	const unsigned int hpd_pin = 14;
	const unsigned int wake_pin = 6;
	struct apple_gpio_pinctrl *pctl;
	struct irq_data *hpd_data, *wake_data;
	u32 *regs;
	int irq_hpd, irq_wake, ret;

	KUNIT_EXPECT_TRUE(test, !!(apple_gpio_irqchip.flags & IRQCHIP_MASK_ON_SUSPEND));

	pctl = apple_gpio_test_setup_named(test, "apple-gpio-suspend-mask",
					   &apple_gpio_test_regmap_config, &regs);
	apple_gpio_test_alloc_sleep_state(test, pctl);

	irq_hpd = irq_create_mapping(pctl->gpio_chip.irq.domain, hpd_pin);
	KUNIT_ASSERT_GT(test, irq_hpd, 0);
	irq_wake = irq_create_mapping(pctl->gpio_chip.irq.domain, wake_pin);
	KUNIT_ASSERT_GT(test, irq_wake, 0);

	ret = request_irq(irq_hpd, apple_gpio_test_irq_handler,
			  IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
			  "apple-gpio-hpd", NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = request_irq(irq_wake, apple_gpio_test_irq_handler,
			  IRQF_TRIGGER_LOW, "apple-gpio-wake", NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, enable_irq_wake(irq_wake), 0);

	hpd_data = irq_get_irq_data(irq_hpd);
	wake_data = irq_get_irq_data(irq_wake);
	KUNIT_ASSERT_NOT_NULL(test, hpd_data);
	KUNIT_ASSERT_NOT_NULL(test, wake_data);
	KUNIT_EXPECT_TRUE(test, !!(hpd_data->chip->flags & IRQCHIP_MASK_ON_SUSPEND));
	KUNIT_EXPECT_FALSE(test, irqd_is_wakeup_set(hpd_data));
	KUNIT_EXPECT_TRUE(test, irqd_is_wakeup_set(wake_data));
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, hpd_pin),
			(u32)REG_GPIOx_IN_IRQ_ANY);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, wake_pin),
			(u32)REG_GPIOx_IN_IRQ_LO);

	/*
	 * Simulate suspend_device_irq() masking the non-wakeup pin before
	 * apple_gpio_pinctrl_save(), then restoring and unmasking on resume.
	 */
	apple_gpio_irq_mask(hpd_data);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, hpd_pin),
			(u32)REG_GPIOx_IN_IRQ_OFF);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, wake_pin),
			(u32)REG_GPIOx_IN_IRQ_LO);

	apple_gpio_pinctrl_save(pctl);
	regs[hpd_pin] = 0;
	regs[wake_pin] = 0;
	apple_gpio_pinctrl_put_back(pctl->dev, pctl);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, hpd_pin),
			(u32)REG_GPIOx_IN_IRQ_OFF);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, wake_pin),
			(u32)REG_GPIOx_IN_IRQ_LO);

	apple_gpio_irq_unmask(hpd_data);
	KUNIT_EXPECT_EQ(test, apple_gpio_test_mode(regs, hpd_pin),
			(u32)REG_GPIOx_IN_IRQ_ANY);

	disable_irq_wake(irq_wake);
	free_irq(irq_wake, NULL);
	free_irq(irq_hpd, NULL);
}
#endif

static struct kunit_case apple_gpio_irq_test_cases[] = {
	KUNIT_CASE(apple_gpio_irq_no_autoen_stays_masked_test),
	KUNIT_CASE(apple_gpio_irq_set_type_masked_and_active_test),
	KUNIT_CASE(apple_gpio_irq_mask_after_restore_test),
	KUNIT_CASE(apple_gpio_write_after_oob_restore_test),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(apple_gpio_syscore_hibernation_test),
	KUNIT_CASE(apple_gpio_irq_mask_on_suspend_test),
#endif
	{}
};

static struct kunit_suite apple_gpio_irq_test_suite = {
	.name = "pinctrl-apple-gpio",
	.test_cases = apple_gpio_irq_test_cases,
};

kunit_test_suite(apple_gpio_irq_test_suite);
#endif
