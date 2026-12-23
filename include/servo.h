#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SERVO_CMD_SET = 0, /* a = angle */
    SERVO_CMD_LIMITS,  /* a = min, b = max */
    SERVO_CMD_SLEW,    /* a = deg/s */
    SERVO_CMD_HOME,    /* both to 90 deg */
} servo_cmd_type_t;

typedef struct {
    uint8_t type; /* servo_cmd_type_t */
    uint8_t id;   /* 0 = both, 1 = GPIO4, 2 = GPIO5 */
    int16_t a;
    int16_t b;
} servo_cmd_t;

typedef struct {
    bool     ready;
    int16_t  angle[2];  /* last written angle */
    int16_t  target[2];
    float    pos[2];    /* slew position, may be fractional */
    uint8_t  lo[2];
    uint8_t  hi[2];
    uint16_t slew[2];   /* deg/s, 0 = immediate */
    uint16_t duty[2];   /* LEDC duty readback (14-bit ticks) */
} servo_status_t;

/* LEDC setup (50 Hz, 16-bit), NVS limits and both servos to 90 deg.
 * Must be called before any other servo_* function. */
esp_err_t servo_init(void);

/* Task context only: drain a command from the actuator task. */
void servo_apply(const servo_cmd_t *cmd);

/* Task context only: integrate the slew and update the PWM duty. */
void servo_update(uint32_t now_ms);

/* Task context only: copy the current state. */
void servo_get_status(servo_status_t *out);

/* Actual PWM frequency reported by the LEDC timer (0 before servo_init). */
uint32_t servo_get_freq_hz(void);

#ifdef __cplusplus
}
#endif
