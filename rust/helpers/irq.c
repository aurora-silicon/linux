// SPDX-License-Identifier: GPL-2.0

#include <linux/interrupt.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>

__rust_helper int rust_helper_request_irq(unsigned int irq,
					  irq_handler_t handler,
					  unsigned long flags, const char *name,
					  void *dev)
{
	return request_irq(irq, handler, flags, name, dev);
}

__rust_helper void
rust_helper_init_irq_work_hard(struct irq_work *work,
			       void (*func)(struct irq_work *))
{
	*work = IRQ_WORK_INIT_HARD(func);
}

__rust_helper bool rust_helper_in_hardirq(void)
{
	return in_hardirq() != 0;
}

__rust_helper void rust_helper_init_irq_work(struct irq_work *work,
					     void (*func)(struct irq_work *))
{
	init_irq_work(work, func);
}
