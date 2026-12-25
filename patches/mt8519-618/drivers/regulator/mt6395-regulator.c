// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2021 MediaTek Inc.
 * Author: Shufan.Lee <shufan_lee@richtek.com>
 *
 * The PMIC sits on i2c1, which the firmware also uses. Probe writes
 * INT_ENABLE/INT_STATUS, and the core writes SLEW_RATE_CTRL when the DT
 * sets regulator-ramp-delay; both match the vendor driver.
 */

#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>

#define MT6395_CH1_VID			0x06
#define MT6395_INTERNAL_ENABLE		0x08
#define MT6395_BUCK_MODE_CTRL		0x09
#define MT6395_SLEEP_MODE_CTRL		0x0C
#define MT6395_INT_ENABLE		0x1D
#define MT6395_INT_STATUS		0x1E
#define MT6395_SLEW_RATE_CTRL		0x45

#define MT6395_SLEEP_MODE_MASK		BIT(0)
#define MT6395_INT_HOTDIE		BIT(0)
#define MT6395_INT_STATUS_MASK		0x61
#define MT6395_CH1_SLEW_RATE_MASK	0xC0
#define MT6395_CH1_SLEW_RATE_SHFT	6

enum mt6395_regulator {
	MT6395_RG_BUCK1 = 0,
	MT6395_RG_BUCK2,
	MT6395_RG_BUCK3,
	MT6395_RG_BUCK4,
	MT6395_RG_BUCK_MAX,
	MT6395_RG_LDO1 = MT6395_RG_BUCK_MAX,
	MT6395_RG_MAX,
};

struct mt6395_chip {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *irq_gpio;
	int irq;
};

static const u8 mt6395_buck_mode_mask[MT6395_RG_BUCK_MAX] = {
	BIT(1), BIT(2), BIT(3), BIT(4),
};

static bool mt6395_volatile_reg(struct device *dev, unsigned int reg)
{
	return reg == MT6395_INT_STATUS;
}

static const struct regmap_config mt6395_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x45,
	.cache_type = REGCACHE_NONE,
	.volatile_reg = mt6395_volatile_reg,
};

static bool mt6395_is_buck(int rid)
{
	return rid >= MT6395_RG_BUCK1 && rid <= MT6395_RG_BUCK4;
}

static int mt6395_regulator_get_status(struct regulator_dev *rdev)
{
	int ret = regulator_is_enabled_regmap(rdev);

	if (ret < 0)
		return ret;

	return ret ? REGULATOR_STATUS_ON : REGULATOR_STATUS_OFF;
}

static int mt6395_set_pwm_mode(struct regulator_dev *rdev, int rid, bool pwm)
{
	u8 mask = mt6395_buck_mode_mask[rid];

	return regmap_update_bits(rdev_get_regmap(rdev), MT6395_BUCK_MODE_CTRL, mask,
				  pwm ? mask : 0);
}

static int mt6395_set_standby_mode(struct regulator_dev *rdev, bool standby)
{
	return regmap_update_bits(rdev_get_regmap(rdev), MT6395_SLEEP_MODE_CTRL,
				  MT6395_SLEEP_MODE_MASK, standby ? MT6395_SLEEP_MODE_MASK : 0);
}

static int mt6395_regulator_set_mode(struct regulator_dev *rdev, unsigned int mode)
{
	int rid = rdev_get_id(rdev);
	int ret;

	switch (mode) {
	case REGULATOR_MODE_FAST:
		if (!mt6395_is_buck(rid))
			return -EINVAL;
		return mt6395_set_pwm_mode(rdev, rid, true);
	case REGULATOR_MODE_NORMAL:
		if (mt6395_is_buck(rid)) {
			ret = mt6395_set_pwm_mode(rdev, rid, false);
			if (ret < 0)
				return ret;
		}
		return mt6395_set_standby_mode(rdev, false);
	case REGULATOR_MODE_STANDBY:
		return mt6395_set_standby_mode(rdev, true);
	default:
		return -EINVAL;
	}
}

static unsigned int mt6395_regulator_get_mode(struct regulator_dev *rdev)
{
	struct regmap *regmap = rdev_get_regmap(rdev);
	int rid = rdev_get_id(rdev);
	unsigned int regval;

	if (regmap_read(regmap, MT6395_SLEEP_MODE_CTRL, &regval))
		return REGULATOR_MODE_INVALID;
	if (regval & MT6395_SLEEP_MODE_MASK)
		return REGULATOR_MODE_STANDBY;
	if (!mt6395_is_buck(rid))
		return REGULATOR_MODE_NORMAL;
	if (regmap_read(regmap, MT6395_BUCK_MODE_CTRL, &regval))
		return REGULATOR_MODE_INVALID;

	return (regval & mt6395_buck_mode_mask[rid]) ? REGULATOR_MODE_FAST :
						       REGULATOR_MODE_NORMAL;
}

/* 5, 10, 15, 20 mV/us; out-of-range requests are clamped as the vendor did. */
static const u8 mt6395_ramp_delay_regval[] = { 0x03, 0x02, 0x01, 0x00 };

static int mt6395_regulator_set_ramp_delay(struct regulator_dev *rdev, int ramp_delay)
{
	u8 regval;

	if (ramp_delay < 0)
		return -EINVAL;

	ramp_delay = clamp(ramp_delay, 5000, 20000);
	regval = mt6395_ramp_delay_regval[(ramp_delay - 1000) / 5000];

	return regmap_update_bits(rdev_get_regmap(rdev), MT6395_SLEW_RATE_CTRL,
				  MT6395_CH1_SLEW_RATE_MASK, regval << MT6395_CH1_SLEW_RATE_SHFT);
}

static const struct regulator_ops mt6395_regulator_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_mode = mt6395_regulator_set_mode,
	.get_mode = mt6395_regulator_get_mode,
	.get_status = mt6395_regulator_get_status,
	.set_ramp_delay = mt6395_regulator_set_ramp_delay,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
};

static const struct regulator_ops mt6395_fixed_regulator_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_mode = mt6395_regulator_set_mode,
	.get_mode = mt6395_regulator_get_mode,
	.get_status = mt6395_regulator_get_status,
};

/* The stock DT puts the regulator nodes directly under the PMIC node. */
#define MT6395_FIXED(_name, _id, _volt, _en_mask)	\
{							\
	.name = _name,					\
	.of_match = _name,				\
	.ops = &mt6395_fixed_regulator_ops,		\
	.type = REGULATOR_VOLTAGE,			\
	.id = _id,					\
	.owner = THIS_MODULE,				\
	.n_voltages = 1,				\
	.fixed_uV = _volt,				\
	.enable_reg = MT6395_INTERNAL_ENABLE,		\
	.enable_mask = _en_mask,			\
	.enable_val = _en_mask,				\
	.disable_val = 0,				\
}

static const struct regulator_desc mt6395_regulators[MT6395_RG_MAX] = {
	{
		.name = "mt6395_buck1",
		.of_match = "mt6395_buck1",
		.ops = &mt6395_regulator_ops,
		.type = REGULATOR_VOLTAGE,
		.id = MT6395_RG_BUCK1,
		.owner = THIS_MODULE,
		.n_voltages = 127,
		.linear_min_sel = 0,
		.min_uV = 600000,
		.uV_step = 6250,
		.vsel_reg = MT6395_CH1_VID,
		.vsel_mask = 0x7F,
		.enable_reg = MT6395_INTERNAL_ENABLE,
		.enable_mask = BIT(1),
		.enable_val = BIT(1),
		.disable_val = 0,
	},
	MT6395_FIXED("mt6395_buck2", MT6395_RG_BUCK2, 1100000, BIT(2)),
	MT6395_FIXED("mt6395_buck3", MT6395_RG_BUCK3, 1800000, BIT(3)),
	MT6395_FIXED("mt6395_buck4", MT6395_RG_BUCK4, 3300000, BIT(4)),
	MT6395_FIXED("mt6395_ldo1", MT6395_RG_LDO1, 1200000, BIT(5)),
};

static int mt6395_register_regulators(struct mt6395_chip *chip)
{
	struct regulator_config cfg = {
		.dev = chip->dev,
		.regmap = chip->regmap,
		.driver_data = chip,
	};
	struct regulator_dev *rdev;
	struct device_node *np;
	int i;

	for (i = 0; i < MT6395_RG_MAX; i++) {
		/* Like the vendor driver, skip outputs without a DT node. */
		np = of_get_child_by_name(chip->dev->of_node, mt6395_regulators[i].of_match);
		if (!np)
			continue;
		of_node_put(np);

		rdev = devm_regulator_register(chip->dev, &mt6395_regulators[i], &cfg);
		if (IS_ERR(rdev))
			return dev_err_probe(chip->dev, PTR_ERR(rdev), "register %s failed\n",
					     mt6395_regulators[i].name);
	}

	return 0;
}

static int mt6395_handle_events(struct mt6395_chip *chip)
{
	unsigned int event, mask;
	int ret;

	ret = regmap_read(chip->regmap, MT6395_INT_STATUS, &event);
	if (ret)
		return ret;
	ret = regmap_read(chip->regmap, MT6395_INT_ENABLE, &mask);
	if (ret)
		return ret;
	ret = regmap_write_bits(chip->regmap, MT6395_INT_STATUS, MT6395_INT_STATUS_MASK, event);
	if (ret)
		return ret;

	/* Power-key bits 5/6 only fed a vendor keypad hook; they are just cleared. */
	if (event & mask & MT6395_INT_HOTDIE)
		dev_err(chip->dev, "hot-die event\n");

	return 0;
}

static irqreturn_t mt6395_irq_handler(int irq, void *data)
{
	struct mt6395_chip *chip = data;
	int ret;

	/* The line is active-low; drain events until it is released. */
	do {
		ret = mt6395_handle_events(chip);
		if (ret < 0)
			dev_err(chip->dev, "handle irq failed (%d)\n", ret);
		ret = gpiod_get_value_cansleep(chip->irq_gpio);
		if (ret < 0)
			dev_err(chip->dev, "get irq gpio failed (%d)\n", ret);
	} while (ret == 0);

	return IRQ_HANDLED;
}

static void mt6395_disable_wakeup(void *dev)
{
	device_init_wakeup(dev, false);
}

static int mt6395_register_irq(struct mt6395_chip *chip)
{
	struct device *dev = chip->dev;
	char *name;
	int ret;

	/* Mask and clear all events (probe-time PMIC writes, as in the vendor driver). */
	ret = regmap_update_bits(chip->regmap, MT6395_INT_ENABLE, MT6395_INT_STATUS_MASK, 0);
	if (ret)
		return ret;
	ret = regmap_write_bits(chip->regmap, MT6395_INT_STATUS, MT6395_INT_STATUS_MASK,
				MT6395_INT_STATUS_MASK);
	if (ret)
		return ret;

	chip->irq_gpio = devm_gpiod_get(dev, "mt6395,irq", GPIOD_IN);
	if (IS_ERR(chip->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(chip->irq_gpio), "no irq gpio\n");

	chip->irq = gpiod_to_irq(chip->irq_gpio);
	if (chip->irq < 0)
		return dev_err_probe(dev, chip->irq, "irq gpio has no irq\n");

	name = devm_kasprintf(dev, GFP_KERNEL, "%s_irq", dev_name(dev));
	if (!name)
		return -ENOMEM;

	ret = devm_request_threaded_irq(dev, chip->irq, NULL, mt6395_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT, name, chip);
	if (ret)
		return dev_err_probe(dev, ret, "request irq failed\n");

	device_init_wakeup(dev, true);

	return devm_add_action_or_reset(dev, mt6395_disable_wakeup, dev);
}

static int mt6395_i2c_probe(struct i2c_client *client)
{
	struct mt6395_chip *chip;
	int ret;

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &client->dev;
	chip->regmap = devm_regmap_init_i2c(client, &mt6395_regmap_config);
	if (IS_ERR(chip->regmap))
		return PTR_ERR(chip->regmap);

	i2c_set_clientdata(client, chip);

	ret = mt6395_register_regulators(chip);
	if (ret)
		return ret;

	ret = mt6395_register_irq(chip);
	if (ret)
		return ret;

	/* Unmask hot-die and power-key events (probe-time PMIC write). */
	return regmap_update_bits(chip->regmap, MT6395_INT_ENABLE, MT6395_INT_STATUS_MASK,
				  MT6395_INT_STATUS_MASK);
}

static int mt6395_suspend(struct device *dev)
{
	struct mt6395_chip *chip = dev_get_drvdata(dev);

	if (device_may_wakeup(dev))
		enable_irq_wake(chip->irq);

	return 0;
}

static int mt6395_resume(struct device *dev)
{
	struct mt6395_chip *chip = dev_get_drvdata(dev);

	if (device_may_wakeup(dev))
		disable_irq_wake(chip->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt6395_pm_ops, mt6395_suspend, mt6395_resume);

static const struct of_device_id mt6395_match_table[] = {
	{ .compatible = "mediatek,mt6395-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6395_match_table);

static const struct i2c_device_id mt6395_dev_id[] = {
	{ "mt6395-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mt6395_dev_id);

static struct i2c_driver mt6395_i2c_driver = {
	.driver = {
		.name = "mt6395-regulator",
		.of_match_table = mt6395_match_table,
		.pm = pm_sleep_ptr(&mt6395_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = mt6395_i2c_probe,
	.id_table = mt6395_dev_id,
};
module_i2c_driver(mt6395_i2c_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("ShuFan Lee <shufan_lee@richtek.com>");
MODULE_DESCRIPTION("Regulator driver for MT6395");
