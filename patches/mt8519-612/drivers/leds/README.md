# IS31FL3246 DT binding (as used by `leds-is31fl3246.c`)

Compatible strings and property names match the vendor 5.4 driver, so the stock DT nodes work
unchanged.

## Chip node

| Property | Required | Meaning |
|---|---|---|
| `compatible = "issi,is31fl3246"` | yes | |
| `reg` | yes | I2C address (0x30 to 0x33 on stock boards) |
| `enable-gpio` / `enable-gpios` | no | Active-high SDB/EN line. Without it the driver resets the chip through register 0x7f |
| `vled-supply` | no | LED supply, enabled before the chip and disabled at shutdown |
| `regmap-read-cache-disable` | no | Flag. Reads go to the chip instead of the register cache |
| `ledcalibparams` | no | String `"<enable> <0xRRGGBB scaling> <0xRRGGBB limit>"`, per unit, normally added by the bootloader. Scaling 0x7f means 1.0 |

Each child node is either an RGB module or a frame.

## RGB module child (multicolor LED)

| Property | Required | Meaning |
|---|---|---|
| `issi,led-module` | yes | Module 0 to 11. Uses channels 3n to 3n+2 and HF PWM register 0x01 + 2n |
| `rgb-map` | no | 3 bytes: channel offset of red, green, blue within the module (default `[00 01 02]`) |
| `label` | no | Class name becomes `<i2c client name>:<label>`, for example `is31fl3246:ledmod_0` |
| `linux,default-trigger` | no | Read by the LED core |

`brightness` drives the module's HF PWM and `multi_intensity` (red green blue) the three LF PWM
channels. The chip multiplies the two.

## Frame child

| Property | Required | Meaning |
|---|---|---|
| `frame-channel-map` | yes | Up to 36 bytes; entry i is the chip channel for logical value i |
| `label` | no | Class name as above, for example `is31fl3246:frame_0` |

Only one frame child per chip is supported. Its LED `brightness` writes all 36 HF PWM channels. The
device attribute `/sys/bus/i2c/devices/<bus>-<addr>/frame` takes one decimal value (0 to 255) per
map entry, separated by white space, in R, G, B order for calibration.

## Example

```dts
leds@31 {
	compatible = "issi,is31fl3246";
	reg = <0x31>;
	vled-supply = <&vled>;
	#address-cells = <1>;
	#size-cells = <0>;

	led@0 {
		reg = <0>;
		label = "ledmod_0";
		issi,led-module = <3>;
		rgb-map = [01 00 02];
	};
};

leds@30 {
	compatible = "issi,is31fl3246";
	reg = <0x30>;
	enable-gpio = <&pio 63 GPIO_ACTIVE_HIGH>;

	frame@0 {
		label = "frame_0";
		frame-channel-map = /bits/ 8 <35 34 33 32 /* ... */ 0>;
	};
};
```

## Other device attributes

`global_current` (RW, `"R G B"`), `ledcalibenable`, `ledpwmscaling`, `ledpwmmaxlimit` (RW, hex
`RRGGBB`), `control_register` and `phase_register` (RO), and the write-only field setters
`control_ssd_en`, `control_pms`, `control_hfps`, `control_rgbm`, `phase_hls`, `phase_pde` and
`phase_clock_ps`.
