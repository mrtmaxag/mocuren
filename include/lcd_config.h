#pragma once

/* GC9A01 240x240 round LCD on the ESP32-S3's second SPI controller.
 *
 * The module has no MISO, so the bus is write-only. CS and DC are driven by
 * esp_lcd_panel_io_spi; RST and BLK are plain GPIOs. The backlight uses LEDC
 * timer 1, because the two servos occupy timer 0 / channels 0 and 1. */
#define LCD_ENABLE 1

#define LCD_PIN_SCLK 12
#define LCD_PIN_MOSI 13
#define LCD_PIN_CS   10
#define LCD_PIN_DC   11
#define LCD_PIN_RST  6
#define LCD_PIN_BL   15

#define LCD_WIDTH  240
#define LCD_HEIGHT 240
#define LCD_FB_BYTES (LCD_WIDTH * LCD_HEIGHT * 2)

#define LCD_SPI_HOST     SPI2_HOST
#define LCD_SPI_CLOCK_HZ (40 * 1000 * 1000)
/* Largest SPI transaction. 32768 bytes is the ESP32-S3 hardware limit. The
 * panel IO splits the 115200-byte frame into three 32768-byte chunks and a
 * 16896-byte remainder; all are cache-line aligned, so direct PSRAM DMA does
 * not need internal bounce buffers. */
#define LCD_SPI_MAX_TRANSFER 32768
/* PSRAM framebuffer alignment; must cover the data-cache line size so the
 * SPI DMA cache sync and direct-PSRAM path stay aligned. */
#define LCD_FB_ALIGN 256
/* Let the SPI DMA read the PSRAM framebuffer directly. Set to 0 to fall back
 * to internal bounce buffers if a particular SPI/PSRAM combination misbehaves. */
#define LCD_PSRAM_DMA_DIRECT 1

/* GC9A01 colour order (MADCTL bit 3). If red and blue are exchanged on a
 * particular module, set this to 0. */
#define LCD_MADCTL_BGR    1
#define LCD_INVERT_COLORS 1
/* MADCTL values for the four rotations (0/90/180/270). The defaults follow
 * the Adafruit GC9A01A convention (MX on rotation 0) and the ESP-IDF GC9A01
 * test (BGR + mirror_x). Override individual values if a module's panel is
 * mounted mirrored or rotated differently. */
#define LCD_MADCTL_ROT0 (0x40 | (LCD_MADCTL_BGR ? 0x08 : 0))
#define LCD_MADCTL_ROT1 (0x20 | (LCD_MADCTL_BGR ? 0x08 : 0))
#define LCD_MADCTL_ROT2 (0x80 | (LCD_MADCTL_BGR ? 0x08 : 0))
#define LCD_MADCTL_ROT3 (0xE0 | (LCD_MADCTL_BGR ? 0x08 : 0))

/* Backlight LEDC. Resolution is 8 bits, duty 0..255. */
#define LCD_BL_LEDC_MODE    LEDC_LOW_SPEED_MODE
#define LCD_BL_LEDC_TIMER   1
#define LCD_BL_LEDC_CHANNEL 2
#define LCD_BL_PWM_HZ       5000
#define LCD_BL_DUTY_RES     8
#define LCD_BL_DEFAULT      100
/* Set to 1 if the module's BLK pin is active low. */
#define LCD_BL_INVERT       0

#define LCD_DEFAULT_ROTATION 0
#define LCD_NVS_NAMESPACE    "lcd"

/* Image store: a 2 MB SPIFFS partition created in partitions.csv. The short
 * VFS prefix keeps the complete path below SPIFFS' 32-byte object-name
 * limit (CONFIG_SPIFFS_OBJ_NAME_LEN=32). */
#define LCD_IMG_PARTITION "images"
#define LCD_IMG_MOUNT     "/img"
#define LCD_IMG_SUFFIX    ".png"
#define LCD_IMG_NAME_MAX  26 /* max file-name characters, including .png */
#define LCD_IMG_MAX_BYTES (512 * 1024)
#define LCD_IMG_TMP_PATH  LCD_IMG_MOUNT "/.upload.tmp"
#define LCD_PNG_BUF_BYTES 4096
#define LCD_UPLOAD_BUF_BYTES 4096

#define LCD_STATUS_PERIOD_MS 1000

#define LCD_TASK_CORE        0
#define LCD_TASK_PRIO        2
#define LCD_TASK_STACK_BYTES 4096
#define LCD_CMD_QUEUE_DEPTH  4
