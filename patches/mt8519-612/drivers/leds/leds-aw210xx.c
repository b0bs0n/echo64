// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW21018 18-channel / 6-RGB-module I2C LED controller driver
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/led-class-multicolor.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#define AW21018_MAX_MODULES	6
#define AW21018_CHANNELS_PER_MOD 3

#define AW21018_REG_GCR		0x20
#define AW21018_REG_BR_BASE	0x21
#define AW21018_REG_UPDATE	0x45
#define AW21018_REG_SL_BASE	0x46
#define AW21018_REG_GCCR	0x58
#define AW21018_REG_GCR2	0x61
#define AW21018_REG_RST		0x70
#define AW21018_MAX_REG		0x8b

#define AW21018_CHIP_ENABLE	BIT(0)
#define AW21018_RGBMD_ENABLE	BIT(0)
#define AW21018_SW_RESET	0x00
#define AW21018_UPDATE_TRIGGER	0x00
#define AW21018_DEFAULT_GCCR	0xff

struct aw210xx_led {
	struct aw210xx *priv;
	struct led_classdev_mc mc_cdev;
	struct mc_subled subleds[AW21018_CHANNELS_PER_MOD];
	u8 module;
	u8 rgb_map[AW21018_CHANNELS_PER_MOD];
	char name[64];
};

struct aw210xx {
	struct i2c_client *client;
	struct regmap *regmap;
	struct regulator *vled;
	struct gpio_desc *enable_gpio;
	struct mutex lock;
	u32 max_brightness;
	size_t num_leds;
	struct aw210xx_led leds[] __counted_by(num_leds);
};

static const struct regmap_config aw21018_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = AW21018_MAX_REG,
	.cache_type = REGCACHE_NONE,
};

static int aw210xx_brightness_set(struct led_classdev *cdev,
				  enum led_brightness brightness)
{
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(cdev);
	struct aw210xx_led *led = container_of(mc_cdev, struct aw210xx_led, mc_cdev);
	struct aw210xx *priv = led->priv;
	u8 color[AW21018_CHANNELS_PER_MOD];
	u8 scaled_br;
	int i, ret;

	led_mc_calc_color_components(mc_cdev, brightness);

	for (i = 0; i < AW21018_CHANNELS_PER_MOD; i++)
		color[led->rgb_map[i]] = clamp_val(mc_cdev->subled_info[i].brightness, 0, 255);

	scaled_br = DIV_ROUND_CLOSEST(brightness * priv->max_brightness, 255);

	mutex_lock(&priv->lock);

	ret = regmap_bulk_write(priv->regmap,
				AW21018_REG_SL_BASE + led->module * AW21018_CHANNELS_PER_MOD,
				color, sizeof(color));
	if (ret)
		goto out_unlock;

	ret = regmap_write(priv->regmap,
			   AW21018_REG_BR_BASE + led->module * 2,
			   scaled_br);
	if (ret)
		goto out_unlock;

	ret = regmap_write(priv->regmap, AW21018_REG_UPDATE, AW21018_UPDATE_TRIGGER);

out_unlock:
	mutex_unlock(&priv->lock);
	return ret;
}

static ssize_t global_current_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct aw210xx *priv = dev_get_drvdata(dev);
	unsigned int val = 0;
	int ret;

	mutex_lock(&priv->lock);
	ret = regmap_read(priv->regmap, AW21018_REG_GCCR, &val);
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t global_current_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct aw210xx *priv = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val > 255)
		return -EINVAL;

	mutex_lock(&priv->lock);
	ret = regmap_write(priv->regmap, AW21018_REG_GCCR, val);
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	return count;
}

static DEVICE_ATTR_RW(global_current);

static struct attribute *aw210xx_attrs[] = {
	&dev_attr_global_current.attr,
	NULL
};
ATTRIBUTE_GROUPS(aw210xx);

static void aw210xx_shutdown_dev(void *data)
{
	struct aw210xx *priv = data;

	regmap_write(priv->regmap, AW21018_REG_GCR, 0);
	if (priv->enable_gpio)
		gpiod_set_value_cansleep(priv->enable_gpio, 0);
	if (priv->vled)
		regulator_disable(priv->vled);
}

static int aw210xx_hw_init(struct aw210xx *priv)
{
	int ret;

	if (priv->vled) {
		ret = regulator_enable(priv->vled);
		if (ret)
			return ret;
	}

	if (priv->enable_gpio) {
		gpiod_set_value_cansleep(priv->enable_gpio, 1);
		usleep_range(500, 700);
	} else {
		ret = regmap_write(priv->regmap, AW21018_REG_RST, AW21018_SW_RESET);
		if (ret)
			return ret;
		usleep_range(500, 1000);
	}

	ret = regmap_write(priv->regmap, AW21018_REG_GCR, AW21018_CHIP_ENABLE);
	if (ret)
		return ret;

	ret = regmap_write(priv->regmap, AW21018_REG_GCCR, AW21018_DEFAULT_GCCR);
	if (ret)
		return ret;

	return regmap_write(priv->regmap, AW21018_REG_GCR2, AW21018_RGBMD_ENABLE);
}

static int aw210xx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct aw210xx *priv;
	struct fwnode_handle *child;
	size_t count, idx = 0;
	int ret;

	count = device_get_child_node_count(dev);
	if (!count || count > AW21018_MAX_MODULES)
		return dev_err_probe(dev, -EINVAL, "invalid LED count %zu\n", count);

	priv = devm_kzalloc(dev, struct_size(priv, leds, count), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	priv->num_leds = count;
	mutex_init(&priv->lock);
	dev_set_drvdata(dev, priv);

	priv->regmap = devm_regmap_init_i2c(client, &aw21018_regmap_config);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);

	priv->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(priv->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->enable_gpio),
				     "failed to get enable GPIO\n");

	priv->vled = devm_regulator_get_optional(dev, "vled");
	if (IS_ERR(priv->vled)) {
		if (PTR_ERR(priv->vled) == -ENODEV)
			priv->vled = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(priv->vled),
					     "failed to get vled supply\n");
	}

	if (device_property_read_u32(dev, "max-brightness", &priv->max_brightness))
		priv->max_brightness = 255;
	priv->max_brightness = clamp_t(u32, priv->max_brightness, 1, 255);

	ret = aw210xx_hw_init(priv);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize AW21018\n");

	ret = devm_add_action_or_reset(dev, aw210xx_shutdown_dev, priv);
	if (ret)
		return ret;

	device_for_each_child_node(dev, child) {
		struct aw210xx_led *led = &priv->leds[idx++];
		struct led_init_data init_data = { .fwnode = child };
		const char *label = NULL;
		u32 mod;

		ret = fwnode_property_read_u32(child, "aw,led-module", &mod);
		if (ret || mod >= AW21018_MAX_MODULES) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, ret ?: -EINVAL,
					     "invalid aw,led-module\n");
		}

		led->priv = priv;
		led->module = mod;
		led->rgb_map[0] = 0;
		led->rgb_map[1] = 1;
		led->rgb_map[2] = 2;
		fwnode_property_read_u8_array(child, "rgb-map", led->rgb_map,
					      AW21018_CHANNELS_PER_MOD);
		if (led->rgb_map[0] >= 3 || led->rgb_map[1] >= 3 || led->rgb_map[2] >= 3) {
			fwnode_handle_put(child);
			return -EINVAL;
		}

		led->subleds[0].color_index = LED_COLOR_ID_RED;
		led->subleds[1].color_index = LED_COLOR_ID_GREEN;
		led->subleds[2].color_index = LED_COLOR_ID_BLUE;
		led->mc_cdev.num_colors = AW21018_CHANNELS_PER_MOD;
		led->mc_cdev.subled_info = led->subleds;

		if (!fwnode_property_read_string(child, "label", &label))
			snprintf(led->name, sizeof(led->name), "aw21018:%s", label);
		else
			snprintf(led->name, sizeof(led->name), "aw21018:led%zu", idx - 1);

		led->mc_cdev.led_cdev.name = led->name;
		led->mc_cdev.led_cdev.max_brightness = 255;
		led->mc_cdev.led_cdev.brightness_set_blocking = aw210xx_brightness_set;
		fwnode_property_read_string(child, "linux,default-trigger",
					    &led->mc_cdev.led_cdev.default_trigger);

		ret = devm_led_classdev_multicolor_register_ext(dev, &led->mc_cdev,
								&init_data);
		if (ret) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, ret,
					     "failed to register LED %s\n", led->name);
		}
	}

	return 0;
}

static const struct i2c_device_id aw210xx_id[] = {
	{ "aw21018", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, aw210xx_id);

static const struct of_device_id aw210xx_of_match[] = {
	{ .compatible = "aw,aw21018" },
	{ .compatible = "awinic,aw21018" },
	{}
};
MODULE_DEVICE_TABLE(of, aw210xx_of_match);

static struct i2c_driver aw210xx_driver = {
	.driver = {
		.name = "aw21018",
		.of_match_table = aw210xx_of_match,
		.dev_groups = aw210xx_groups,
	},
	.probe = aw210xx_probe,
	.id_table = aw210xx_id,
};
module_i2c_driver(aw210xx_driver);

MODULE_DESCRIPTION("Awinic AW21018 multicolor LED driver");
MODULE_LICENSE("GPL");
