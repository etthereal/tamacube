// Pin map and fixed addresses of the board the firmware is built for:
//   default            the Waveshare ESP32-S3-Touch-AMOLED-2.16 (the board this project runs on)
//   TAMA_BOARD_DEVKIT  the breadboard test unit: an ESP32-S3-DevKitC-1 style board (N16R8) with a 1.8" ST7735 TFT (128x160, red
//                      "V1.2" module with an SD slot on its back), three push buttons and a passive piezo. Everything sits on the
//                      pin row that runs 3V3, 3V3, RST, 4, 5, 6, 7, 15, 16, 17, 18, 8, 3, 46, 9 .. 14, 5Vin, GND.
#pragma once

#ifndef TAMA_BOARD_DEVKIT

#define XPOWERS_CHIP_AXP2101

// ---- display: 480x480 CO5300 AMOLED on a quad-SPI bus ------------------------------------------------------------
#define LCD_SDIO0 4
#define LCD_SDIO1 5
#define LCD_SDIO2 6
#define LCD_SDIO3 7
#define LCD_SCLK 38
#define LCD_RESET 39
#define LCD_CS 12
#define LCD_WIDTH 480
#define LCD_HEIGHT 480

// ---- I2C bus: touch controller (CST9220), power chip (AXP2101), audio codec (ES8311) --------------------------------
#define IIC_SDA 15
#define IIC_SCL 14
#define TP_INT 11
#define TP_RST 40
#define PMU_I2C_ADDRESS 0x34

// ---- audio: I2S to the ES8311 codec, speaker amplifier enable -------------------------------------------------------
#define PIN_ES7210_BCLK 9
#define PIN_ES7210_LRCK 45
#define PIN_ES7210_DIN 10
#define PIN_ES7210_MCLK 42
#define PIN_ES8311_DOUT 8
#define PA 46  // speaker amplifier, high = on
#define ES7210_I2C_ADDRESS 0x40

// ---- microSD slot (SPI) -------------------------------------------------------------------------------------------
#define SD_MOSI 1
#define SD_SCK 2
#define SD_MISO 3
#define SD_CS 41

// ---- keys: A = BOOT (GPIO 0), B = PWR key (read through the AXP2101), C = user key (GPIO 18) -------------------------
#define PIN_BTN_A 0
#define PIN_BTN_C 18

#else  // TAMA_BOARD_DEVKIT

// ---- display: ST7735 on SPI (FSPI). The app still draws for a 480x480 panel; DevkitPanel shrinks that 3x. -------------
#define TFT_SCK 12
#define TFT_MOSI 11  // "SDA" on the module
#define TFT_CS 10
#define TFT_DC 9  // "A0" on the module
#define TFT_RESET 8
#define LCD_WIDTH 480  // the app's drawing surface, not the TFT
#define LCD_HEIGHT 480

// ---- the SD slot on the back of the TFT module (its own pins, on HSPI) ------------------------------------------------
#define SD_MOSI 13
#define SD_SCK 14
#define SD_MISO 6
#define SD_CS 18

// ---- keys (to GND, internal pull-ups) and the piezo ------------------------------------------------------------------
#define PIN_BTN_A 15
#define PIN_BTN_B 16
#define PIN_BTN_C 17
#define PIN_PIEZO 7

// ---- kept free for the infrared experiments (tools/irmodem) -----------------------------------------------------------
#define PIN_IR_RX 4
#define PIN_IR_TX 5

#endif
