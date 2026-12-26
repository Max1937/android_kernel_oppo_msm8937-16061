// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO A57 (16061) UEFI-style direct framebuffer console.
 *
 * 照搬 Max1937/uefi-on-oppo-a57 的 FrameBufferSerialPortLib.c：
 * 直接往 bootloader/lk2nd 留下的 cont_splash 显存 0x90001000 画 8x16
 * 位图字，不注册 fbdev、不依赖 DRM/simpledrm/fbcon。
 * 显存格式 720x1280 RGB888 (24bpp, stride=720*3)，由 lk2nd 持续刷新。
 *
 * 注册为 earlycon/console，从 start_kernel 第一行就开始上屏；
 * 配 console=tty0 时由这里接管输出，clk_ignore_unused / pd_ignore_unused
 * 保住 MDSS 时钟与 GDSC 不被 7.3 关掉。
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/console.h>
#include <linux/io.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/font.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>

#define A57_FB_PHYS		0x90001000ULL
#define A57_FB_WIDTH		720
#define A57_FB_HEIGHT		1280
#define A57_FB_BPP		3
#define A57_FB_STRIDE		(A57_FB_WIDTH * A57_FB_BPP)
#define A57_FONT_W		8
#define A57_FONT_H		16

static void __iomem *a57_fb_base;
static DEFINE_SPINLOCK(a57_fb_lock);
static int a57_fb_x, a57_fb_y;

static void a57_fb_put_pixel(int x, int y, u8 r, u8 g, u8 b)
{
	u8 __iomem *p = (u8 __iomem *)a57_fb_base + y * A57_FB_STRIDE + x * A57_FB_BPP;
	writeb(b, p);
	writeb(g, p + 1);
	writeb(r, p + 2);
}

static void a57_fb_clear_line(int y)
{
	u8 __iomem *p = (u8 __iomem *)a57_fb_base + y * A57_FB_STRIDE;
	memset_io(p, 0, A57_FB_STRIDE);
}

static void a57_fb_scroll(void)
{
	/* 上滚一行：经临时缓冲逐行拷贝，避免非缓存 IO 直接 memcpy */
	static u8 buf[A57_FB_STRIDE];
	int y;
	for (y = 0; y < A57_FB_HEIGHT - A57_FONT_H; y++) {
		memcpy_fromio(buf, (const void __iomem *)a57_fb_base + (y + A57_FONT_H) * A57_FB_STRIDE,
			      A57_FB_STRIDE);
		memcpy_toio((u8 __iomem *)a57_fb_base + y * A57_FB_STRIDE, buf, A57_FB_STRIDE);
	}
	for (y = A57_FB_HEIGHT - A57_FONT_H; y < A57_FB_HEIGHT; y++)
		a57_fb_clear_line(y);
}

static void a57_fb_draw_char(char c)
{
	const struct font_desc *font = &font_vga_8x16;
	const u8 *glyph;
	int row, col;
	unsigned char ch = (unsigned char)c;

	if (ch < 32 || ch > 126)
		return;
	glyph = font->data + (ch - 32) * A57_FONT_H;

	/* 先清字符格背景 */
	for (row = 0; row < A57_FONT_H; row++) {
		u8 __iomem *p = (u8 __iomem *)a57_fb_base + (a57_fb_y + row) * A57_FB_STRIDE
				+ a57_fb_x * A57_FB_BPP;
		memset_io(p, 0, A57_FONT_W * A57_FB_BPP);
	}
	for (row = 0; row < A57_FONT_H; row++) {
		u8 bits = glyph[row];
		for (col = 0; col < A57_FONT_W; col++) {
			if (bits & (0x80 >> col))
				a57_fb_put_pixel(a57_fb_x + col, a57_fb_y + row, 0xe0, 0xe0, 0xe0);
		}
	}
}

static void a57_fb_write(struct console *con, const char *s, unsigned n)
{
	unsigned long flags;
	unsigned i;

	if (!a57_fb_base)
		return;
	spin_lock_irqsave(&a57_fb_lock, flags);
	for (i = 0; i < n; i++) {
		char c = s[i];
		if (c == '\n') {
			a57_fb_x = 0;
			a57_fb_y += A57_FONT_H;
		} else if (c == '\r') {
			a57_fb_x = 0;
		} else if (c == '\t') {
			a57_fb_x = (a57_fb_x + 8) & ~7;
		} else if (c >= 32) {
			a57_fb_draw_char(c);
			a57_fb_x++;
		}
		if (a57_fb_x >= A57_FB_WIDTH / A57_FONT_W) {
			a57_fb_x = 0;
			a57_fb_y += A57_FONT_H;
		}
		if (a57_fb_y + A57_FONT_H > A57_FB_HEIGHT) {
			a57_fb_scroll();
			a57_fb_y = A57_FB_HEIGHT - A57_FONT_H;
		}
	}
	spin_unlock_irqrestore(&a57_fb_lock, flags);
}

static struct console a57_fb_console = {
	.name		= "a57fb",
	.write		= a57_fb_write,
	.flags		= CON_PRINTBUFFER | CON_ANYTIME,
	.index		= -1,
};

static int __init a57_fb_console_init(void)
{
	a57_fb_base = ioremap(A57_FB_PHYS, A57_FB_WIDTH * A57_FB_HEIGHT * A57_FB_BPP);
	if (!a57_fb_base) {
		pr_err("a57_fbcon: ioremap failed\n");
		return -ENOMEM;
	}
	/* 启动自检：整屏填暗蓝再画 banner，确认显存可写 */
	{
		int y, x;
		for (y = 0; y < A57_FB_HEIGHT; y++) {
			u8 __iomem *p = (u8 __iomem *)a57_fb_base + y * A57_FB_STRIDE;
			for (x = 0; x < A57_FB_WIDTH; x++) {
				writeb(0x60, p);
				writeb(0x10, p + 1);
				writeb(0x00, p + 2);
				p += A57_FB_BPP;
			}
		}
	}
	a57_fb_write(&a57_fb_console,
		"OPPO A57 7.3 direct framebuffer console ready\n", 47);
	register_console(&a57_fb_console);
	pr_info("a57_fbcon: registered UEFI-style direct framebuffer console at 0x%llx\n",
		A57_FB_PHYS);
	return 0;
}
console_initcall(a57_fb_console_init);
MODULE_LICENSE("GPL");

/* ---- sysfs 调试节点：/sys/kernel/a57_fbcon/ ---- */
static ssize_t a57_fb_write_show(struct kobject *kobj, struct kobj_attribute *attr,
				  char *buf)
{
	return sprintf(buf, "phys=0x%llx %dx%d bpp=%d x=%d y=%d ready=%d\n",
		       A57_FB_PHYS, A57_FB_WIDTH, A57_FB_HEIGHT,
		       A57_FB_BPP * 8, a57_fb_x, a57_fb_y, a57_fb_base != NULL);
}

static ssize_t a57_fb_write_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	size_t n = count;
	if (n > 512)
		n = 512;
	a57_fb_write(&a57_fb_console, buf, (unsigned)n);
	return count;
}

static ssize_t a57_fb_color_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	u8 r = 0, g = 0, b = 0;
	unsigned long flags;
	int x, y;

	if (!a57_fb_base)
		return -ENODEV;
	if (!strncmp(buf, "red", 3))
		r = 0xff;
	else if (!strncmp(buf, "green", 5))
		g = 0xff;
	else if (!strncmp(buf, "blue", 4))
		b = 0xff;
	else if (!strncmp(buf, "white", 5))
		r = g = b = 0xff;
	else
		r = g = b = 0;

	spin_lock_irqsave(&a57_fb_lock, flags);
	for (y = 0; y < A57_FB_HEIGHT; y++) {
		u8 __iomem *p = (u8 __iomem *)a57_fb_base + y * A57_FB_STRIDE;
		for (x = 0; x < A57_FB_WIDTH; x++) {
			writeb(b, p);
			writeb(g, p + 1);
			writeb(r, p + 2);
			p += A57_FB_BPP;
		}
	}
	a57_fb_x = 0;
	a57_fb_y = 0;
	spin_unlock_irqrestore(&a57_fb_lock, flags);
	return count;
}

static struct kobject *a57_fb_kobj;
static struct kobj_attribute a57_fb_write_attr =
	__ATTR(write, 0644, a57_fb_write_show, a57_fb_write_store);
static struct kobj_attribute a57_fb_color_attr =
	__ATTR(color, 0200, NULL, a57_fb_color_store);
static struct attribute *a57_fb_attrs[] = {
	&a57_fb_write_attr.attr,
	&a57_fb_color_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(a57_fb);

static int __init a57_fb_sysfs_init(void)
{
	a57_fb_kobj = kobject_create_and_add("a57_fbcon", kernel_kobj);
	if (!a57_fb_kobj)
		return -ENOMEM;
	if (sysfs_create_groups(a57_fb_kobj, a57_fb_groups)) {
		kobject_put(a57_fb_kobj);
		return -ENOMEM;
	}
	pr_info("a57_fbcon: sysfs nodes at /sys/kernel/a57_fbcon/{write,color}\n");
	return 0;
}
late_initcall(a57_fb_sysfs_init);
