#pragma once

#include <stdbool.h>

#include "esp_err.h"

#include "servo.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool          ready;
    servo_status_t servo;
} actuator_status_t;

/* Creates the command queue, initialises the servos and starts the
 * actuator task (core 0, 5 ms). */
esp_err_t actuator_start(void);

/* Called from the HTTP handlers; never blocks. Returns ESP_ERR_TIMEOUT
 * when the command queue is full and ESP_ERR_INVALID_STATE when the task
 * is not running. */
esp_err_t servo_post(const servo_cmd_t *cmd);

void actuator_get_status(actuator_status_t *out);

#ifdef __cplusplus
}
#endif
