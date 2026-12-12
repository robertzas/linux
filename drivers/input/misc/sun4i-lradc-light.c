// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Allwinner LRADC wired to an ambient light sensor divider instead of keys.
 * Reports the 6-bit channel 0 reading as ABS_MISC through a polled input device.
 */

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/input.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/reset.h>

#define LRADC_CTRL		0x00
#define LRADC_INTC		0x04
#define LRADC_INTS		0x08
#define LRADC_DATA0		0x0c

#define LRADC_HOLD_EN		BIT(6)
#define LRADC_ENABLE		BIT(0)
#define LRADC_DATA_MASK		0x3f

#define LRADC_LIGHT_POLL_MS	250

struct sun4i_lradc_light {
	void __iomem *base;
};

static void sun4i_lradc_light_poll(struct input_dev *input)
{
	struct sun4i_lradc_light *light = input_get_drvdata(input);

	input_report_abs(input, ABS_MISC,
			 readl(light->base + LRADC_DATA0) & LRADC_DATA_MASK);
	input_sync(input);
}

static int sun4i_lradc_light_open(struct input_dev *input)
{
	struct sun4i_lradc_light *light = input_get_drvdata(input);

	writel(0, light->base + LRADC_INTC);
	writel(GENMASK(31, 0), light->base + LRADC_INTS);
	writel(LRADC_HOLD_EN | LRADC_ENABLE, light->base + LRADC_CTRL);
	usleep_range(10000, 12000);
	return 0;
}

static void sun4i_lradc_light_close(struct input_dev *input)
{
	struct sun4i_lradc_light *light = input_get_drvdata(input);

	writel(0, light->base + LRADC_CTRL);
}

static int sun4i_lradc_light_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun4i_lradc_light *light;
	struct reset_control *reset;
	struct input_dev *input;
	struct clk *clk;
	int ret;

	light = devm_kzalloc(dev, sizeof(*light), GFP_KERNEL);
	if (!light)
		return -ENOMEM;

	light->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(light->base))
		return PTR_ERR(light->base);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to get clock\n");

	reset = devm_reset_control_get_exclusive_deasserted(dev, NULL);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "failed to get reset\n");

	writel(0, light->base + LRADC_CTRL);

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = "sun4i-lradc-light";
	input->phys = "sun4i_lradc_light/input0";
	input->id.bustype = BUS_HOST;
	input->open = sun4i_lradc_light_open;
	input->close = sun4i_lradc_light_close;
	input_set_abs_params(input, ABS_MISC, 0, LRADC_DATA_MASK, 0, 0);
	input_set_drvdata(input, light);

	ret = input_setup_polling(input, sun4i_lradc_light_poll);
	if (ret)
		return ret;
	input_set_poll_interval(input, LRADC_LIGHT_POLL_MS);

	return input_register_device(input);
}

static const struct of_device_id sun4i_lradc_light_of_match[] = {
	{ .compatible = "allwinner,sun50i-a100-lradc-light" },
	{ }
};
MODULE_DEVICE_TABLE(of, sun4i_lradc_light_of_match);

static struct platform_driver sun4i_lradc_light_driver = {
	.driver = {
		.name = "sun4i-lradc-light",
		.of_match_table = sun4i_lradc_light_of_match,
	},
	.probe = sun4i_lradc_light_probe,
};
module_platform_driver(sun4i_lradc_light_driver);

MODULE_DESCRIPTION("Allwinner LRADC ambient light sensor input driver");
MODULE_LICENSE("GPL");
