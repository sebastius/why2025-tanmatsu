
// SPDX-License-Identifier: MIT

// Private include file, not intended to be included by end users

#pragma once

// Internal I2C bus
#define BSP_I2C_BUS     0
#define BSP_I2C_SDA_PIN 18
#define BSP_I2C_SCL_PIN 20

#define BSP_KBD_INT 2
#define BSP_KBD_SCL BSP_I2C_SCL_PIN
#define BSP_KBD_SDA BSP_I2C_SDA_PIN
#define BSP_KBD_RST -1

// MIPI DSI display
#define BSP_DSI_LDO_CHAN       3
#define BSP_DSI_LDO_VOLTAGE_MV 2500
#define BSP_LCD_RESET_PIN      17  // Note: low for normal operation, high for reset

// Audio: MAX98357A class D amplifier on the carrier board (no I2C, no hardware volume).
// The I2S net names on the M.2 card do not match the carrier's; these are the amplifier's pins.
#define BSP_I2S_SD_MODE 24  // SD_MODE: low (10k pull-down) = shut down, high = play the left channel
#define BSP_I2S_WS      25  // LRCLK
#define BSP_I2S_BCLK    26  // BCLK
#define BSP_I2S_DOUT    27  // DIN

// USB switch (U11) of the bottom USB-C port's data lines: 0 = the P4's high-speed USB (device or host),
// 1 (pull-up, the default) = the C6's USB-Serial/JTAG. The port's VBUS is the charger input: no 5 V output.
#define BSP_USB_SEL_PIN 2
