#include "eye_http.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>

#include "esp_log.h"

#include "eye.h"

static const char *TAG = "eye_http";

/* The control server is single-threaded, so a static buffer is enough. */
static char s_json[512];

static const char *bool_str(bool v)
{
    return v ? "true" : "false";
}

static esp_err_t eye_json_get_handler(httpd_req_t *req)
{
    eye_status_t st;
    eye_get_status(&st);

    int n = snprintf(
        s_json, sizeof(s_json),
        "{\"sensor\":%s,\"stale\":%s,\"impact\":%s,"
        "\"q\":[%.3f,%.3f,%.3f,%.3f],"
        "\"roll\":%.1f,\"pitch\":%.1f,\"yaw\":%.1f,"
        "\"g\":%.2f,\"gyro\":%.1f,"
        "\"cal\":{\"mode\":\"%s\",\"progress\":%u,\"err\":%u,"
        "\"default\":%s},"
        "\"bias\":[%.3f,%.3f,%.3f],"
        "\"i2c_err\":%" PRIu32 ",\"bad\":%" PRIu32 ",\"impacts\":%" PRIu32
        "}\n",
        bool_str(st.sensor_ok), bool_str(st.stale), bool_str(st.impact),
        (double)st.q[0], (double)st.q[1], (double)st.q[2], (double)st.q[3],
        (double)st.roll, (double)st.pitch, (double)st.yaw,
        (double)st.total_g, (double)st.gyro_mag, eye_cal_name(st.cal_mode),
        (unsigned)st.cal_progress, (unsigned)st.cal_err,
        bool_str(st.cal_is_default), (double)st.accel_bias[0],
        (double)st.accel_bias[1], (double)st.accel_bias[2], st.i2c_errors,
        st.bad_reads, st.impacts);

    if (n < 0 || (size_t)n >= sizeof(s_json)) {
        ESP_LOGW(TAG, "eye json truncated");
        return httpd_resp_send_500(req);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_json, n);
}

esp_err_t eye_http_register(httpd_handle_t server)
{
    httpd_uri_t uri = {
        .uri = "/eye.json",
        .method = HTTP_GET,
        .handler = eye_json_get_handler,
        .user_ctx = NULL,
    };

    esp_err_t err = httpd_register_uri_handler(server, &uri);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register /eye.json: %s", esp_err_to_name(err));
    }
    return err;
}
