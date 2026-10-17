// SPDX-License-Identifier: GPL-2.0-only
/*
 * Allwinner A100/A133 GPU power domain driver.
 *
 * The A100 family has a small PPU (power policy unit) in the R domain that
 * switches the two power islands of the PowerVR GPU: domain A (host/firmware
 * side) and domain B (the 3D core). Linux powers both on and off through the
 * genpd callbacks. While the GPU runs, its firmware asks to gate domain B when
 * idle and to ungate it again; the PPU raises an interrupt for every request,
 * the driver switches the island and acknowledges it.
 *
 * Based on the Allwinner BSP driver (drivers/soc/sunxi/pm_domains.c, 4.9),
 * Copyright (C) 2019 Allwinner Technology, Inc.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/reset.h>
#include <linux/spinlock.h>

#define GPU_RSTN_REG		0x00
#define GPU_CLK_GATE_REG	0x04
#define GPU_POWEROFF_GATE_REG	0x08
#define GPU_ISO_A			BIT(0)
#define GPU_ISO_B			BIT(1)
#define GPU_PSWON_REG		0x0c
#define GPU_PSWOFF_REG		0x10
#define GPU_PDA_OFF			GENMASK(7, 0)
#define GPU_PDB_OFF			GENMASK(23, 16)
#define GPU_PD_STAT_REG		0x20
#define GPU_PD_STAT_MASK		GENMASK(1, 0)
#define GPU_PD_STAT_3D			0x0
#define GPU_PD_STAT_HOST		0x1
#define GPU_PD_STAT_ALLOFF		0x2
#define PPU_CFG_REG		0x24
#define PPU_POWER_CTRL_MODE_SW		0x1
#define PPU_POWER_ON_COMPLETE		BIT(4)
#define PPU_STAT_REG		0x28
#define PPU_GPU_POWER_REQ		BIT(0)
#define PPU_GPU_REQ_MASK		GENMASK(18, 16)
#define PPU_GPU_REQ_3D_TO_HOST		0x2
#define PPU_GPU_REQ_HOST_TO_3D		0x4
#define PPU_IRQ_MASK_REG	0x2c

struct sun50i_a100_gpu_ppu {
	struct generic_pm_domain	genpd;
	void __iomem			*base;
	spinlock_t			lock;
};

#define to_ppu(gpd) container_of(gpd, struct sun50i_a100_gpu_ppu, genpd)

static void ppu_update(struct sun50i_a100_gpu_ppu *ppu, u32 reg, u32 mask, bool set)
{
	u32 val = readl(ppu->base + reg);

	writel(set ? val | mask : val & ~mask, ppu->base + reg);
}

static void ppu_pwra_on(struct sun50i_a100_gpu_ppu *ppu)
{
	int i;

	/* Close the domain A power switches one by one to limit inrush. */
	for (i = 0; i < 8; i++) {
		writel(BIT(i), ppu->base + GPU_PSWON_REG);
		udelay(1);
	}
}

static void ppu_pwrb_on(struct sun50i_a100_gpu_ppu *ppu)
{
	/* The switch order and delays of domain B are the BSP's. */
	static const struct { u8 bit, us; } seq[] = {
		{ 23, 10 }, { 18, 10 }, { 16, 5 }, { 19, 5 },
		{ 20, 5 }, { 21, 5 }, { 22, 5 }, { 17, 5 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(seq); i++) {
		writel(BIT(seq[i].bit), ppu->base + GPU_PSWON_REG);
		udelay(seq[i].us);
	}
}

static void ppu_domain_b(struct sun50i_a100_gpu_ppu *ppu, bool on)
{
	if (on) {
		ppu_pwrb_on(ppu);
		ppu_update(ppu, GPU_POWEROFF_GATE_REG, GPU_ISO_B, false);
		writel(GPU_PD_STAT_3D, ppu->base + GPU_PD_STAT_REG);
	} else {
		ppu_update(ppu, GPU_POWEROFF_GATE_REG, GPU_ISO_B, true);
		writel(GPU_PDB_OFF, ppu->base + GPU_PSWOFF_REG);
		writel(GPU_PD_STAT_HOST, ppu->base + GPU_PD_STAT_REG);
	}
}

static irqreturn_t sun50i_a100_gpu_ppu_irq(int irq, void *data)
{
	struct sun50i_a100_gpu_ppu *ppu = data;
	u32 stat = readl(ppu->base + PPU_STAT_REG);

	if (!(stat & PPU_GPU_POWER_REQ))
		return IRQ_NONE;

	spin_lock(&ppu->lock);
	switch (FIELD_GET(PPU_GPU_REQ_MASK, stat)) {
	case PPU_GPU_REQ_3D_TO_HOST:
		ppu_domain_b(ppu, false);
		break;
	case PPU_GPU_REQ_HOST_TO_3D:
		ppu_domain_b(ppu, true);
		break;
	}
	/* Clear the request, then tell the GPU the transition is done. */
	writel(PPU_GPU_POWER_REQ, ppu->base + PPU_STAT_REG);
	ppu_update(ppu, PPU_CFG_REG, PPU_POWER_ON_COMPLETE, true);
	spin_unlock(&ppu->lock);

	return IRQ_HANDLED;
}

static int sun50i_a100_gpu_ppu_power_on(struct generic_pm_domain *genpd)
{
	struct sun50i_a100_gpu_ppu *ppu = to_ppu(genpd);
	unsigned long flags;

	spin_lock_irqsave(&ppu->lock, flags);
	ppu_pwra_on(ppu);
	writel(1, ppu->base + GPU_CLK_GATE_REG);
	udelay(1);
	ppu_update(ppu, GPU_POWEROFF_GATE_REG, GPU_ISO_A, false);
	ppu_pwrb_on(ppu);
	ppu_update(ppu, GPU_POWEROFF_GATE_REG, GPU_ISO_B, false);
	udelay(1);
	writel(1, ppu->base + GPU_RSTN_REG);
	udelay(10);
	writel(GPU_PD_STAT_3D, ppu->base + GPU_PD_STAT_REG);
	writel(PPU_GPU_POWER_REQ, ppu->base + PPU_STAT_REG);
	writel(1, ppu->base + PPU_IRQ_MASK_REG);
	spin_unlock_irqrestore(&ppu->lock, flags);

	return 0;
}

static int sun50i_a100_gpu_ppu_power_off(struct generic_pm_domain *genpd)
{
	struct sun50i_a100_gpu_ppu *ppu = to_ppu(genpd);
	unsigned long flags;

	spin_lock_irqsave(&ppu->lock, flags);
	ppu_update(ppu, GPU_POWEROFF_GATE_REG, GPU_ISO_A | GPU_ISO_B, true);
	writel(0, ppu->base + GPU_CLK_GATE_REG);
	udelay(2);
	writel(0, ppu->base + GPU_RSTN_REG);
	writel(GPU_PDB_OFF, ppu->base + GPU_PSWOFF_REG);
	writel(GPU_PDA_OFF, ppu->base + GPU_PSWOFF_REG);
	writel(GPU_PD_STAT_ALLOFF, ppu->base + GPU_PD_STAT_REG);
	writel(PPU_GPU_POWER_REQ, ppu->base + PPU_STAT_REG);
	writel(0, ppu->base + PPU_IRQ_MASK_REG);
	spin_unlock_irqrestore(&ppu->lock, flags);

	return 0;
}

static int sun50i_a100_gpu_ppu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun50i_a100_gpu_ppu *ppu;
	struct reset_control *rst;
	struct clk *clk;
	int irq, ret;

	ppu = devm_kzalloc(dev, sizeof(*ppu), GFP_KERNEL);
	if (!ppu)
		return -ENOMEM;
	spin_lock_init(&ppu->lock);

	ppu->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ppu->base))
		return PTR_ERR(ppu->base);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to get clock\n");

	rst = devm_reset_control_get_exclusive_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "failed to get reset\n");

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/*
	 * A kernel started with kexec finds the GPU powered and running the
	 * previous kernel's firmware; starting new firmware on it hangs the
	 * system. Power it off so that the first power-on resets the GPU.
	 */
	if ((readl(ppu->base + GPU_PD_STAT_REG) & GPU_PD_STAT_MASK) != GPU_PD_STAT_ALLOFF) {
		dev_info(dev, "GPU left powered, powering it off\n");
		sun50i_a100_gpu_ppu_power_off(&ppu->genpd);
	}

	writel(PPU_POWER_CTRL_MODE_SW, ppu->base + PPU_CFG_REG);
	writel(PPU_GPU_POWER_REQ, ppu->base + PPU_STAT_REG);

	ret = devm_request_irq(dev, irq, sun50i_a100_gpu_ppu_irq, 0,
			       dev_name(dev), ppu);
	if (ret)
		return ret;

	ppu->genpd.name = "gpu";
	ppu->genpd.power_on = sun50i_a100_gpu_ppu_power_on;
	ppu->genpd.power_off = sun50i_a100_gpu_ppu_power_off;
	ret = pm_genpd_init(&ppu->genpd, NULL, true);
	if (ret)
		return ret;

	ret = of_genpd_add_provider_simple(dev->of_node, &ppu->genpd);
	if (ret) {
		pm_genpd_remove(&ppu->genpd);
		return ret;
	}

	return 0;
}

static const struct of_device_id sun50i_a100_gpu_ppu_of_match[] = {
	{ .compatible = "allwinner,sun50i-a100-gpu-ppu" },
	{ }
};
MODULE_DEVICE_TABLE(of, sun50i_a100_gpu_ppu_of_match);

static struct platform_driver sun50i_a100_gpu_ppu_driver = {
	.probe	= sun50i_a100_gpu_ppu_probe,
	.driver	= {
		.name			= "sun50i-a100-gpu-ppu",
		.of_match_table		= sun50i_a100_gpu_ppu_of_match,
		/* Power domains cannot be removed while they are in use. */
		.suppress_bind_attrs	= true,
	},
};
module_platform_driver(sun50i_a100_gpu_ppu_driver);

MODULE_DESCRIPTION("Allwinner A100/A133 GPU power domain driver");
MODULE_LICENSE("GPL");
