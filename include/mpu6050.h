#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One burst read of the MPU6050 data registers. */
typedef struct {
    int16_t accel[3];   /* raw LSB, +-2 g full scale (16384 LSB/g) */
    int16_t gyro[3];    /* raw LSB, +-250 deg/s full scale (131 LSB/dps) */
    float   accel_g[3]; /* accel[3] / 16384 */
    float   gyro_dps[3];/* gyro[3] / 131, bias NOT removed */
} mpu6050_sample_t;

/* Creates the I2C bus and the device, probes WHO_AM_I and configures the
 * registers. Idempotent: returns ESP_OK immediately when already set up.
 * ESP_ERR_NOT_FOUND means the device did not answer. */
esp_err_t mpu6050_init(void);

/* WHO_AM_I probe without touching the configuration. */
esp_err_t mpu6050_probe(void);

/* Re-apply PWR_MGMT_1/SMPLRT_DIV/CONFIG/GYRO_CONFIG/ACCEL_CONFIG. */
esp_err_t mpu6050_configure(void);

/* Reset the I2C bus and re-configure the sensor after a recovery. */
esp_err_t mpu6050_recover(void);

esp_err_t mpu6050_read(mpu6050_sample_t *out);

#ifdef __cplusplus
}
#endif
