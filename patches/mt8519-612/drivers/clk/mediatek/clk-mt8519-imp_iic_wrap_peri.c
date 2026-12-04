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

static const struct mtk_gate_regs imp_iic_wrap_peri_cg_regs = {
	.set_ofs = 0xe00,
	.clr_ofs = 0xe00,
	.sta_ofs = 0xe00,
};

#define GATE_IMP_IIC_WRAP_PERI_FLAGS(_id, _name, _parent, _shift, _flags) \
	GATE_MTK_FLAGS(_id, _name, _parent, &imp_iic_wrap_peri_cg_regs,	  \
		       _shift, &mtk_clk_gate_ops_no_setclr, _flags)

/*
 * Keep I2C3/I2C4 wrapper gates (amp, CPLD, mic ADC) critical so the parent
 * infra_ao_i2c_pwr_bclk_set / i2c_pwr_sel chain stays clocked when clk_summary
 * or clk_disable_unused reads 0x11009e00.
 */
static const struct mtk_gate imp_iic_wrap_peri_clks[] = {
	GATE_IMP_IIC_WRAP_PERI_FLAGS(CLK_IMP_IIC_WRAP_PERI_AP_CLOCK_I2C3_RO,
		"imp_iic_wrap_peri_ap_clock_i2c3_ro", "infra_ao_i2c_pwr_bclk_set", 0,
		CLK_IS_CRITICAL),
	GATE_IMP_IIC_WRAP_PERI_FLAGS(CLK_IMP_IIC_WRAP_PERI_AP_CLOCK_I2C4_RO,
		"imp_iic_wrap_peri_ap_clock_i2c4_ro", "infra_ao_i2c_pwr_bclk_set", 1,
		CLK_IS_CRITICAL),
};

static const struct mtk_clk_desc imp_iic_wrap_peri_desc = {
	.clks = imp_iic_wrap_peri_clks,
	.num_clks = ARRAY_SIZE(imp_iic_wrap_peri_clks),
};

static const struct of_device_id of_match_clk_mt8519_imp_iic_wrap_peri[] = {
	{
		.compatible = "mediatek,mt8519-imp_iic_wrap_peri",
		.data = &imp_iic_wrap_peri_desc,
	}, {
		/* sentinel */
	}
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt8519_imp_iic_wrap_peri);

static struct platform_driver clk_mt8519_imp_iic_wrap_peri_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt8519-imp_iic_wrap_peri",
		.of_match_table = of_match_clk_mt8519_imp_iic_wrap_peri,
	},
};
module_platform_driver(clk_mt8519_imp_iic_wrap_peri_drv);

MODULE_DESCRIPTION("MediaTek MT8519 I2C wrapper (peri) clocks driver");
MODULE_LICENSE("GPL");
