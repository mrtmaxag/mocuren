#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Network inputs for the speaker. One source runs at a time; each one feeds
 * native s16 mono 16 kHz PCM into the speaker jitter ring. */
typedef enum {
    SPK_SRC_NONE = 0,
    SPK_SRC_RTP,  /* RTP/UDP L16 receiver */
    SPK_SRC_HTTP, /* HTTP WAV client */
} spk_src_t;

/* Maximum URL length including the terminating NUL, and the maximum bare
 * file-name length including its NUL. */
#define SPK_NET_URL_MAX 128
#define SPK_NET_NAME_MAX 128

/* Create the network-source task; it blocks until spk_net_play(). */
esp_err_t spk_net_init(void);

/* Queue a source start. Non-blocking: returns ESP_OK once queued, then the
 * task opens the source and arms the speaker stream. `url` is ignored for
 * SPK_SRC_RTP; for SPK_SRC_HTTP it is required, at most SPK_NET_URL_MAX-1
 * chars, and must start with "http://" (https is not supported). Returns
 * ESP_ERR_INVALID_STATE when not initialised, ESP_ERR_TIMEOUT when the
 * command queue is full, ESP_ERR_INVALID_ARG for a missing/oversized URL and
 * ESP_ERR_NOT_SUPPORTED for a non-http scheme. */
esp_err_t spk_net_play(spk_src_t src, const char *url);

/* Play a file by bare name against the stored server base URL. The name is
 * validated (no path separators/control chars), percent-encoded as a path
 * segment and appended to the base. The constructed URL is persisted like
 * spk_net_play(). Returns ESP_ERR_INVALID_STATE if no base is configured and
 * otherwise the errors from spk_net_play(). */
esp_err_t spk_net_play_name(const char *name);

/* Queue a stop. The task closes its socket and stops the speaker stream
 * within one receive/read timeout (100 ms RTP, up to ~1 s HTTP read). */
void spk_net_stop(void);

/* Source currently selected by the task (SPK_SRC_NONE when stopped). */
spk_src_t spk_net_source(void);

/* "none" / "rtp" / "http". */
const char *spk_net_source_name(spk_src_t src);

/* Runtime network configuration, persisted in NVS namespace "spk" (keys
 * url/base/grp/port) and loaded by spk_net_init(). Getters return task-owned
 * storage; control-task use only (same task as the setters). */
const char *spk_net_get_url(void);
const char *spk_net_get_base_url(void);
const char *spk_net_get_rtp_group(void);
uint16_t spk_net_get_rtp_port(void);

/* Validate, apply and persist. URL: plain http://, <= SPK_NET_URL_MAX-1,
 * no control chars/quotes/backslashes. Group: IPv4 multicast address.
 * Port: 1..65535. Group/port changes take effect on the next RTP play; an
 * already running receiver keeps its socket. */
esp_err_t spk_net_set_url(const char *url);
/* Server base URL (plain http://, directory prefix, trailing '/' is added if
 * missing). The media server's /files list and file names are resolved
 * relative to it. */
esp_err_t spk_net_set_base_url(const char *base);
esp_err_t spk_net_set_rtp_group(const char *group);
esp_err_t spk_net_set_rtp_port(uint16_t port);

#ifdef __cplusplus
}
#endif
