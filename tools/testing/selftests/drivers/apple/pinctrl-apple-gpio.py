#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify production apple_gpio_register() girq->parents lifetime against gpiolib mocks."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


def function(source, name):
    match = re.search(r"^static [^\n]*\b" + name + r"\(", source, re.M)
    assert match, name
    start = source.index("{", match.start())
    depth, end = 1, start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end] + "\n"


def run_source(source):
    harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GFP_KERNEL 0
#define IRQ_TYPE_NONE 0

struct device {
	const char *name;
};

struct platform_device {
	struct device dev;
};

static struct platform_device *to_platform_device(struct device *dev)
{
	return (struct platform_device *)dev;
}

static const char *dev_name(const struct device *dev)
{
	return dev->name;
}

struct irq_chip {
	const char *name;
};

typedef void (*irq_flow_handler_t)(void);

struct gpio_irq_chip {
	const struct irq_chip *chip;
	irq_flow_handler_t parent_handler;
	void **parent_handler_data_array;
	unsigned int num_parents;
	unsigned int *parents;
	bool per_parent_data;
	unsigned int default_type;
	irq_flow_handler_t handler;
};

struct gpio_chip {
	const char *label;
	void *request;
	void *free;
	void *get_direction;
	void *direction_input;
	void *direction_output;
	void *get;
	void *set;
	int base;
	unsigned int ngpio;
	struct device *parent;
	struct gpio_irq_chip irq;
};

struct pinctrl_desc {
	unsigned int npins;
};

struct apple_gpio_pinctrl;

struct apple_gpio_irqgroup {
	struct apple_gpio_pinctrl *pctl;
	unsigned int index;
};

struct apple_gpio_pinctrl {
	struct device *dev;
	struct pinctrl_desc pinctrl_desc;
	struct gpio_chip gpio_chip;
	unsigned int irq_group_base;
	struct apple_gpio_irqgroup irqgrps[7];
};

static const struct irq_chip apple_gpio_irqchip = { .name = "apple-gpio" };
static void apple_gpio_irq_handler(void) {}
static void handle_level_irq(void) {}
static void gpiochip_generic_request(void) {}
static void gpiochip_generic_free(void) {}
static void apple_gpio_get_direction(void) {}
static void apple_gpio_direction_input(void) {}
static void apple_gpio_direction_output(void) {}
static void apple_gpio_get(void) {}
static void apple_gpio_set(void) {}

static void gpio_irq_chip_set_chip(struct gpio_irq_chip *girq,
				   const struct irq_chip *chip)
{
	girq->chip = chip;
}

/* Minimal LIFO devres model matching drivers/base/devres.c and gpiolib.c. */
struct devres_action {
	void (*release)(void *data);
	void *data;
};

static struct devres_action devres_stack[32];
static unsigned int devres_count;
static int live_allocs;

static void devres_push(void (*release)(void *), void *data)
{
	assert(devres_count < 32);
	devres_stack[devres_count].release = release;
	devres_stack[devres_count].data = data;
	devres_count++;
}

static void devres_free_mem(void *p)
{
	assert(live_allocs > 0);
	live_allocs--;
	free(p);
}

static void devres_release_all(void)
{
	while (devres_count > 0) {
		struct devres_action act = devres_stack[--devres_count];

		act.release(act.data);
	}
}

static __attribute__((unused)) void *devm_kcalloc(struct device *dev, size_t n, size_t size, int gfp)
{
	void *p;

	(void)dev;
	(void)gfp;
	p = calloc(n, size);
	if (p) {
		live_allocs++;
		devres_push(devres_free_mem, p);
	}
	return p;
}
#define devm_kzalloc_objs(dev, obj, n) devm_kcalloc(dev, n, sizeof(obj), 0)

static __attribute__((unused)) void *kmalloc_array(size_t n, size_t size, int gfp)
{
	(void)gfp;
	return malloc(n * size);
}

#define kmalloc_objs(var, count) calloc((count), sizeof(var))
#define kfree(p) free(p)

static int mock_irqs[7];
static int mock_fail_irq_idx = -1;
static int mock_add_data_ret;
static unsigned int added_parents[7];
static void *added_parent_data[7];
static unsigned int added_count;
static unsigned int removed_parents[7];
static unsigned int removed_count;

static int platform_get_irq(struct platform_device *pdev, unsigned int num)
{
	(void)pdev;
	if ((int)num == mock_fail_irq_idx)
		return -ENXIO;
	return mock_irqs[num];
}

/* Mirrors gpiochip_irqchip_remove() in drivers/gpio/gpiolib.c. */
static void devm_gpiochip_remove_cb(void *data)
{
	struct gpio_chip *gc = data;
	struct gpio_irq_chip *girq = &gc->irq;
	unsigned int i;

	if (girq->chip && girq->parent_handler) {
		for (i = 0; i < girq->num_parents; i++) {
			assert(removed_count < 7);
			removed_parents[removed_count++] = girq->parents[i];
		}
	}
}

/* Mirrors gpiochip_add_irqchip() + devm_gpiochip_add_data(). */
static int devm_gpiochip_add_data(struct device *dev, struct gpio_chip *gc,
				  void *data)
{
	struct gpio_irq_chip *girq = &gc->irq;
	unsigned int i;

	(void)dev;
	(void)data;
	if (mock_add_data_ret)
		return mock_add_data_ret;

	if (girq->parent_handler) {
		for (i = 0; i < girq->num_parents; i++) {
			assert(girq->per_parent_data);
			assert(girq->parent_handler_data_array != NULL);
			added_parents[added_count] = girq->parents[i];
			added_parent_data[added_count] =
				girq->parent_handler_data_array[i];
			added_count++;
		}
	}
	devres_push(devm_gpiochip_remove_cb, gc);
	return 0;
}
'''
    tests = r'''
static void reset_mocks(void)
{
	devres_count = 0;
	live_allocs = 0;
	mock_fail_irq_idx = -1;
	mock_add_data_ret = 0;
	added_count = 0;
	removed_count = 0;
	memset(added_parents, 0, sizeof(added_parents));
	memset(added_parent_data, 0, sizeof(added_parent_data));
	memset(removed_parents, 0, sizeof(removed_parents));
}

int main(void)
{
	struct platform_device pdev = { .dev = { .name = "23c100000.pinctrl" } };
	struct apple_gpio_pinctrl pctl;
	unsigned int i;

	/* 1. Multi-parent controller (7 IRQ groups, matching J313 AP GPIO). */
	reset_mocks();
	memset(&pctl, 0, sizeof(pctl));
	pctl.dev = &pdev.dev;
	pctl.pinctrl_desc.npins = 212;
	pctl.gpio_chip.irq.num_parents = 7;
	for (i = 0; i < 7; i++)
		mock_irqs[i] = 190 + (int)i;
	assert(apple_gpio_register(&pctl) == 0);
	assert(added_count == 7);
	for (i = 0; i < 7; i++) {
		assert(added_parents[i] == 190 + i);
		assert(added_parent_data[i] == &pctl.irqgrps[i]);
		/* Parents array remains live after registration returns. */
		assert(pctl.gpio_chip.irq.parents[i] == 190 + i);
		assert(pctl.gpio_chip.irq.parent_handler_data_array[i] ==
		       &pctl.irqgrps[i]);
	}
	/* LIFO remove runs gpiochip_irqchip_remove() before freeing girq->parents. */
	devres_release_all();
	assert(removed_count == 7);
	for (i = 0; i < 7; i++)
		assert(removed_parents[i] == 190 + i);
	assert(live_allocs == 0);

	/* 2. Single-parent controller: gpiochip_irq_map() reads girq->parents[0]. */
	reset_mocks();
	memset(&pctl, 0, sizeof(pctl));
	pctl.dev = &pdev.dev;
	pctl.pinctrl_desc.npins = 16;
	pctl.gpio_chip.irq.num_parents = 1;
	mock_irqs[0] = 330;
	assert(apple_gpio_register(&pctl) == 0);
	assert(pctl.gpio_chip.irq.parents[0] == 330);
	devres_release_all();
	assert(removed_count == 1 && removed_parents[0] == 330);
	assert(live_allocs == 0);

	/* 3. Mid-loop platform_get_irq() failure unwinds cleanly with no leaks. */
	reset_mocks();
	memset(&pctl, 0, sizeof(pctl));
	pctl.dev = &pdev.dev;
	pctl.pinctrl_desc.npins = 23;
	pctl.gpio_chip.irq.num_parents = 4;
	mock_fail_irq_idx = 2;
	assert(apple_gpio_register(&pctl) == -ENXIO);
	devres_release_all();
	assert(removed_count == 0);
	assert(live_allocs == 0);

	/* 4. devm_gpiochip_add_data() failure unwinds cleanly with no leaks. */
	reset_mocks();
	memset(&pctl, 0, sizeof(pctl));
	pctl.dev = &pdev.dev;
	pctl.pinctrl_desc.npins = 23;
	pctl.gpio_chip.irq.num_parents = 2;
	mock_irqs[0] = 330;
	mock_irqs[1] = 331;
	mock_add_data_ret = -EINVAL;
	assert(apple_gpio_register(&pctl) == -EINVAL);
	devres_release_all();
	assert(removed_count == 0);
	assert(live_allocs == 0);

	/* 5. Controller without interrupt-controller (num_parents == 0). */
	reset_mocks();
	memset(&pctl, 0, sizeof(pctl));
	pctl.dev = &pdev.dev;
	pctl.pinctrl_desc.npins = 16;
	assert(apple_gpio_register(&pctl) == 0);
	assert(pctl.gpio_chip.irq.parents == NULL);
	devres_release_all();
	assert(removed_count == 0 && live_allocs == 0);

	puts("pinctrl-apple-gpio: all 5 girq->parents lifetime checks passed");
	return 0;
}
'''
    cc = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory() as tmp:
        cfile = Path(tmp) / "test.c"
        exe = Path(tmp) / "test"
        cfile.write_text(harness + function(source, "apple_gpio_register") + tests)
        subprocess.run(
            cc + ["-std=gnu11", "-Wall", "-Wextra", "-Wno-sign-compare", "-Werror",
                  "-fsanitize=address,undefined", "-g", str(cfile), "-o", str(exe)],
            check=True,
        )
        return subprocess.run([str(exe)], capture_output=True, text=True)


def main():
    root = Path(__file__).resolve().parents[5]
    path = root / "drivers/pinctrl/pinctrl-apple-gpio.c"
    if not path.exists():
        print("# SKIP: requires the matching kernel source tree")
        return 4
    res = run_source(path.read_text())
    if res.stdout:
        print(res.stdout, end="")
    if res.stderr:
        print(res.stderr, end="")
    return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
