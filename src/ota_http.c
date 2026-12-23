#include "ota_http.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"

static const char *TAG = "ota";

static uint8_t s_buf[OTA_HTTP_BUF_SIZE];

static const char s_page[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 firmware update</title>"
    "<style>body{font-family:system-ui,sans-serif;margin:1.5rem;max-width:40rem}"
    "input[type=password]{width:16rem}"
    "pre{background:#f3f3f3;padding:.6rem;border-radius:6px;white-space:pre-wrap}"
    "</style></head><body>"
    "<h1>Firmware update</h1>"
    "<p><a href='/'>&larr; status</a></p>"
    "<p>Key <input id='k' type='password' size='24'> "
    "firmware.bin <input id='f' type='file' accept='.bin'></p>"
    "<p><button onclick='up()'>Upload and reboot</button></p>"
    "<pre id='st'>idle</pre>"
    "<script>"
    "async function up(){"
    "const st=document.getElementById('st');"
    "const f=document.getElementById('f').files[0];"
    "const k=document.getElementById('k').value;"
    "if(!f){st.textContent='choose a firmware.bin first';return;}"
    "st.textContent='uploading '+f.name+' ('+f.size+' bytes) ...';"
    "try{"
    "const r=await fetch('/ota?key='+encodeURIComponent(k),"
    "{method:'POST',body:f});"
    "st.textContent=r.ok?'uploaded, device is rebooting':"
    "'failed: '+await r.text();"
    "}catch(e){st.textContent='connection lost (device rebooting?)';}"
    "}"
    "</script></body></html>";

static bool key_ok(httpd_req_t *req)
{
    char query[96];
    const size_t len = httpd_req_get_url_query_len(req) + 1;
    if (len < 2 || len > sizeof(query)) {
        return false;
    }
    if (httpd_req_get_url_query_str(req, query, len) != ESP_OK) {
        return false;
    }

    char value[64];
    if (httpd_query_key_value(query, "key", value, sizeof(value)) != ESP_OK) {
        return false;
    }
    return strcmp(value, OTA_KEY) == 0;
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    if (OTA_KEY[0] == '\0') {
        ESP_LOGW(TAG, "disabled: set OTA_KEY in include/secrets.h");
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                   "OTA disabled\n");
    }
    if (!key_ok(req)) {
        ESP_LOGW(TAG, "rejected: bad key");
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "bad key\n");
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (update == NULL) {
        ESP_LOGE(TAG, "no inactive OTA slot");
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no OTA slot\n");
    }

    ESP_LOGI(TAG, "writing '%s' at 0x%08" PRIx32 " (%" PRIu32 " KiB)",
             update->label, update->address, update->size / 1024u);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(update, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "begin: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "OTA begin failed\n");
    }

    size_t total = 0;
    uint32_t next_log = 512u * 1024u;

    for (;;) {
        const int received =
            httpd_req_recv(req, (char *)s_buf, sizeof(s_buf));

        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received < 0) {
            ESP_LOGE(TAG, "recv error %d", received);
            (void)esp_ota_abort(handle);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "receive failed\n");
        }
        if (received == 0) {
            break;
        }

        err = esp_ota_write(handle, s_buf, (size_t)received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "write: %s", esp_err_to_name(err));
            (void)esp_ota_abort(handle);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "flash write failed\n");
        }

        total += (size_t)received;
        if (total >= next_log) {
            ESP_LOGI(TAG, "%u KiB written", (unsigned)(total / 1024u));
            next_log += 512u * 1024u;
        }
    }

    if (total == 0) {
        (void)esp_ota_abort(handle);
        ESP_LOGW(TAG, "empty upload");
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body\n");
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "image rejected: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "invalid image\n");
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set boot partition: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "boot partition failed\n");
    }

    ESP_LOGI(TAG, "%u KiB uploaded, rebooting into '%s'",
             (unsigned)(total / 1024u), update->label);

    httpd_resp_set_type(req, "text/plain");
    (void)httpd_resp_sendstr(req, "ok, rebooting\n");

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static esp_err_t ota_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_page, sizeof(s_page) - 1);
}

esp_err_t ota_http_register(httpd_handle_t server)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/ota",
         .method = HTTP_POST,
         .handler = ota_post_handler,
         .user_ctx = NULL},
        {.uri = "/ota.html",
         .method = HTTP_GET,
         .handler = ota_page_handler,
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
