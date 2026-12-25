// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lumissil IS31FL3246 36-channel LED driver
 *
 * Copyright (c) 2021 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * Ported to the multicolor LED class. Each "issi,led-module" child becomes one
 * RGB LED; a "frame-channel-map" child becomes a plain LED for bank brightness
 * plus a "frame" device attribute that writes all channels at once.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define IS31FL3246_I2C_NAME	"is31fl3246_led"

#define REG_CONTROL		0x00
#define REG_HF_PWM_BASE		0x01	/* HFP_L/HFP_H pairs, one per channel */
#define REG_LF_PWM_BASE		0x49	/* one LFP byte per channel */
#define REG_UPDATE		0x6d
#define REG_GCCR_G		0x6e
#define REG_GCCR_R		0x6f
#define REG_GCCR_B		0x70
#define REG_PDCPR		0x71
#define REG_RESET		0x7f

#define CTRL_SSD		BIT(0)
#define CTRL_PMS		BIT(1)
#define CTRL_HFPS		GENMASK(5, 4)
#define CTRL_RGBM		BIT(6)

#define PDCPR_PS		GENMASK(5, 0)
#define PDCPR_HLS		BIT(6)
#define PDCPR_PDE		BIT(7)

#define IS31FL3246_SW_RESET		0x00
#define IS31FL3246_UPDATE_TRIGGER	0x00
#define IS31FL3246_GCCR_DEFAULT		0xff
#define IS31FL3246_STARTUP_BR		0xff
#define IS31FL3246_HF_PWM_H_DEFAULT	0x00

#define IS31FL3246_CHANNELS		36
#define IS31FL3246_MODULES		12
#define IS31FL3246_COLORS		3	/* red, green, blue */

#define IS31FL3246_PWM_SCALING_MAX	0x7f
#define IS31FL3246_PWM_SCALING_DEFAULT	0x7f7f7f
#define IS31FL3246_PWM_LIMIT_DEFAULT	0xffffff

struct is31fl3246;

struct is31fl3246_led {
	struct is31fl3246 *priv;
	struct led_classdev_mc mc_cdev;
	struct mc_subled subled[IS31FL3246_COLORS];
	u8 module;
	/* rgb_map[color] is the channel offset of that color within the module */
	u8 rgb_map[IS31FL3246_COLORS];
};

struct is31fl3246 {
	struct i2c_client *client;
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
	struct regulator *vled;
	/* Serializes PWM writes with the update trigger and calibration state */
	struct mutex lock;
	bool powered;

	bool calib_enable;
	u8 pwm_scaling[IS31FL3246_COLORS];
	u8 pwm_limit[IS31FL3246_COLORS];

	struct led_classdev frame_cdev;
	unsigned int frame_len;
	u8 frame_map[IS31FL3246_CHANNELS];
	u8 frame[IS31FL3246_CHANNELS];

	unsigned int num_leds;
	struct is31fl3246_led leds[] __counted_by(num_leds);
};

static const struct reg_default is31fl3246_reg_defs[] = {
	{ REG_CONTROL, 0x00 },
	{ REG_HF_PWM_BASE, 0x00 },
	{ REG_LF_PWM_BASE, 0x00 },
	{ REG_UPDATE, IS31FL3246_UPDATE_TRIGGER },
	{ REG_GCCR_G, 0x00 },
	{ REG_GCCR_R, 0x00 },
	{ REG_GCCR_B, 0x00 },
	{ REG_PDCPR, 0x00 },
	{ REG_RESET, 0x00 },
};

/* Never modified; probe works on a per-device copy */
static const struct regmap_config is31fl3246_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = REG_RESET,
	.reg_defaults = is31fl3246_reg_defs,
	.num_reg_defaults = ARRAY_SIZE(is31fl3246_reg_defs),
	.cache_type = REGCACHE_MAPLE,
};

/* Apply the per-color PWM scaling and ceiling; caller holds priv->lock */
static u8 is31fl3246_calib(struct is31fl3246 *priv, unsigned int color, unsigned int val)
{
	if (!priv->calib_enable)
		return min_t(unsigned int, val, U8_MAX);

	val = val * priv->pwm_scaling[color] / IS31FL3246_PWM_SCALING_MAX;
	return min_t(unsigned int, val, priv->pwm_limit[color]);
}

static int is31fl3246_update(struct is31fl3246 *priv)
{
	return regmap_write(priv->regmap, REG_UPDATE, IS31FL3246_UPDATE_TRIGGER);
}

static struct is31fl3246_led *mc_to_led(struct led_classdev *cdev)
{
	return container_of(lcdev_to_mccdev(cdev), struct is31fl3246_led, mc_cdev);
}

/*
 * The chip multiplies HF PWM by LF PWM, so brightness goes to the module's
 * HF PWM register and the color intensities go to its three LF PWM registers,
 * as in the vendor driver.
 */
static int is31fl3246_mc_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct is31fl3246_led *led = mc_to_led(cdev);
	struct is31fl3246 *priv = led->priv;
	u8 lf[IS31FL3246_COLORS];
	unsigned int i;
	int ret;

	guard(mutex)(&priv->lock);

	for (i = 0; i < IS31FL3246_COLORS; i++)
		lf[led->rgb_map[i]] = is31fl3246_calib(priv, i, led->subled[i].intensity);

	ret = regmap_bulk_write(priv->regmap, REG_LF_PWM_BASE + led->module * IS31FL3246_COLORS,
				lf, IS31FL3246_COLORS);
	if (ret)
		return ret;

	ret = regmap_write(priv->regmap, REG_HF_PWM_BASE + led->module * 2, brightness);
	if (ret)
		return ret;

	return is31fl3246_update(priv);
}

static enum led_brightness is31fl3246_mc_get(struct led_classdev *cdev)
{
	struct is31fl3246_led *led = mc_to_led(cdev);
	struct is31fl3246 *priv = led->priv;
	unsigned int val;
	int ret;

	guard(mutex)(&priv->lock);

	ret = regmap_read(priv->regmap, REG_HF_PWM_BASE + led->module * 2, &val);
	return ret ? ret : val;
}

/* No real bank register: set every channel's HFP_L and keep HFP_H at default */
static int is31fl3246_frame_brightness_set(struct led_classdev *cdev,
					   enum led_brightness brightness)
{
	struct is31fl3246 *priv = container_of(cdev, struct is31fl3246, frame_cdev);
	u8 hf[IS31FL3246_CHANNELS * 2];
	unsigned int i;
	int ret;

	for (i = 0; i < IS31FL3246_CHANNELS; i++) {
		hf[2 * i] = brightness;
		hf[2 * i + 1] = IS31FL3246_HF_PWM_H_DEFAULT;
	}

	guard(mutex)(&priv->lock);

	ret = regmap_bulk_write(priv->regmap, REG_HF_PWM_BASE, hf, sizeof(hf));
	if (ret)
		return ret;

	return is31fl3246_update(priv);
}

static enum led_brightness is31fl3246_frame_brightness_get(struct led_classdev *cdev)
{
	struct is31fl3246 *priv = container_of(cdev, struct is31fl3246, frame_cdev);
	u8 hf[IS31FL3246_CHANNELS * 2];
	unsigned int i, sum = 0;
	int ret = 0;

	scoped_guard(mutex, &priv->lock)
		ret = regmap_bulk_read(priv->regmap, REG_HF_PWM_BASE, hf, sizeof(hf));
	if (ret)
		return ret;

	for (i = 0; i < IS31FL3246_CHANNELS; i++)
		sum += hf[2 * i];

	return sum / IS31FL3246_CHANNELS;
}

static int is31fl3246_write_frame(struct is31fl3246 *priv, const u8 *vals)
{
	u8 lf[IS31FL3246_CHANNELS] = { };
	unsigned int i;
	int ret;

	guard(mutex)(&priv->lock);

	/* Calibration colors follow the logical frame order: R, G, B, R, ... */
	for (i = 0; i < priv->frame_len; i++)
		lf[priv->frame_map[i]] = is31fl3246_calib(priv, i % IS31FL3246_COLORS, vals[i]);

	ret = regmap_bulk_write(priv->regmap, REG_LF_PWM_BASE, lf, sizeof(lf));
	if (ret)
		return ret;

	ret = is31fl3246_update(priv);
	if (ret)
		return ret;

	memcpy(priv->frame, vals, priv->frame_len);
	return 0;
}

/* sysfs */

static ssize_t frame_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t len)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	u8 vals[IS31FL3246_CHANNELS];
	unsigned int i, val;
	int used, ret;

	for (i = 0; i < priv->frame_len; i++) {
		if (sscanf(buf, "%u%n", &val, &used) != 1 || val > U8_MAX)
			return -EINVAL;
		vals[i] = val;
		buf += used;
	}
	if (*skip_spaces(buf))
		return -EINVAL;

	ret = is31fl3246_write_frame(priv, vals);
	return ret ? ret : len;
}

static ssize_t frame_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	unsigned int i;
	int len = 0;

	guard(mutex)(&priv->lock);

	for (i = 0; i < priv->frame_len; i++)
		len += sysfs_emit_at(buf, len, "%u%c", priv->frame[i],
				     i + 1 < priv->frame_len ? ' ' : '\n');
	return len;
}
static DEVICE_ATTR_RW(frame);

static ssize_t is31fl3246_field_store(struct device *dev, const char *buf, size_t len,
				      unsigned int reg, unsigned int mask)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret)
		return ret;
	if (val > (mask >> __ffs(mask)))
		return -EINVAL;

	guard(mutex)(&priv->lock);

	ret = regmap_write_bits(priv->regmap, reg, mask, val << __ffs(mask));
	return ret ? ret : len;
}

#define IS31FL3246_FIELD_ATTR(_name, _reg, _mask)					\
static ssize_t _name##_store(struct device *dev, struct device_attribute *attr,	\
			     const char *buf, size_t len)				\
{											\
	return is31fl3246_field_store(dev, buf, len, _reg, _mask);			\
}											\
static DEVICE_ATTR_WO(_name)

IS31FL3246_FIELD_ATTR(control_ssd_en, REG_CONTROL, CTRL_SSD);
IS31FL3246_FIELD_ATTR(control_pms, REG_CONTROL, CTRL_PMS);
IS31FL3246_FIELD_ATTR(control_hfps, REG_CONTROL, CTRL_HFPS);
IS31FL3246_FIELD_ATTR(control_rgbm, REG_CONTROL, CTRL_RGBM);
IS31FL3246_FIELD_ATTR(phase_hls, REG_PDCPR, PDCPR_HLS);
IS31FL3246_FIELD_ATTR(phase_pde, REG_PDCPR, PDCPR_PDE);
IS31FL3246_FIELD_ATTR(phase_clock_ps, REG_PDCPR, PDCPR_PS);

static int is31fl3246_read_locked(struct is31fl3246 *priv, unsigned int reg, unsigned int *val)
{
	guard(mutex)(&priv->lock);
	return regmap_read(priv->regmap, reg, val);
}

static ssize_t control_register_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	unsigned int val;
	int ret;

	ret = is31fl3246_read_locked(dev_get_drvdata(dev), REG_CONTROL, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%x SSD(%lu) PMS(%lu)  HFPS(%lu) RGBM(%lu)\n", val,
			  FIELD_GET(CTRL_SSD, val), FIELD_GET(CTRL_PMS, val),
			  FIELD_GET(CTRL_HFPS, val), FIELD_GET(CTRL_RGBM, val));
}
static DEVICE_ATTR_RO(control_register);

static ssize_t phase_register_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int val;
	int ret;

	ret = is31fl3246_read_locked(dev_get_drvdata(dev), REG_PDCPR, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%x HLS(%lu) PDE(%lu)  PS(%lu)\n", val,
			  FIELD_GET(PDCPR_HLS, val), FIELD_GET(PDCPR_PDE, val),
			  FIELD_GET(PDCPR_PS, val));
}
static DEVICE_ATTR_RO(phase_register);

/* Input and output are "R G B"; the registers are ordered G, R, B */
static ssize_t global_current_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	unsigned int r, g, b;
	u8 gccr[3];
	int ret;

	if (sscanf(buf, "%u %u %u", &r, &g, &b) != 3 || r > U8_MAX || g > U8_MAX || b > U8_MAX)
		return -EINVAL;

	gccr[0] = g;
	gccr[1] = r;
	gccr[2] = b;

	guard(mutex)(&priv->lock);

	ret = regmap_bulk_write(priv->regmap, REG_GCCR_G, gccr, sizeof(gccr));
	return ret ? ret : len;
}

static ssize_t global_current_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	u8 gccr[3];
	int ret = 0;

	scoped_guard(mutex, &priv->lock)
		ret = regmap_bulk_read(priv->regmap, REG_GCCR_G, gccr, sizeof(gccr));
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u %u %u\n", gccr[1], gccr[0], gccr[2]);
}
static DEVICE_ATTR_RW(global_current);

static void is31fl3246_unpack_rgb(u8 *rgb, u32 packed)
{
	rgb[0] = (packed >> 16) & 0xff;
	rgb[1] = (packed >> 8) & 0xff;
	rgb[2] = packed & 0xff;
}

static u32 is31fl3246_pack_rgb(const u8 *rgb)
{
	return rgb[0] << 16 | rgb[1] << 8 | rgb[2];
}

static ssize_t ledcalibenable_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	guard(mutex)(&priv->lock);
	priv->calib_enable = enable;
	return len;
}

static ssize_t ledcalibenable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", priv->calib_enable);
}
static DEVICE_ATTR_RW(ledcalibenable);

static ssize_t is31fl3246_rgb_store(struct device *dev, const char *buf, size_t len, u8 *rgb)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 16, &val);
	if (ret)
		return ret;
	if (val > 0xffffff)
		return -EINVAL;

	guard(mutex)(&priv->lock);
	is31fl3246_unpack_rgb(rgb, val);
	return len;
}

static ssize_t ledpwmscaling_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t len)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);

	return is31fl3246_rgb_store(dev, buf, len, priv->pwm_scaling);
}

static ssize_t ledpwmscaling_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%06x\n", is31fl3246_pack_rgb(priv->pwm_scaling));
}
static DEVICE_ATTR_RW(ledpwmscaling);

static ssize_t ledpwmmaxlimit_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);

	return is31fl3246_rgb_store(dev, buf, len, priv->pwm_limit);
}

static ssize_t ledpwmmaxlimit_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct is31fl3246 *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%06x\n", is31fl3246_pack_rgb(priv->pwm_limit));
}
static DEVICE_ATTR_RW(ledpwmmaxlimit);

static struct attribute *is31fl3246_attrs[] = {
	&dev_attr_ledcalibenable.attr,
	&dev_attr_ledpwmscaling.attr,
	&dev_attr_ledpwmmaxlimit.attr,
	&dev_attr_global_current.attr,
	&dev_attr_control_register.attr,
	&dev_attr_control_ssd_en.attr,
	&dev_attr_control_pms.attr,
	&dev_attr_control_hfps.attr,
	&dev_attr_control_rgbm.attr,
	&dev_attr_phase_register.attr,
	&dev_attr_phase_hls.attr,
	&dev_attr_phase_pde.attr,
	&dev_attr_phase_clock_ps.attr,
	&dev_attr_frame.attr,
	NULL
};

static umode_t is31fl3246_attr_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct is31fl3246 *priv = dev_get_drvdata(kobj_to_dev(kobj));

	if (attr == &dev_attr_frame.attr && !priv->frame_len)
		return 0;

	return attr->mode;
}

static const struct attribute_group is31fl3246_group = {
	.attrs = is31fl3246_attrs,
	.is_visible = is31fl3246_attr_visible,
};
__ATTRIBUTE_GROUPS(is31fl3246);

/* Device tree */

static void is31fl3246_parse_calib(struct is31fl3246 *priv)
{
	struct device *dev = &priv->client->dev;
	u32 scaling = IS31FL3246_PWM_SCALING_DEFAULT;
	u32 limit = IS31FL3246_PWM_LIMIT_DEFAULT;
	const char *prop;
	int enable;

	/* "<enable> <0xRRGGBB scaling> <0xRRGGBB limit>", per-unit, set by the bootloader */
	if (!device_property_read_string(dev, "ledcalibparams", &prop)) {
		if (sscanf(prop, "%d %x %x", &enable, &scaling, &limit) == 3) {
			priv->calib_enable = enable;
		} else {
			dev_warn(dev, "malformed ledcalibparams, using defaults\n");
			scaling = IS31FL3246_PWM_SCALING_DEFAULT;
			limit = IS31FL3246_PWM_LIMIT_DEFAULT;
		}
	}

	is31fl3246_unpack_rgb(priv->pwm_scaling, scaling);
	is31fl3246_unpack_rgb(priv->pwm_limit, limit);
}

static int is31fl3246_parse_frame(struct is31fl3246 *priv, struct fwnode_handle *child)
{
	struct device *dev = &priv->client->dev;
	int count, ret, i;

	if (priv->frame_len)
		return dev_err_probe(dev, -EINVAL, "only one frame node is supported\n");

	count = fwnode_property_count_u8(child, "frame-channel-map");
	if (count <= 0 || count > IS31FL3246_CHANNELS)
		return dev_err_probe(dev, -EINVAL, "invalid frame-channel-map size %d\n", count);

	ret = fwnode_property_read_u8_array(child, "frame-channel-map", priv->frame_map, count);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read frame-channel-map\n");

	for (i = 0; i < count; i++) {
		if (priv->frame_map[i] >= IS31FL3246_CHANNELS) {
			dev_warn(dev, "invalid frame-channel-map entry %u at %d\n",
				 priv->frame_map[i], i);
			priv->frame_map[i] = i;
		}
	}

	priv->frame_len = count;
	return 0;
}

static int is31fl3246_parse_led(struct is31fl3246 *priv, struct fwnode_handle *child,
				struct is31fl3246_led *led)
{
	struct device *dev = &priv->client->dev;
	u32 module;
	int count, ret, i;

	ret = fwnode_property_read_u32(child, "issi,led-module", &module);
	if (ret)
		return dev_err_probe(dev, ret, "missing issi,led-module\n");
	if (module >= IS31FL3246_MODULES)
		return dev_err_probe(dev, -EINVAL, "invalid issi,led-module %u\n", module);

	count = fwnode_property_count_u8(child, "rgb-map");
	if (count < 0) {
		for (i = 0; i < IS31FL3246_COLORS; i++)
			led->rgb_map[i] = i;
	} else if (count == IS31FL3246_COLORS) {
		ret = fwnode_property_read_u8_array(child, "rgb-map", led->rgb_map, count);
		if (ret)
			return dev_err_probe(dev, ret, "failed to read rgb-map\n");
		for (i = 0; i < IS31FL3246_COLORS; i++)
			if (led->rgb_map[i] >= IS31FL3246_COLORS)
				return dev_err_probe(dev, -EINVAL, "invalid rgb-map entry %u\n",
						     led->rgb_map[i]);
	} else {
		return dev_err_probe(dev, -EINVAL, "invalid rgb-map size %d\n", count);
	}

	led->priv = priv;
	led->module = module;
	return 0;
}

/* Power and chip setup */

static void is31fl3246_power_off(void *data)
{
	struct is31fl3246 *priv = data;

	guard(mutex)(&priv->lock);

	if (!priv->powered)
		return;

	if (regmap_update_bits(priv->regmap, REG_CONTROL, CTRL_SSD, 0))
		dev_err(&priv->client->dev, "failed to enter shutdown\n");

	gpiod_set_value_cansleep(priv->enable_gpio, 0);

	if (priv->vled)
		regulator_disable(priv->vled);

	priv->powered = false;
}

static int is31fl3246_power_on(struct is31fl3246 *priv)
{
	struct device *dev = &priv->client->dev;
	unsigned int reg;
	int ret;

	if (priv->vled) {
		ret = regulator_enable(priv->vled);
		if (ret)
			return dev_err_probe(dev, ret, "failed to enable vled\n");
	}
	priv->powered = true;

	ret = devm_add_action_or_reset(dev, is31fl3246_power_off, priv);
	if (ret)
		return ret;

	if (priv->enable_gpio) {
		gpiod_set_value_cansleep(priv->enable_gpio, 1);
		/* tEN_H */
		usleep_range(500, 700);
	} else {
		ret = regmap_write(priv->regmap, REG_RESET, IS31FL3246_SW_RESET);
		if (ret)
			return dev_err_probe(dev, ret, "failed to reset\n");
	}

	/* Normal operation, 8-bit HF PWM, RGB group brightness */
	ret = regmap_write(priv->regmap, REG_CONTROL, CTRL_SSD | CTRL_RGBM);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable chip\n");

	for (reg = REG_GCCR_G; reg <= REG_GCCR_B; reg++) {
		ret = regmap_write(priv->regmap, reg, IS31FL3246_GCCR_DEFAULT);
		if (ret)
			return ret;
	}

	/* HFP_H = 0 selects HFP + LFP mode on every channel */
	for (reg = REG_HF_PWM_BASE + 1; reg < REG_LF_PWM_BASE; reg += 2) {
		ret = regmap_write(priv->regmap, reg, IS31FL3246_HF_PWM_H_DEFAULT);
		if (ret)
			return ret;
	}

	return is31fl3246_update(priv);
}

static int is31fl3246_register_led(struct is31fl3246 *priv, struct fwnode_handle *child,
				   struct is31fl3246_led *led)
{
	struct device *dev = &priv->client->dev;
	struct led_init_data init_data = {
		.fwnode = child,
		.devicename = priv->client->name,
		.default_label = ":",
	};
	struct led_classdev *cdev = &led->mc_cdev.led_cdev;
	static const unsigned int colors[IS31FL3246_COLORS] = {
		LED_COLOR_ID_RED, LED_COLOR_ID_GREEN, LED_COLOR_ID_BLUE,
	};
	unsigned int i;
	int ret = 0;

	for (i = 0; i < IS31FL3246_COLORS; i++) {
		led->subled[i].color_index = colors[i];
		led->subled[i].channel = led->module * IS31FL3246_COLORS + led->rgb_map[i];
	}
	led->mc_cdev.subled_info = led->subled;
	led->mc_cdev.num_colors = IS31FL3246_COLORS;

	cdev->color = LED_COLOR_ID_RGB;
	cdev->max_brightness = LED_FULL;
	cdev->brightness_set_blocking = is31fl3246_mc_set;
	cdev->brightness_get = is31fl3246_mc_get;

	/* The vendor driver starts each module at full HF PWM with colors off */
	scoped_guard(mutex, &priv->lock) {
		ret = regmap_write(priv->regmap, REG_HF_PWM_BASE + led->module * 2,
				   IS31FL3246_STARTUP_BR);
		if (!ret)
			ret = is31fl3246_update(priv);
	}
	if (ret)
		return ret;

	ret = devm_led_classdev_multicolor_register_ext(dev, &led->mc_cdev, &init_data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register LED module %u\n", led->module);

	return 0;
}

static int is31fl3246_register_frame(struct is31fl3246 *priv, struct fwnode_handle *child)
{
	struct device *dev = &priv->client->dev;
	struct led_init_data init_data = {
		.fwnode = child,
		.devicename = priv->client->name,
		.default_label = ":",
	};
	struct led_classdev *cdev = &priv->frame_cdev;
	int ret;

	cdev->max_brightness = LED_FULL;
	cdev->brightness_set_blocking = is31fl3246_frame_brightness_set;
	cdev->brightness_get = is31fl3246_frame_brightness_get;

	ret = is31fl3246_frame_brightness_set(cdev, IS31FL3246_STARTUP_BR);
	if (ret)
		return ret;

	ret = devm_led_classdev_register_ext(dev, cdev, &init_data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register frame LED\n");

	return 0;
}

static int is31fl3246_probe(struct i2c_client *client)
{
	struct regmap_config regmap_cfg = is31fl3246_regmap_config;
	struct device *dev = &client->dev;
	struct is31fl3246 *priv;
	unsigned int count, n = 0;
	int ret;

	count = device_get_child_node_count(dev);
	if (!count)
		return dev_err_probe(dev, -ENODEV, "no LEDs defined\n");

	priv = devm_kzalloc(dev, struct_size(priv, leds, count), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->num_leds = count;
	priv->client = client;
	i2c_set_clientdata(client, priv);

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	/* Lets reads reach the hardware when something else may drive the chip */
	if (device_property_read_bool(dev, "regmap-read-cache-disable"))
		regmap_cfg.cache_type = REGCACHE_NONE;

	priv->regmap = devm_regmap_init_i2c(client, &regmap_cfg);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(dev, PTR_ERR(priv->regmap), "failed to init regmap\n");

	priv->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(priv->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->enable_gpio), "failed to get enable GPIO\n");

	priv->vled = devm_regulator_get_optional(dev, "vled");
	if (IS_ERR(priv->vled)) {
		ret = PTR_ERR(priv->vled);
		if (ret != -ENODEV)
			return dev_err_probe(dev, ret, "failed to get vled supply\n");
		priv->vled = NULL;
	}

	is31fl3246_parse_calib(priv);

	device_for_each_child_node_scoped(dev, child) {
		if (fwnode_property_present(child, "frame-channel-map"))
			ret = is31fl3246_parse_frame(priv, child);
		else
			ret = is31fl3246_parse_led(priv, child, &priv->leds[n++]);
		if (ret)
			return ret;
	}

	ret = is31fl3246_power_on(priv);
	if (ret)
		return ret;

	n = 0;
	device_for_each_child_node_scoped(dev, child) {
		if (fwnode_property_present(child, "frame-channel-map"))
			ret = is31fl3246_register_frame(priv, child);
		else
			ret = is31fl3246_register_led(priv, child, &priv->leds[n++]);
		if (ret)
			return ret;
	}

	return 0;
}

static void is31fl3246_shutdown(struct i2c_client *client)
{
	is31fl3246_power_off(i2c_get_clientdata(client));
}

static const struct i2c_device_id is31fl3246_id[] = {
	{ "is31fl3246" },
	{ IS31FL3246_I2C_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, is31fl3246_id);

static const struct of_device_id is31fl3246_of_match[] = {
	{ .compatible = "issi,is31fl3246" },
	{ }
};
MODULE_DEVICE_TABLE(of, is31fl3246_of_match);

static struct i2c_driver is31fl3246_driver = {
	.driver = {
		.name = IS31FL3246_I2C_NAME,
		.of_match_table = is31fl3246_of_match,
		.dev_groups = is31fl3246_groups,
	},
	.probe = is31fl3246_probe,
	.shutdown = is31fl3246_shutdown,
	.id_table = is31fl3246_id,
};
module_i2c_driver(is31fl3246_driver);

MODULE_DESCRIPTION("Lumissil IS31FL3246 LED driver");
MODULE_LICENSE("GPL");
