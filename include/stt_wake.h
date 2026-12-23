#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Load the model partition, initialise the microfrontend/TFLite and start the
 * wake-word task. Returns an error (without crashing) if the model partition is
 * missing or the model cannot be loaded. */
esp_err_t stt_wake_start(void);
bool stt_wake_is_ready(void);

#ifdef __cplusplus
}
#endif
