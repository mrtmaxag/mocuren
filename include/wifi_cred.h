#pragma once

/* One Wi-Fi network from the list in secrets.h. */
typedef struct {
    const char *ssid;
    const char *pass;
} wifi_cred_t;
