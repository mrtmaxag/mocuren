#include "eye.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "eye_config.h"
#include "mpu6050.h"

static const char *TAG = "eye";

#define RAD_TO_DEG 57.29577951308232f
#define DEG_TO_RAD 0.017453292519943295f

/* Published snapshot, guarded by s_lock. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static eye_status_t s_status;
static volatile bool s_started;

/* Accelerometer calibration (written at load time, before the task runs). */
static float s_bias[3];
static float s_w[6] = {1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f};
static bool s_cal_default = true;

/* Fusion. */
static float s_q[4] = {1.0f, 0.0f, 0.0f, 0.0f};
static float s_gyro_bias[3];
static bool s_gyro_bias_ok;

/* Runtime state, owned by the eye task. */
static bool s_sensor_ok;
static bool s_stale = true;
static uint32_t s_bad;
static uint32_t s_i2c_errors;
static uint32_t s_impacts;
static bool s_impact;
static uint32_t s_impact_ms;
static uint32_t s_last_probe_ms;
static float s_last_total_g = 1.0f;
static float s_last_gyro_mag;

/* Gyro calibration state machine. */
static uint8_t s_cal_mode;
static uint16_t s_cal_samples;
static float s_cal_sum[3];
static uint8_t s_cal_progress;

/* ------------------------------------------------------------------ */
/*  Accelerometer calibration (NVS namespace "eye", key names from the */
/*  Arduino sketch: float blobs of 4 bytes).                            */
/* ------------------------------------------------------------------ */

static bool validate_cal(const float b[3], const float w[6])
{
    for (int i = 0; i < 3; i++) {
        if (fabsf(b[i]) > EYE_CAL_BIAS_MAX_G) {
            return false;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (w[i] < EYE_CAL_W_MIN || w[i] > EYE_CAL_W_MAX) {
            return false;
        }
    }
    if (fabsf(w[3]) > EYE_CAL_WOFF_MAX || fabsf(w[4]) > EYE_CAL_WOFF_MAX ||
        fabsf(w[5]) > EYE_CAL_WOFF_MAX) {
        return false;
    }

    const float det = w[0] * (w[1] * w[2] - w[5] * w[5]) -
                      w[3] * (w[3] * w[2] - w[5] * w[4]) +
                      w[4] * (w[3] * w[5] - w[1] * w[4]);
    return det >= EYE_CAL_DET_MIN;
}

static bool nvs_get_f32(nvs_handle_t h, const char *key, float *out)
{
    size_t len = sizeof(float);
    return nvs_get_blob(h, key, out, &len) == ESP_OK && len == sizeof(float);
}

static bool load_accel_cal(void)
{
    nvs_handle_t h;
    if (nvs_open(EYE_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "accel cal: no stored values, using defaults");
        return false;
    }

    static const char *const bk[3] = {"bx", "by", "bz"};
    static const char *const wk[6] = {"wxx", "wyy", "wzz",
                                      "wxy", "wxz", "wyz"};
    float b[3];
    float w[6];
    bool ok = true;

    for (int i = 0; i < 3 && ok; i++) {
        ok = nvs_get_f32(h, bk[i], &b[i]);
    }
    for (int i = 0; i < 6 && ok; i++) {
        ok = nvs_get_f32(h, wk[i], &w[i]);
    }
    nvs_close(h);

    if (!ok) {
        ESP_LOGW(TAG, "accel cal: incomplete, using defaults");
        return false;
    }
    if (!validate_cal(b, w)) {
        ESP_LOGW(TAG, "accel cal: out of range, using defaults");
        return false;
    }

    memcpy(s_bias, b, sizeof(s_bias));
    memcpy(s_w, w, sizeof(s_w));
    s_cal_default = false;
    ESP_LOGI(TAG, "accel cal: bias %.3f %.3f %.3f g", (double)s_bias[0],
             (double)s_bias[1], (double)s_bias[2]);
    return true;
}

static void apply_accel_cal(const float in[3], float out[3])
{
    const float dx = in[0] - s_bias[0];
    const float dy = in[1] - s_bias[1];
    const float dz = in[2] - s_bias[2];

    out[0] = s_w[0] * dx + s_w[3] * dy + s_w[4] * dz;
    out[1] = s_w[3] * dx + s_w[1] * dy + s_w[5] * dz;
    out[2] = s_w[4] * dx + s_w[5] * dy + s_w[2] * dz;
}

/* ------------------------------------------------------------------ */
/*  Madgwick (6-axis, as in the reference sketch)                      */
/* ------------------------------------------------------------------ */

static void madgwick_update(float gx, float gy, float gz, const float a[3],
                            float dt, bool trust_accel)
{
    float q0 = s_q[0];
    float q1 = s_q[1];
    float q2 = s_q[2];
    float q3 = s_q[3];

    float q_dot1 = 0.5f * (-q1 * gx - q2 * gy - q3 * gz);
    float q_dot2 = 0.5f * (q0 * gx + q2 * gz - q3 * gy);
    float q_dot3 = 0.5f * (q0 * gy - q1 * gz + q3 * gx);
    float q_dot4 = 0.5f * (q0 * gz + q1 * gy - q2 * gx);

    if (trust_accel) {
        float ax = a[0];
        float ay = a[1];
        float az = a[2];

        const float recip = 1.0f / sqrtf(ax * ax + ay * ay + az * az);
        ax *= recip;
        ay *= recip;
        az *= recip;

        const float _2q0 = 2.0f * q0;
        const float _2q1 = 2.0f * q1;
        const float _2q2 = 2.0f * q2;
        const float _2q3 = 2.0f * q3;
        const float _4q0 = 4.0f * q0;
        const float _4q1 = 4.0f * q1;
        const float _4q2 = 4.0f * q2;
        const float _8q1 = 8.0f * q1;
        const float _8q2 = 8.0f * q2;
        const float q0q0 = q0 * q0;
        const float q1q1 = q1 * q1;
        const float q2q2 = q2 * q2;
        const float q3q3 = q3 * q3;

        float s0 = _4q0 * q2q2 + _2q2 * ax + _4q0 * q1q1 - _2q1 * ay;
        float s1 = _4q1 * q3q3 - _2q3 * ax + 4.0f * q0q0 * q1 - _2q0 * ay -
                   _4q1 + _8q1 * q1q1 + _8q1 * q2q2 + _4q1 * az;
        float s2 = 4.0f * q0q0 * q2 + _2q0 * ax + _4q2 * q3q3 - _2q3 * ay -
                   _4q2 + _8q2 * q1q1 + _8q2 * q2q2 + _4q2 * az;
        float s3 = 4.0f * q1q1 * q3 - _2q1 * ax + 4.0f * q2q2 * q3 -
                   _2q2 * ay;
        const float sn = sqrtf(s0 * s0 + s1 * s1 + s2 * s2 + s3 * s3);
        if (sn > 1e-6f) {
            const float inv = 1.0f / sn;
            s0 *= inv;
            s1 *= inv;
            s2 *= inv;
            s3 *= inv;
            q_dot1 -= EYE_MADGWICK_BETA * s0;
            q_dot2 -= EYE_MADGWICK_BETA * s1;
            q_dot3 -= EYE_MADGWICK_BETA * s2;
            q_dot4 -= EYE_MADGWICK_BETA * s3;
        }
    }

    q0 += q_dot1 * dt;
    q1 += q_dot2 * dt;
    q2 += q_dot3 * dt;
    q3 += q_dot4 * dt;

    float n = sqrtf(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
    if (n < 1e-6f) {
        s_q[0] = 1.0f;
        s_q[1] = s_q[2] = s_q[3] = 0.0f;
        return;
    }
    const float inv = 1.0f / n;
    s_q[0] = q0 * inv;
    s_q[1] = q1 * inv;
    s_q[2] = q2 * inv;
    s_q[3] = q3 * inv;
}

static float wrap180(float a)
{
    if (a > 180.0f) {
        a -= 360.0f;
    }
    if (a < -180.0f) {
        a += 360.0f;
    }
    return a;
}

static void quat_to_euler(const float q[4], float *roll, float *pitch,
                          float *yaw)
{
    const float w = q[0], x = q[1], y = q[2], z = q[3];

    *roll = atan2f(2.0f * (w * x + y * z), 1.0f - 2.0f * (x * x + y * y)) *
            RAD_TO_DEG;

    float sp = 2.0f * (w * y - z * x);
    if (sp > 1.0f) {
        sp = 1.0f;
    }
    if (sp < -1.0f) {
        sp = -1.0f;
    }
    *pitch = asinf(sp) * RAD_TO_DEG;
    *yaw = atan2f(2.0f * (w * z + x * y), 1.0f - 2.0f * (y * y + z * z)) *
           RAD_TO_DEG;

    *roll = wrap180(*roll);
    *pitch = wrap180(*pitch);
    *yaw = wrap180(*yaw);
}

/* ------------------------------------------------------------------ */
/*  Task                                                               */
/* ------------------------------------------------------------------ */

static void start_gyro_cal(void)
{
    s_cal_mode = EYE_CAL_GYRO;
    s_cal_samples = 0;
    s_cal_progress = 0;
    s_cal_sum[0] = s_cal_sum[1] = s_cal_sum[2] = 0.0f;
    s_gyro_bias_ok = false;
    s_stale = true;
}

static void publish(void)
{
    eye_status_t st;
    memset(&st, 0, sizeof(st));

    st.sensor_ok = s_sensor_ok;
    st.stale = s_stale;
    st.impact = s_impact;
    st.i2c_errors = s_i2c_errors;
    st.bad_reads = s_bad;
    st.impacts = s_impacts;

    memcpy(st.q, s_q, sizeof(st.q));
    if (s_sensor_ok) {
        quat_to_euler(s_q, &st.roll, &st.pitch, &st.yaw);
    }
    st.total_g = s_sensor_ok ? s_last_total_g : 0.0f;
    st.gyro_mag = s_sensor_ok ? s_last_gyro_mag : 0.0f;

    st.cal_mode = s_cal_mode;
    st.cal_progress = s_cal_progress;
    st.cal_err = 0;

    memcpy(st.accel_bias, s_bias, sizeof(st.accel_bias));
    memcpy(st.accel_w, s_w, sizeof(st.accel_w));
    st.cal_is_default = s_cal_default;

    memcpy(st.gyro_bias, s_gyro_bias, sizeof(st.gyro_bias));

    portENTER_CRITICAL(&s_lock);
    s_status = st;
    portEXIT_CRITICAL(&s_lock);
}

static void try_recover(uint32_t now_ms)
{
    if (s_last_probe_ms != 0 && now_ms - s_last_probe_ms < EYE_REPROBE_MS) {
        return;
    }
    s_last_probe_ms = now_ms;

    esp_err_t err = mpu6050_recover();
    if (err != ESP_OK) {
        s_i2c_errors++;
        return;
    }

    s_sensor_ok = true;
    s_bad = 0;
    start_gyro_cal();
    ESP_LOGI(TAG, "sensor recovered, recalibrating gyro");
}

static void on_sample(const mpu6050_sample_t *smp, float dt, uint32_t now_ms)
{
    s_bad = 0;

    if (s_cal_mode == EYE_CAL_GYRO) {
        s_cal_sum[0] += smp->gyro_dps[0];
        s_cal_sum[1] += smp->gyro_dps[1];
        s_cal_sum[2] += smp->gyro_dps[2];
        s_cal_samples++;

        if (s_cal_samples >= EYE_GYRO_CAL_SAMPLES) {
            const float inv = 1.0f / (float)s_cal_samples;
            for (int i = 0; i < 3; i++) {
                s_gyro_bias[i] = s_cal_sum[i] * inv;
            }
            s_gyro_bias_ok = true;
            s_q[0] = 1.0f;
            s_q[1] = s_q[2] = s_q[3] = 0.0f;
            s_cal_mode = EYE_CAL_IDLE;
            s_cal_progress = 100;
            s_stale = false;
            ESP_LOGI(TAG, "gyro bias %.2f %.2f %.2f dps",
                     (double)s_gyro_bias[0], (double)s_gyro_bias[1],
                     (double)s_gyro_bias[2]);
        } else {
            s_cal_progress =
                (uint8_t)((s_cal_samples * 100u) / EYE_GYRO_CAL_SAMPLES);
        }
        return;
    }

    s_stale = false;

    const float accel_in[3] = {smp->accel_g[0], smp->accel_g[1],
                               smp->accel_g[2]};
    float accel[3];
    apply_accel_cal(accel_in, accel);

    const float total_g =
        sqrtf(accel[0] * accel[0] + accel[1] * accel[1] + accel[2] * accel[2]);

    float gx = smp->gyro_dps[0];
    float gy = smp->gyro_dps[1];
    float gz = smp->gyro_dps[2];
    if (s_gyro_bias_ok) {
        gx -= s_gyro_bias[0];
        gy -= s_gyro_bias[1];
        gz -= s_gyro_bias[2];
    }

    if (s_impact && (now_ms - s_impact_ms) > EYE_IMPACT_HOLD_MS) {
        s_impact = false;
    }
    if (total_g > EYE_IMPACT_THRESHOLD_G &&
        (now_ms - s_impact_ms) > EYE_IMPACT_COOLDOWN_MS) {
        s_impacts++;
        s_impact = true;
        s_impact_ms = now_ms;
    }

    const bool trust_accel = !s_impact &&
                             total_g > EYE_ACCEL_TRUST_MIN_G &&
                             total_g < EYE_ACCEL_TRUST_MAX_G;
    madgwick_update(gx * DEG_TO_RAD, gy * DEG_TO_RAD, gz * DEG_TO_RAD, accel,
                    dt, trust_accel);

    s_last_total_g = total_g;
    s_last_gyro_mag = sqrtf(gx * gx + gy * gy + gz * gz);
}

static void eye_task(void *arg)
{
    (void)arg;

    TickType_t last_wake = xTaskGetTickCount();
    int64_t last_us = esp_timer_get_time();

    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(EYE_PERIOD_MS));

        const int64_t now_us = esp_timer_get_time();
        float dt = (float)(now_us - last_us) / 1e6f;
        last_us = now_us;
        if (dt <= 0.0f || dt > 0.5f) {
            dt = (float)EYE_PERIOD_MS / 1000.0f;
        }
        const uint32_t now_ms = (uint32_t)(now_us / 1000);

        if (!s_sensor_ok) {
            try_recover(now_ms);
        }

        mpu6050_sample_t smp;
        const esp_err_t rd =
            s_sensor_ok ? mpu6050_read(&smp) : ESP_ERR_INVALID_STATE;
        const bool zero = rd == ESP_OK && smp.accel[0] == 0 &&
                          smp.accel[1] == 0 && smp.accel[2] == 0;

        if (rd == ESP_OK && !zero) {
            on_sample(&smp, dt, now_ms);
        } else if (s_sensor_ok) {
            if (rd != ESP_OK) {
                s_i2c_errors++;
            }
            if (s_bad < 0xFFFFu) {
                s_bad++;
            }
            if (s_bad > EYE_BAD_READ_LIMIT) {
                s_stale = true;
            }
            if (s_bad > EYE_SENSOR_LOST_READS) {
                s_sensor_ok = false;
                s_stale = true;
                s_last_probe_ms = now_ms;
                ESP_LOGW(TAG, "sensor lost, probing every %d ms",
                         EYE_REPROBE_MS);
            }
        }

        publish();
    }
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

esp_err_t eye_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    (void)load_accel_cal();

    esp_err_t err = mpu6050_init();
    if (err == ESP_OK) {
        s_sensor_ok = true;
        start_gyro_cal();
    } else {
        s_sensor_ok = false;
        s_stale = true;
        s_last_probe_ms = (uint32_t)(esp_timer_get_time() / 1000);
        ESP_LOGW(TAG, "mpu6050 not found (%s), retry every %d ms",
                 esp_err_to_name(err), EYE_REPROBE_MS);
    }

    BaseType_t ok = xTaskCreatePinnedToCore(eye_task, "eye", EYE_TASK_STACK,
                                            NULL, EYE_TASK_PRIO, NULL,
                                            EYE_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    ESP_LOGI(TAG, "task started (core %d, %d ms)", EYE_TASK_CORE,
             EYE_PERIOD_MS);
    return ESP_OK;
}

bool eye_is_ready(void)
{
    return s_started;
}

void eye_get_status(eye_status_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_lock);
}

const char *eye_cal_name(uint8_t mode)
{
    switch (mode) {
    case EYE_CAL_GYRO:
        return "gyro";
    default:
        return "idle";
    }
}
