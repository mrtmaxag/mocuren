#include "speaker_http.h"

#include "speaker_config.h"

#if SPK_ENABLE

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "app_config.h"
#include "app_stats.h"
#include "speaker.h"
#include "spk_net.h"

static const char *TAG = "speaker_http";

/* Single-threaded control server: static buffers are safe. */
static char s_json[768];
static char s_query[512];
/* Reused argument scratch for the control handlers (single-threaded server).
 * Larger than a URL so an over-long query reaches the validators and gets a
 * 400 instead of being mistaken for a missing parameter. */
static char s_arg[SPK_NET_URL_MAX * 4];

/* Reads an integer query parameter; false when absent or malformed. */
static bool query_int(httpd_req_t *req, const char *key, int *out)
{
    const size_t len = httpd_req_get_url_query_len(req) + 1;
    if (len < 2 || len > sizeof(s_query)) {
        return false;
    }
    if (httpd_req_get_url_query_str(req, s_query, len) != ESP_OK) {
        return false;
    }

    char value[16];
    if (httpd_query_key_value(s_query, key, value, sizeof(value)) != ESP_OK) {
        return false;
    }

    char *end = NULL;
    const long v = strtol(value, &end, 10);
    if (end == value || *end != '\0' || v < INT32_MIN || v > INT32_MAX) {
        return false;
    }
    *out = (int)v;
    return true;
}

/* Reads a string query parameter (raw, not percent-decoded); false when
 * absent, malformed or too long for out. */
static bool query_str(httpd_req_t *req, const char *key, char *out,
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

/* Decode %XX in place. A literal '+' is left alone (this is a URL value, not
 * a form field). Needed because the URL itself may contain '&' or other query
 * delimiters, which must be percent-encoded in the request. */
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

static esp_err_t reply_error(httpd_req_t *req, httpd_err_code_t code,
                             const char *msg)
{
    return httpd_resp_send_err(req, code, msg);
}

static esp_err_t reply_busy(httpd_req_t *req, const char *msg)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t speaker_json_handler(httpd_req_t *req)
{
    speaker_status_t st;
    speaker_get_status(&st);

    const size_t fill = speaker_ring_fill();
    const unsigned fill_ms =
        (unsigned)((fill * 1000u) / (unsigned)AUDIO_SAMPLE_RATE_HZ);

    const int n = snprintf(
        s_json, sizeof(s_json),
        "{\"enabled\":true,\"ready\":%s,\"state\":\"%s\",\"source\":\"%s\","
        "\"stream\":%s,\"vol\":%u,\"fill_ms\":%u,\"under\":%u,"
        "\"over\":%u,\"skips\":%u,\"tones\":%u,\"errors\":%u,"
        "\"rtp_pkts\":%u,\"rtp_lost\":%u,\"rtp_resync\":%u,"
        "\"http_bytes\":%u,\"http_conn\":%u,\"http_resume\":%u,"
        "\"net_err\":%u,\"url\":\"%s\",\"base\":\"%s\","
        "\"group\":\"%s\",\"port\":%u,\"rate\":%d}\n",
        st.ready ? "true" : "false", speaker_state_name(st.state),
        spk_net_source_name(spk_net_source()),
        speaker_stream_active() ? "true" : "false", (unsigned)st.volume,
        fill_ms, (unsigned)g_stats.spk_underruns,
        (unsigned)g_stats.spk_overflows, (unsigned)g_stats.spk_skips,
        (unsigned)g_stats.spk_tones, (unsigned)g_stats.spk_errors,
        (unsigned)g_stats.spk_rtp_pkts, (unsigned)g_stats.spk_rtp_lost,
        (unsigned)g_stats.spk_rtp_resync,
        (unsigned)g_stats.spk_http_bytes, (unsigned)g_stats.spk_http_conn,
        (unsigned)g_stats.spk_http_resumes, (unsigned)g_stats.spk_net_errors,
        spk_net_get_url(), spk_net_get_base_url(),
        spk_net_get_rtp_group(), (unsigned)spk_net_get_rtp_port(),
        AUDIO_SAMPLE_RATE_HZ);

    if (n < 0 || (size_t)n >= sizeof(s_json)) {
        ESP_LOGW(TAG, "speaker json truncated");
        return httpd_resp_send_500(req);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_json, n);
}

static esp_err_t speaker_beep_handler(httpd_req_t *req)
{
    int freq = SPK_BEEP_DEFAULT_HZ;
    int ms = SPK_BEEP_DEFAULT_MS;
    (void)query_int(req, "f", &freq);
    (void)query_int(req, "ms", &ms);

    if (freq < SPK_TONE_MIN_HZ || freq > SPK_TONE_MAX_HZ) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "f must be 100..8000\n");
    }
    if (ms < SPK_TONE_MIN_MS || ms > SPK_TONE_MAX_MS) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "ms must be 20..2000\n");
    }

    const esp_err_t err =
        speaker_tone((uint16_t)freq, (uint16_t)ms, SPK_BEEP_AMP);
    if (err == ESP_ERR_INVALID_STATE) {
        return reply_busy(req, "speaker not running\n");
    }
    if (err == ESP_ERR_TIMEOUT) {
        return reply_busy(req, "tone queue full\n");
    }
    if (err != ESP_OK) {
        return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                           "tone failed\n");
    }

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok\n");
}

static esp_err_t speaker_play_handler(httpd_req_t *req)
{
    char src[8] = "rtp";
    (void)query_str(req, "src", src, sizeof(src));

    if (strcmp(src, "rtp") == 0) {
        const esp_err_t err = spk_net_play(SPK_SRC_RTP, NULL);
        if (err == ESP_ERR_INVALID_STATE) {
            return reply_busy(req, "speaker network task not running\n");
        }
        if (err == ESP_ERR_TIMEOUT) {
            return reply_busy(req, "source command queue full\n");
        }
        if (err != ESP_OK) {
            return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "play failed\n");
        }
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "ok\n");
    }

    if (strcmp(src, "http") == 0) {
        esp_err_t err;
        if (query_str(req, "url", s_arg, sizeof(s_arg))) {
            if (!url_decode(s_arg)) {
                return reply_error(req, HTTPD_400_BAD_REQUEST,
                                   "bad url encoding\n");
            }
            err = spk_net_play(SPK_SRC_HTTP, s_arg);
        } else if (query_str(req, "name", s_arg, sizeof(s_arg))) {
            if (!url_decode(s_arg)) {
                return reply_error(req, HTTPD_400_BAD_REQUEST,
                                   "bad name encoding\n");
            }
            if (spk_net_get_base_url()[0] == '\0') {
                return reply_error(req, HTTPD_400_BAD_REQUEST,
                                   "base url not configured\n");
            }
            err = spk_net_play_name(s_arg);
        } else {
            const char *saved = spk_net_get_url();
            if (saved == NULL || saved[0] == '\0') {
                return reply_error(req, HTTPD_400_BAD_REQUEST,
                                   "url missing\n");
            }
            const int n = snprintf(s_arg, sizeof(s_arg), "%s", saved);
            if (n < 0 || (size_t)n >= sizeof(s_arg)) {
                return reply_error(req, HTTPD_400_BAD_REQUEST,
                                   "saved url too long\n");
            }
            err = spk_net_play(SPK_SRC_HTTP, s_arg);
        }

        if (err == ESP_ERR_INVALID_STATE) {
            return reply_busy(req, "speaker network task not running\n");
        }
        if (err == ESP_ERR_TIMEOUT) {
            return reply_busy(req, "source command queue full\n");
        }
        if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_NOT_SUPPORTED) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "bad file name/url (http://, max 127 chars)\n");
        }
        if (err != ESP_OK) {
            return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "play failed\n");
        }
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "ok\n");
    }

    return reply_error(req, HTTPD_400_BAD_REQUEST, "src must be rtp or http\n");
}

static esp_err_t speaker_stop_handler(httpd_req_t *req)
{
    spk_net_stop();
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok\n");
}

static esp_err_t speaker_config_handler(httpd_req_t *req)
{
    bool any = false;
    int port = 0;

    if (query_str(req, "base", s_arg, sizeof(s_arg))) {
        any = true;
        if (!url_decode(s_arg)) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "bad base encoding\n");
        }
        const esp_err_t err = spk_net_set_base_url(s_arg);
        if (err == ESP_ERR_INVALID_ARG) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "base must be http://... (max 127 chars)\n");
        }
        if (err == ESP_ERR_NOT_SUPPORTED) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "only http:// base URLs are supported\n");
        }
        if (err != ESP_OK) {
            return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "set base failed\n");
        }
    }
    if (query_str(req, "url", s_arg, sizeof(s_arg))) {
        any = true;
        if (!url_decode(s_arg)) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "bad url encoding\n");
        }
        const esp_err_t err = spk_net_set_url(s_arg);
        if (err == ESP_ERR_INVALID_ARG) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "url must be http://... (max 127 chars)\n");
        }
        if (err == ESP_ERR_NOT_SUPPORTED) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "only http:// URLs are supported\n");
        }
        if (err != ESP_OK) {
            return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "set url failed\n");
        }
    }
    if (query_str(req, "group", s_arg, sizeof(s_arg))) {
        any = true;
        if (!url_decode(s_arg)) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "bad group encoding\n");
        }
        const esp_err_t err = spk_net_set_rtp_group(s_arg);
        if (err == ESP_ERR_INVALID_ARG) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "group must be a multicast IPv4 address\n");
        }
        if (err != ESP_OK) {
            return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "set group failed\n");
        }
    }
    if (query_int(req, "port", &port)) {
        any = true;
        if (port < 1 || port > 65535) {
            return reply_error(req, HTTPD_400_BAD_REQUEST,
                               "port must be 1..65535\n");
        }
        const esp_err_t err = spk_net_set_rtp_port((uint16_t)port);
        if (err != ESP_OK) {
            return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "set port failed\n");
        }
    }

    if (!any) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "nothing to set\n");
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok\n");
}

static const char s_page[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 speaker</title><style>"
    "body{font-family:system-ui,sans-serif;margin:1.5rem;max-width:46rem}"
    "#st{font-family:ui-monospace,monospace;background:#f3f3f3;padding:.6rem;"
    "border-radius:6px;white-space:pre-wrap;font-size:12px}"
    ".row{margin:.5rem 0;display:flex;gap:.5rem;align-items:center;"
    "flex-wrap:wrap}"
    "input[type=text]{width:100%;box-sizing:border-box;padding:.4rem}"
    "</style></head><body>"
    "<h1>Speaker</h1><p><a href='/'>&larr; UI</a></p>"
    "<div id='st'>loading</div>"
    "<h2>Tone</h2><button onclick='beep()'>Beep 1 kHz</button>"
    "<h2>Volume</h2><div class='row'>"
    "<input id='vol' type='range' min='0' max='100' oninput='vl()' "
    "onchange='setVol()'><span id='vv'></span></div>"
    "<h2>Source</h2><div class='row'><select id='src'>"
    "<option value='rtp'>RTP multicast</option>"
    "<option value='http'>HTTP WAV</option></select></div>"
    "<div class='row'><input id='base' type='text' "
    "placeholder='http://10.42.0.1:9000/'><button onclick='applyBase()'>"
    "Apply</button></div>"
    "<div class='row'><input id='name' type='text' placeholder='F.wav'></div>"
    "<div class='row'><button onclick='play()'>Play</button>"
    "<button onclick='stop()'>Stop</button></div>"
    "<div class='row'><input id='grp' type='text' placeholder='239.255.42.99' "
    "size='15'><input id='port' type='number' min='1' max='65535' value='5004' "
    "style='width:6rem'><button onclick='saveCfg()'>Save RTP</button></div>"
    "<script>"
    "const $=id=>document.getElementById(id);"
    "let init=false;"
    "async function g(u){const r=await fetch(u,{cache:'no-store'});"
    "const t=await r.text();if(!r.ok)throw new Error(t||r.status);return t;}"
    "async function refresh(){try{const j=await (await fetch('/speaker.json',"
    "{cache:'no-store'})).json();$('st').textContent=JSON.stringify(j,null,1);"
    "const v=Number(j.vol)||0;if(document.activeElement!==$('vol'))"
    "$('vol').value=String(v);$('vv').textContent=v+'%';"
    "if(!init){init=true;if(j.base)$('base').value=j.base;"
    "else if(j.url){try{const x=new URL(j.url);$('base').value=x.origin+"
    "x.pathname.replace(/[^/]*$/,'');}catch(e){}}"
    "if(j.url){try{const x=new URL(j.url);const n=decodeURIComponent("
    "x.pathname.split('/').pop()||'');if(n)$('name').value=n;}catch(e){}}"
    "$('grp').value=j.group||'';$('port').value=String(j.port||5004);"
    "if(j.source==='http')$('src').value='http';}}"
    "catch(e){$('st').textContent='device unreachable';}}"
    "function vl(){$('vv').textContent=$('vol').value+'%';}"
    "async function setVol(){try{await g('/speaker/volume?v='"
    "+encodeURIComponent($('vol').value));}catch(e){alert(e.message);}"
    "refresh();}"
    "async function beep(){try{await g('/speaker/beep?f=1000&ms=100');}"
    "catch(e){alert(e.message);}}"
    "async function applyBase(){const b=$('base').value.trim();"
    "if(!b){alert('Base URL required');return;}"
    "try{await g('/speaker/config?base='+encodeURIComponent(b));}"
    "catch(e){alert(e.message);}refresh();}"
    "async function play(){const s=$('src').value;let u='/speaker/play?src='+s;"
    "if(s==='http'){const b=$('base').value.trim();"
    "const x=$('name').value.trim();if(!b){alert('Base URL required');return;}"
    "if(!x){alert('File name required');return;}"
    "try{await g('/speaker/config?base='+encodeURIComponent(b));}"
    "catch(e){alert(e.message);return;}u+='&name='+encodeURIComponent(x);}"
    "try{await g(u);}catch(e){alert(e.message);}refresh();}"
    "async function stop(){try{await g('/speaker/stop');}"
    "catch(e){alert(e.message);}refresh();}"
    "async function saveCfg(){const x=$('grp').value.trim();"
    "const p=$('port').value.trim();let u='/speaker/config?group='"
    "+encodeURIComponent(x)+'&port='+encodeURIComponent(p);"
    "try{await g(u);}catch(e){alert(e.message);}refresh();}"
    "setInterval(refresh,500);refresh();"
    "</script></body></html>";

static esp_err_t speaker_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_page, sizeof(s_page) - 1);
}

static esp_err_t speaker_volume_handler(httpd_req_t *req)
{
    int v = 0;
    if (!query_int(req, "v", &v) || v < 0 || v > 100) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "v must be 0..100\n");
    }

    speaker_set_volume((uint8_t)v);

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok\n");
}

esp_err_t speaker_http_register(httpd_handle_t server)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/speaker.json",
         .method = HTTP_GET,
         .handler = speaker_json_handler,
         .user_ctx = NULL},
        {.uri = "/speaker/beep",
         .method = HTTP_GET,
         .handler = speaker_beep_handler,
         .user_ctx = NULL},
        {.uri = "/speaker/play",
         .method = HTTP_GET,
         .handler = speaker_play_handler,
         .user_ctx = NULL},
        {.uri = "/speaker/stop",
         .method = HTTP_GET,
         .handler = speaker_stop_handler,
         .user_ctx = NULL},
        {.uri = "/speaker/volume",
         .method = HTTP_GET,
         .handler = speaker_volume_handler,
         .user_ctx = NULL},
        {.uri = "/speaker/config",
         .method = HTTP_GET,
         .handler = speaker_config_handler,
         .user_ctx = NULL},
        {.uri = "/speaker.html",
         .method = HTTP_GET,
         .handler = speaker_page_handler,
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

#else /* !SPK_ENABLE */

esp_err_t speaker_http_register(httpd_handle_t server)
{
    (void)server;
    return ESP_ERR_NOT_SUPPORTED;
}

#endif /* SPK_ENABLE */
