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

static const struct mtk_gate_regs pericfg_cg_regs = {
	.set_ofs = 0x20c,
	.clr_ofs = 0x20c,
	.sta_ofs = 0x20c,
};

#define GATE_PERICFG(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &pericfg_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_no_setclr_inv)

static const struct mtk_gate pericfg_clks[] = {
	GATE_PERICFG(CLK_PERICFG_PERIAXI_DISABLE, "pericfg_periaxi_disable", "axi_sel", 31),
};

static const struct mtk_clk_desc pericfg_desc = {
	.clks = pericfg_clks,
	.num_clks = ARRAY_SIZE(pericfg_clks),
};

static const struct of_device_id of_match_clk_mt8519_pericfg[] = {
	{
		.compatible = "mediatek,mt8519-pericfg",
		.data = &pericfg_desc,
	}, {
		/* sentinel */
	}
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt8519_pericfg);

static struct platform_driver clk_mt8519_pericfg_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt8519-pericfg",
		.of_match_table = of_match_clk_mt8519_pericfg,
	},
};
module_platform_driver(clk_mt8519_pericfg_drv);

MODULE_DESCRIPTION("MediaTek MT8519 pericfg clocks driver");
MODULE_LICENSE("GPL");
