#include "lcd_images.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "lcd_config.h"

static const char *TAG = "lcd_images";

static bool s_mounted;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_storage;

esp_err_t lcd_images_mount(void)
{
    if (s_mounted) {
        return ESP_OK;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_vfs_spiffs_conf_t conf = {
        .base_path = LCD_IMG_MOUNT,
        .partition_label = LCD_IMG_PARTITION,
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount '%s' at %s failed: %s", LCD_IMG_PARTITION,
                 LCD_IMG_MOUNT, esp_err_to_name(err));
        return err;
    }

    size_t total = 0;
    size_t used = 0;
    err = esp_spiffs_info(LCD_IMG_PARTITION, &total, &used);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_spiffs_info: %s", esp_err_to_name(err));
    }

    s_mounted = true;
    ESP_LOGI(TAG, "mounted %s at %s, %u/%u bytes used",
             LCD_IMG_PARTITION, LCD_IMG_MOUNT, (unsigned)used,
             (unsigned)total);
    return ESP_OK;
}

bool lcd_images_ready(void)
{
    return s_mounted;
}

esp_err_t lcd_images_lock(void)
{
    if (!s_mounted || s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdPASS) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

void lcd_images_unlock(void)
{
    if (s_lock != NULL) {
        (void)xSemaphoreGive(s_lock);
    }
}

bool lcd_image_name_valid(const char *name)
{
    if (name == NULL) {
        return false;
    }

    const size_t len = strlen(name);
    const size_t suffix_len = sizeof(LCD_IMG_SUFFIX) - 1;
    if (len < suffix_len + 1 || len > LCD_IMG_NAME_MAX) {
        return false;
    }
    if (strcmp(name + len - suffix_len, LCD_IMG_SUFFIX) != 0) {
        return false;
    }
    if (name[0] == '.' || strstr(name, "..") != NULL) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

void lcd_image_path(const char *name, char *path, size_t path_len)
{
    (void)snprintf(path, path_len, "%s/%s", LCD_IMG_MOUNT,
                   name != NULL ? name : "");
}

esp_err_t lcd_images_info(uint32_t *total, uint32_t *used)
{
    if (total == NULL || used == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t lock_err = lcd_images_lock();
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    size_t t = 0;
    size_t u = 0;
    esp_err_t err = esp_spiffs_info(LCD_IMG_PARTITION, &t, &u);
    lcd_images_unlock();
    if (err != ESP_OK) {
        return err;
    }
    *total = (uint32_t)t;
    *used = (uint32_t)u;
    return ESP_OK;
}

esp_err_t lcd_image_delete(const char *name)
{
    if (!lcd_image_name_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t lock_err = lcd_images_lock();
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    char path[40];
    lcd_image_path(name, path, sizeof(path));
    const int rc = unlink(path);
    const int saved_errno = errno;
    lcd_images_unlock();
    if (rc == 0) {
        return ESP_OK;
    }
    return saved_errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}

esp_err_t lcd_image_exists(const char *name)
{
    if (!lcd_image_name_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t lock_err = lcd_images_lock();
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    char path[40];
    lcd_image_path(name, path, sizeof(path));
    struct stat st;
    const int rc = stat(path, &st);
    const int saved_errno = errno;
    lcd_images_unlock();
    if (rc != 0) {
        return saved_errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    return S_ISREG(st.st_mode) ? ESP_OK : ESP_ERR_NOT_FOUND;
}
