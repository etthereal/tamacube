// Pin map and fixed addresses of the Waveshare ESP32-S3-Touch-AMOLED-2.16 (the board this project runs on).
#pragma once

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
