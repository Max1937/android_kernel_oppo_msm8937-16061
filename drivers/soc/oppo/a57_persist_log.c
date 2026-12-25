// SPDX-License-Identifier: GPL-2.0-only
/*
 * A57 persistent boot log: writes the kernel log to a reserved 4 MiB region
 * at boot partition offset 0x3C00000 (60 MiB), so TWRP can read it after a
 * failed 7.3 boot even when pstore/ramoops is cleared by TWRP's own kernel.
 *
 * Layout (little-endian):
 *   magic "A57LOG01" (8 bytes), seq (u32), len (u32), then raw log bytes.
 * Written on every kmsg_dump (panic/oops/emerg/reboot) and every 5 seconds
 * from a late workqueue so even a hang without panic leaves a trace.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/kmsg_dump.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/printk.h>

#define A57_LOG_MAGIC "A57LOG01"
#define A57_LOG_OFF   (60ULL * 1024 * 1024)
#define A57_LOG_SIZE  (4ULL * 1024 * 1024)
#define A57_LOG_HDR   16
#define A57_LOG_MAX   (A57_LOG_SIZE - A57_LOG_HDR)

static DEFINE_SPINLOCK(a57_log_lock);
static void __iomem *a57_log_base;
static u32 a57_log_seq;
static struct delayed_work a57_log_work;
static bool a57_log_ready;

static void a57_log_write(const char *buf, size_t len, bool force)
{
	unsigned long flags;
	size_t pos = 0;
	u32 seq;

	if (!a57_log_base || !len)
		return;
	if (len > A57_LOG_MAX)
		len = A57_LOG_MAX;
	spin_lock_irqsave(&a57_log_lock, flags);
	seq = ++a57_log_seq;
	memcpy_toio(a57_log_base, A57_LOG_MAGIC, 8);
	__raw_writel(seq, a57_log_base + 8);
	__raw_writel((u32)len, a57_log_base + 12);
	while (pos < len) {
		/* 4-byte aligned chunk copy */
		size_t chunk = min_t(size_t, len - pos, 1024);
		memcpy_toio(a57_log_base + A57_LOG_HDR + pos, buf + pos, chunk);
		pos += chunk;
	}
	/* barrier so a reset right after write sees complete data */
	mb();
	spin_unlock_irqrestore(&a57_log_lock, flags);
	if (force)
		pr_info("a57_persist_log: wrote %zu bytes (seq %u)\n", len, seq);
}

static void a57_log_dump(struct kmsg_dumper *dumper,
			 struct kmsg_dump_detail *detail)
{
	static char buf[256 * 1024];
	size_t len = 0, line_len;
	struct kmsg_dump_iter iter;

	if (!a57_log_base)
		return;
	kmsg_dump_rewind(&iter);
	while (len < sizeof(buf) &&
	       kmsg_dump_get_line(&iter, true, buf + len, sizeof(buf) - len, &line_len)) {
		len += line_len;
	}
	a57_log_write(buf, len, true);
}

static struct kmsg_dumper a57_log_dumper = {
	.dump = a57_log_dump,
};

static void a57_log_timer(struct work_struct *work)
{
	static char buf[256 * 1024];
	size_t len = 0;
	struct kmsg_dump_iter iter;
	size_t line_len;

	if (!a57_log_ready)
		return;
	kmsg_dump_rewind(&iter);
	while (len < sizeof(buf) &&
	       kmsg_dump_get_line(&iter, true, buf + len, sizeof(buf) - len, &line_len))
		len += line_len;
	a57_log_write(buf, len, false);
	schedule_delayed_work(&a57_log_work, msecs_to_jiffies(5000));
}

static int __init a57_persist_log_init(void)
{
	struct device_node *np;
	struct resource res;
	int ret;

	np = of_find_node_by_path("/soc/a57-persist-log");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ret;
	a57_log_base = ioremap(res.start, resource_size(&res));
	if (!a57_log_base)
		return -ENOMEM;
	pr_info("a57_persist_log: region %pa..%pa\n", &res.start, &res.end);
	ret = kmsg_dump_register(&a57_log_dumper);
	if (ret) {
		iounmap(a57_log_base);
		a57_log_base = NULL;
		return ret;
	}
	a57_log_ready = true;
	INIT_DELAYED_WORK(&a57_log_work, a57_log_timer);
	schedule_delayed_work(&a57_log_work, msecs_to_jiffies(3000));
	return 0;
}
late_initcall(a57_persist_log_init);
MODULE_LICENSE("GPL");
