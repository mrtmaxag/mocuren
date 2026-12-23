#include "wifi_sta.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"

static const char *TAG = "wifi";

/* Known networks, in priority order. secrets.h defines WIFI_NETWORK_LIST;
 * the old single-network WIFI_SSID/WIFI_PASSWORD form still works. */
#ifdef WIFI_NETWORK_LIST
static const wifi_cred_t s_nets[] = {WIFI_NETWORK_LIST};
#else
static const wifi_cred_t s_nets[] = {{WIFI_SSID, WIFI_PASSWORD}};
#endif
#define NET_COUNT ((int)(sizeof(s_nets) / sizeof(s_nets[0])))

typedef enum {
    WIFI_ST_CONNECTING = 0,
    WIFI_ST_ONLINE,
    WIFI_ST_AP,
} wifi_state_t;

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;

static volatile bool s_got_ip;
static volatile bool s_ap_up;
static bool s_connect_pending;
static volatile uint32_t s_reconnects;
static volatile uint8_t s_reason;

static wifi_state_t s_state;
static int s_idx;
static int s_round;
static int64_t s_deadline_ms;
static int64_t s_next_scan_ms;
static wifi_ap_record_t s_recs[WIFI_SCAN_MAX_APS];

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void start_connect(int idx)
{
    if (idx < 0 || idx >= NET_COUNT) {
        return;
    }

    wifi_config_t cfg = {0};
    (void)snprintf((char *)cfg.sta.ssid, sizeof(cfg.sta.ssid), "%s",
                   s_nets[idx].ssid);
    (void)snprintf((char *)cfg.sta.password, sizeof(cfg.sta.password), "%s",
                   s_nets[idx].pass);
    /* Accept any security mode, including an open network. */
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;

    (void)esp_wifi_disconnect();

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set config: %s", esp_err_to_name(err));
        return;
    }

    s_got_ip = false;
    s_state = WIFI_ST_CONNECTING;
    s_idx = idx;
    s_deadline_ms = now_ms() + WIFI_CONNECT_TIMEOUT_MS;

    ESP_LOGI(TAG, "connecting to \"%s\" (%d/%d, round %d/%d)", s_nets[idx].ssid,
             idx + 1, NET_COUNT, s_round + 1, WIFI_MAX_ROUNDS);

    err = esp_wifi_connect();
    s_connect_pending = (err != ESP_OK && err != ESP_ERR_WIFI_CONN);
    if (s_connect_pending) {
        ESP_LOGW(TAG, "connect: %s, retrying", esp_err_to_name(err));
    }
}

static void start_ap(void)
{
    if (s_ap_up) {
        return;
    }

    const size_t pass_len = strlen(WIFI_AP_PASSWORD);
    wifi_config_t cfg = {0};
    (void)snprintf((char *)cfg.ap.ssid, sizeof(cfg.ap.ssid), "%s",
                   WIFI_AP_SSID);
    cfg.ap.ssid_len = (uint8_t)strlen(WIFI_AP_SSID);
    cfg.ap.channel = WIFI_AP_CHANNEL;
    cfg.ap.max_connection = WIFI_AP_MAX_CONN;
    if (pass_len >= 8) {
        (void)snprintf((char *)cfg.ap.password, sizeof(cfg.ap.password), "%s",
                       WIFI_AP_PASSWORD);
        cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        cfg.ap.authmode = WIFI_AUTH_OPEN;
    }

    (void)esp_wifi_disconnect();

    /* APSTA so the station can keep scanning while the AP is advertised. */
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "fallback AP: %s", esp_err_to_name(err));
        return;
    }

    s_ap_up = true;
    s_state = WIFI_ST_AP;
    s_next_scan_ms = now_ms() + WIFI_AP_SCAN_MS;

    ESP_LOGW(TAG, "no known network after %d rounds: fallback AP \"%s\" (%s), "
                  "http://192.168.4.1",
             WIFI_MAX_ROUNDS, WIFI_AP_SSID,
             (pass_len >= 8) ? "WPA2" : "open");
}

static void stop_ap(void)
{
    if (!s_ap_up) {
        return;
    }
    s_ap_up = false;
    const esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AP stop: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "fallback AP stopped");
    }
}

/* Scans while the fallback AP is up; on a hit, drops the AP and tries to
 * join. Called from the manager task only. */
static void probe_known(void)
{
    if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
        return;
    }

    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0) {
        return;
    }
    if (num > WIFI_SCAN_MAX_APS) {
        num = WIFI_SCAN_MAX_APS;
    }

    uint16_t got = num;
    if (esp_wifi_scan_get_ap_records(&got, s_recs) != ESP_OK) {
        return;
    }

    for (int i = 0; i < NET_COUNT; i++) {
        for (int r = 0; r < (int)got; r++) {
            if (strncmp((const char *)s_recs[r].ssid, s_nets[i].ssid,
                        sizeof(s_recs[r].ssid)) == 0) {
                ESP_LOGI(TAG, "scan found \"%s\" (%d dBm), leaving AP mode",
                         s_nets[i].ssid, s_recs[r].rssi);
                /* Stop the AP before connecting: an APSTA-to-STA switch
                 * would otherwise restart Wi-Fi and kill the new link. */
                stop_ap();
                s_round = 0;
                start_connect(i);
                return;
            }
        }
    }
}

static void advance(void)
{
    s_idx++;
    if (s_idx >= NET_COUNT) {
        s_idx = 0;
        s_round++;
    }

    if (s_round >= WIFI_MAX_ROUNDS) {
        start_ap();
    } else {
        start_connect(s_idx);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_CONNECTED) {
            ESP_LOGI(TAG, "associated with AP");
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *evt =
                (const wifi_event_sta_disconnected_t *)event_data;
            s_reason = (evt != NULL) ? evt->reason : 0;
            s_reconnects++;
            s_got_ip = false;
        } else if (event_id == WIFI_EVENT_AP_STACONNECTED) {
            ESP_LOGI(TAG, "fallback AP: client joined");
        } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
            ESP_LOGI(TAG, "fallback AP: client left");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *evt = (const ip_event_got_ip_t *)event_data;
        s_got_ip = true;
        ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&evt->ip_info.ip));
    }
}

static void wifi_mgr_task(void *arg)
{
    (void)arg;

    if (NET_COUNT > 0) {
        start_connect(0);
    }

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));

        const int64_t now = now_ms();

        if (s_state == WIFI_ST_AP) {
            if (now >= s_next_scan_ms) {
                s_next_scan_ms = now + WIFI_AP_SCAN_MS;
                probe_known();
            }
            continue;
        }

        if (s_got_ip) {
            if (s_state != WIFI_ST_ONLINE) {
                s_state = WIFI_ST_ONLINE;
                s_round = 0;
                s_connect_pending = false;
                ESP_LOGI(TAG, "online");
            }
            continue;
        }

        if (s_state == WIFI_ST_ONLINE) {
            ESP_LOGW(TAG, "link lost (reason %u), retrying", (unsigned)s_reason);
            start_connect(s_idx);
            continue;
        }

        if (now >= s_deadline_ms) {
            ESP_LOGW(TAG, "\"%s\" failed (reason %u)", s_nets[s_idx].ssid,
                     (unsigned)s_reason);
            advance();
            continue;
        }

        /* A mode switch can leave the driver briefly not ready to connect;
         * retry instead of burning the whole timeout. */
        if (s_connect_pending) {
            const esp_err_t err = esp_wifi_connect();
            if (err == ESP_OK || err == ESP_ERR_WIFI_CONN) {
                s_connect_pending = false;
            }
        }
    }
}

esp_err_t wifi_sta_start(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(err));
        return err;
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_sta_netif == NULL) {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta failed");
        return ESP_ERR_NO_MEM;
    }
    (void)esp_netif_set_hostname(s_sta_netif, WIFI_HOSTNAME);

    /* Created up front so the fallback AP only has to be switched on; the
     * DHCP server it carries starts with the AP interface. */
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (s_ap_netif == NULL) {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_ap failed");
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));
        return err;
    }

    /* Low-latency audio: no modem power save. */
    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps: %s", esp_err_to_name(err));
    }

    if (NET_COUNT == 0) {
        ESP_LOGE(TAG, "no networks in include/secrets.h, starting AP only");
        start_ap();
    } else {
        for (int i = 0; i < NET_COUNT; i++) {
            ESP_LOGI(TAG, "network %d: \"%s\"", i + 1, s_nets[i].ssid);
            if (strcmp(s_nets[i].ssid, "CHANGE_ME") == 0) {
                ESP_LOGE(TAG, "network %d is still the placeholder: edit "
                              "include/secrets.h", i + 1);
            }
        }
    }

    BaseType_t ok = xTaskCreatePinnedToCore(wifi_mgr_task, "wifi_mgr",
                                            WIFI_MGR_TASK_STACK, NULL,
                                            WIFI_MGR_TASK_PRIO, NULL, 0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "wifi_mgr task create failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "hostname %s, %d known network(s), fallback AP \"%s\"",
             WIFI_HOSTNAME, NET_COUNT, WIFI_AP_SSID);
    return ESP_OK;
}

bool wifi_sta_is_connected(void)
{
    return s_got_ip;
}

bool wifi_sta_is_ap(void)
{
    return s_ap_up;
}

int8_t wifi_sta_get_rssi(void)
{
    if (!s_got_ip) {
        return -127;
    }
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return -127;
}

bool wifi_sta_get_ip(char *buf, size_t len)
{
    if (buf == NULL || len < 16) {
        return false;
    }

    esp_netif_t *netif = NULL;
    if (s_got_ip) {
        netif = s_sta_netif;
    } else if (s_ap_up) {
        netif = s_ap_netif;
    }
    if (netif == NULL) {
        return false;
    }

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK ||
        ip_info.ip.addr == 0) {
        return false;
    }

    (void)esp_ip4addr_ntoa(&ip_info.ip, buf, (int)len);
    return true;
}

uint32_t wifi_sta_reconnect_count(void)
{
    return s_reconnects;
}

uint8_t wifi_sta_last_disconnect_reason(void)
{
    return s_reason;
}
