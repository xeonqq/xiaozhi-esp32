#ifndef _PHONIEBOX_ESP32S3_CONFIG_H_
#define _PHONIEBOX_ESP32S3_CONFIG_H_

#include <driver/gpio.h>
#include <driver/spi_master.h>

// ---------------------------------------------------------------------------
// Phoniebox on ESP32-S3 (e.g. ESP32-S3-WROOM-1 N16R8).
//
// This board reuses the Phoniebox logic from phoniebox-esp32 but uses pins that
// are safe on an ESP32-S3 with octal PSRAM. The classic ESP32 pin numbers
// cannot be reused:
//   - GPIO26..GPIO32 are the SPI flash pins.
//   - GPIO33..GPIO37 are the octal PSRAM data lines (CONFIG_SPIRAM_MODE_OCT).
//   - GPIO19/GPIO20 are the native USB D-/D+ pins.
//   - GPIO43/GPIO44 are UART0 (console).
//   - GPIO45/GPIO46 and GPIO0/GPIO3 are strapping pins.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Audio: MAX98357A I2S amplifier (output) + INMP441 I2S microphone (input).
// MAX98357A needs no control interface, so the generic I2S codec is enough.
// These are the pins used by the bread-compact-wifi S3 board.
// ---------------------------------------------------------------------------
#define AUDIO_INPUT_SAMPLE_RATE 16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

#define AUDIO_I2S_METHOD_SIMPLEX

#define AUDIO_I2S_MIC_GPIO_WS GPIO_NUM_4
#define AUDIO_I2S_MIC_GPIO_SCK GPIO_NUM_5
#define AUDIO_I2S_MIC_GPIO_DIN GPIO_NUM_6

#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_7
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_15
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_16

// ---------------------------------------------------------------------------
// Shared SPI bus: SD card and MFRC522/RC522. Give each device its own CS.
//
// GPIO11/12/13 are the ESP32-S3 SPI2 IOMUX pins, so use them for MOSI/SCK/MISO
// to get the fast IOMUX path. Do NOT use GPIO9/10/14 for CS/HD/WP: they belong
// to the same SPI2 IOMUX group and conflict with the bus, which prevents the
// chip selects from working.
// ---------------------------------------------------------------------------
#define PHONIEBOX_SPI_HOST SPI2_HOST
#define PHONIEBOX_SPI_SCK_PIN GPIO_NUM_12
#define PHONIEBOX_SPI_MOSI_PIN GPIO_NUM_11
#define PHONIEBOX_SPI_MISO_PIN GPIO_NUM_13

#define SD_CARD_CS_PIN GPIO_NUM_21
#define SD_CARD_MOUNT_POINT "/sdcard"

#define RFID_CS_PIN GPIO_NUM_18
#define RFID_RST_PIN GPIO_NUM_17
// MFRC522 IRQ is optional for polling, but wired here for bring-up debugging.
#define RFID_IRQ_PIN GPIO_NUM_8

// ---------------------------------------------------------------------------
// Buttons. BOOT keeps the normal XiaoZhi behaviour (chat / Wi-Fi config).
// The other three control the local music player.
// ---------------------------------------------------------------------------
#define BOOT_BUTTON_GPIO GPIO_NUM_0
#define NEXT_BUTTON_GPIO GPIO_NUM_40
#define PREVIOUS_BUTTON_GPIO GPIO_NUM_39
#define PLAY_PAUSE_BUTTON_GPIO GPIO_NUM_38

// ---------------------------------------------------------------------------
// Optional 128x64 OLED status display on I2C. The SSD1306 and SH1106 panels
// use the same wiring; the build variant selects the controller driver.
// SDA/SCL match the bread-compact-wifi S3 board.
// ---------------------------------------------------------------------------
#define DISPLAY_SDA_PIN GPIO_NUM_41
#define DISPLAY_SCL_PIN GPIO_NUM_42
#define DISPLAY_WIDTH 128
#if CONFIG_OLED_SSD1306_128X32
#define DISPLAY_HEIGHT 32
#elif CONFIG_OLED_SSD1306_128X64
#define DISPLAY_HEIGHT 64
#elif CONFIG_OLED_SH1106_128X64
#define DISPLAY_HEIGHT 64
#define SH1106
#else
#error "OLED display type is not selected"
#endif
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true

#endif  // _PHONIEBOX_ESP32S3_CONFIG_H_
