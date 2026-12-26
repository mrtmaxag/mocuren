#include "web_ui.h"

#include <stddef.h>
#include <stdint.h>

#include "esp_log.h"

static const char *TAG = "web_ui";

/* Generated from src/web/index.html by tools/gen_web_ui.py (run automatically
 * by tools/pio_gen_web.py before every PlatformIO build). The array lives in
 * .rodata, i.e. in flash. */
extern const uint8_t web_ui_html[];
extern const size_t web_ui_html_len;

static esp_err_t ui_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* The page talks to the firmware, so a cached copy after an OTA would be
     * wrong more often than not. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, (const char *)web_ui_html,
                                          (ssize_t)web_ui_html_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "page send failed (%u bytes): %s",
                 (unsigned)web_ui_html_len, esp_err_to_name(err));
    }
    return err;
}

esp_err_t web_ui_register(httpd_handle_t server)
{
    httpd_uri_t uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = ui_page_handler,
        .user_ctx = NULL,
    };

    esp_err_t err = httpd_register_uri_handler(server, &uri);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register /: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "embedded ui, %u bytes", (unsigned)web_ui_html_len);
    return ESP_OK;
}
