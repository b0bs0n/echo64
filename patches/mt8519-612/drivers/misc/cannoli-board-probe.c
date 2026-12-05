// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multi-SKU I2C hardware detector for MT8519 Echo Dot 5th Gen (cannoli).
 *
 * Production Echo Dot 5 boards ship with interchangeable I2C parts across
 * three subsystems:
 *   - LED ring (i2c0 @ 0x31): ISSI IS31FL3246 or TI LP5036
 *   - Speaker amp (i2c3 @ 0x38 / 0x3e): Maxim MAX98396 or TI TAS2764
 *   - Mic ADC (i2c4 @ 0x10 / 0x4c): AKM AK5704 or TI TLV320ADC5140
 *
 * All candidate nodes start with status = "disabled" alongside /sound. Once
 * the I2C buses, GPIOs, and regulators are ready, this driver probes each
 * subsystem read-only and applies an official mainline of_changeset to enable
 * the fitted devices and point /sound at the detected codecs.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define LP5036_DEV_CFG0		0x00
#define LP5036_DEV_CFG1		0x01
#define LP5036_LED_CFG1		0x03

struct cannoli_board_priv {
	struct of_changeset cset_i2c;
	struct of_changeset cset_snd;
	bool cset_i2c_applied;
	bool cset_snd_applied;
};

static bool ring_is_lp5036(int cfg0, int cfg1, int led_cfg1)
{
	if (cfg0 < 0 || cfg1 < 0 || led_cfg1 < 0)
		return false;
	return (cfg0 & ~0x40) == 0 && (cfg1 & 0xfc) == 0x3c &&
	       (led_cfg1 & 0xf0) == 0;
}

static int smbus_read_reg(struct i2c_adapter *adap, u16 addr, u8 reg)
{
	union i2c_smbus_data d;
	int ret;

	ret = i2c_smbus_xfer(adap, addr, 0, I2C_SMBUS_READ, reg,
			     I2C_SMBUS_BYTE_DATA, &d);
	return ret < 0 ? ret : d.byte;
}

static bool i2c_node_acks(struct i2c_adapter *adap, struct device_node *np)
{
	u32 addr;
	u8 val = 0;
	struct i2c_msg msg;

	if (!adap || !np || of_property_read_u32(np, "reg", &addr))
		return false;

	msg.addr = addr;
	msg.flags = I2C_M_RD;
	msg.len = 1;
	msg.buf = &val;

	return i2c_transfer(adap, &msg, 1) == 1;
}

static struct i2c_adapter *adapter_of_child(struct device_node *child)
{
	struct device_node *bus;
	struct i2c_adapter *adap;

	if (!child)
		return NULL;
	bus = of_get_parent(child);
	if (!bus)
		return NULL;
	adap = of_get_i2c_adapter_by_node(bus);
	of_node_put(bus);
	return adap;
}

static int cset_set_prop(struct of_changeset *ocs, struct device_node *np,
			 const char *name, const void *val, int len)
{
	struct property *prop;
	int ret;

	prop = kzalloc(sizeof(*prop), GFP_KERNEL);
	if (!prop)
		return -ENOMEM;

	prop->name = kstrdup(name, GFP_KERNEL);
	prop->value = kmemdup(val, len, GFP_KERNEL);
	prop->length = len;
	if (!prop->name || !prop->value) {
		kfree(prop->name);
		kfree(prop->value);
		kfree(prop);
		return -ENOMEM;
	}

	if (of_find_property(np, name, NULL))
		ret = of_changeset_update_property(ocs, np, prop);
	else
		ret = of_changeset_add_property(ocs, np, prop);
	if (ret) {
		kfree(prop->name);
		kfree(prop->value);
		kfree(prop);
	}
	return ret;
}

static int cset_enable_node(struct of_changeset *ocs, struct device_node *np)
{
	static const char okay[] = "okay";

	return cset_set_prop(ocs, np, "status", okay, sizeof(okay));
}

static int cset_set_string(struct of_changeset *ocs, struct device_node *np,
			   const char *name, const char *str)
{
	return cset_set_prop(ocs, np, name, str, strlen(str) + 1);
}

static int cset_set_phandle(struct of_changeset *ocs, struct device_node *np,
			    const char *name, struct device_node *target)
{
	__be32 ph = cpu_to_be32(target->phandle);

	if (!target->phandle)
		return -EINVAL;
	return cset_set_prop(ocs, np, name, &ph, sizeof(ph));
}

static int cset_set_u32(struct of_changeset *ocs, struct device_node *np,
			const char *name, u32 val)
{
	__be32 v = cpu_to_be32(val);

	return cset_set_prop(ocs, np, name, &v, sizeof(v));
}

static int cset_enable_sound(struct device *dev, struct cannoli_board_priv *priv,
			     struct device_node *sound)
{
	int ret;

	if (of_device_is_available(sound))
		return 0;

	of_changeset_init(&priv->cset_snd);
	ret = cset_enable_node(&priv->cset_snd, sound);
	if (!ret)
		ret = of_changeset_apply(&priv->cset_snd);
	if (ret) {
		dev_err(dev, "failed to enable /sound: %d\n", ret);
		of_changeset_destroy(&priv->cset_snd);
		if (priv->cset_i2c_applied) {
			of_changeset_revert(&priv->cset_i2c);
			of_changeset_destroy(&priv->cset_i2c);
			priv->cset_i2c_applied = false;
		}
		return ret;
	}
	priv->cset_snd_applied = true;
	return 0;
}

static void cannoli_regulator_release(void *data)
{
	struct regulator *reg = data;

	regulator_disable(reg);
	regulator_put(reg);
}

static int cannoli_board_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct cannoli_board_priv *priv;
	struct device_node *ring_is31, *ring_lp50;
	struct device_node *amp_max, *amp_tas;
	struct device_node *adc_ak, *adc_ti;
	struct device_node *sound;
	struct device_node *pick_ring = NULL, *pick_amp = NULL, *pick_adc = NULL;
	struct i2c_adapter *adap_ring = NULL, *adap_amp = NULL, *adap_adc = NULL;
	struct regulator *vled = NULL, *adc_reset = NULL;
	struct gpio_desc *amp_reset = NULL;
	bool ring_need, amp_need, adc_need;
	int ret = 0;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	platform_set_drvdata(pdev, priv);

	ring_is31 = of_parse_phandle(np, "ring-is31fl3246", 0);
	ring_lp50 = of_parse_phandle(np, "ring-lp5036", 0);
	amp_max = of_parse_phandle(np, "amp-max98396", 0);
	amp_tas = of_parse_phandle(np, "amp-tas2764", 0);
	adc_ak = of_parse_phandle(np, "adc-ak5704", 0);
	adc_ti = of_parse_phandle(np, "adc-tlv320adc5140", 0);
	sound = of_parse_phandle(np, "sound-card", 0);

	if (!ring_is31 || !ring_lp50 || !amp_max || !amp_tas ||
	    !adc_ak || !adc_ti || !sound) {
		dev_err(dev, "missing required candidate phandles in DT\n");
		ret = -EINVAL;
		goto out_put_nodes;
	}

	ring_need = !of_device_is_available(ring_is31) && !of_device_is_available(ring_lp50);
	amp_need = !of_device_is_available(amp_max) && !of_device_is_available(amp_tas);
	adc_need = !of_device_is_available(adc_ak) && !of_device_is_available(adc_ti);

	/* Ensure all required I2C buses, GPIOs, and regulators are ready before probing */
	if (ring_need) {
		adap_ring = adapter_of_child(ring_is31);
		if (!adap_ring) {
			ret = -EPROBE_DEFER;
			goto out_cleanup;
		}
	}
	if (ring_need || of_device_is_available(ring_lp50)) {
		vled = regulator_get_optional(dev, "vled");
		if (IS_ERR(vled)) {
			ret = PTR_ERR(vled);
			vled = NULL;
			if (ret == -EPROBE_DEFER)
				goto out_cleanup;
			/* Optional: continue without explicit regulator */
			ret = 0;
		}
	}

	if (amp_need) {
		adap_amp = adapter_of_child(amp_max);
		if (!adap_amp) {
			ret = -EPROBE_DEFER;
			goto out_cleanup;
		}
		amp_reset = gpiod_get_optional(dev, "amp-reset", GPIOD_OUT_HIGH);
		if (IS_ERR(amp_reset)) {
			ret = PTR_ERR(amp_reset);
			amp_reset = NULL;
			goto out_cleanup;
		}
	}

	if (adc_need) {
		adap_adc = adapter_of_child(adc_ak);
		if (!adap_adc) {
			ret = -EPROBE_DEFER;
			goto out_cleanup;
		}
		adc_reset = regulator_get_optional(dev, "adc-reset");
		if (IS_ERR(adc_reset)) {
			ret = PTR_ERR(adc_reset);
			adc_reset = NULL;
			if (ret == -EPROBE_DEFER)
				goto out_cleanup;
			ret = 0;
		}
	}

	/* 1. Probe LED ring (read-only LP5036 register signature at 0x31) */
	if (ring_need) {
		u32 addr = 0x31;
		int c0, c1, l1;

		if (vled) {
			if (regulator_enable(vled) == 0)
				usleep_range(5000, 6000);
			else {
				regulator_put(vled);
				vled = NULL;
			}
		}

		of_property_read_u32(ring_lp50, "reg", &addr);
		c0 = smbus_read_reg(adap_ring, addr, LP5036_DEV_CFG0);
		c1 = c0 < 0 ? c0 : smbus_read_reg(adap_ring, addr, LP5036_DEV_CFG1);
		l1 = c1 < 0 ? c1 : smbus_read_reg(adap_ring, addr, LP5036_LED_CFG1);

		if (c0 >= 0)
			dev_info(dev, "ring 0x%02x regs: cfg0=0x%02x cfg1=0x%02x led_cfg1=0x%02x\n",
				 addr, c0 & 0xff, c1 & 0xff, l1 & 0xff);
		if (ring_is_lp5036(c0, c1, l1)) {
			pick_ring = ring_lp50;
			dev_info(dev, "detected LED ring: TI LP5036 at 0x%02x\n", addr);
		} else {
			pick_ring = ring_is31;
			dev_info(dev, "detected LED ring: ISSI IS31FL3246 at 0x%02x\n", addr);
		}

		/*
		 * Mainline leds-lp50xx does not take vled-supply; keep led_power
		 * enabled for LP5036 while bound.
		 */
		if (vled) {
			if (pick_ring == ring_lp50) {
				ret = devm_add_action_or_reset(dev,
							       cannoli_regulator_release,
							       vled);
				vled = NULL;
				if (ret)
					goto out_cleanup;
			} else {
				regulator_disable(vled);
				regulator_put(vled);
				vled = NULL;
			}
		}
	} else if (vled && of_device_is_available(ring_lp50)) {
		if (regulator_enable(vled) == 0) {
			ret = devm_add_action_or_reset(dev,
						       cannoli_regulator_release,
						       vled);
			vled = NULL;
			if (ret)
				goto out_cleanup;
		} else {
			regulator_put(vled);
			vled = NULL;
		}
	}

	/* 2. Probe speaker amplifier (MAX98396 @ 0x38 vs TAS2764 @ 0x3e) */
	if (amp_need) {
		bool max_ok, tas_ok;

		if (amp_reset)
			usleep_range(5000, 6000);

		max_ok = i2c_node_acks(adap_amp, amp_max);
		tas_ok = !max_ok && i2c_node_acks(adap_amp, amp_tas);

		/* Release reset GPIO before enabling codec so codec driver can claim it */
		if (amp_reset) {
			gpiod_put(amp_reset);
			amp_reset = NULL;
		}

		if (tas_ok) {
			pick_amp = amp_tas;
			dev_info(dev, "detected speaker amp: TI TAS2764\n");
		} else {
			pick_amp = amp_max;
			dev_info(dev, "detected speaker amp: Maxim MAX98396%s\n",
				 max_ok ? "" : " (default fallback)");
		}
	}

	/* 3. Probe microphone ADC (AK5704 @ 0x10 vs TLV320ADC5140 @ 0x4c) */
	if (adc_need) {
		bool ak_ok, ti_ok;
		bool adc_reg_on = false;

		if (adc_reset) {
			if (regulator_enable(adc_reset) == 0) {
				adc_reg_on = true;
				usleep_range(5000, 6000);
			}
		}

		ak_ok = i2c_node_acks(adap_adc, adc_ak);
		ti_ok = !ak_ok && i2c_node_acks(adap_adc, adc_ti);

		if (ti_ok) {
			pick_adc = adc_ti;
			dev_info(dev, "detected mic ADC: TI TLV320ADC5140\n");
			/*
			 * Mainline tlv320adcx140 uses internal AREG LDO when areg-supply is
			 * omitted; keep reset_adc (CPLD GPIO 9) enabled so the chip stays
			 * out of hardware shutdown.
			 */
			if (adc_reg_on) {
				ret = devm_add_action_or_reset(dev, cannoli_regulator_release,
							       adc_reset);
				adc_reset = NULL;
				if (ret)
					goto out_cleanup;
			}
		} else {
			pick_adc = adc_ak;
			dev_info(dev, "detected mic ADC: AKM AK5704%s\n",
				 ak_ok ? "" : " (default fallback)");
			if (adc_reg_on)
				regulator_disable(adc_reset);
			if (adc_reset) {
				regulator_put(adc_reset);
				adc_reset = NULL;
			}
		}
	}

	/* 4. Apply changeset 1: enable fitted I2C parts and retarget /sound links */
	of_changeset_init(&priv->cset_i2c);
	if (pick_ring)
		ret = cset_enable_node(&priv->cset_i2c, pick_ring);
	if (!ret && pick_amp) {
		ret = cset_enable_node(&priv->cset_i2c, pick_amp);
		if (!ret && pick_amp == amp_tas) {
			ret = cset_set_phandle(&priv->cset_i2c, sound,
					       "mediatek,etdm2-out-audio-codec",
					       amp_tas);
			if (!ret)
				ret = cset_set_string(&priv->cset_i2c, sound,
						      "mediatek,etdm2-out-codec-dai-name",
						      "tas2764 ASI1");
		}
	}
	if (!ret && pick_adc) {
		ret = cset_enable_node(&priv->cset_i2c, pick_adc);
		if (!ret && pick_adc == adc_ti) {
			ret = cset_set_phandle(&priv->cset_i2c, sound,
					       "mediatek,etdm1-in-audio-codec",
					       adc_ti);
			if (!ret)
				ret = cset_set_string(&priv->cset_i2c, sound,
						      "mediatek,etdm1-in-codec-dai-name",
						      "tlv320adcx140-codec");
		}
	}
	if (!ret) {
		ret = of_changeset_apply(&priv->cset_i2c);
		if (!ret)
			priv->cset_i2c_applied = true;
	}
	if (ret) {
		dev_err(dev, "failed to apply I2C board changeset: %d\n", ret);
		of_changeset_destroy(&priv->cset_i2c);
		goto out_cleanup;
	}

	/* 5. Apply changeset 2: enable /sound once I2C codecs are registered */
	ret = cset_enable_sound(dev, priv, sound);

out_cleanup:
	if (amp_reset)
		gpiod_put(amp_reset);
	if (vled)
		regulator_put(vled);
	if (adc_reset)
		regulator_put(adc_reset);
	if (adap_ring)
		i2c_put_adapter(adap_ring);
	if (adap_amp)
		i2c_put_adapter(adap_amp);
	if (adap_adc)
		i2c_put_adapter(adap_adc);
out_put_nodes:
	of_node_put(ring_is31);
	of_node_put(ring_lp50);
	of_node_put(amp_max);
	of_node_put(amp_tas);
	of_node_put(adc_ak);
	of_node_put(adc_ti);
	of_node_put(sound);
	return ret;
}

static void cannoli_board_remove(struct platform_device *pdev)
{
	struct cannoli_board_priv *priv = platform_get_drvdata(pdev);

	if (priv->cset_snd_applied) {
		of_changeset_revert(&priv->cset_snd);
		of_changeset_destroy(&priv->cset_snd);
	}
	if (priv->cset_i2c_applied) {
		of_changeset_revert(&priv->cset_i2c);
		of_changeset_destroy(&priv->cset_i2c);
	}
}

static int churro_set_sound_capture(struct of_changeset *ocs,
				    struct device_node *sound,
				    struct device_node *c0,
				    struct device_node *c1,
				    const char *dai_name)
{
	int ret;

	if (c0 && c1) {
		ret = cset_set_u32(ocs, sound,
				   "mediatek,etdm1-in-audio-codec-num", 2);
		if (!ret)
			ret = cset_set_phandle(ocs, sound,
					       "mediatek,etdm1-in-audio-codec0",
					       c0);
		if (!ret)
			ret = cset_set_string(ocs, sound,
					      "mediatek,etdm1-in-codec-dai-name0",
					      dai_name);
		if (!ret)
			ret = cset_set_phandle(ocs, sound,
					       "mediatek,etdm1-in-audio-codec1",
					       c1);
		if (!ret)
			ret = cset_set_string(ocs, sound,
					      "mediatek,etdm1-in-codec-dai-name1",
					      dai_name);
		return ret;
	}

	ret = cset_set_phandle(ocs, sound, "mediatek,etdm1-in-audio-codec", c0);
	if (!ret)
		ret = cset_set_string(ocs, sound,
				      "mediatek,etdm1-in-codec-dai-name",
				      dai_name);
	return ret;
}

static int churro_board_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct cannoli_board_priv *priv;
	struct device_node *ring_aw, *ring_lp;
	struct device_node *amp_tas, *amp_max;
	struct device_node *adc_ti0, *adc_ti1, *adc_es0, *adc_es1;
	struct device_node *hwmon_ina, *hwmon_tmp, *sound;
	struct device_node *pick_ring = NULL, *pick_amp = NULL;
	struct device_node *pick_adc0 = NULL, *pick_adc1 = NULL;
	struct i2c_adapter *adap_i2c0 = NULL, *adap_i2c3 = NULL, *adap_i2c2 = NULL;
	struct regulator *vled = NULL;
	struct gpio_desc *amp_reset = NULL;
	bool aw_ok = false, lp_ok = false, tas_ok = false, max_ok = false;
	bool ina_ok = false, tmp_ok = false;
	const char *adc_dai = NULL;
	int ret = 0;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	platform_set_drvdata(pdev, priv);

	ring_aw = of_parse_phandle(np, "ring-aw21018", 0);
	ring_lp = of_parse_phandle(np, "ring-lp5018", 0);
	amp_tas = of_parse_phandle(np, "amp-tas5805m", 0);
	amp_max = of_parse_phandle(np, "amp-max98396", 0);
	adc_ti0 = of_parse_phandle(np, "adc-tlv320-0", 0);
	adc_ti1 = of_parse_phandle(np, "adc-tlv320-1", 0);
	adc_es0 = of_parse_phandle(np, "adc-es7243l-0", 0);
	adc_es1 = of_parse_phandle(np, "adc-es7243l-1", 0);
	hwmon_ina = of_parse_phandle(np, "hwmon-ina231", 0);
	hwmon_tmp = of_parse_phandle(np, "hwmon-tmp108", 0);
	sound = of_parse_phandle(np, "sound-card", 0);

	if (!ring_aw || !ring_lp || !amp_tas || !amp_max ||
	    !adc_ti0 || !adc_ti1 || !adc_es0 || !adc_es1 || !sound) {
		dev_err(dev, "missing required candidate phandles in DT\n");
		ret = -EINVAL;
		goto out_put_nodes;
	}

	adap_i2c0 = adapter_of_child(amp_tas);
	adap_i2c3 = adapter_of_child(adc_ti0);
	if (!adap_i2c0 || !adap_i2c3) {
		ret = -EPROBE_DEFER;
		goto out_cleanup;
	}
	if (hwmon_tmp || hwmon_ina) {
		adap_i2c2 = adapter_of_child(hwmon_tmp ?: hwmon_ina);
		if (!adap_i2c2) {
			ret = -EPROBE_DEFER;
			goto out_cleanup;
		}
	}

	vled = regulator_get_optional(dev, "vled");
	if (IS_ERR(vled)) {
		ret = PTR_ERR(vled);
		vled = NULL;
		if (ret == -EPROBE_DEFER)
			goto out_cleanup;
		ret = 0;
	}

	amp_reset = gpiod_get_optional(dev, "amp-reset", GPIOD_OUT_HIGH);
	if (IS_ERR(amp_reset)) {
		ret = PTR_ERR(amp_reset);
		amp_reset = NULL;
		goto out_cleanup;
	}

	/* 1. Probe LED controller on i2c0 (AW21018 @ 0x20 vs LP5018 @ 0x28) */
	if (vled && regulator_enable(vled) == 0)
		usleep_range(5000, 6000);
	else if (vled) {
		regulator_put(vled);
		vled = NULL;
	}

	if (!of_device_is_available(ring_aw) && !of_device_is_available(ring_lp)) {
		lp_ok = i2c_node_acks(adap_i2c0, ring_lp);
		aw_ok = !lp_ok && i2c_node_acks(adap_i2c0, ring_aw);
		if (lp_ok) {
			pick_ring = ring_lp;
			dev_info(dev, "detected LED ring: TI LP5018\n");
		} else if (aw_ok) {
			pick_ring = ring_aw;
			dev_info(dev, "detected LED ring: Awinic AW21018\n");
		}
	}

	/*
	 * Mainline leds-lp50xx does not take vled-supply; keep led_power
	 * enabled for LP5018 while bound (including when U-Boot hwfixup
	 * pre-enabled lp5018@28 in the DTB before Linux booted).
	 */
	if (vled) {
		if (pick_ring == ring_lp || of_device_is_available(ring_lp)) {
			ret = devm_add_action_or_reset(dev,
						       cannoli_regulator_release,
						       vled);
			vled = NULL;
			if (ret)
				goto out_cleanup;
		} else {
			regulator_disable(vled);
			regulator_put(vled);
			vled = NULL;
		}
	}

	/* 2. Probe speaker amp on i2c0 (TAS5805M @ 0x2d vs MAX98396 @ 0x38) */
	if (amp_reset)
		usleep_range(5000, 6000);

	if (!of_device_is_available(amp_tas) && !of_device_is_available(amp_max)) {
		tas_ok = i2c_node_acks(adap_i2c0, amp_tas);
		max_ok = !tas_ok && i2c_node_acks(adap_i2c0, amp_max);
		if (tas_ok) {
			pick_amp = amp_tas;
			dev_info(dev, "detected speaker amp: TI TAS5805M\n");
		} else if (max_ok) {
			pick_amp = amp_max;
			dev_info(dev, "detected speaker amp: Maxim MAX98396\n");
		}
	}

	if (amp_reset) {
		gpiod_put(amp_reset);
		amp_reset = NULL;
	}

	/* 3. Probe mic ADCs (dual TLV320ADC5120 @ 0x4e or dual ES7243L @ 0x10/0x11) */
	if (i2c_node_acks(adap_i2c3, adc_ti0)) {
		pick_adc0 = adc_ti0;
		if (i2c_node_acks(adap_i2c0, adc_ti1))
			pick_adc1 = adc_ti1;
		adc_dai = "tlv320adcx140-codec";
		dev_info(dev, "detected mic ADC: TI TLV320ADC5120 (%s)\n",
			 pick_adc1 ? "dual" : "single");
	} else if (i2c_node_acks(adap_i2c3, adc_es0)) {
		pick_adc0 = adc_es0;
		if (i2c_node_acks(adap_i2c3, adc_es1))
			pick_adc1 = adc_es1;
		adc_dai = "es7243l-hifi";
		dev_info(dev, "detected mic ADC: Everest ES7243L (%s)\n",
			 pick_adc1 ? "dual" : "single");
	}

	/* 4. Optional i2c2 sensors */
	if (adap_i2c2) {
		ina_ok = hwmon_ina && !of_device_is_available(hwmon_ina) &&
			 i2c_node_acks(adap_i2c2, hwmon_ina);
		tmp_ok = hwmon_tmp && !of_device_is_available(hwmon_tmp) &&
			 i2c_node_acks(adap_i2c2, hwmon_tmp);
	}

	of_changeset_init(&priv->cset_i2c);
	if (pick_ring)
		ret = cset_enable_node(&priv->cset_i2c, pick_ring);
	if (!ret && pick_amp) {
		ret = cset_enable_node(&priv->cset_i2c, pick_amp);
		if (!ret)
			ret = cset_set_phandle(&priv->cset_i2c, sound,
					       "mediatek,etdm2-out-audio-codec",
					       pick_amp);
		if (!ret)
			ret = cset_set_string(&priv->cset_i2c, sound,
					      "mediatek,etdm2-out-codec-dai-name",
					      pick_amp == amp_tas ?
					      "tas5805m-amplifier" :
					      "max98396-aif1");
	}
	if (!ret && pick_adc0) {
		ret = cset_enable_node(&priv->cset_i2c, pick_adc0);
		if (!ret && pick_adc1)
			ret = cset_enable_node(&priv->cset_i2c, pick_adc1);
		if (!ret)
			ret = churro_set_sound_capture(&priv->cset_i2c, sound,
						       pick_adc0, pick_adc1,
						       adc_dai);
	}
	if (!ret && ina_ok)
		ret = cset_enable_node(&priv->cset_i2c, hwmon_ina);
	if (!ret && tmp_ok)
		ret = cset_enable_node(&priv->cset_i2c, hwmon_tmp);

	if (!ret) {
		ret = of_changeset_apply(&priv->cset_i2c);
		if (!ret)
			priv->cset_i2c_applied = true;
	}
	if (ret) {
		dev_err(dev, "failed to apply I2C board changeset: %d\n", ret);
		of_changeset_destroy(&priv->cset_i2c);
		goto out_cleanup;
	}

	ret = cset_enable_sound(dev, priv, sound);

out_cleanup:
	if (amp_reset)
		gpiod_put(amp_reset);
	if (vled)
		regulator_put(vled);
	if (adap_i2c0)
		i2c_put_adapter(adap_i2c0);
	if (adap_i2c3)
		i2c_put_adapter(adap_i2c3);
	if (adap_i2c2)
		i2c_put_adapter(adap_i2c2);
out_put_nodes:
	of_node_put(ring_aw);
	of_node_put(ring_lp);
	of_node_put(amp_tas);
	of_node_put(amp_max);
	of_node_put(adc_ti0);
	of_node_put(adc_ti1);
	of_node_put(adc_es0);
	of_node_put(adc_es1);
	of_node_put(hwmon_ina);
	of_node_put(hwmon_tmp);
	of_node_put(sound);
	return ret;
}

static int board_probe_dispatch(struct platform_device *pdev)
{
	int (*probe_fn)(struct platform_device *pdev);

	probe_fn = device_get_match_data(&pdev->dev);
	if (!probe_fn)
		return -ENODEV;
	return probe_fn(pdev);
}

static const struct of_device_id cannoli_board_of_match[] = {
	{ .compatible = "amazon,cannoli-board", .data = cannoli_board_probe },
	{ .compatible = "amazon,churro-board", .data = churro_board_probe },
	{ }
};
MODULE_DEVICE_TABLE(of, cannoli_board_of_match);

static struct platform_driver cannoli_board_driver = {
	.probe = board_probe_dispatch,
	.remove = cannoli_board_remove,
	.driver = {
		.name = "cannoli-board-probe",
		.of_match_table = cannoli_board_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(cannoli_board_driver);

MODULE_DESCRIPTION("MT8519 multi-SKU I2C hardware detector");
MODULE_LICENSE("GPL");
