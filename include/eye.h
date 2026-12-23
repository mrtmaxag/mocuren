#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EYE_CAL_IDLE = 0,
    EYE_CAL_GYRO, /* gyro zero-rate calibration in progress */
} eye_cal_mode_t;

/* Snapshot of the eye task state. Filled by eye_get_status() only; the
 * task publishes it under a spinlock so readers never see a torn float. */
typedef struct {
    bool     sensor_ok;
    bool     stale;  /* fusion frozen: bad reads, gyro cal, sensor missing */
    bool     impact;
    uint32_t i2c_errors;
    uint32_t bad_reads;
    uint32_t impacts;

    float    q[4];
    float    roll, pitch, yaw; /* degrees, wrapped to +-180 */
    float    total_g;
    float    gyro_mag; /* deg/s */

    uint8_t  cal_mode;     /* eye_cal_mode_t */
    uint8_t  cal_progress; /* 0..100 */
    uint8_t  cal_err;      /* 0 = ok */

    float    accel_bias[3]; /* g */
    float    accel_w[6];    /* wxx wyy wzz wxy wxz wyz */
    bool     cal_is_default;

    float    gyro_bias[3]; /* deg/s, RAM only (re-measured at boot) */
} eye_status_t;

/* Loads the accelerometer calibration, initialises the MPU6050 (a missing
 * sensor is not fatal: the task retries every EYE_REPROBE_MS) and starts
 * the eye task. Must be called after nvs_flash_init(). */
esp_err_t eye_start(void);

bool eye_is_ready(void);

void eye_get_status(eye_status_t *out);

const char *eye_cal_name(uint8_t mode);

#ifdef __cplusplus
}
#endif
