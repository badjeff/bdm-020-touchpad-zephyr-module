# bdm-020-touchpad-zephyr-module

This is a derivative work from [maxtouch-zephyr-module](https://github.com/george-norton/maxtouch-zephyr-module/).

A Zephyr input driver for the maXTouch touchpad found in the PlayStation 5
DualSense BDM-020 controller.

## Features

- CHG edge-driven, interrupt-based touch reporting.
- Two-finger multitouch. Individual finger touch report.

## Devicetree

```dts
/*
 * mXT144U touchpad (PS5 DualSense BDM-020, SMALL-IC / 4 mm QFN variant) on XIAO BLE
 * The BIG-IC variant is a different touch controller and is not supported here.
 * --------------------------------------------------------
 *
 * The I2C bus uses D4 / D5 (P0.04 / P0.05). CHG and RESET use D6 / D7
 * (P1.11 / P1.12); those two are the XIAO UART pins, so uart0 is disabled
 * below to release them as plain GPIOs.
 *
 * Wiring (the tinned silver pads on the back of the touchpad module):
 *
 *   XIAO BLE                     mXT144U module (bm-020)
 *   -------------------------    -------------------------------------------
 *   3V3  --------------------->  VDD        core/analog + sensor
 *   3V3  --------------------->  VDDIO      I/O rail (see below)
 *   GND  --------------------->  GND
 *   D4 / P0.04 --------------->  SDA        I2C address 0x4B (measured)
 *   D5 / P0.05 --------------->  SCL
 *   D6 / P1.11 <---------------  CHG        active-low IRQ
 *   D7 / P1.12 --------------->  RESET      active-low
 *   (leave open)                 DBG_SS     debug only
 *   (leave open)                 DBG_CLK    debug only
 *
 *   Physical touch surface: ~52 x 23 mm (small-IC module outline ~65 x 40 mm
 *   per parts listings; another listing gives the PCB as 50 x 25 mm).
 */

#include <zephyr/dt-bindings/gpio/gpio.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>

/* P1.11 / P1.12 are the XIAO UART pins; release them for CHG / RESET. */
&uart0 {
	status = "disabled";
};

&pinctrl {
	i2c1_default: i2c1_default {
		group1 {
			psels = <NRF_PSEL(TWIM_SDA, 0, 4)>,
						  <NRF_PSEL(TWIM_SCL, 0, 5)>;
			bias-pull-up;
		};
	};

	i2c1_sleep: i2c1_sleep {
		group1 {
			psels = <NRF_PSEL(TWIM_SDA, 0, 4)>,
				<NRF_PSEL(TWIM_SCL, 0, 5)>;
			low-power-enable;
		};
	};
};

&i2c1 {
	status = "okay";
	compatible = "nordic,nrf-twim";
	pinctrl-0 = <&i2c1_default>;
	pinctrl-1 = <&i2c1_sleep>;
	pinctrl-names = "default", "sleep";
	clock-frequency = <100000>;

	zephyr,concat-buf-size = <128>;
	zephyr,flash-buf-max-size = <128>;

	mxt144u: mxt144u@4b {
		compatible = "microchip,maxtouch-bdm-020";
		status = "okay";
		reg = <0x4b>;

		chg-gpios = <&gpio1 11 (GPIO_ACTIVE_LOW | GPIO_PULL_UP)>;
		reset-gpios = <&gpio1 12 GPIO_ACTIVE_LOW>;

		/* Less sensitive than factory (gain=20 / tchthr=30): on this bare
		 * module those values report a finger hovering about 5 mm above. */
		gain = <8>;
		touch-threshold = <40>;

		/* Optional orientation tweaks for this physical mounting: */
		/* swap-xy; */
		invert-x;
		invert-y;
	};
};

/ {
	mxt144u_listener: mxt144u_listener {
		compatible = "zmk,input-listener";
		device = <&mxt144u>;
	};
};
```

## Kconfig options

| Option | Purpose |
| --- | --- |
| `CONFIG_INPUT_MICROCHIP_MAXTOUCH` | Enable the driver (default y when the DT node is enabled). |
| `CONFIG_INPUT_MICROCHIP_MAXTOUCH_I2C_SCAN` | Diagnostic: log all I2C addresses that ACK at init. |
| `CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN` | Diagnostic: diff the register table on every CHG edge. |

## License

MIT — see [LICENSE](LICENSE).
