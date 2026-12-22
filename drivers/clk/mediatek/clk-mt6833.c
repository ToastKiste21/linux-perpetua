// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6833 APMIXEDSYS, TOPCKGEN and INFRACFG_AO clock drivers
 *
 * Copyright (c) 2020 MediaTek Inc.
 *
 * The register layout comes from clk-mt6833.c in MediaTek's Linux 4.14
 * kernel for MT6833. Only the clocks that MT6833 boards use so far are
 * registered; a clock that is not registered is left as the bootloader set
 * it up.
 */

#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/units.h>

#include <dt-bindings/clock/mediatek,mt6833-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"
#include "clk-mux.h"
#include "clk-pll.h"

#define MT6833_PLL_FMAX		(3800UL * MHZ)
#define MT6833_PLL_FMIN		(1500UL * MHZ)
#define MT6833_INTEGER_BITS	8

#define PLL(_id, _name, _reg, _pwr_reg, _flags, _rst_bar_mask,		\
	    _pd_reg, _pd_shift, _pcw_reg, _en_reg, _pll_en_bit) {	\
		.id = _id,						\
		.name = _name,						\
		.reg = _reg,						\
		.pwr_reg = _pwr_reg,					\
		.flags = _flags,					\
		.rst_bar_mask = _rst_bar_mask,				\
		.fmax = MT6833_PLL_FMAX,				\
		.fmin = MT6833_PLL_FMIN,				\
		.pcwbits = 22,						\
		.pcwibits = MT6833_INTEGER_BITS,			\
		.pd_reg = _pd_reg,					\
		.pd_shift = _pd_shift,					\
		.pcw_reg = _pcw_reg,					\
		.en_reg = _en_reg,					\
		.pll_en_bit = _pll_en_bit,				\
	}

/*
 * mainpll clocks the buses and is always on, as in MediaTek's driver. univpll
 * also feeds blocks that are not described yet, so it is kept on as well.
 */
static const struct mtk_pll_data mt6833_plls[] = {
	PLL(CLK_APMIXED_MAINPLL, "mainpll", 0x0340, 0x034c,
	    HAVE_RST_BAR | PLL_AO, BIT(23), 0x0344, 24, 0x0344, 0, 0),
	PLL(CLK_APMIXED_UNIVPLL, "univpll", 0x0308, 0x0314,
	    HAVE_RST_BAR | PLL_AO, BIT(23), 0x030c, 24, 0x030c, 0, 0),
	PLL(CLK_APMIXED_MSDCPLL, "msdcpll", 0x0350, 0x035c,
	    0, 0, 0x0354, 24, 0x0354, 0, 0),
	PLL(CLK_APMIXED_USBPLL, "usbpll", 0x03c4, 0x03cc,
	    0, 0, 0x03c4, 24, 0x03c4, 0x03cc, 2),
};

static int clk_mt6833_apmixed_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *clk_data;
	struct device *dev = &pdev->dev;
	int ret;

	clk_data = mtk_alloc_clk_data(CLK_APMIXED_NR_CLK);
	if (!clk_data)
		return -ENOMEM;

	ret = mtk_clk_register_plls(dev, mt6833_plls, ARRAY_SIZE(mt6833_plls),
				    clk_data);
	if (ret)
		goto err_free;

	ret = of_clk_add_hw_provider(dev->of_node, of_clk_hw_onecell_get,
				     clk_data);
	if (ret)
		goto err_unregister;

	platform_set_drvdata(pdev, clk_data);
	return 0;

err_unregister:
	mtk_clk_unregister_plls(mt6833_plls, ARRAY_SIZE(mt6833_plls), clk_data);
err_free:
	mtk_free_clk_data(clk_data);
	return ret;
}

static void clk_mt6833_apmixed_remove(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *clk_data = platform_get_drvdata(pdev);

	of_clk_del_provider(pdev->dev.of_node);
	mtk_clk_unregister_plls(mt6833_plls, ARRAY_SIZE(mt6833_plls), clk_data);
	mtk_free_clk_data(clk_data);
}

static DEFINE_SPINLOCK(mt6833_clk_lock);

static const struct mtk_fixed_factor mt6833_top_divs[] = {
	FACTOR(CLK_TOP_MAINPLL_D4_D4, "mainpll_d4_d4", "mainpll", 1, 16),
	FACTOR(CLK_TOP_MAINPLL_D4_D8, "mainpll_d4_d8", "mainpll", 1, 32),
	FACTOR(CLK_TOP_MAINPLL_D5_D2, "mainpll_d5_d2", "mainpll", 1, 10),
	FACTOR(CLK_TOP_MAINPLL_D6_D2, "mainpll_d6_d2", "mainpll", 1, 12),
	FACTOR(CLK_TOP_UNIVPLL_D4_D4, "univpll_d4_d4", "univpll", 1, 16),
	FACTOR(CLK_TOP_UNIVPLL_D5_D2, "univpll_d5_d2", "univpll", 1, 10),
	FACTOR(CLK_TOP_UNIVPLL_D5_D4, "univpll_d5_d4", "univpll", 1, 20),
	FACTOR(CLK_TOP_UNIVPLL_D6_D4, "univpll_d6_d4", "univpll", 1, 24),
	FACTOR(CLK_TOP_UNIVPLL_D6_D8, "univpll_d6_d8", "univpll", 1, 48),
	FACTOR(CLK_TOP_MSDCPLL_D2, "msdcpll_d2", "msdcpll", 1, 2),
};

static const char * const uart_parents[] = {
	"clk26m",
	"univpll_d6_d8"
};

static const char * const usb_top_parents[] = {
	"clk26m",
	"univpll_d5_d4",
	"univpll_d6_d4",
	"univpll_d5_d2"
};

static const char * const ufs_parents[] = {
	"clk26m",
	"mainpll_d4_d4",
	"mainpll_d4_d8",
	"univpll_d4_d4",
	"mainpll_d6_d2",
	"mainpll_d5_d2",
	"msdcpll_d2"
};

static const struct mtk_mux mt6833_top_muxes[] = {
	/* CLK_CFG_6 */
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UART_SEL, "uart_sel", uart_parents,
			     0x0070, 0x0074, 0x0078, 8, 1, 15, 0x0004, 25),
	/* CLK_CFG_9 */
	MUX_GATE_CLR_SET_UPD(CLK_TOP_USB_TOP_SEL, "usb_top_sel", usb_top_parents,
			     0x00a0, 0x00a4, 0x00a8, 24, 2, 31, 0x0008, 8),
	/* CLK_CFG_12 */
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UFS_SEL, "ufs_sel", ufs_parents,
			     0x00d0, 0x00d4, 0x00d8, 24, 3, 31, 0x0008, 20),
};

static const struct mtk_clk_desc mt6833_topck_desc = {
	.factor_clks = mt6833_top_divs,
	.num_factor_clks = ARRAY_SIZE(mt6833_top_divs),
	.mux_clks = mt6833_top_muxes,
	.num_mux_clks = ARRAY_SIZE(mt6833_top_muxes),
	.clk_lock = &mt6833_clk_lock,
};

static const struct mtk_gate_regs mt6833_infra0_cg_regs = {
	.set_ofs = 0x80,
	.clr_ofs = 0x84,
	.sta_ofs = 0x90,
};

static const struct mtk_gate_regs mt6833_infra2_cg_regs = {
	.set_ofs = 0xa4,
	.clr_ofs = 0xa8,
	.sta_ofs = 0xac,
};

#define GATE_INFRA0(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &mt6833_infra0_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

#define GATE_INFRA2(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &mt6833_infra2_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate mt6833_infra_clks[] = {
	GATE_INFRA0(CLK_INFRA_UART0, "infra_uart0", "uart_sel", 22),
	GATE_INFRA2(CLK_INFRA_SSUSB, "infra_ssusb", "usb_top_sel", 1),
	GATE_INFRA2(CLK_INFRA_UFS, "infra_ufs", "ufs_sel", 28),
};

static const struct mtk_clk_desc mt6833_infra_desc = {
	.clks = mt6833_infra_clks,
	.num_clks = ARRAY_SIZE(mt6833_infra_clks),
};

static const struct of_device_id of_match_clk_mt6833_apmixed[] = {
	{ .compatible = "mediatek,mt6833-apmixedsys" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6833_apmixed);

static struct platform_driver clk_mt6833_apmixed_drv = {
	.probe = clk_mt6833_apmixed_probe,
	.remove = clk_mt6833_apmixed_remove,
	.driver = {
		.name = "clk-mt6833-apmixed",
		.of_match_table = of_match_clk_mt6833_apmixed,
	},
};

static const struct of_device_id of_match_clk_mt6833[] = {
	{ .compatible = "mediatek,mt6833-infracfg-ao", .data = &mt6833_infra_desc },
	{ .compatible = "mediatek,mt6833-topckgen", .data = &mt6833_topck_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6833);

static struct platform_driver clk_mt6833_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6833",
		.of_match_table = of_match_clk_mt6833,
	},
};

static struct platform_driver * const clk_mt6833_drivers[] = {
	&clk_mt6833_apmixed_drv,
	&clk_mt6833_drv,
};

static int __init clk_mt6833_init(void)
{
	return platform_register_drivers(clk_mt6833_drivers,
					 ARRAY_SIZE(clk_mt6833_drivers));
}
subsys_initcall(clk_mt6833_init);

static void __exit clk_mt6833_exit(void)
{
	platform_unregister_drivers(clk_mt6833_drivers,
				    ARRAY_SIZE(clk_mt6833_drivers));
}
module_exit(clk_mt6833_exit);

MODULE_DESCRIPTION("MediaTek MT6833 clock drivers");
MODULE_LICENSE("GPL");
