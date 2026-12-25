// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO A57 (16061) 4.19-style framebuffer console.
 *
 * 4.19 的 mdss_fb.c 直接接管 bootloader 留下的 0x90001000 连续显存
 * (720x1280x3, r8g8b8)，register_framebuffer() 之后 fbcon 把
 * console=tty0 的 printk 画在第一屏上。7.3 主线删掉了 mdss_fb，
 * 这里用最简 fbdev 走完全相同的路径：不碰时钟/power-domain/DRM，
 * 只 ioremap  bootloader 已经初始化好的显存并注册 fb0。
 *
 * 同时背光由 bootloader 保持打开，因此内核一行日志起就能看见。
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/delay.h>

#define A57_FB_PHYS	0x90001000ULL
#define A57_FB_SIZE	(720 * 1280 * 3)
#define A57_FB_WIDTH	720
#define A57_FB_HEIGHT	1280
#define A57_FB_STRIDE	(720 * 3)

static void __iomem *a57_fb_vaddr;
static struct fb_info *a57_fb_info;

static int a57_fb_setcolreg(unsigned regno, unsigned red, unsigned green,
			    unsigned blue, unsigned transp, struct fb_info *info)
{
	if (regno >= 16)
		return 1;
	red >>= 8; green >>= 8; blue >>= 8; transp >>= 8;
	((u32 *)info->pseudo_palette)[regno] =
		(red << 16) | (green << 8) | blue;
	return 0;
}

static int a57_fb_blank(int blank, struct fb_info *info)
{
	/* 4.19 mdss_fb 的做法：不要关硬件，背光保持 bootloader 的状态 */
	return 0;
}

static const struct fb_ops a57_fb_ops = {
	.owner		= THIS_MODULE,
	.fb_fillrect	= cfb_fillrect,
	.fb_copyarea	= cfb_copyarea,
	.fb_imageblit	= cfb_imageblit,
	.fb_setcolreg	= a57_fb_setcolreg,
	.fb_blank	= a57_fb_blank,
};

static int __init a57_fb_init(void)
{
	struct fb_info *info;
	int ret;

	a57_fb_vaddr = ioremap(A57_FB_PHYS, A57_FB_SIZE);
	if (!a57_fb_vaddr) {
		pr_err("a57_fb: ioremap 0x%llx failed\n", A57_FB_PHYS);
		return -ENOMEM;
	}

	info = framebuffer_alloc(sizeof(u32) * 16, NULL);
	if (!info) {
		iounmap(a57_fb_vaddr);
		return -ENOMEM;
	}
	info->par = NULL;
	info->fbops = &a57_fb_ops;
	info->flags = FBINFO_VIRTFB;
	info->pseudo_palette = (void *)(info + 1);

	info->var.xres = A57_FB_WIDTH;
	info->var.yres = A57_FB_HEIGHT;
	info->var.xres_virtual = A57_FB_WIDTH;
	info->var.yres_virtual = A57_FB_HEIGHT;
	info->var.bits_per_pixel = 24;
	info->var.red.offset   = 16; info->var.red.length   = 8; info->var.red.msb_right   = 0;
	info->var.green.offset = 8;  info->var.green.length = 8; info->var.green.msb_right = 0;
	info->var.blue.offset  = 0;  info->var.blue.length  = 8; info->var.blue.msb_right  = 0;
	info->var.transp.offset = 0; info->var.transp.length = 0; info->var.transp.msb_right = 0;
	info->var.pixclock = 0;
	info->var.left_margin = 0;
	info->var.right_margin = 0;
	info->var.upper_margin = 0;
	info->var.lower_margin = 0;
	info->var.hsync_len = 0;
	info->var.vsync_len = 0;
	info->var.vmode = FB_VMODE_NONINTERLACED;
	info->var.rotate = 0;

	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.xpanstep = 0;
	info->fix.ypanstep = 0;
	info->fix.ywrapstep = 0;
	info->fix.line_length = A57_FB_STRIDE;
	info->fix.accel = FB_ACCEL_NONE;
	info->fix.smem_start = A57_FB_PHYS;
	info->fix.smem_len = A57_FB_SIZE;
	info->screen_base = (char __iomem *)a57_fb_vaddr;
	info->screen_size = A57_FB_SIZE;
	strscpy(info->fix.id, "a57-boot-fb", sizeof(info->fix.id));

	ret = register_framebuffer(info);
	if (ret) {
		pr_err("a57_fb: register_framebuffer failed %d\n", ret);
		framebuffer_release(info);
		iounmap(a57_fb_vaddr);
		return ret;
	}
	a57_fb_info = info;
	pr_info("a57_fb: registered %dx%d@%d bootloader framebuffer at 0x%llx\n",
		A57_FB_WIDTH, A57_FB_HEIGHT, info->var.bits_per_pixel, A57_FB_PHYS);
	return 0;
}
arch_initcall(a57_fb_init);
MODULE_LICENSE("GPL");
