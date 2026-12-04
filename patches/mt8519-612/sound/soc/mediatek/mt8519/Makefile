# SPDX-License-Identifier: GPL-2.0
# Drop in as sound/soc/mediatek/mt8519/Makefile.

# platform driver
snd-soc-mt8519-afe-y := \
	mt8519-afe-pcm.o \
	mt8519-afe-utils.o \
	mt8519-afe-controls.o \
	mt8519-afe-debug.o

obj-$(CONFIG_SND_SOC_MT8519) += snd-soc-mt8519-afe.o

# machine driver
obj-$(CONFIG_SND_SOC_MT8519_MENDOCINO) += mendocino.o
