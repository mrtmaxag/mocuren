#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SPIFFS image store. All operations that touch SPIFFS must hold the lock:
 * the display task reads a PNG while HTTP may be listing, uploading or
 * deleting. */
esp_err_t lcd_images_mount(void);
bool lcd_images_ready(void);

esp_err_t lcd_images_lock(void);
void lcd_images_unlock(void);

bool lcd_image_name_valid(const char *name);
void lcd_image_path(const char *name, char *path, size_t path_len);

esp_err_t lcd_images_info(uint32_t *total, uint32_t *used);
esp_err_t lcd_image_delete(const char *name);
esp_err_t lcd_image_exists(const char *name);

#ifdef __cplusplus
}
#endif
