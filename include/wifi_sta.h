#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t wifi_sta_start(void);

bool wifi_sta_is_connected(void);

/* True while the fallback access point is being advertised. */
bool wifi_sta_is_ap(void);

int8_t wifi_sta_get_rssi(void);

/* Writes a dotted-quad IP into buf: the station IP when connected, the AP
 * IP (192.168.4.1) while only the fallback AP is up. */
bool wifi_sta_get_ip(char *buf, size_t len);

uint32_t wifi_sta_reconnect_count(void);
uint8_t wifi_sta_last_disconnect_reason(void);
