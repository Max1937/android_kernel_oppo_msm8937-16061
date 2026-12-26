// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO A57 (16061) 4.19-style framebuffer console.
 *
 * 4.19 的 mdss_fb.c 直接接管 bootloader 留下的 0x90001000 连续显存
 * (720x1280x3, r8g8b8)，并且通过 power-domains(MDSS_GDSC) 与
 * clocks(MDSS AHB/AXI/VSYNC/MDP/BYTE0/PCLK0/ESC0) 把 MDSS 保持在线，
 * register_framebuffer() 后 fbcon 把 console=tty0 的 printk 画在第一屏。
 *
 * 7.3 主线删掉了 mdss_fb，本驱动以 platform_driver 绑定
 * /chosen/framebuffer@90001000，持住同一组时钟和电源域，然后注册 fb0，
 * 走与 4.19 完全相同的显示路径。不碰 DRM/面板初始化。
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/of_clk.h>
#include <linux/pm_runtime.h>
#include <linux/platform_device.h>
#include <linux/string.h>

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
	/* 4.19 mdss_fb 的修复：不要关硬件，背光保持 bootloader 状态 */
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

static int a57_fb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fb_info *info;
	int ret, i, nclks;

	/* 保持 MDSS_GDSC 电源域开启（与 4.19 mdss_fb footswitch_ctrl(true) 等价） */
	pm_runtime_enable(dev);
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		dev_warn(dev, "a57_fb: pm_runtime_get_sync failed %d\n", ret);

	/* 持住 DTSI 里列出的 7 条 MDSS 时钟，防止 clk_disable_unused 关掉显示 */
	nclks = of_clk_get_parent_count(dev->of_node);
	for (i = 0; i < nclks; i++) {
		struct clk *clk = of_clk_get(dev->of_node, i);
		if (IS_ERR(clk)) {
			dev_warn(dev, "a57_fb: clock %d not found: %ld\n", i, PTR_ERR(clk));
			continue;
		}
		ret = clk_prepare_enable(clk);
		if (ret)
			dev_warn(dev, "a57_fb: clock %d enable failed %d\n", i, ret);
		else
			dev_info(dev, "a57_fb: clock %d enabled\n", i);
	}

	a57_fb_vaddr = devm_ioremap(dev, A57_FB_PHYS, A57_FB_SIZE);
	if (!a57_fb_vaddr) {
		dev_err(dev, "a57_fb: ioremap 0x%llx failed\n", A57_FB_PHYS);
		return -ENOMEM;
	}

	info = framebuffer_alloc(sizeof(u32) * 16, dev);
	if (!info)
		return -ENOMEM;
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
	info->var.vmode = FB_VMODE_NONINTERLACED;
	info->var.rotate = 0;

	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.line_length = A57_FB_STRIDE;
	info->fix.accel = FB_ACCEL_NONE;
	info->fix.smem_start = A57_FB_PHYS;
	info->fix.smem_len = A57_FB_SIZE;
	info->screen_base = (char __iomem *)a57_fb_vaddr;
	info->screen_size = A57_FB_SIZE;
	strscpy(info->fix.id, "a57-boot-fb", sizeof(info->fix.id));

	ret = register_framebuffer(info);
	if (ret) {
		dev_err(dev, "a57_fb: register_framebuffer failed %d\n", ret);
		framebuffer_release(info);
		return ret;
	}
	a57_fb_info = info;
	/* 显存探针：不经过 fbcon，直接写像素，验证 MDSS/DSI 是否仍在刷新 */
	memset_io(a57_fb_vaddr, 0x20, A57_FB_SIZE);
	{
		int y;
		for (y = 0; y < 80; y++)
			memset_io(a57_fb_vaddr + (y * A57_FB_STRIDE), 0xe0, A57_FB_STRIDE);
	}
	dev_info(dev, "a57_fb: registered %dx%d@%d bootloader framebuffer at 0x%llx (color probe written)\n",
		A57_FB_WIDTH, A57_FB_HEIGHT, info->var.bits_per_pixel, A57_FB_PHYS);
	return 0;
}

static const struct of_device_id a57_fb_of_match[] = {
	{ .compatible = "simple-framebuffer", },
	{ },
};
MODULE_DEVICE_TABLE(of, a57_fb_of_match);

static struct platform_driver a57_fb_driver = {
	.probe = a57_fb_probe,
	.driver = {
		.name = "a57-boot-fb",
		.of_match_table = a57_fb_of_match,
	},
};

static int __init a57_fb_init(void)
{
	/* arch_initcall 时 platform 总线与 gcc 已就绪，且早于 fbcon 的注册 */
	return platform_driver_register(&a57_fb_driver);
}
arch_initcall(a57_fb_init);
MODULE_LICENSE("GPL");
