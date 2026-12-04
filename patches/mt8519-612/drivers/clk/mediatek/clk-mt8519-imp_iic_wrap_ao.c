// SPDX-License-Identifier: GPL-2.0-only
//
// Copyright (c) 2021 MediaTek Inc.
// Author: Wentao He <wentao.he@mediatek.com>

#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/mt8519-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs imp_iic_wrap_ao_cg_regs = {
	.set_ofs = 0xe00,
	.clr_ofs = 0xe00,
	.sta_ofs = 0xe00,
};

#define GATE_IMP_IIC_WRAP_AO_FLAGS(_id, _name, _parent, _shift, _flags)	\
	GATE_MTK_FLAGS(_id, _name, _parent, &imp_iic_wrap_ao_cg_regs,	\
		       _shift, &mtk_clk_gate_ops_no_setclr, _flags)

/* I2C0..I2C2 (LED controllers, PMIC) are kept on, as on the 5.4 driver. */
static const struct mtk_gate imp_iic_wrap_ao_clks[] = {
	GATE_IMP_IIC_WRAP_AO_FLAGS(CLK_IMP_IIC_WRAP_AO_AP_CLOCK_I2C0_RO,
		"imp_iic_wrap_ao_ap_clock_i2c0_ro", "infra_ao_i2c0_bclk_ck", 0,
		CLK_IS_CRITICAL),
	GATE_IMP_IIC_WRAP_AO_FLAGS(CLK_IMP_IIC_WRAP_AO_AP_CLOCK_I2C1_RO,
		"imp_iic_wrap_ao_ap_clock_i2c1_ro", "infra_ao_i2c0_bclk_ck", 1,
		CLK_IS_CRITICAL),
	GATE_IMP_IIC_WRAP_AO_FLAGS(CLK_IMP_IIC_WRAP_AO_AP_CLOCK_I2C2_RO,
		"imp_iic_wrap_ao_ap_clock_i2c2_ro", "infra_ao_i2c0_bclk_ck", 2,
		CLK_IS_CRITICAL),
};

static const struct mtk_clk_desc imp_iic_wrap_ao_desc = {
	.clks = imp_iic_wrap_ao_clks,
	.num_clks = ARRAY_SIZE(imp_iic_wrap_ao_clks),
};

static const struct of_device_id of_match_clk_mt8519_imp_iic_wrap_ao[] = {
	{
		.compatible = "mediatek,mt8519-imp_iic_wrap_ao",
		.data = &imp_iic_wrap_ao_desc,
	}, {
		/* sentinel */
	}
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt8519_imp_iic_wrap_ao);

static struct platform_driver clk_mt8519_imp_iic_wrap_ao_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt8519-imp_iic_wrap_ao",
		.of_match_table = of_match_clk_mt8519_imp_iic_wrap_ao,
	},
};
module_platform_driver(clk_mt8519_imp_iic_wrap_ao_drv);

MODULE_DESCRIPTION("MediaTek MT8519 I2C wrapper (AO) clocks driver");
MODULE_LICENSE("GPL");
