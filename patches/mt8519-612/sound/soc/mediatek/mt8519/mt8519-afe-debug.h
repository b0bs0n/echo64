/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Mediatek 8519 audio debugfs
 *
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Jia Zeng <jia.zeng@mediatek.com>
 */

#ifndef __MT8519_AFE_DEBUG_H__
#define __MT8519_AFE_DEBUG_H__

struct mtk_base_afe;

void mt8519_afe_init_debugfs(struct mtk_base_afe *afe);

void mt8519_afe_cleanup_debugfs(struct mtk_base_afe *afe);

#endif
