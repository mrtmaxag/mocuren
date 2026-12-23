#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the periodic per-task CPU usage report. Compiles to a no-op when
 * CPU_STATS_ENABLE is 0. */
esp_err_t cpu_stats_start(void);

#ifdef __cplusplus
}
#endif
