#include "lcd_http.h"

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "lcd.h"
#include "lcd_config.h"
#include "lcd_images.h"

static const char *TAG = "lcd_http";

/* The control HTTP server is single-threaded, so one scratch query and one
 * upload buffer are enough. */
static char s_query[256];
static char s_arg[128];
static uint8_t *s_upload_buf;

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* Decode %XX in place. A literal '+' is left alone: this is a URL value, not
 * a form field. */
static bool url_decode(char *s)
{
    char *in = s;
    char *out = s;
    while (*in != '\0') {
        if (*in == '%') {
            if (in[1] == '\0' || in[2] == '\0') {
                return false;
            }
            const int hi = hex_nibble(in[1]);
            const int lo = hex_nibble(in[2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            *out++ = (char)((hi << 4) | lo);
            in += 3;
        } else {
            *out++ = *in++;
        }
    }
    *out = '\0';
    return true;
}

static bool query_get(httpd_req_t *req, const char *key, char *out,
                      size_t out_len)
{
    const size_t len = httpd_req_get_url_query_len(req) + 1;
    if (len < 2 || len > sizeof(s_query)) {
        return false;
    }
    if (httpd_req_get_url_query_str(req, s_query, len) != ESP_OK) {
        return false;
    }
    return httpd_query_key_value(s_query, key, out, out_len) == ESP_OK;
}

static bool query_name(httpd_req_t *req, const char *key, char *out,
                       size_t out_len)
{
    if (!query_get(req, key, out, out_len)) {
        return false;
    }
    return url_decode(out);
}

static bool query_int(httpd_req_t *req, const char *key, int *out)
{
    if (!query_get(req, key, s_arg, sizeof(s_arg))) {
        return false;
    }
    char *end = NULL;
    const long value = strtol(s_arg, &end, 10);
    if (end == s_arg || *end != '\0' || value < INT32_MIN ||
        value > INT32_MAX) {
        return false;
    }
    *out = (int)value;
    return true;
}

static esp_err_t send_text(httpd_req_t *req, const char *text)
{
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, text);
}

static esp_err_t send_busy(httpd_req_t *req, const char *text)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, text);
}

/* ------------------------------------------------------------------ */
/*  /lcd*                                                              */
/* ------------------------------------------------------------------ */

static esp_err_t lcd_json_handler(httpd_req_t *req)
{
    lcd_status_t st;
    lcd_get_status(&st);

    static char json[768];
    const uint32_t free_bytes =
        st.storage_total > st.storage_used
            ? st.storage_total - st.storage_used
            : 0;
    const int n = snprintf(
        json, sizeof(json),
        "{\"ready\":%s,\"storage_ready\":%s,\"busy\":%s,"
        "\"mode\":\"%s\",\"image\":\"%s\","
        "\"brightness\":%u,\"rotation\":%u,"
        "\"error\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"state\":\"%s\","
        "\"total\":%u,\"used\":%u,\"free\":%u}\n",
        st.ready ? "true" : "false",
        st.storage_ready ? "true" : "false", st.busy ? "true" : "false",
        lcd_mode_name(st.mode), st.image, (unsigned)st.brightness,
        (unsigned)st.rotation, st.last_error, st.ip, (int)st.rssi, st.state,
        (unsigned)st.storage_total, (unsigned)st.storage_used,
        (unsigned)free_bytes);
    if (n < 0 || (size_t)n >= sizeof(json)) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, n);
}

static esp_err_t lcd_show_handler(httpd_req_t *req)
{
    char name[LCD_IMG_NAME_MAX + 1];
    if (!query_name(req, "name", name, sizeof(name)) ||
        !lcd_image_name_valid(name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "bad image name\n");
    }

    const esp_err_t err = lcd_show_image(name);
    if (err == ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND,
                                   "image not found\n");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "bad image name\n");
    }
    if (err != ESP_OK) {
        return send_busy(req, "display unavailable or busy\n");
    }
    ESP_LOGI(TAG, "show %s", name);
    return send_text(req, "ok\n");
}

static esp_err_t lcd_status_handler(httpd_req_t *req)
{
    const esp_err_t err = lcd_show_status();
    if (err != ESP_OK) {
        return send_busy(req, "display unavailable or busy\n");
    }
    return send_text(req, "ok\n");
}

static esp_err_t lcd_off_handler(httpd_req_t *req)
{
    const esp_err_t err = lcd_blank();
    if (err != ESP_OK) {
        return send_busy(req, "display unavailable or busy\n");
    }
    return send_text(req, "ok\n");
}

static esp_err_t lcd_backlight_handler(httpd_req_t *req)
{
    int percent = 0;
    if (!query_int(req, "v", &percent) || percent < 0 || percent > 100) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "v must be 0..100\n");
    }
    const esp_err_t err = lcd_set_brightness(percent);
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "v must be 0..100\n");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_busy(req, "display unavailable\n");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "brightness failed\n");
    }
    return send_text(req, "ok\n");
}

static esp_err_t lcd_rotation_handler(httpd_req_t *req)
{
    int rotation = 0;
    if (!query_int(req, "r", &rotation) || rotation < 0 || rotation > 3) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "r must be 0..3\n");
    }
    const esp_err_t err = lcd_set_rotation(rotation);
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "bad rotation\n");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_busy(req, "display unavailable\n");
    }
    if (err != ESP_OK) {
        return send_busy(req, "rotation failed\n");
    }
    return send_text(req, "ok\n");
}

/* ------------------------------------------------------------------ */
/*  /images*                                                           */
/* ------------------------------------------------------------------ */

static bool png_header_valid(const char *path)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a,
                                   0x0a};
    uint8_t hdr[33];
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    const size_t got = fread(hdr, 1, sizeof(hdr), fp);
    (void)fclose(fp);
    if (got != sizeof(hdr) || memcmp(hdr, sig, sizeof(sig)) != 0) {
        return false;
    }
    if (hdr[8] != 0 || hdr[9] != 0 || hdr[10] != 0 || hdr[11] != 13 ||
        memcmp(hdr + 12, "IHDR", 4) != 0) {
        return false;
    }
    const uint32_t width = ((uint32_t)hdr[16] << 24) |
                           ((uint32_t)hdr[17] << 16) |
                           ((uint32_t)hdr[18] << 8) | hdr[19];
    const uint32_t height = ((uint32_t)hdr[20] << 24) |
                            ((uint32_t)hdr[21] << 16) |
                            ((uint32_t)hdr[22] << 8) | hdr[23];
    return width == LCD_WIDTH && height == LCD_HEIGHT;
}

static esp_err_t images_list_handler(httpd_req_t *req)
{
    if (!lcd_images_ready()) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_sendstr(
            req, "{\"ready\":false,\"total\":0,\"used\":0,\"free\":0,"
                 "\"images\":[]}\n");
    }

    uint32_t total = 0;
    uint32_t used = 0;
    (void)lcd_images_info(&total, &used);
    const uint32_t free_bytes = total > used ? total - used : 0;

    const esp_err_t lock_err = lcd_images_lock();
    if (lock_err != ESP_OK) {
        return send_busy(req, "image store busy\n");
    }

    DIR *dir = opendir(LCD_IMG_MOUNT);
    if (dir == NULL) {
        lcd_images_unlock();
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "cannot list images\n");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    int n = snprintf(s_arg, sizeof(s_arg),
                     "{\"ready\":true,\"total\":%u,\"used\":%u,"
                     "\"free\":%u,\"images\":[",
                     (unsigned)total, (unsigned)used,
                     (unsigned)free_bytes);
    if (n < 0 || (size_t)n >= sizeof(s_arg)) {
        closedir(dir);
        lcd_images_unlock();
        return httpd_resp_send_500(req);
    }
    if (httpd_resp_send_chunk(req, s_arg, n) != ESP_OK) {
        closedir(dir);
        lcd_images_unlock();
        return ESP_FAIL;
    }

    bool first = true;
    for (;;) {
        struct dirent *entry = readdir(dir);
        if (entry == NULL) {
            break;
        }
        if (!lcd_image_name_valid(entry->d_name)) {
            continue;
        }
        char path[40];
        lcd_image_path(entry->d_name, path, sizeof(path));
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }

        char item[96];
        const int len = snprintf(
            item, sizeof(item), "%s{\"name\":\"%s\",\"size\":%u}",
            first ? "" : ",", entry->d_name, (unsigned)st.st_size);
        if (len < 0 || (size_t)len >= sizeof(item)) {
            continue;
        }
        first = false;
        if (httpd_resp_send_chunk(req, item, len) != ESP_OK) {
            closedir(dir);
            lcd_images_unlock();
            return ESP_FAIL;
        }
    }

    closedir(dir);
    lcd_images_unlock();
    if (httpd_resp_send_chunk(req, "]}\n", 3) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t images_upload_handler(httpd_req_t *req)
{
    char name[LCD_IMG_NAME_MAX + 1];
    if (!query_name(req, "name", name, sizeof(name)) ||
        !lcd_image_name_valid(name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "bad image name\n");
    }
    if (!lcd_images_ready()) {
        return send_busy(req, "image store unavailable\n");
    }
    if (req->content_len == 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body\n");
    }
    if (req->content_len > LCD_IMG_MAX_BYTES) {
        return httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE,
                                   "PNG too large\n");
    }

    if (lcd_images_lock() != ESP_OK) {
        return send_busy(req, "image store busy\n");
    }
    if (s_upload_buf == NULL) {
        lcd_images_unlock();
        return send_busy(req, "upload buffer unavailable\n");
    }

    bool ok = false;
    bool storage_error = false;
    (void)unlink(LCD_IMG_TMP_PATH);
    FILE *fp = fopen(LCD_IMG_TMP_PATH, "wb");
    if (fp == NULL) {
        storage_error = true;
        goto done;
    }

    size_t total = 0;
    while (total < req->content_len) {
        const int received =
            httpd_req_recv(req, (char *)s_upload_buf, sizeof(s_upload_buf));
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0 ||
            (size_t)received > req->content_len - total) {
            break;
        }
        if (fwrite(s_upload_buf, 1, (size_t)received, fp) !=
            (size_t)received) {
            storage_error = true;
            break;
        }
        total += (size_t)received;
    }
    if (fclose(fp) != 0) {
        storage_error = true;
        total = 0;
    }
    if (total != req->content_len || !png_header_valid(LCD_IMG_TMP_PATH)) {
        goto done;
    }

    char target[40];
    lcd_image_path(name, target, sizeof(target));
    (void)unlink(target);
    if (rename(LCD_IMG_TMP_PATH, target) != 0) {
        storage_error = true;
        goto done;
    }
    ok = true;

done:
    if (!ok) {
        (void)unlink(LCD_IMG_TMP_PATH);
    }
    lcd_images_unlock();

    if (!ok) {
        ESP_LOGW(TAG, "upload %s rejected (%s)", name,
                 storage_error ? "storage error" : "invalid PNG");
        if (storage_error) {
            return httpd_resp_send_err(req,
                                       HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "cannot store image (full?)\n");
        }
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "invalid PNG (240x240 required)\n");
    }
    ESP_LOGI(TAG, "stored %s (%u bytes)", name,
             (unsigned)req->content_len);
    return send_text(req, "ok\n");
}

static esp_err_t images_delete_handler(httpd_req_t *req)
{
    char name[LCD_IMG_NAME_MAX + 1];
    if (!query_name(req, "name", name, sizeof(name)) ||
        !lcd_image_name_valid(name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "bad image name\n");
    }
    if (!lcd_images_ready()) {
        return send_busy(req, "image store unavailable\n");
    }

    const esp_err_t err = lcd_image_delete(name);
    if (err == ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND,
                                   "image not found\n");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "delete failed\n");
    }
    ESP_LOGI(TAG, "deleted %s", name);
    return send_text(req, "ok\n");
}

/* ------------------------------------------------------------------ */
/*  Registration                                                       */
/* ------------------------------------------------------------------ */

esp_err_t lcd_http_register(httpd_handle_t server)
{
    if (s_upload_buf == NULL) {
        s_upload_buf = (uint8_t *)heap_caps_malloc(
            LCD_UPLOAD_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_upload_buf == NULL) {
            ESP_LOGW(TAG, "upload buffer allocation failed");
        }
    }

    static const httpd_uri_t uris[] = {
        {.uri = "/lcd.json",
         .method = HTTP_GET,
         .handler = lcd_json_handler,
         .user_ctx = NULL},
        {.uri = "/lcd/show",
         .method = HTTP_GET,
         .handler = lcd_show_handler,
         .user_ctx = NULL},
        {.uri = "/lcd/status",
         .method = HTTP_GET,
         .handler = lcd_status_handler,
         .user_ctx = NULL},
        {.uri = "/lcd/off",
         .method = HTTP_GET,
         .handler = lcd_off_handler,
         .user_ctx = NULL},
        {.uri = "/lcd/backlight",
         .method = HTTP_GET,
         .handler = lcd_backlight_handler,
         .user_ctx = NULL},
        {.uri = "/lcd/rotation",
         .method = HTTP_GET,
         .handler = lcd_rotation_handler,
         .user_ctx = NULL},
        {.uri = "/images.json",
         .method = HTTP_GET,
         .handler = images_list_handler,
         .user_ctx = NULL},
        {.uri = "/images/upload",
         .method = HTTP_POST,
         .handler = images_upload_handler,
         .user_ctx = NULL},
        {.uri = "/images/delete",
         .method = HTTP_POST,
         .handler = images_delete_handler,
         .user_ctx = NULL},
    };

    esp_err_t result = ESP_OK;
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        const esp_err_t err = httpd_register_uri_handler(server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s: %s", uris[i].uri,
                     esp_err_to_name(err));
            result = err;
        }
    }
    return result;
}
