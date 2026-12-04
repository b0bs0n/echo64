/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Mediatek 8519 audio controls
 *
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Jia Zeng <jia.zeng@mediatek.com>
 */

#ifndef _MT8519_AFE_CONTROLS_H_
#define _MT8519_AFE_CONTROLS_H_

struct snd_soc_component;

int mt8519_afe_add_controls(struct snd_soc_component *component);

#endif
