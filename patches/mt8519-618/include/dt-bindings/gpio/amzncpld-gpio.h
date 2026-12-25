/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GPIO definitions for the custom button/mute CPLD
 */

#ifndef _DT_BINDINGS_CPLD_GPIO_H
#define _DT_BINDINGS_CPLD_GPIO_H

#include <dt-bindings/gpio/gpio.h>

/* GPIOs implemented by CPLD */
#define AMZ_CPLD_GPIO_BTN_VOL_DN_L 0
#define AMZ_CPLD_GPIO_BTN_VOL_UP_L 1
#define AMZ_CPLD_GPIO_BTN_ACT_L 2
#define AMZ_CPLD_GPIO_BTN_MUTE_L 3
#define AMZ_CPLD_GPIO_MUTE_STATE_L 4
#define AMZ_CPLD_GPIO_INT_STATUS 5
#define AMZ_CPLD_GPIO_MUTE_STATE 6
#define AMZ_CPLD_GPIO_SW_MUTE_SET 7
#define AMZ_CPLD_GPIO_MUTE_PWM_L 8
#define AMZ_CPLD_GPIO_ADC_RST 9
#define AMZ_CPLD_GPIO_NR 10

#endif
