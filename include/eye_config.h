#pragma once

/* Feature switch: 0 builds the audio-only image (no eye task, no I2C). */
#define EYE_ENABLE 1

/* ------------------------------------------------------------------ */
/*  MPU6050 on I2C                                                     */
/* ------------------------------------------------------------------ */
#define EYE_I2C_PORT        0
#define EYE_I2C_SDA_GPIO    8
#define EYE_I2C_SCL_GPIO    9
#define EYE_I2C_CLK_HZ      400000
#define EYE_I2C_TIMEOUT_MS  10

/* AD0 low = 0x68, AD0 tied to 3V3 = 0x69. */
#define EYE_MPU_ADDR        0x68

/* Output data rate = 1 kHz / (1 + SMPLRT_DIV): 4 -> 200 Hz, matching the
 * task period. DLPF_CFG 3 = 44 Hz accel / 42 Hz gyro bandwidth, so the
 * 200 Hz loop samples an anti-aliased signal. */
#define EYE_MPU_SMPLRT_DIV  4
#define EYE_MPU_DLPF_CFG    3

/* Consecutive failed reads before the fusion is frozen, and before the
 * sensor is declared missing (then probed again every REPROBE_MS). */
#define EYE_BAD_READ_LIMIT    5
#define EYE_SENSOR_LOST_READS 100
#define EYE_REPROBE_MS        5000

/* ------------------------------------------------------------------ */
/*  Task                                                               */
/* ------------------------------------------------------------------ */
/* IMU read + fusion + impact detection. Sits below every network task
 * so a late tick only stretches the measured fusion dt. */
#define EYE_TASK_CORE       0
#define EYE_TASK_PRIO       3
#define EYE_TASK_STACK      4096
#define EYE_PERIOD_MS       5

/* ------------------------------------------------------------------ */
/*  Fusion / impact                                                    */
/* ------------------------------------------------------------------ */
#define EYE_MADGWICK_BETA      0.1f
#define EYE_ACCEL_TRUST_MIN_G  0.70f
#define EYE_ACCEL_TRUST_MAX_G  1.30f
#define EYE_IMPACT_THRESHOLD_G 2.0f
#define EYE_IMPACT_COOLDOWN_MS 200
#define EYE_IMPACT_HOLD_MS     100

/* ------------------------------------------------------------------ */
/*  Calibration                                                        */
/* ------------------------------------------------------------------ */
#define EYE_GYRO_CAL_SAMPLES 200 /* 1 s at 200 Hz, device must be still */

#define EYE_CAL_BIAS_MAX_G   0.80f
#define EYE_CAL_W_MIN        0.50f
#define EYE_CAL_W_MAX        2.00f
#define EYE_CAL_WOFF_MAX     0.30f
#define EYE_CAL_DET_MIN      0.20f

/* Accelerometer calibration is persisted in NVS namespace "eye"; the key
 * names and types match the Arduino sketch (float blobs, 4 bytes each). */
#define EYE_NVS_NAMESPACE "eye"
