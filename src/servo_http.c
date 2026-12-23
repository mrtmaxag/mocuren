#include "servo_http.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"

#include "actuator.h"
#include "servo_config.h"

static const char *TAG = "servo_http";

/* Single-threaded control server: static buffers are safe. */
static char s_json[384];

static const char s_page[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 eye servos</title>"
    "<style>"
    "body{font-family:system-ui,sans-serif;margin:1.5rem;max-width:44rem}"
    "h2{font-size:1rem;margin-top:1.6rem}"
    ".row{margin:.55rem 0}"
    "input[type=range]{width:15rem;vertical-align:middle}"
    "input[type=number]{width:4.5rem}"
    "#st{font-family:ui-monospace,monospace;background:#f3f3f3;"
    "padding:.6rem;border-radius:6px}"
    "</style></head><body>"
    "<h1>Servo control</h1>"
    "<p><a href='/'>&larr; status</a></p>"
    "<div id='st'>loading</div>"
    "<h2>Servo 1 (GPIO4)</h2>"
    "<div class='row'><input id='a1' type='range' min='0' max='180' "
    "value='90' oninput='sync(1)'><span id='v1'>90</span> deg "
    "<button onclick='setAngle(1)'>Set</button></div>"
    "<div class='row'>limits <input id='lo1' type='number' min='0' max='180' "
    "value='0'> - <input id='hi1' type='number' min='0' max='180' "
    "value='180'> slew <input id='sl1' type='number' min='0' max='1000' "
    "value='0'> deg/s <button onclick='applyLimits(1)'>Apply</button></div>"
    "<h2>Servo 2 (GPIO5)</h2>"
    "<div class='row'><input id='a2' type='range' min='0' max='180' "
    "value='90' oninput='sync(2)'><span id='v2'>90</span> deg "
    "<button onclick='setAngle(2)'>Set</button></div>"
    "<div class='row'>limits <input id='lo2' type='number' min='0' max='180' "
    "value='0'> - <input id='hi2' type='number' min='0' max='180' "
    "value='180'> slew <input id='sl2' type='number' min='0' max='1000' "
    "value='0'> deg/s <button onclick='applyLimits(2)'>Apply</button></div>"
    "<div class='row'><button onclick='home()'>Home (both 90 deg)</button>"
    "</div>"
    "<script>"
    "function sync(n){document.getElementById('v'+n).textContent="
    "document.getElementById('a'+n).value;}"
    "async function setAngle(n){const a=document.getElementById('a'+n).value;"
    "await fetch('/servo?id='+n+'&a='+a);refresh();}"
    "async function home(){await fetch('/servo/home');refresh();}"
    "async function applyLimits(n){"
    "const lo=document.getElementById('lo'+n).value;"
    "const hi=document.getElementById('hi'+n).value;"
    "const sl=document.getElementById('sl'+n).value;"
    "await fetch('/servo/limits?id='+n+'&lo='+lo+'&hi='+hi);"
    "await fetch('/servo/slew?id='+n+'&dps='+sl);refresh();}"
    "async function refresh(){const st=document.getElementById('st');"
    "try{const r=await fetch('/servo.json');const j=await r.json();"
    "if(!j.ready){st.textContent='servo task not ready';return;}"
    "st.textContent='S1 angle '+j.s1.angle+' target '+j.s1.target+"
    "' pos '+j.s1.pos+' limits '+j.s1.lo+'-'+j.s1.hi+' slew '+j.s1.slew+"
    "' | S2 angle '+j.s2.angle+' target '+j.s2.target+"
    "' pos '+j.s2.pos+' limits '+j.s2.lo+'-'+j.s2.hi+' slew '+j.s2.slew;}"
    "catch(e){st.textContent='device unreachable';}}"
    "setInterval(refresh,500);refresh();"
    "</script></body></html>";

/* Reads an integer query parameter; false when absent or malformed. */
static bool query_int(httpd_req_t *req, const char *key, int *out)
{
    char query[96];
    const size_t len = httpd_req_get_url_query_len(req) + 1;
    if (len < 2 || len > sizeof(query)) {
        return false;
    }
    if (httpd_req_get_url_query_str(req, query, len) != ESP_OK) {
        return false;
    }

    char value[16];
    if (httpd_query_key_value(query, key, value, sizeof(value)) != ESP_OK) {
        return false;
    }

    char *end = NULL;
    const long v = strtol(value, &end, 10);
    if (end == value || *end != '\0' || v < INT16_MIN || v > INT16_MAX) {
        return false;
    }
    *out = (int)v;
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

static esp_err_t post_command(httpd_req_t *req, const servo_cmd_t *cmd)
{
    const esp_err_t err = servo_post(cmd);
    if (err == ESP_ERR_INVALID_STATE) {
        return reply_busy(req, "servo task not running\n");
    }
    if (err == ESP_ERR_TIMEOUT) {
        return reply_busy(req, "command queue full\n");
    }
    if (err != ESP_OK) {
        return reply_error(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                           "command failed\n");
    }

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok\n");
}

static esp_err_t servo_set_handler(httpd_req_t *req)
{
    int id = 0;
    int angle = 0;

    if (!query_int(req, "id", &id) || id < 0 || id > 2) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "id must be 0..2\n");
    }
    if (!query_int(req, "a", &angle)) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "a missing\n");
    }

    /* An out-of-range angle is not rejected here: the servo layer drives
     * both servos home, matching the reference behaviour. */
    const servo_cmd_t cmd = {
        .type = SERVO_CMD_SET,
        .id = (uint8_t)id,
        .a = (int16_t)angle,
        .b = 0,
    };
    return post_command(req, &cmd);
}

static esp_err_t servo_limits_handler(httpd_req_t *req)
{
    int id = 0;
    int lo = 0;
    int hi = 0;

    if (!query_int(req, "id", &id) || id < 0 || id > 2) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "id must be 0..2\n");
    }
    if (!query_int(req, "lo", &lo) || !query_int(req, "hi", &hi) ||
        lo < SERVO_ANGLE_MIN || hi > SERVO_ANGLE_MAX || lo > hi) {
        return reply_error(req, HTTPD_400_BAD_REQUEST,
                           "need 0 <= lo <= hi <= 180\n");
    }

    const servo_cmd_t cmd = {
        .type = SERVO_CMD_LIMITS,
        .id = (uint8_t)id,
        .a = (int16_t)lo,
        .b = (int16_t)hi,
    };
    return post_command(req, &cmd);
}

static esp_err_t servo_slew_handler(httpd_req_t *req)
{
    int id = 0;
    int dps = 0;

    if (!query_int(req, "id", &id) || id < 0 || id > 2) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "id must be 0..2\n");
    }
    if (!query_int(req, "dps", &dps)) {
        return reply_error(req, HTTPD_400_BAD_REQUEST, "dps missing\n");
    }
    if (dps < 0) {
        dps = 0;
    }
    if (dps > SERVO_MAX_SLEW) {
        dps = SERVO_MAX_SLEW;
    }

    const servo_cmd_t cmd = {
        .type = SERVO_CMD_SLEW,
        .id = (uint8_t)id,
        .a = (int16_t)dps,
        .b = 0,
    };
    return post_command(req, &cmd);
}

static esp_err_t servo_home_handler(httpd_req_t *req)
{
    const servo_cmd_t cmd = {
        .type = SERVO_CMD_HOME,
        .id = 0,
        .a = 0,
        .b = 0,
    };
    return post_command(req, &cmd);
}

static esp_err_t servo_json_handler(httpd_req_t *req)
{
    actuator_status_t st;
    actuator_get_status(&st);

    const int n = snprintf(
        s_json, sizeof(s_json),
        "{\"ready\":%s,"
        "\"freq\":%u,"
        "\"s1\":{\"angle\":%d,\"target\":%d,\"pos\":%.1f,"
        "\"lo\":%u,\"hi\":%u,\"slew\":%u,\"duty\":%u},"
        "\"s2\":{\"angle\":%d,\"target\":%d,\"pos\":%.1f,"
        "\"lo\":%u,\"hi\":%u,\"slew\":%u,\"duty\":%u}}\n",
        st.ready ? "true" : "false",
        (unsigned)servo_get_freq_hz(), (int)st.servo.angle[0],
        (int)st.servo.target[0], (double)st.servo.pos[0],
        (unsigned)st.servo.lo[0], (unsigned)st.servo.hi[0],
        (unsigned)st.servo.slew[0], (unsigned)st.servo.duty[0],
        (int)st.servo.angle[1], (int)st.servo.target[1],
        (double)st.servo.pos[1], (unsigned)st.servo.lo[1],
        (unsigned)st.servo.hi[1], (unsigned)st.servo.slew[1],
        (unsigned)st.servo.duty[1]);

    if (n < 0 || (size_t)n >= sizeof(s_json)) {
        ESP_LOGW(TAG, "servo json truncated");
        return httpd_resp_send_500(req);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_json, n);
}

static esp_err_t servo_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_page, sizeof(s_page) - 1);
}

esp_err_t servo_http_register(httpd_handle_t server)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/servo.json",
         .method = HTTP_GET,
         .handler = servo_json_handler,
         .user_ctx = NULL},
        {.uri = "/servo.html",
         .method = HTTP_GET,
         .handler = servo_page_handler,
         .user_ctx = NULL},
        {.uri = "/servo",
         .method = HTTP_GET,
         .handler = servo_set_handler,
         .user_ctx = NULL},
        {.uri = "/servo/limits",
         .method = HTTP_GET,
         .handler = servo_limits_handler,
         .user_ctx = NULL},
        {.uri = "/servo/slew",
         .method = HTTP_GET,
         .handler = servo_slew_handler,
         .user_ctx = NULL},
        {.uri = "/servo/home",
         .method = HTTP_GET,
         .handler = servo_home_handler,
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
