// SPDX-License-Identifier: (GPL-2.0-only OR MIT) AND GPL-2.0-only
/*
 * Apple SMC GPIO driver
 * Copyright The Asahi Linux Contributors
 *
 * This driver implements basic SMC PMU GPIO support that can read inputs
 * and write outputs, and, for a node marked interrupt-controller, the SMC's
 * input interrupts. Pin mode changes are not implemented.
 */

#include <kunit/static_stub.h>
#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/gpio/driver.h>
#include <linux/hex.h>
#include <linux/irq.h>
#include <linux/mfd/core.h>
#include <linux/mfd/macsmc.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/unaligned.h>

#define MAX_GPIO 64

/*
 * The trackpad analog front end reset and the radio power line use
 * pKW8("pcIO", low word, high word). Bits 23:16 of the high word
 * select the pin and the low 16 bits of the low word carry the level.
 */
#define MACSMC_PCIO_AFE_RESET_GPIO	19
#define MACSMC_PCIO_AFE_RESET_LO	0x10000
#define MACSMC_PCIO_AFE_RESET_HI	0x130000
#define MACSMC_PCIO_RADIO_REG_ON_GPIO	8
#define MACSMC_PCIO_RADIO_REG_ON_LO	0x800000
#define MACSMC_PCIO_RADIO_REG_ON_HI	0x80000

/*
 * Fallback for device trees that predate apple,output-templates on gP13: on
 * the affected T8132 boards and the J716s, gP13 is the
 * radio's power line (ADT /amfm/function-reg_on, on the J716s the N1's
 * pci-bridge0 function-reset), written as this template with the level in its
 * low bits and with no readback. A tree that lists gP13 in
 * apple,output-templates always wins. Remove once a boot loader release that
 * ships the DTB with the property is the oldest one supported.
 */
#define MACSMC_LEGACY_RADIO_REG_ON_GPIO		0x13
#define MACSMC_LEGACY_RADIO_REG_ON_TEMPLATE	0x00800000

/*
 * Commands 0-6 are, presumably, the intended API.
 * Command 0xff lets you get/set the pin configuration in detail directly,
 * but the bit meanings seem not to be stable between devices/PMU hardware
 * versions.
 *
 * We're going to try to make do with the low commands for now.
 * We don't implement pin mode changes at this time.
 */

#define CMD_ACTION	(0 << 24)
#define CMD_OUTPUT	(1 << 24)
#define CMD_INPUT	(2 << 24)
#define CMD_PINMODE	(3 << 24)
#define CMD_IRQ_ENABLE	(4 << 24)
#define CMD_IRQ_ACK	(5 << 24)
#define CMD_IRQ_MODE	(6 << 24)
#define CMD_CONFIG	(0xff << 24)

#define MODE_INPUT	0
#define MODE_OUTPUT	1
#define MODE_VALUE_0	0
#define MODE_VALUE_1	2

#define IRQ_MODE_HIGH		0
#define IRQ_MODE_LOW		1
#define IRQ_MODE_RISING		2
#define IRQ_MODE_FALLING	3
#define IRQ_MODE_BOTH		4

#define CONFIG_MASK	GENMASK(23, 16)
#define CONFIG_VAL	GENMASK(7, 0)

#define CONFIG_OUTMODE	GENMASK(7, 6)
#define CONFIG_IRQMODE	GENMASK(5, 3)
#define CONFIG_PULLDOWN	BIT(2)
#define CONFIG_PULLUP	BIT(1)
#define CONFIG_OUTVAL	BIT(0)

/*
 * Output modes seem to differ depending on the PMU in use... ?
 * j274 / M1 (Sera PMU):
 *   0 = input
 *   1 = output
 *   2 = open drain
 *   3 = disable
 * j314 / M1Pro (Maverick PMU):
 *   0 = input
 *   1 = open drain
 *   2 = output
 *   3 = ?
 */

struct macsmc_gpio {
	struct device *dev;
	struct apple_smc *smc;
	struct gpio_chip gc;

	u64 *output_commands;
	int first_index;
	smc_key base_key;

	DECLARE_BITMAP(pcio_level, MAX_GPIO);
	DECLARE_BITMAP(pcio_template_valid, MAX_GPIO);
	u32 pcio_template_lo[MAX_GPIO];
	u32 pcio_template_hi[MAX_GPIO];
	DECLARE_BITMAP(output_template_valid, MAX_GPIO);
	u32 output_template[MAX_GPIO];

	/*
	 * Templated outputs the device tree lists in apple,write-only-outputs:
	 * no readback of the output latch is established for them, so a read
	 * reports the level of the last successful write (output_level, valid
	 * where output_level_known is set). output_lock orders those writes
	 * with the cache.
	 */
	DECLARE_BITMAP(output_write_only, MAX_GPIO);
	DECLARE_BITMAP(output_level_known, MAX_GPIO);
	DECLARE_BITMAP(output_level, MAX_GPIO);
	struct mutex output_lock;

	/* Input interrupts (macsmc_gpio_init_irq()); nb is set only with an irqchip */
	struct notifier_block nb;
	/* Serialises the irqchip bus lock: the mode / enable SMC writes of one line at a time */
	struct mutex irq_lock;
	DECLARE_BITMAP(irq_supported, MAX_GPIO);
	DECLARE_BITMAP(irq_enable_want, MAX_GPIO);
	DECLARE_BITMAP(irq_enable_hw, MAX_GPIO);
	DECLARE_BITMAP(irq_enable_known, MAX_GPIO);
	u8 irq_mode_want[MAX_GPIO];
	u8 irq_mode_hw[MAX_GPIO];
};

static bool macsmc_gpio_is_pcio(struct macsmc_gpio *smcgp, unsigned int offset)
{
	return test_bit(offset, smcgp->pcio_template_valid);
}

static bool macsmc_gpio_has_output_template(struct macsmc_gpio *smcgp,
					     unsigned int offset)
{
	return test_bit(offset, smcgp->output_template_valid);
}

static bool macsmc_gpio_is_write_only(struct macsmc_gpio *smcgp,
				      unsigned int offset)
{
	return offset < MAX_GPIO && test_bit(offset, smcgp->output_write_only);
}

static int macsmc_gpio_nr(smc_key key)
{
	int low = hex_to_bin(key & 0xff);
	int high = hex_to_bin((key >> 8) & 0xff);

	if (low < 0 || high < 0)
		return -1;

	return low | (high << 4);
}

static int macsmc_gpio_key(smc_key base_key, unsigned int offset)
{
	return base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset);
}

static int macsmc_gpio_find_first_gpio_index(struct macsmc_gpio *smcgp)
{
	struct apple_smc *smc = smcgp->smc;
	smc_key key = macsmc_gpio_key(smcgp->base_key, 0);
	smc_key first_key, last_key;
	int start, count, ret;

	/* Return early if the key is out of bounds */
	ret = apple_smc_get_key_by_index(smc, 0, &first_key);
	if (ret)
		return ret;
	if (key <= first_key)
		return -ENODEV;

	ret = apple_smc_get_key_by_index(smc, smc->key_count - 1, &last_key);
	if (ret)
		return ret;
	if (key > last_key)
		return -ENODEV;

	/* Binary search to find index of first SMC key bigger or equal to key */
	start = 0;
	count = smc->key_count;
	while (count > 1) {
		smc_key pkey;
		int pivot = start + ((count - 1) >> 1);

		ret = apple_smc_get_key_by_index(smc, pivot, &pkey);
		if (ret < 0)
			return ret;

		if (pkey == key)
			return pivot;

		pivot++;

		if (pkey < key) {
			count -= pivot - start;
			start = pivot;
		} else {
			count = pivot - start;
		}
	}

	return start;
}

static int macsmc_gpio_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	smc_key key = macsmc_gpio_key(smcgp->base_key, offset);
	u32 val;
	int ret;

	if (macsmc_gpio_is_pcio(smcgp, offset) ||
	    macsmc_gpio_has_output_template(smcgp, offset))
		return GPIO_LINE_DIRECTION_OUT;

	/* First try reading the explicit pin mode register */
	ret = apple_smc_rw_u32(smcgp->smc, key, CMD_PINMODE, &val);
	if (!ret)
		return (val & MODE_OUTPUT) ? GPIO_LINE_DIRECTION_OUT : GPIO_LINE_DIRECTION_IN;

	/*
	 * Less common IRQ configs cause CMD_PINMODE to fail, and so does open drain mode.
	 * Fall back to reading IRQ mode, which will only succeed for inputs.
	 */
	ret = apple_smc_rw_u32(smcgp->smc, key, CMD_IRQ_MODE, &val);
	return ret ? GPIO_LINE_DIRECTION_OUT : GPIO_LINE_DIRECTION_IN;
}

static int macsmc_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	smc_key key = macsmc_gpio_key(smcgp->base_key, offset);
	u32 cmd, val;
	int ret;

	/* No established readback: report only the last successful write. */
	if (macsmc_gpio_is_write_only(smcgp, offset)) {
		mutex_lock(&smcgp->output_lock);
		ret = test_bit(offset, smcgp->output_level_known) ?
		      test_bit(offset, smcgp->output_level) : -EOPNOTSUPP;
		mutex_unlock(&smcgp->output_lock);
		return ret;
	}

	/* Query the SMC output latch; CMD_OUTPUT does not change the line. */
	if (macsmc_gpio_has_output_template(smcgp, offset)) {
		ret = apple_smc_rw_u32(smcgp->smc, key, CMD_OUTPUT, &val);
		if (ret < 0)
			return ret;

		return !!val;
	}

	/* pcIO cannot be read back; report the last level written. */
	if (macsmc_gpio_is_pcio(smcgp, offset))
		return test_bit(offset, smcgp->pcio_level);

	ret = macsmc_gpio_get_direction(gc, offset);
	if (ret < 0)
		return ret;

	if (ret == GPIO_LINE_DIRECTION_OUT)
		cmd = CMD_OUTPUT;
	else
		cmd = CMD_INPUT;

	ret = apple_smc_rw_u32(smcgp->smc, key, cmd, &val);
	if (ret < 0)
		return ret;

	return val ? 1 : 0;
}

static int macsmc_gpio_set(struct gpio_chip *gc, unsigned int offset, int value)
{
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	smc_key key = macsmc_gpio_key(smcgp->base_key, offset);
	int ret;

	if (macsmc_gpio_has_output_template(smcgp, offset)) {
		bool write_only = macsmc_gpio_is_write_only(smcgp, offset);

		if (write_only)
			mutex_lock(&smcgp->output_lock);
		ret = apple_smc_write_u32(smcgp->smc, key,
					  smcgp->output_template[offset] |
					  (value ? 1 : 0));
		if (write_only) {
			/* A failed write keeps the last known level. */
			if (!ret) {
				assign_bit(offset, smcgp->output_level, value);
				assign_bit(offset, smcgp->output_level_known, true);
			}
			mutex_unlock(&smcgp->output_lock);
		}
		if (ret < 0)
			dev_err_ratelimited(smcgp->dev,
					    "templated GPIO %u set to %u failed: %d\n",
					    offset, !!value, ret);
		return ret;
	}

	if (macsmc_gpio_is_pcio(smcgp, offset)) {
		u32 lo = smcgp->pcio_template_lo[offset];
		u32 hi = smcgp->pcio_template_hi[offset];
		u64 payload = ((u64)hi << 32) | lo | (value ? 1 : 0);

		ret = apple_smc_write_u64(smcgp->smc, SMC_KEY(pcIO), payload);
		if (ret < 0) {
			dev_err_ratelimited(smcgp->dev,
					    "pcIO GPIO %u set to %u failed: %d\n",
					    offset, !!value, ret);
			return ret;
		}
		assign_bit(offset, smcgp->pcio_level, value);
		return 0;
	}

	value |= CMD_OUTPUT;
	ret = apple_smc_write_u32(smcgp->smc, key, CMD_OUTPUT | value);
	if (ret < 0)
		dev_err(smcgp->dev, "GPIO set failed %p4ch = 0x%x\n",
			&key, value);

	return ret;
}

static int macsmc_gpio_get_key_by_index(struct apple_smc *smc, int index,
					smc_key *key)
{
	if (IS_ENABLED(CONFIG_GPIO_MACSMC_KUNIT_TEST))
		KUNIT_STATIC_STUB_REDIRECT(macsmc_gpio_get_key_by_index, smc,
					   index, key);

	return apple_smc_get_key_by_index(smc, index, key);
}

static int macsmc_gpio_init_valid_mask(struct gpio_chip *gc,
				       unsigned long *valid_mask, unsigned int ngpios)
{
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	int count;
	int i;

	count = smcgp->first_index >= 0 &&
		(u32)smcgp->first_index < smcgp->smc->key_count ?
		min_t(u32, smcgp->smc->key_count - smcgp->first_index,
		      MAX_GPIO) : 0;

	bitmap_or(valid_mask, smcgp->pcio_template_valid, smcgp->output_template_valid, ngpios);

	for (i = 0; i < count; i++) {
		int ret, gpio_nr;
		smc_key key;

		ret = macsmc_gpio_get_key_by_index(smcgp->smc,
						   smcgp->first_index + i, &key);
		if (ret < 0)
			return ret;

		if (key > macsmc_gpio_key(smcgp->base_key, MAX_GPIO - 1))
			break;

		gpio_nr = macsmc_gpio_nr(key);
		if (gpio_nr < 0 || gpio_nr >= MAX_GPIO) {
			dev_err(smcgp->dev, "Bad GPIO key %p4ch\n", &key);
			continue;
		}

		set_bit(gpio_nr, valid_mask);
	}

	return 0;
}

/* Each DT template identifies one output; its low 16 bits carry the value. */
static int macsmc_pcio_set(struct gpio_chip *gc, unsigned int offset, int value)
{
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	u8 command[8];
	int ret;

	put_unaligned_le64(smcgp->output_commands[offset] | (value ? 1 : 0), command);
	ret = apple_smc_write(smcgp->smc, SMC_KEY(pcIO), command, sizeof(command));
	/* SMC writes return status, not a byte count. */
	return ret < 0 ? ret : 0;
}

static int macsmc_pcio_get(struct gpio_chip *gc, unsigned int offset)
{
	/* The native output command has no established input/readback operation. */
	return -EOPNOTSUPP;
}

static int macsmc_pcio_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	return GPIO_LINE_DIRECTION_OUT;
}

static int macsmc_pcio_probe(struct macsmc_gpio *smcgp)
{
	struct device *dev = smcgp->dev;
	struct apple_smc_key_info info;
	int count, ret;

	/* A board that uses none of the outputs leaves the list out. */
	if (!of_property_present(dev->of_node, "apple,output-commands"))
		return -ENODEV;

	ret = apple_smc_get_key_info(smcgp->smc, SMC_KEY(pcIO), &info);
	if (ret < 0)
		return ret;
	if (info.size != 8 || !(info.flags & APPLE_SMC_WRITABLE))
		return dev_err_probe(dev, -EINVAL, "pcIO is not an eight-byte output key\n");
	count = of_property_count_u64_elems(dev->of_node, "apple,output-commands");
	if (count <= 0 || count > MAX_GPIO)
		return -EINVAL;
	smcgp->output_commands = devm_kcalloc(dev, count, sizeof(u64), GFP_KERNEL);
	if (!smcgp->output_commands)
		return -ENOMEM;
	ret = of_property_read_u64_array(dev->of_node, "apple,output-commands",
					smcgp->output_commands, count);
	if (ret)
		return ret;
	for (int i = 0; i < count; i++) {
		if (smcgp->output_commands[i] & 0xffff)
			return -EINVAL;
		for (int j = 0; j < i; j++)
			if (smcgp->output_commands[i] == smcgp->output_commands[j])
				return -EINVAL;
	}

	smcgp->gc.label = "macsmc-pcio-output";
	smcgp->gc.owner = THIS_MODULE;
	smcgp->gc.get = macsmc_pcio_get;
	smcgp->gc.set = macsmc_pcio_set;
	smcgp->gc.direction_output = macsmc_pcio_set;
	smcgp->gc.get_direction = macsmc_pcio_get_direction;
	smcgp->gc.can_sleep = true;
	smcgp->gc.ngpio = count;
	smcgp->gc.base = -1;
	smcgp->gc.parent = dev;
	return devm_gpiochip_add_data(dev, &smcgp->gc, smcgp);
}

struct macsmc_gpio_of_match_data {
	smc_key base_key;
};

/*
 * Input interrupts. The SMC reports an input's configured level or edge as an
 * event of type SMC_EV_GPIO with the line number in bits 15:8, and holds the
 * next one for that line until it is acknowledged with CMD_IRQ_ACK. Mode and
 * enable are SMC writes, which sleep: the irqchip callbacks only record what is
 * wanted, and macsmc_gpio_irq_bus_sync_unlock() writes what changed. Events
 * arrive on the SMC's notifier chain in process context, so the lines are
 * nested (threaded) interrupts. The layout follows the Asahi Linux driver's
 * earlier interrupt support.
 */
#define SMC_EV_GPIO		0x7202
#define IRQ_MODE_UNSET		0xff

static int macsmc_gpio_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct macsmc_gpio *smcgp = container_of(nb, struct macsmc_gpio, nb);
	unsigned int offset = (event >> 8) & 0xff;
	smc_key key;
	int irq;

	if ((event >> 16) != SMC_EV_GPIO)
		return NOTIFY_DONE;
	if (smcgp->base_key != (smc_key)_SMC_KEY("gP\0\0"))
		return NOTIFY_DONE;
	if (offset >= MAX_GPIO) {
		dev_err_ratelimited(smcgp->dev, "GPIO event for line %u out of range\n", offset);
		return NOTIFY_BAD;
	}

	irq = irq_find_mapping(smcgp->gc.irq.domain, offset);
	if (irq)
		handle_nested_irq(irq);

	key = macsmc_gpio_key(smcgp->base_key, offset);
	if (apple_smc_write_u32(smcgp->smc, key, CMD_IRQ_ACK | 1) < 0)
		dev_err_ratelimited(smcgp->dev, "GPIO IRQ ack failed for %p4ch\n", &key);

	return NOTIFY_OK;
}

static void macsmc_gpio_irq_mask(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	clear_bit(hwirq, smcgp->irq_enable_want);
	gpiochip_disable_irq(gc, hwirq);
}

static void macsmc_gpio_irq_unmask(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	gpiochip_enable_irq(gc, hwirq);
	set_bit(hwirq, smcgp->irq_enable_want);
}

static int macsmc_gpio_irq_set_type(struct irq_data *d, unsigned int type)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);
	u8 mode;

	if (!test_bit(hwirq, smcgp->irq_supported))
		return -EINVAL;

	switch (type & IRQ_TYPE_SENSE_MASK) {
	case IRQ_TYPE_LEVEL_HIGH:
		mode = IRQ_MODE_HIGH;
		break;
	case IRQ_TYPE_LEVEL_LOW:
		mode = IRQ_MODE_LOW;
		break;
	case IRQ_TYPE_EDGE_RISING:
		mode = IRQ_MODE_RISING;
		break;
	case IRQ_TYPE_EDGE_FALLING:
		mode = IRQ_MODE_FALLING;
		break;
	case IRQ_TYPE_EDGE_BOTH:
		mode = IRQ_MODE_BOTH;
		break;
	default:
		return -EINVAL;
	}

	smcgp->irq_mode_want[hwirq] = mode;
	return 0;
}

static void macsmc_gpio_irq_bus_lock(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);

	mutex_lock(&smcgp->irq_lock);
}

/* Write the mode, then the enable, each only when it differs from what the SMC was last given. */
static void macsmc_gpio_irq_bus_sync_unlock(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);
	smc_key key = macsmc_gpio_key(smcgp->base_key, hwirq);
	u8 mode = smcgp->irq_mode_want[hwirq];
	bool enable = test_bit(hwirq, smcgp->irq_enable_want);

	if (mode != IRQ_MODE_UNSET && mode != smcgp->irq_mode_hw[hwirq]) {
		if (apple_smc_write_u32(smcgp->smc, key, CMD_IRQ_MODE | mode) < 0)
			dev_err(smcgp->dev, "GPIO IRQ mode %u failed for %p4ch\n", mode, &key);
		else
			smcgp->irq_mode_hw[hwirq] = mode;
	}

	if (!test_bit(hwirq, smcgp->irq_enable_known) ||
	    test_bit(hwirq, smcgp->irq_enable_hw) != enable) {
		if (apple_smc_write_u32(smcgp->smc, key, CMD_IRQ_ENABLE | enable) < 0) {
			dev_err(smcgp->dev, "GPIO IRQ %s failed for %p4ch\n",
				enable ? "enable" : "disable", &key);
		} else {
			assign_bit(hwirq, smcgp->irq_enable_hw, enable);
			set_bit(hwirq, smcgp->irq_enable_known);
		}
	}

	mutex_unlock(&smcgp->irq_lock);
}

static const struct irq_chip macsmc_gpio_irqchip = {
	.name = "macsmc-pmu-gpio",
	.irq_mask = macsmc_gpio_irq_mask,
	.irq_unmask = macsmc_gpio_irq_unmask,
	.irq_set_type = macsmc_gpio_irq_set_type,
	.irq_bus_lock = macsmc_gpio_irq_bus_lock,
	.irq_bus_sync_unlock = macsmc_gpio_irq_bus_sync_unlock,
	.flags = IRQCHIP_SET_TYPE_MASKED | IRQCHIP_MASK_ON_SUSPEND | IRQCHIP_IMMUTABLE,
	GPIOCHIP_IRQ_RESOURCE_HELPERS,
};

static void macsmc_gpio_irq_valid_mask(struct gpio_chip *gc, unsigned long *valid_mask,
				       unsigned int ngpios)
{
	struct macsmc_gpio *smcgp = gpiochip_get_data(gc);

	bitmap_copy(valid_mask, smcgp->irq_supported, min_t(unsigned int, ngpios, MAX_GPIO));
}

/* An input whose IRQ mode reads back is one the SMC can report. */
static int macsmc_gpio_init_irq(struct macsmc_gpio *smcgp)
{
	struct gpio_irq_chip *girq = &smcgp->gc.irq;
	unsigned int i;
	u32 val;

	if (!of_property_read_bool(smcgp->dev->of_node, "interrupt-controller") ||
	    smcgp->base_key != (smc_key)_SMC_KEY("gP\0\0"))
		return 0;

	mutex_init(&smcgp->irq_lock);
	for (i = 0; i < MAX_GPIO; i++) {
		smcgp->irq_mode_want[i] = IRQ_MODE_UNSET;
		smcgp->irq_mode_hw[i] = IRQ_MODE_UNSET;
		if (!apple_smc_rw_u32(smcgp->smc, macsmc_gpio_key(smcgp->base_key, i),
				      CMD_IRQ_MODE, &val))
			set_bit(i, smcgp->irq_supported);
	}
	dev_info(smcgp->dev, "%u GPIO lines can interrupt\n",
		 bitmap_weight(smcgp->irq_supported, MAX_GPIO));

	gpio_irq_chip_set_chip(girq, &macsmc_gpio_irqchip);
	girq->handler = handle_simple_irq;
	girq->default_type = IRQ_TYPE_NONE;
	girq->threaded = true;
	girq->init_valid_mask = macsmc_gpio_irq_valid_mask;
	smcgp->nb.notifier_call = macsmc_gpio_event;
	return 0;
}

static void macsmc_gpio_unregister_nb(void *data)
{
	struct macsmc_gpio *smcgp = data;

	blocking_notifier_chain_unregister(&smcgp->smc->event_handlers, &smcgp->nb);
}

static int macsmc_gpio_parse_templates(struct macsmc_gpio *smcgp)
{
	struct device *dev = smcgp->dev;
	u32 *values;
	int count, i, ret;

	count = device_property_count_u32(dev, "apple,output-templates");
	if (count > 0) {
		if (count % 2)
			return -EINVAL;
		values = devm_kcalloc(dev, count, sizeof(*values), GFP_KERNEL);
		if (!values)
			return -ENOMEM;
		ret = device_property_read_u32_array(dev, "apple,output-templates",
						     values, count);
		if (ret)
			return ret;
		for (i = 0; i < count; i += 2) {
			if (values[i] >= MAX_GPIO)
				return -EINVAL;
			smcgp->output_template[values[i]] = values[i + 1];
			set_bit(values[i], smcgp->output_template_valid);
		}
	}

	count = device_property_count_u32(dev, "apple,pcio-templates");
	if (count > 0) {
		if (count % 3)
			return -EINVAL;
		values = devm_kcalloc(dev, count, sizeof(*values), GFP_KERNEL);
		if (!values)
			return -ENOMEM;
		ret = device_property_read_u32_array(dev, "apple,pcio-templates",
						     values, count);
		if (ret)
			return ret;
		for (i = 0; i < count; i += 3) {
			if (values[i] >= MAX_GPIO)
				return -EINVAL;
			smcgp->pcio_template_lo[values[i]] = values[i + 1];
			smcgp->pcio_template_hi[values[i]] = values[i + 2];
			set_bit(values[i], smcgp->pcio_template_valid);
		}
	}

	/* Write-only outputs: a subset of the templated outputs above. */
	count = device_property_count_u32(dev, "apple,write-only-outputs");
	if (count > 0) {
		if (count > MAX_GPIO)
			return -EINVAL;
		values = devm_kcalloc(dev, count, sizeof(*values), GFP_KERNEL);
		if (!values)
			return -ENOMEM;
		ret = device_property_read_u32_array(dev, "apple,write-only-outputs",
						     values, count);
		if (ret)
			return ret;
		for (i = 0; i < count; i++) {
			if (values[i] >= MAX_GPIO ||
			    !test_bit(values[i], smcgp->output_template_valid))
				return -EINVAL;
			set_bit(values[i], smcgp->output_write_only);
		}
	}

	return 0;
}

/*
 * These single-GPIO properties describe wiring even on a port the boot
 * loader has left disabled. Match the provider as well as the line.
 */
static bool macsmc_gpio_has_consumer(struct device *dev, const char *prop, unsigned int pin)
{
	struct device_node *np;

	for_each_node_with_property(np, prop) {
		struct of_phandle_args args;
		bool match;

		if (of_property_count_u32_elems(np, prop) != 3 ||
		    of_parse_phandle_with_args(np, prop, "#gpio-cells", 0, &args))
			continue;

		match = args.np == dev->of_node && args.args_count == 2 && args.args[0] == pin;
		of_node_put(args.np);
		if (match) {
			of_node_put(np);
			return true;
		}
	}

	return false;
}

static void macsmc_gpio_legacy_pcio(struct macsmc_gpio *smcgp, bool afe_reset, bool radio)
{
	unsigned int pin = MACSMC_PCIO_AFE_RESET_GPIO;

	if (afe_reset && !macsmc_gpio_is_pcio(smcgp, pin)) {
		smcgp->pcio_template_lo[pin] = MACSMC_PCIO_AFE_RESET_LO;
		smcgp->pcio_template_hi[pin] = MACSMC_PCIO_AFE_RESET_HI;
		set_bit(pin, smcgp->pcio_template_valid);
	}

	/* The fixed radio command historically took precedence over pcIO templates. */
	pin = MACSMC_PCIO_RADIO_REG_ON_GPIO;
	if (radio) {
		smcgp->pcio_template_lo[pin] = MACSMC_PCIO_RADIO_REG_ON_LO;
		smcgp->pcio_template_hi[pin] = MACSMC_PCIO_RADIO_REG_ON_HI;
		set_bit(pin, smcgp->pcio_template_valid);
	}
}

static void macsmc_gpio_legacy_radio(struct macsmc_gpio *smcgp)
{
	unsigned int pin = MACSMC_LEGACY_RADIO_REG_ON_GPIO;

	smcgp->output_template[pin] = MACSMC_LEGACY_RADIO_REG_ON_TEMPLATE;
	set_bit(pin, smcgp->output_template_valid);
	set_bit(pin, smcgp->output_write_only);
}

static void macsmc_gpio_setup_outputs(struct macsmc_gpio *smcgp)
{
	const unsigned int pin = MACSMC_LEGACY_RADIO_REG_ON_GPIO;
	struct device *dev = smcgp->dev;
	bool upper = device_is_compatible(dev, "apple,smc-gpio");

	if (upper && device_is_compatible(dev->parent, "apple,t8140-smc")) {
		bool afe_reset, radio;

		afe_reset = macsmc_gpio_has_consumer(dev, "apple,afe-reset-gpios",
						     MACSMC_PCIO_AFE_RESET_GPIO);
		radio = macsmc_gpio_has_consumer(dev, "pwren-gpios", MACSMC_PCIO_RADIO_REG_ON_GPIO);
		macsmc_gpio_legacy_pcio(smcgp, afe_reset, radio);
		return;
	}

	/* Only the T8140 upper bank multiplexes pcIO onto gP lines. */
	bitmap_zero(smcgp->pcio_template_valid, MAX_GPIO);

	/* Other SMCs also wire PCIe power to gP13 but use CMD_OUTPUT. */
	if (!upper || macsmc_gpio_has_output_template(smcgp, pin))
		return;

	if ((device_is_compatible(dev->parent, "apple,t8132-smc") ||
	     device_is_compatible(dev->parent, "apple,t6050-smc")) &&
	    macsmc_gpio_has_consumer(dev, "pwren-gpios", pin)) {
		macsmc_gpio_legacy_radio(smcgp);
		dev_info(dev, "gP13: no template in the device tree, using the built-in one\n");
	}
}

static int macsmc_gpio_probe(struct platform_device *pdev)
{
	struct macsmc_gpio *smcgp;
	struct apple_smc *smc = dev_get_drvdata(pdev->dev.parent);
	const struct macsmc_gpio_of_match_data *data = of_device_get_match_data(&pdev->dev);
	smc_key key;
	int ret;

	smcgp = devm_kzalloc_obj(&pdev->dev, *smcgp);
	if (!smcgp)
		return -ENOMEM;

	smcgp->dev = &pdev->dev;
	smcgp->smc = smc;
	if (device_is_compatible(&pdev->dev, "apple,smc-pcio-gpio"))
		return macsmc_pcio_probe(smcgp);
	smcgp->base_key = data ? data->base_key : _SMC_KEY("gP\0\0");
	mutex_init(&smcgp->output_lock);
	ret = macsmc_gpio_parse_templates(smcgp);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "invalid GPIO command templates\n");

	macsmc_gpio_setup_outputs(smcgp);

	smcgp->first_index = macsmc_gpio_find_first_gpio_index(smcgp);
	if (smcgp->first_index < 0)
		return smcgp->first_index;

	ret = apple_smc_get_key_by_index(smc, smcgp->first_index, &key);
	if (ret < 0)
		return ret;

	if (key > macsmc_gpio_key(smcgp->base_key, MAX_GPIO - 1))
		return -ENODEV;

	dev_info(smcgp->dev, "First GPIO key: %p4ch\n", &key);

	if (device_is_compatible(&pdev->dev, "apple,smc-low-gpio"))
		smcgp->gc.label = "macsmc-pmu-low-gpio";
	else
		smcgp->gc.label = "macsmc-pmu-gpio";
	smcgp->gc.owner = THIS_MODULE;
	smcgp->gc.get = macsmc_gpio_get;
	smcgp->gc.set = macsmc_gpio_set;
	smcgp->gc.get_direction = macsmc_gpio_get_direction;
	smcgp->gc.init_valid_mask = macsmc_gpio_init_valid_mask;
	smcgp->gc.can_sleep = true;
	smcgp->gc.ngpio = MAX_GPIO;
	smcgp->gc.base = -1;
	smcgp->gc.parent = &pdev->dev;

	ret = macsmc_gpio_init_irq(smcgp);
	if (ret)
		return ret;

	ret = devm_gpiochip_add_data(&pdev->dev, &smcgp->gc, smcgp);
	if (ret)
		return ret;

	device_enable_async_suspend(&pdev->dev);
	if (!smcgp->nb.notifier_call)
		return 0;

	/* Events reach the lines only once their domain exists. */
	ret = blocking_notifier_chain_register(&smc->event_handlers, &smcgp->nb);
	if (ret)
		return ret;
	return devm_add_action_or_reset(&pdev->dev, macsmc_gpio_unregister_nb, smcgp);
}

static const struct macsmc_gpio_of_match_data macsmc_gpio_up_data = {
	.base_key = _SMC_KEY("gP\0\0"),
};

static const struct macsmc_gpio_of_match_data macsmc_gpio_low_data = {
	.base_key = _SMC_KEY("gp\0\0"),
};

static const struct of_device_id macsmc_gpio_of_table[] = {
	{ .compatible = "apple,smc-pcio-gpio" },
	{
		.compatible = "apple,smc-gpio",
		.data = &macsmc_gpio_up_data,
	},
	{
		.compatible = "apple,smc-low-gpio",
		.data = &macsmc_gpio_low_data,
	},
	{}
};
MODULE_DEVICE_TABLE(of, macsmc_gpio_of_table);

static struct platform_driver macsmc_gpio_driver = {
	.driver = {
		.name = "macsmc-gpio",
		.of_match_table = macsmc_gpio_of_table,
	},
	.probe = macsmc_gpio_probe,
};

static int __init macsmc_gpio_driver_init(void)
{
	return platform_driver_register(&macsmc_gpio_driver);
}
fs_initcall(macsmc_gpio_driver_init);

static void __exit macsmc_gpio_driver_exit(void)
{
	platform_driver_unregister(&macsmc_gpio_driver);
}
module_exit(macsmc_gpio_driver_exit);

MODULE_AUTHOR("Hector Martin <marcan@marcan.st>");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("Apple SMC GPIO driver");

#if IS_ENABLED(CONFIG_GPIO_MACSMC_KUNIT_TEST)
#include "gpio-macsmc-test.c"
#endif
