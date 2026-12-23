#include "cpu_stats.h"

#include "app_config.h"

#if CPU_STATS_ENABLE

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "cpu";

#define CPU_STATS_MAX_TASKS 24

typedef struct {
    const char    *name;
    uint32_t       used_us;
    uint32_t       pct_x10;
    uint32_t       stack_free;
    uint16_t       prio;
} cpu_row_t;

/* Own copy of the previous snapshot: the TaskStatus_t name pointers refer to
 * task control blocks and would dangle if a task is deleted in between. */
typedef struct {
    TaskHandle_t handle;
    char         name[configMAX_TASK_NAME_LEN];
    uint32_t     counter;
    uint32_t     stack_free;
    uint16_t     prio;
} prev_task_t;

static TaskStatus_t s_cur[CPU_STATS_MAX_TASKS];
static cpu_row_t    s_rows[CPU_STATS_MAX_TASKS];
static prev_task_t  s_prev[CPU_STATS_MAX_TASKS];
static UBaseType_t  s_prev_count;
static uint32_t     s_prev_total;

static bool name_is_idle(const char *name)
{
    return strncmp(name, "IDLE", 4) == 0;
}

static void save_snapshot(UBaseType_t count)
{
    s_prev_count = count;
    for (UBaseType_t i = 0; i < count; i++) {
        s_prev[i].handle = s_cur[i].xHandle;
        (void)snprintf(s_prev[i].name, sizeof(s_prev[i].name), "%s",
                       s_cur[i].pcTaskName);
        s_prev[i].counter = (uint32_t)s_cur[i].ulRunTimeCounter;
        s_prev[i].stack_free = (uint32_t)s_cur[i].usStackHighWaterMark;
        s_prev[i].prio = (uint16_t)s_cur[i].uxCurrentPriority;
    }
}

/* Percentages are relative to the total CPU time in the window, i.e. both
 * cores: a task that owns one core reads 50.0 %. */
static void emit_report(UBaseType_t count, uint32_t window_us)
{
    const uint64_t denom = (uint64_t)window_us * configNUMBER_OF_CORES;
    uint32_t idle_x10 = 0;
    int rows = 0;

    if (denom == 0) {
        return;
    }

    for (UBaseType_t i = 0; i < count && rows < CPU_STATS_MAX_TASKS; i++) {
        const TaskStatus_t *cur = &s_cur[i];
        uint32_t used = 0;

        /* A handle plus the name: there are several tasks called "httpd"
         * (one per HTTP server), so the name alone is not unique, and a
         * reused handle can point at a different task. */
        for (UBaseType_t j = 0; j < s_prev_count; j++) {
            if (s_prev[j].handle == cur->xHandle &&
                strncmp(s_prev[j].name, cur->pcTaskName,
                        configMAX_TASK_NAME_LEN) == 0) {
                used = (uint32_t)cur->ulRunTimeCounter - s_prev[j].counter;
                break;
            }
        }

        /* A task cannot use more CPU time than has elapsed. Anything above
         * the window means the task was re-created (counter restarted at 0)
         * or the 32-bit counter wrapped; report it as unknown rather than as
         * a four-billion-percent outlier. */
        if (used > window_us) {
            used = 0;
        }

        const uint32_t pct = (uint32_t)(((uint64_t)used * 1000u) / denom);

        if (name_is_idle(cur->pcTaskName)) {
            idle_x10 += pct;
        }
        if (pct == 0) {
            continue;
        }

        s_rows[rows].name = cur->pcTaskName;
        s_rows[rows].used_us = used;
        s_rows[rows].pct_x10 = pct;
        s_rows[rows].stack_free = (uint32_t)cur->usStackHighWaterMark;
        s_rows[rows].prio = (uint16_t)cur->uxCurrentPriority;
        rows++;
    }

    /* Heaviest first. */
    for (int i = 1; i < rows; i++) {
        const cpu_row_t key = s_rows[i];
        int j = i - 1;
        while (j >= 0 && s_rows[j].used_us < key.used_us) {
            s_rows[j + 1] = s_rows[j];
            j--;
        }
        s_rows[j + 1] = key;
    }

    const uint32_t busy_x10 =
        (idle_x10 < 1000u) ? (1000u - idle_x10) : 0u;
    ESP_LOGI(TAG,
             "%" PRIu32 " ms window, busy %" PRIu32 ".%" PRIu32
             "%% of %d cores",
             window_us / 1000u, busy_x10 / 10u, busy_x10 % 10u,
             (int)configNUMBER_OF_CORES);

    for (int i = 0; i < rows; i++) {
        ESP_LOGI(TAG,
                 "  %3" PRIu32 ".%" PRIu32 "%%  %-12s p%-2u stack %" PRIu32 " B",
                 s_rows[i].pct_x10 / 10u, s_rows[i].pct_x10 % 10u,
                 s_rows[i].name, (unsigned)s_rows[i].prio,
                 s_rows[i].stack_free);
    }
}

static void cpu_stats_task(void *arg)
{
    (void)arg;

    uint32_t total = 0;
    const UBaseType_t count =
        uxTaskGetSystemState(s_cur, CPU_STATS_MAX_TASKS, &total);
    save_snapshot(count);
    s_prev_total = total;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(CPU_STATS_PERIOD_MS));

        total = 0;
        const UBaseType_t now_count =
            uxTaskGetSystemState(s_cur, CPU_STATS_MAX_TASKS, &total);

        const uint32_t window_us = total - s_prev_total;
        if (s_prev_count > 0 && window_us > 0) {
            emit_report(now_count, window_us);
        }

        save_snapshot(now_count);
        s_prev_total = total;
    }
}

esp_err_t cpu_stats_start(void)
{
    const BaseType_t ok = xTaskCreatePinnedToCore(
        cpu_stats_task, "cpu_stats", CPU_STATS_TASK_STACK, NULL,
        CPU_STATS_TASK_PRIO, NULL, CPU_STATS_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "reporting every %d ms", CPU_STATS_PERIOD_MS);
    return ESP_OK;
}

#else /* !CPU_STATS_ENABLE */

esp_err_t cpu_stats_start(void)
{
    return ESP_OK;
}

#endif /* CPU_STATS_ENABLE */
