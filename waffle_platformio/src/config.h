#ifndef CONFIG_H
#define CONFIG_H

#include <driver/gpio.h>
#include <driver/spi_master.h>

#define CODE_REV "    dev    "

// Variables for radio
#define OFFSET 0.0035           // device specific, in MHz. See README.md for more information on the matter.
#define FREQUENCY 439.98750     // Operational frequency
#define RSSI_DECAY 600          // Decay of the RSSI value in seconds
#define BACKLIGHT_SLEEP_TIME 10 // Time in seconds before the backlight goes off
#define DISPLAY_SLEEP_TIME 30   // Time in seconds before the display goes to sleep
#define IDLE_TIMEOUT_S 30       // Return to idle screen after this many seconds

/*
 * Display selection
 * Only one display type can be selected at a time.
 */
#ifdef SSD1306
#undef ST7567
#endif

#ifdef ST7567
#undef SSD1306
#endif

/*
 * Pin definitions for the LILIGO TTGO LoRa32 board.
 *
 * Radio chip selected via build flag: -D SX1278 or -D SX1262
 *
 * SX1278 pins: SCK/MISO/MOSI/CS + DIO0 (PayloadReady IRQ) + RST
 * SX1262 pins: SCK/MISO/MOSI/CS + DIO1 (IRQ) + BUSY + RST
 */
#ifdef TTGO
#define PIN_SDA 21
#define PIN_SCL 22

// Radio SPI host: TTGO uses I2C display (SSD1306), so SPI2_HOST is free
#define LORA_SPI_HOST SPI2_HOST

// Shared SPI pins
#define LORA_SCK  5
#define LORA_MISO 19
#define LORA_MOSI 27
#define LORA_SS   18   // CS (NSS)
#define LORA_RST  23

#ifdef SX1262
#define LORA_DIO1 26   // SX1262 DIO1 (main IRQ: RxDone, SyncWordValid)
#define LORA_BUSY 35   // SX1262 BUSY (chip status output)
#elif defined(SX1278_DIRECT)
#define LORA_DIO1_CLK  35  // SX1278 DIO1 = recovered bit clock (1200 Hz)
#define LORA_DIO2_DATA 34  // SX1278 DIO2 = demodulated data
#else // SX1278 packet mode
#define LORA_DIO0 26   // SX1278 DIO0 (PayloadReady IRQ)
#define LORA_DIO1 35   // SX1278 DIO1 (optional: sync word detect)
#define LORA_DIO2 34   // SX1278 DIO2 (optional: data output)
#endif

#define LED GPIO_NUM_25
#define UP GPIO_NUM_13
#define OK GPIO_NUM_15
#define DOWN GPIO_NUM_2
#define BUZZER GPIO_NUM_4
#define VIBRATOR GPIO_NUM_17
#endif

/*
 * Pin definitions for the Lolin S3 Mini board.
 ! Currently under development, pins may change !
 */
#ifdef S3MINI
#define PIN_SDA 35
#define PIN_SCL 36

#define MOSI 11
#define SCK 12
#define LCD_CS 18
#define LCD_DC 21
#define LCD_RST 16
#define LCD_BACKLIGHT 17

// Radio SPI host: shares SPI2_HOST with the ST7567 display.
// The bus is initialized once in app_main() with all pins (including MISO).
// Both display and radio add their devices to the existing bus.
#define LORA_SPI_HOST SPI2_HOST

// Shared SPI pins (shares SCK/MOSI with LCD, separate CS)
// User wiring: SCK=12, MOSI=11, MISO=13, RST not connected
#define LORA_SCK  12
#define LORA_MISO 13
#define LORA_MOSI 11
#define LORA_SS   10
#define LORA_RST  -1  // Not connected - SX1278 has internal power-on reset

#ifdef SX1262
#define LORA_DIO1 14
#define LORA_BUSY 38
#elif defined(SX1278_DIRECT)
#define LORA_DIO1_CLK  38
#define LORA_DIO2_DATA 39
#else // SX1278
#define LORA_DIO0 14
#define LORA_DIO1 38
#define LORA_DIO2 39
#endif

#define LED GPIO_NUM_5
#define UP GPIO_NUM_13
#define OK GPIO_NUM_15
#define DOWN GPIO_NUM_2
#define BUZZER GPIO_NUM_4
#define VIBRATOR GPIO_NUM_6
#endif

// Notification timing
#define BUZZER_BEEP_MS 200
#define VIBRATOR_PULSE_MS 300
#define SCREEN_FLASH_MS 100
#define SCREEN_FLASH_COUNT 3

// Fallback: if no board-specific SPI host defined, use SPI2_HOST
#ifndef LORA_SPI_HOST
#define LORA_SPI_HOST SPI2_HOST
#endif

#endif // CONFIG_H
