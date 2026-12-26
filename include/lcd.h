#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "lcd_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LCD_MODE_STATUS = 0, /* live IP / RSSI / activity dashboard */
    LCD_MODE_IMAGE,      /* a stored PNG */
    LCD_MODE_BLANK,      /* black */
} lcd_mode_t;

typedef struct {
    bool ready;
    bool storage_ready;
    bool busy;
    uint8_t mode; /* lcd_mode_t */
    char image[LCD_IMG_NAME_MAX + 1];
    uint8_t brightness; /* 0..100 */
    uint8_t rotation;   /* 0..3 */
    char last_error[64];
    char ip[16];
    int8_t rssi;
    char state[12]; /* idle / listening / playing */
    uint32_t storage_total;
    uint32_t storage_used;
} lcd_status_t;

esp_err_t lcd_start(void);
bool lcd_is_ready(void);

/* Queue a mode change. The display task owns the panel and framebuffer. */
esp_err_t lcd_show_image(const char *name);
esp_err_t lcd_show_status(void);
esp_err_t lcd_blank(void);

/* Applied immediately and persisted in NVS namespace "lcd". */
esp_err_t lcd_set_brightness(int percent);
int lcd_get_brightness(void);
esp_err_t lcd_set_rotation(int rotation);
int lcd_get_rotation(void);

void lcd_get_status(lcd_status_t *out);
const char *lcd_mode_name(uint8_t mode);

#ifdef __cplusplus
}
#endif
