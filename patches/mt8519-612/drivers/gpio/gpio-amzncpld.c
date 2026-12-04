// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2021-2022 Amazon Technologies, Inc. All Rights Reserved.
 *
 * GPIO and interrupt driver for the I2C button/mute CPLD.
 */

#include <dt-bindings/gpio/amzncpld-gpio.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/property.h>
#include <linux/workqueue.h>

#define AMZ_CPLD_INTERRUPT_POLLING_INTERVAL_MS	50
#define AMZ_CPLD_DEFAULT_DEBOUNCE_MS		50
#define DEVICE_NAME				"amz-cpld"

enum cpld_model {
	CPLD45575,	/* 3 buttons */
	CPLD45165,	/* 4 buttons */
};

struct amzncpld_regs {
	u8 reg_io;
	u8 reg_mute_l;
	u8 reg_interrupt_1;
	u8 reg_mute;
	u8 reg_i2c;
	u8 reg_interrupt;
	u8 reg_i2c_exp;

	/* reg_interrupt */
	u8 mask_mute_state_delta;
	u8 mask_mute_int;
	u8 mask_action_int;
	u8 mask_vol_up_int;
	u8 mask_vol_dn_int;
	u8 mask_ext_int;

	/* reg_io */
	u8 mask_btn_mute_l;
	u8 mask_btn_act_l;
	u8 mask_btn_vol_up_l;
	u8 mask_btn_vol_dn_l;
	u8 mask_ext_int_l;

	/* reg_mute_l */
	u8 mask_mute_state_l;

	/* reg_i2c_exp */
	u8 mask_mute_pwm_l;

	u8 mask_sw_mute_set;
	u8 mask_adc_rst;

	u8 bit_interrupt_clear;
	u8 bit_sw_mute_set;
	u8 bit_sw_mute_dir;
	u8 bit_adc_rst_dir;
	u8 bit_adc_rst;
	u8 bit_ext_int_mask;
};

static const struct amzncpld_regs cpld45575_regs = {
	.reg_io = 0xF0,
	.reg_mute_l = 0xF1,
	.reg_interrupt_1 = 0xF2,
	.reg_mute = 0xF3,
	.reg_i2c = 0xF4,
	.reg_interrupt = 0xF5,
	.reg_i2c_exp = 0xF6,

	.mask_mute_state_delta = BIT(0),
	.mask_mute_int = BIT(1),
	.mask_action_int = 0,	/* unused */
	.mask_vol_up_int = BIT(2),
	.mask_vol_dn_int = BIT(3),
	.mask_ext_int = BIT(4),
	.mask_btn_mute_l = BIT(1),
	.mask_btn_act_l = 0,	/* unused */
	.mask_btn_vol_up_l = BIT(2),
	.mask_btn_vol_dn_l = BIT(3),
	.mask_ext_int_l = BIT(4),
	.mask_mute_state_l = BIT(5),
	.mask_mute_pwm_l = BIT(5),
	.mask_sw_mute_set = BIT(1),
	.mask_adc_rst = BIT(2),

	.bit_interrupt_clear = 0,
	.bit_sw_mute_set = 1,
	.bit_sw_mute_dir = 0,	/* unused */
	.bit_adc_rst_dir = 2,
	.bit_adc_rst = 3,
	.bit_ext_int_mask = 6,
};

static const struct amzncpld_regs cpld45165_regs = {
	.reg_io = 0xF0,
	.reg_mute_l = 0xF1,
	.reg_interrupt_1 = 0xF2,
	.reg_mute = 0xF3,
	.reg_i2c = 0xF4,
	.reg_interrupt = 0xF5,
	.reg_i2c_exp = 0xF6,

	.mask_mute_state_delta = BIT(0),
	.mask_mute_int = BIT(1),
	.mask_action_int = BIT(2),
	.mask_vol_up_int = BIT(3),
	.mask_vol_dn_int = BIT(4),
	.mask_ext_int = BIT(6),

	.mask_btn_mute_l = BIT(1),
	.mask_btn_act_l = BIT(2),
	.mask_btn_vol_up_l = BIT(3),
	.mask_btn_vol_dn_l = BIT(4),
	.mask_ext_int_l = BIT(6),
	.mask_mute_state_l = BIT(5),
	.mask_mute_pwm_l = BIT(5),
	.mask_sw_mute_set = BIT(1),
	.mask_adc_rst = BIT(2),

	.bit_interrupt_clear = 0,
	.bit_sw_mute_set = 1,
	.bit_sw_mute_dir = 2,
	.bit_adc_rst = 3,
	.bit_ext_int_mask = 0,	/* unused */
	.bit_adc_rst_dir = 4,
};

struct amzncpld_data {
	struct device *dev;
	struct i2c_client *client;
	struct mutex irq_lock;		/* irq_bus_lock/irq_bus_sync_unlock */
	struct mutex i2c_lock;		/* read-modify-write of CPLD registers */
	struct gpio_chip gpio_chip;
	struct delayed_work work;
	u32 sw_debounce_ms;
	u8 irq_type[AMZ_CPLD_GPIO_NR];
	bool irq_mask[AMZ_CPLD_GPIO_NR];
	bool ext_irq_mask_pending;
	bool wakeup_capable;
	enum cpld_model model_id;
	const struct amzncpld_regs *regs;
};

/* Returns 0/1 for the masked bit, or a negative error code. */
static int amzncpld_read_bit(struct amzncpld_data *data, u8 reg, u8 mask)
{
	int val = i2c_smbus_read_byte_data(data->client, reg);

	if (val < 0)
		return val;

	return !!(val & mask);
}

static int amzncpld_set_bit(struct amzncpld_data *data, u8 reg, u8 bit, u8 value)
{
	u8 mask = BIT(bit);
	int val;

	guard(mutex)(&data->i2c_lock);

	val = i2c_smbus_read_byte_data(data->client, reg);
	if (val < 0)
		return val;

	val = (val & ~mask) | ((value << bit) & mask);

	return i2c_smbus_write_byte_data(data->client, reg, val);
}

static int amzncpld_gpio_get_direction(struct gpio_chip *chip, unsigned int offset)
{
	struct amzncpld_data *data = gpiochip_get_data(chip);
	const struct amzncpld_regs *regs = data->regs;
	int ret;

	switch (offset) {
	case AMZ_CPLD_GPIO_SW_MUTE_SET:
		if (data->model_id != CPLD45165)
			return GPIO_LINE_DIRECTION_OUT;
		ret = amzncpld_read_bit(data, regs->reg_i2c, BIT(regs->bit_sw_mute_dir));
		break;
	case AMZ_CPLD_GPIO_ADC_RST:
		ret = amzncpld_read_bit(data, regs->reg_i2c, BIT(regs->bit_adc_rst_dir));
		break;
	case AMZ_CPLD_GPIO_BTN_VOL_DN_L:
	case AMZ_CPLD_GPIO_BTN_VOL_UP_L:
	case AMZ_CPLD_GPIO_BTN_ACT_L:
	case AMZ_CPLD_GPIO_BTN_MUTE_L:
	case AMZ_CPLD_GPIO_MUTE_STATE_L:
	case AMZ_CPLD_GPIO_INT_STATUS:
	case AMZ_CPLD_GPIO_MUTE_STATE:
	case AMZ_CPLD_GPIO_MUTE_PWM_L:
		return GPIO_LINE_DIRECTION_IN;
	default:
		return -EINVAL;
	}

	if (ret < 0)
		return ret;

	/* A set direction bit means output, as in direction_output() below. */
	return ret ? GPIO_LINE_DIRECTION_OUT : GPIO_LINE_DIRECTION_IN;
}

static int amzncpld_gpio_direction_output(struct gpio_chip *chip,
					  unsigned int offset, int value)
{
	struct amzncpld_data *data = gpiochip_get_data(chip);
	const struct amzncpld_regs *regs = data->regs;
	int ret;

	switch (offset) {
	case AMZ_CPLD_GPIO_SW_MUTE_SET:
		if (data->model_id != CPLD45165)
			return 0;

		ret = amzncpld_set_bit(data, regs->reg_i2c, regs->bit_sw_mute_dir, 1);
		if (ret)
			return ret;
		return amzncpld_set_bit(data, regs->reg_i2c, regs->bit_sw_mute_set, !!value);
	case AMZ_CPLD_GPIO_ADC_RST:
		ret = amzncpld_set_bit(data, regs->reg_i2c, regs->bit_adc_rst_dir, 1);
		if (ret)
			return ret;
		return amzncpld_set_bit(data, regs->reg_i2c, regs->bit_adc_rst, !!value);
	default:
		return -EINVAL;
	}
}

static int amzncpld_gpio_direction_input(struct gpio_chip *chip, unsigned int offset)
{
	struct amzncpld_data *data = gpiochip_get_data(chip);
	const struct amzncpld_regs *regs = data->regs;

	switch (offset) {
	case AMZ_CPLD_GPIO_BTN_VOL_DN_L:
	case AMZ_CPLD_GPIO_BTN_VOL_UP_L:
	case AMZ_CPLD_GPIO_BTN_ACT_L:
	case AMZ_CPLD_GPIO_BTN_MUTE_L:
	case AMZ_CPLD_GPIO_MUTE_STATE_L:
	case AMZ_CPLD_GPIO_INT_STATUS:
	case AMZ_CPLD_GPIO_MUTE_STATE:
	case AMZ_CPLD_GPIO_MUTE_PWM_L:
		return 0;
	case AMZ_CPLD_GPIO_ADC_RST:
		return amzncpld_set_bit(data, regs->reg_i2c, regs->bit_adc_rst_dir, 0);
	case AMZ_CPLD_GPIO_SW_MUTE_SET:
		if (data->model_id != CPLD45165)
			return 0;
		return amzncpld_set_bit(data, regs->reg_i2c, regs->bit_sw_mute_dir, 0);
	default:
		return -EINVAL;
	}
}

static void amzncpld_gpio_set(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct amzncpld_data *data = gpiochip_get_data(chip);
	const struct amzncpld_regs *regs = data->regs;

	switch (offset) {
	case AMZ_CPLD_GPIO_SW_MUTE_SET:
		amzncpld_set_bit(data, regs->reg_i2c, regs->bit_sw_mute_set, !!value);
		break;
	case AMZ_CPLD_GPIO_ADC_RST:
		amzncpld_set_bit(data, regs->reg_i2c, regs->bit_adc_rst, !!value);
		break;
	default:
		break;
	}
}

static int amzncpld_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct amzncpld_data *data = gpiochip_get_data(chip);
	const struct amzncpld_regs *regs = data->regs;

	switch (offset) {
	case AMZ_CPLD_GPIO_BTN_MUTE_L:
		return amzncpld_read_bit(data, regs->reg_io, regs->mask_btn_mute_l);
	case AMZ_CPLD_GPIO_BTN_ACT_L:
		if (data->model_id != CPLD45165)
			return -EINVAL;
		return amzncpld_read_bit(data, regs->reg_io, regs->mask_btn_act_l);
	case AMZ_CPLD_GPIO_BTN_VOL_UP_L:
		return amzncpld_read_bit(data, regs->reg_io, regs->mask_btn_vol_up_l);
	case AMZ_CPLD_GPIO_BTN_VOL_DN_L:
		return amzncpld_read_bit(data, regs->reg_io, regs->mask_btn_vol_dn_l);
	case AMZ_CPLD_GPIO_MUTE_STATE_L:
		return amzncpld_read_bit(data, regs->reg_mute_l, regs->mask_mute_state_l);
	case AMZ_CPLD_GPIO_INT_STATUS:
		return amzncpld_read_bit(data, regs->reg_interrupt_1, regs->mask_ext_int_l);
	case AMZ_CPLD_GPIO_MUTE_PWM_L:
		return amzncpld_read_bit(data, regs->reg_i2c_exp, regs->mask_mute_pwm_l);
	case AMZ_CPLD_GPIO_SW_MUTE_SET:
		return amzncpld_read_bit(data, regs->reg_i2c, regs->mask_sw_mute_set);
	case AMZ_CPLD_GPIO_ADC_RST:
		return amzncpld_read_bit(data, regs->reg_i2c, regs->mask_adc_rst);
	default:
		return -EINVAL;
	}
}

static void amzncpld_irq_mask(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct amzncpld_data *data = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	data->irq_mask[hwirq] = true;
	if (data->model_id == CPLD45575 && hwirq == AMZ_CPLD_GPIO_INT_STATUS)
		data->ext_irq_mask_pending = true;
	gpiochip_disable_irq(gc, hwirq);
}

static void amzncpld_irq_unmask(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct amzncpld_data *data = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	gpiochip_enable_irq(gc, hwirq);
	data->irq_mask[hwirq] = false;
	if (data->model_id == CPLD45575 && hwirq == AMZ_CPLD_GPIO_INT_STATUS)
		data->ext_irq_mask_pending = true;
}

static void amzncpld_irq_bus_lock(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct amzncpld_data *data = gpiochip_get_data(gc);

	mutex_lock(&data->irq_lock);
}

static void amzncpld_irq_bus_sync_unlock(struct irq_data *d)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct amzncpld_data *data = gpiochip_get_data(gc);
	irq_hw_number_t hwirq = irqd_to_hwirq(d);

	/* Only the 3-button CPLD has a hardware mask, for the external line. */
	if (data->model_id == CPLD45575 && hwirq == AMZ_CPLD_GPIO_INT_STATUS &&
	    data->ext_irq_mask_pending) {
		amzncpld_set_bit(data, data->regs->reg_i2c, data->regs->bit_ext_int_mask,
				 data->irq_mask[hwirq] ? 1 : 0);
		data->ext_irq_mask_pending = false;
	}
	mutex_unlock(&data->irq_lock);
}

static int amzncpld_irq_set_type(struct irq_data *d, unsigned int type)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(d);
	struct amzncpld_data *data = gpiochip_get_data(gc);

	data->irq_type[irqd_to_hwirq(d)] = type;

	return 0;
}

static const struct irq_chip amzncpld_irq_chip = {
	.name			= "cpld",
	.irq_mask		= amzncpld_irq_mask,
	.irq_unmask		= amzncpld_irq_unmask,
	.irq_bus_lock		= amzncpld_irq_bus_lock,
	.irq_bus_sync_unlock	= amzncpld_irq_bus_sync_unlock,
	.irq_set_type		= amzncpld_irq_set_type,
	.flags			= IRQCHIP_IMMUTABLE,
	GPIOCHIP_IRQ_RESOURCE_HELPERS,
};

/* Runs in process context, so child handlers are nested threads. */
static void amzncpld_dispatch(struct amzncpld_data *data, unsigned int hwirq)
{
	unsigned int virq = irq_find_mapping(data->gpio_chip.irq.domain, hwirq);

	if (virq)
		handle_nested_irq(virq);
}

static int amzncpld_clear_irqs(struct amzncpld_data *data)
{
	int ret;

	ret = amzncpld_set_bit(data, data->regs->reg_i2c, data->regs->bit_interrupt_clear, 1);
	if (ret < 0) {
		dev_err(data->dev, "failed to clear irq %d\n", ret);
		return ret;
	}

	usleep_range(1000, 1100);

	ret = amzncpld_set_bit(data, data->regs->reg_i2c, data->regs->bit_interrupt_clear, 0);
	if (ret < 0) {
		dev_err(data->dev, "failed to clear irq %d\n", ret);
		return ret;
	}

	return 0;
}

struct amzncpld_irq_handler {
	int model_bit;
	u8 irq_bit;
	int gpio_num;
};

static void amzncpld_handle_ext_irqs(struct amzncpld_data *data, u8 pending)
{
	u8 gpio_int;

	if (data->irq_mask[AMZ_CPLD_GPIO_INT_STATUS] || !(pending & data->regs->mask_ext_int))
		return;

	switch (data->irq_type[AMZ_CPLD_GPIO_INT_STATUS]) {
	case IRQ_TYPE_EDGE_RISING:
	case IRQ_TYPE_LEVEL_HIGH:
		gpio_int = pending & data->regs->mask_ext_int;
		break;
	case IRQ_TYPE_EDGE_FALLING:
	case IRQ_TYPE_LEVEL_LOW:
		gpio_int = !(pending & data->regs->mask_ext_int);
		break;
	case IRQ_TYPE_EDGE_BOTH:
	default:
		gpio_int = 1;
	}

	if (gpio_int)
		amzncpld_dispatch(data, AMZ_CPLD_GPIO_INT_STATUS);
}

static void amzncpld_handle_irqs(struct amzncpld_data *data, u8 pending)
{
	const struct amzncpld_regs *regs = data->regs;
	const struct amzncpld_irq_handler irq_handlers[] = {
		{
			.model_bit = BIT(CPLD45575) | BIT(CPLD45165),
			.irq_bit = regs->mask_mute_int,
			.gpio_num = AMZ_CPLD_GPIO_BTN_MUTE_L,
		},
		{
			.model_bit = BIT(CPLD45165),
			.irq_bit = regs->mask_action_int,
			.gpio_num = AMZ_CPLD_GPIO_BTN_ACT_L,
		},
		{
			.model_bit = BIT(CPLD45575) | BIT(CPLD45165),
			.irq_bit = regs->mask_vol_up_int,
			.gpio_num = AMZ_CPLD_GPIO_BTN_VOL_UP_L,
		},
		{
			.model_bit = BIT(CPLD45575) | BIT(CPLD45165),
			.irq_bit = regs->mask_vol_dn_int,
			.gpio_num = AMZ_CPLD_GPIO_BTN_VOL_DN_L,
		},
		{
			.model_bit = BIT(CPLD45575) | BIT(CPLD45165),
			.irq_bit = regs->mask_mute_state_delta,
			.gpio_num = AMZ_CPLD_GPIO_MUTE_STATE_L,
		},
		{
			.model_bit = BIT(CPLD45575) | BIT(CPLD45165),
			.irq_bit = regs->mask_ext_int,
			.gpio_num = AMZ_CPLD_GPIO_INT_STATUS,
		},
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(irq_handlers); i++) {
		const struct amzncpld_irq_handler *mapping = &irq_handlers[i];

		if ((BIT(data->model_id) & mapping->model_bit) &&
		    !data->irq_mask[mapping->gpio_num] &&
		    (mapping->irq_bit & pending))
			amzncpld_dispatch(data, mapping->gpio_num);
	}

	/*
	 * The external line is dispatched a second time so consumers see both
	 * edges of one CPLD event.
	 */
	amzncpld_handle_ext_irqs(data, pending);

	dev_dbg(data->dev, "%s: irqs handled=0x%x\n", __func__, pending);
}

static int amzncpld_irq_status_read_and_clear(struct amzncpld_data *data, u8 *status)
{
	int ret;

	ret = i2c_smbus_read_byte_data(data->client, data->regs->reg_interrupt);
	if (unlikely(ret < 0))
		return ret;
	*status = ret;

	/*
	 * The CPLD drops any interrupt raised between the status read and the
	 * clear; the work function compensates with a bogus mute-state event.
	 */
	return amzncpld_clear_irqs(data);
}

static void amzncpld_irq_work_func(struct work_struct *work)
{
	struct amzncpld_data *data = container_of(work, struct amzncpld_data, work.work);
	const struct amzncpld_regs *regs = data->regs;
	const int sleep_us = AMZ_CPLD_INTERRUPT_POLLING_INTERVAL_MS * 1000;
	u8 cur_status, prev_status = 0, pending = 0;
	u8 irq_mask, cur_status_mask;

	irq_mask = regs->mask_mute_int | regs->mask_vol_up_int | regs->mask_vol_dn_int |
		   regs->mask_ext_int | regs->mask_mute_state_delta | regs->mask_action_int;

	if (amzncpld_irq_status_read_and_clear(data, &cur_status))
		goto out;
	cur_status &= irq_mask;

	dev_dbg(data->dev, "%s: enter cur_status=0x%x\n", __func__, cur_status);

	if (!cur_status) {
		/*
		 * An empty status means the clear workaround may have eaten an
		 * event. A lost mute-state change misreports privacy state, so
		 * always raise it; consumers re-read the state on each event.
		 */
		pending = regs->mask_mute_state_delta;
		goto rising_edge;
	}

	/* Handle the currently pending interrupts first such as button press */
	amzncpld_handle_irqs(data, cur_status);

	/* The CPLD will not clear a button interrupt until the button is released. */
	while (1) {
		if (amzncpld_irq_status_read_and_clear(data, &cur_status))
			goto out;
		cur_status &= irq_mask;

		if (prev_status != cur_status) {
			dev_dbg(data->dev, "%s: prev_status=0x%x -> cur_status=0x%x\n",
				__func__, prev_status, cur_status);
			prev_status = cur_status;
		}

		cur_status_mask = cur_status & (regs->mask_ext_int | regs->mask_mute_state_delta |
						regs->mask_vol_up_int | regs->mask_vol_dn_int);

		if (!cur_status)
			break;
		else if (cur_status_mask)
			amzncpld_handle_irqs(data, cur_status_mask);
		else
			pending |= cur_status;

		usleep_range(sleep_us, sleep_us + 10000);
	}

rising_edge:
	/* Interrupt is cleared as the button released */
	dev_dbg(data->dev, "%s: pending irqs=0x%x\n", __func__, pending);

	if (pending)
		amzncpld_handle_irqs(data, pending);
out:
	if (data->wakeup_capable)
		pm_relax(data->dev);
}

static irqreturn_t amzncpld_irq_handler(int irq, void *d)
{
	struct amzncpld_data *data = d;

	if (data->wakeup_capable)
		pm_stay_awake(data->dev);

	mod_delayed_work(system_wq, &data->work, msecs_to_jiffies(data->sw_debounce_ms));

	return IRQ_HANDLED;
}

static void amzncpld_cleanup(void *arg)
{
	struct amzncpld_data *data = arg;

	cancel_delayed_work_sync(&data->work);
	device_init_wakeup(data->dev, false);
}

static int amzncpld_probe(struct i2c_client *client)
{
	const struct i2c_device_id *id = i2c_client_get_device_id(client);
	struct device *dev = &client->dev;
	struct amzncpld_data *data;
	struct gpio_chip *gc;
	int ret;

	if (!id)
		return dev_err_probe(dev, -ENODEV, "unknown cpld model\n");

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return dev_err_probe(dev, -EIO, "Required i2c functionality is not supported\n");

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	data->dev = dev;
	data->model_id = id->driver_data;

	switch (data->model_id) {
	case CPLD45575:
		data->regs = &cpld45575_regs;
		break;
	case CPLD45165:
		data->regs = &cpld45165_regs;
		break;
	default:
		return dev_err_probe(dev, -EINVAL, "unknown cpld model_id=%d\n", data->model_id);
	}

	mutex_init(&data->irq_lock);
	mutex_init(&data->i2c_lock);
	INIT_DELAYED_WORK(&data->work, amzncpld_irq_work_func);

	if (device_property_read_u32(dev, "swdebounce-interval", &data->sw_debounce_ms))
		data->sw_debounce_ms = AMZ_CPLD_DEFAULT_DEBOUNCE_MS;

	data->wakeup_capable = device_property_read_bool(dev, "wakeup-source");
	i2c_set_clientdata(client, data);

	gc = &data->gpio_chip;
	gc->parent = dev;
	gc->owner = THIS_MODULE;
	gc->label = DEVICE_NAME;
	gc->ngpio = AMZ_CPLD_GPIO_NR;
	gc->get_direction = amzncpld_gpio_get_direction;
	gc->direction_input = amzncpld_gpio_direction_input;
	gc->direction_output = amzncpld_gpio_direction_output;
	gc->set = amzncpld_gpio_set;
	gc->get = amzncpld_gpio_get;
	gc->base = -1;
	gc->can_sleep = true;

	if (client->irq) {
		struct gpio_irq_chip *girq = &gc->irq;

		gpio_irq_chip_set_chip(girq, &amzncpld_irq_chip);
		/* Children are fired from the work item, not from a chained parent. */
		girq->parent_handler = NULL;
		girq->num_parents = 0;
		girq->parents = NULL;
		girq->default_type = IRQ_TYPE_NONE;
		girq->handler = handle_simple_irq;
		girq->threaded = true;
	}

	ret = devm_gpiochip_add_data(dev, gc, data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add gpiochip\n");

	device_init_wakeup(dev, data->wakeup_capable);

	/* Registered before the IRQ so the work is canceled after the IRQ is freed. */
	ret = devm_add_action_or_reset(dev, amzncpld_cleanup, data);
	if (ret)
		return ret;

	if (client->irq) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL, amzncpld_irq_handler,
						IRQF_ONESHOT | IRQF_SHARED, dev_name(dev), data);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request irq %d\n", client->irq);

		/* Clear status latched before boot; this writes the CPLD clear bit. */
		mod_delayed_work(system_wq, &data->work, msecs_to_jiffies(data->sw_debounce_ms));
	}

	dev_info(dev, "%s cpld chip model=%d sw_debounce_ms=%u probed\n",
		 client->name, data->model_id, data->sw_debounce_ms);

	return 0;
}

static int amzncpld_suspend(struct device *dev)
{
	struct amzncpld_data *data = dev_get_drvdata(dev);

	if (data->client->irq && device_may_wakeup(dev))
		enable_irq_wake(data->client->irq);

	return 0;
}

static int amzncpld_resume(struct device *dev)
{
	struct amzncpld_data *data = dev_get_drvdata(dev);

	if (data->client->irq && device_may_wakeup(dev))
		disable_irq_wake(data->client->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(amzncpld_pm_ops, amzncpld_suspend, amzncpld_resume);

static const struct i2c_device_id amzncpld_id[] = {
	{ "cpld45575", CPLD45575 },
	{ "cpld45165", CPLD45165 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, amzncpld_id);

static const struct of_device_id amzncpld_of_match[] = {
	{ .compatible = "amzn,cpld45575" },
	{ .compatible = "amzn,cpld45165" },
	{ }
};
MODULE_DEVICE_TABLE(of, amzncpld_of_match);

static struct i2c_driver amzncpld_driver = {
	.driver = {
		.name = "amzn_cpld",
		.of_match_table = amzncpld_of_match,
		.pm = pm_sleep_ptr(&amzncpld_pm_ops),
	},
	.probe = amzncpld_probe,
	.id_table = amzncpld_id,
};
module_i2c_driver(amzncpld_driver);

MODULE_AUTHOR("Yadwinder Singh Brar <ybbrar@amazon.com>");
MODULE_DESCRIPTION("Button and mute CPLD GPIO driver");
MODULE_LICENSE("GPL");
