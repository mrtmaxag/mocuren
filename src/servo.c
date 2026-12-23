#include "servo.h"

#include <stdbool.h>

#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "servo_config.h"

static const char *TAG = "servo";

typedef struct {
    int            gpio;
    ledc_channel_t ch;
    uint8_t        lo;
    uint8_t        hi;
    uint16_t       slew;
    int16_t        target;
    int16_t        written;      /* rounded angle, for status only */
    uint32_t       written_duty; /* last duty programmed into LEDC */
    float          pos;
    uint32_t       last_ms;
} servo_slot_t;

static servo_slot_t s_srv[2];
static bool s_ready;

static const char *const k_lo[2] = {"lo1", "lo2"};
static const char *const k_hi[2] = {"hi1", "hi2"};
static const char *const k_sl[2] = {"sl1", "sl2"};

static uint32_t servo_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ESP32-S3 LEDC counters are 14 bits wide (SOC_LEDC_TIMER_BIT_WIDTH), so the
 * duty is 0..16383 for a 20 ms period, i.e. ~1.2 us per step. */

/* Fractional 0..180 deg -> 500..2400 us -> duty of a 20 ms period, so a
 * slow slew moves in sub-degree steps instead of 1 deg jumps (1 duty tick
 * is 20 ms / 16384 = 1.22 us, i.e. about 0.116 deg). */
static uint32_t angle_to_duty(float angle)
{
    if (angle < (float)SERVO_ANGLE_MIN) {
        angle = (float)SERVO_ANGLE_MIN;
    }
    if (angle > (float)SERVO_ANGLE_MAX) {
        angle = (float)SERVO_ANGLE_MAX;
    }

    const float span_us = (float)(SERVO_PULSE_MAX_US - SERVO_PULSE_MIN_US);
    const float pulse_us =
        (float)SERVO_PULSE_MIN_US +
        angle * span_us / (float)SERVO_ANGLE_MAX;

    float duty = pulse_us * 16384.0f / (float)SERVO_PWM_PERIOD_US;
    if (duty < 0.0f) {
        duty = 0.0f;
    }
    if (duty > 16383.0f) {
        duty = 16383.0f;
    }
    return (uint32_t)(duty + 0.5f);
}

static void servo_write(servo_slot_t *s, float angle)
{
    if (angle < (float)SERVO_ANGLE_MIN) {
        angle = (float)SERVO_ANGLE_MIN;
    }
    if (angle > (float)SERVO_ANGLE_MAX) {
        angle = (float)SERVO_ANGLE_MAX;
    }

    const uint32_t duty = angle_to_duty(angle);
    if (duty == s->written_duty) {
        return;
    }
    s->written_duty = duty;
    s->written = (int16_t)(angle + 0.5f);
    const esp_err_t e1 = ledc_set_duty(LEDC_LOW_SPEED_MODE, s->ch, duty);
    const esp_err_t e2 = ledc_update_duty(LEDC_LOW_SPEED_MODE, s->ch);
    if (e1 != ESP_OK || e2 != ESP_OK) {
        ESP_LOGE(TAG, "ch%d duty %u failed: %s / %s", (int)s->ch,
                 (unsigned)duty, esp_err_to_name(e1), esp_err_to_name(e2));
    }
}

static void servo_slam_home(void)
{
    for (int i = 0; i < 2; i++) {
        s_srv[i].target = SERVO_HOME_ANGLE;
        s_srv[i].pos = (float)SERVO_HOME_ANGLE;
        servo_write(&s_srv[i], (float)SERVO_HOME_ANGLE);
    }
}

static void clamp_slot(servo_slot_t *s)
{
    if (s->hi > SERVO_ANGLE_MAX) {
        s->hi = SERVO_ANGLE_MAX;
    }
    if (s->lo > s->hi) {
        s->lo = s->hi;
    }
    if (s->slew > SERVO_MAX_SLEW) {
        s->slew = SERVO_MAX_SLEW;
    }
}

static void load_limits(void)
{
    nvs_handle_t h;
    if (nvs_open(SERVO_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }

    for (int i = 0; i < 2; i++) {
        uint8_t v8 = 0;
        uint16_t v16 = 0;

        if (nvs_get_u8(h, k_lo[i], &v8) == ESP_OK) {
            s_srv[i].lo = v8;
        }
        if (nvs_get_u8(h, k_hi[i], &v8) == ESP_OK) {
            s_srv[i].hi = v8;
        }
        if (nvs_get_u16(h, k_sl[i], &v16) == ESP_OK) {
            s_srv[i].slew = v16;
        }
        clamp_slot(&s_srv[i]);
    }
    nvs_close(h);
}

static void save_limits(int idx)
{
    nvs_handle_t h;
    if (nvs_open(SERVO_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed, limits not persisted");
        return;
    }

    (void)nvs_set_u8(h, k_lo[idx], s_srv[idx].lo);
    (void)nvs_set_u8(h, k_hi[idx], s_srv[idx].hi);
    (void)nvs_set_u16(h, k_sl[idx], s_srv[idx].slew);
    const esp_err_t err = nvs_commit(h);
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs commit: %s", esp_err_to_name(err));
    }
}

esp_err_t servo_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    for (int i = 0; i < 2; i++) {
        s_srv[i].gpio = (i == 0) ? SERVO1_GPIO : SERVO2_GPIO;
        s_srv[i].ch =
            (ledc_channel_t)((i == 0) ? SERVO_LEDC_CH_A : SERVO_LEDC_CH_B);
        s_srv[i].lo = SERVO_ANGLE_MIN;
        s_srv[i].hi = SERVO_ANGLE_MAX;
        s_srv[i].slew = SERVO_SLEW_DEFAULT;
        s_srv[i].target = SERVO_HOME_ANGLE;
        s_srv[i].written = SERVO_HOME_ANGLE;
        s_srv[i].written_duty = 0;
        s_srv[i].pos = (float)SERVO_HOME_ANGLE;
        s_srv[i].last_ms = servo_now_ms();
    }
    load_limits();

    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_14_BIT,
        .timer_num = (ledc_timer_t)SERVO_LEDC_TIMER,
        .freq_hz = SERVO_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc timer: %s", esp_err_to_name(err));
        return err;
    }

    for (int i = 0; i < 2; i++) {
        ledc_channel_config_t cfg = {
            .gpio_num = s_srv[i].gpio,
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = s_srv[i].ch,
            .timer_sel = (ledc_timer_t)SERVO_LEDC_TIMER,
            .duty = angle_to_duty((float)SERVO_HOME_ANGLE),
            .hpoint = 0,
            .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD,
        };
        err = ledc_channel_config(&cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ledc channel %d: %s", (int)s_srv[i].ch,
                     esp_err_to_name(err));
            return err;
        }
        /* The channel is already driving the home pulse. */
        s_srv[i].written = SERVO_HOME_ANGLE;
        s_srv[i].written_duty = angle_to_duty((float)SERVO_HOME_ANGLE);
    }

    s_ready = true;
    ESP_LOGI(TAG, "pwm %u Hz on gpio %d/%d, home %d deg, duty %u/%u of 16384",
             (unsigned)ledc_get_freq(LEDC_LOW_SPEED_MODE,
                                     (ledc_timer_t)SERVO_LEDC_TIMER),
             SERVO1_GPIO, SERVO2_GPIO, SERVO_HOME_ANGLE,
             (unsigned)ledc_get_duty(LEDC_LOW_SPEED_MODE, s_srv[0].ch),
             (unsigned)ledc_get_duty(LEDC_LOW_SPEED_MODE, s_srv[1].ch));
    return ESP_OK;
}

static bool idx_range(uint8_t id, uint8_t *first, uint8_t *last)
{
    if (id == 0) {
        *first = 0;
        *last = 1;
        return true;
    }
    if (id == 1) {
        *first = 0;
        *last = 0;
        return true;
    }
    if (id == 2) {
        *first = 1;
        *last = 1;
        return true;
    }
    return false;
}

void servo_apply(const servo_cmd_t *cmd)
{
    if (cmd == NULL || !s_ready) {
        return;
    }

    uint8_t first = 0;
    uint8_t last = 0;

    switch (cmd->type) {
    case SERVO_CMD_SET: {
        if (!idx_range(cmd->id, &first, &last)) {
            return;
        }
        bool bad = cmd->a < SERVO_ANGLE_MIN || cmd->a > SERVO_ANGLE_MAX;
        for (uint8_t i = first; i <= last && !bad; i++) {
            if (cmd->a < s_srv[i].lo || cmd->a > s_srv[i].hi) {
                bad = true;
            }
        }
        if (bad) {
            /* The reference drives both servos home on a rejected angle. */
            ESP_LOGW(TAG, "set id=%u a=%d rejected, both servos home",
                     (unsigned)cmd->id, (int)cmd->a);
            servo_slam_home();
            return;
        }
        for (uint8_t i = first; i <= last; i++) {
            s_srv[i].target = cmd->a;
            ESP_LOGI(TAG, "set servo %u target %d (slew %u dps)", i + 1,
                     (int)cmd->a, (unsigned)s_srv[i].slew);
        }
        break;
    }
    case SERVO_CMD_LIMITS: {
        if (!idx_range(cmd->id, &first, &last)) {
            return;
        }
        if (cmd->a < SERVO_ANGLE_MIN || cmd->b > SERVO_ANGLE_MAX ||
            cmd->a > cmd->b) {
            return;
        }
        for (uint8_t i = first; i <= last; i++) {
            s_srv[i].lo = (uint8_t)cmd->a;
            s_srv[i].hi = (uint8_t)cmd->b;

            if (s_srv[i].target < (int16_t)s_srv[i].lo) {
                s_srv[i].target = (int16_t)s_srv[i].lo;
            }
            if (s_srv[i].target > (int16_t)s_srv[i].hi) {
                s_srv[i].target = (int16_t)s_srv[i].hi;
            }
            if (s_srv[i].pos < (float)s_srv[i].lo) {
                s_srv[i].pos = (float)s_srv[i].lo;
            }
            if (s_srv[i].pos > (float)s_srv[i].hi) {
                s_srv[i].pos = (float)s_srv[i].hi;
            }
            save_limits(i);
            ESP_LOGI(TAG, "servo %u limits %u..%u", i + 1,
                     (unsigned)s_srv[i].lo, (unsigned)s_srv[i].hi);
        }
        break;
    }
    case SERVO_CMD_SLEW: {
        if (!idx_range(cmd->id, &first, &last)) {
            return;
        }
        int32_t rate = cmd->a;
        if (rate < 0) {
            rate = 0;
        }
        if (rate > SERVO_MAX_SLEW) {
            rate = SERVO_MAX_SLEW;
        }
        for (uint8_t i = first; i <= last; i++) {
            s_srv[i].slew = (uint16_t)rate;
            save_limits(i);
            ESP_LOGI(TAG, "servo %u slew %u dps", i + 1,
                     (unsigned)s_srv[i].slew);
        }
        break;
    }
    case SERVO_CMD_HOME:
        ESP_LOGI(TAG, "home");
        servo_slam_home();
        break;
    default:
        break;
    }
}

void servo_update(uint32_t now_ms)
{
    for (int i = 0; i < 2; i++) {
        servo_slot_t *s = &s_srv[i];

        const uint32_t elapsed = now_ms - s->last_ms;
        s->last_ms = now_ms;

        float dt = (float)elapsed / 1000.0f;
        if (dt <= 0.0f || dt > 0.5f) {
            /* Stalled or sub-millisecond tick: use the nominal period so a
             * slew is never turned into an instant jump. */
            dt = (float)SERVO_PERIOD_MS / 1000.0f;
        }

        if (s->slew == 0) {
            s->pos = (float)s->target;
        } else {
            const float step = (float)s->slew * dt;
            const float tgt = (float)s->target;
            if (s->pos < tgt) {
                s->pos += step;
                if (s->pos > tgt) {
                    s->pos = tgt;
                }
            } else if (s->pos > tgt) {
                s->pos -= step;
                if (s->pos < tgt) {
                    s->pos = tgt;
                }
            }
        }

        servo_write(s, s->pos);
    }
}

uint32_t servo_get_freq_hz(void)
{
    if (!s_ready) {
        return 0;
    }
    return ledc_get_freq(LEDC_LOW_SPEED_MODE, (ledc_timer_t)SERVO_LEDC_TIMER);
}

void servo_get_status(servo_status_t *out)
{
    if (out == NULL) {
        return;
    }

    out->ready = s_ready;
    for (int i = 0; i < 2; i++) {
        out->angle[i] = (s_srv[i].written < 0) ? 0 : s_srv[i].written;
        out->target[i] = s_srv[i].target;
        out->pos[i] = s_srv[i].pos;
        out->lo[i] = s_srv[i].lo;
        out->hi[i] = s_srv[i].hi;
        out->slew[i] = s_srv[i].slew;
        out->duty[i] =
            (uint16_t)ledc_get_duty(LEDC_LOW_SPEED_MODE, s_srv[i].ch);
    }
}
