#include "actuator.h"


#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "servo_config.h"

static const char *TAG = "actuator";

static StaticQueue_t s_q_struct;
static uint8_t s_q_storage[SERVO_CMD_QUEUE_DEPTH * sizeof(servo_cmd_t)]
    __attribute__((aligned(4)));
static QueueHandle_t s_q;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static actuator_status_t s_status;
static volatile bool s_started;

static void actuator_task(void *arg)
{
    (void)arg;

    TickType_t last_wake = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(SERVO_PERIOD_MS));

        servo_cmd_t cmd;
        for (int n = 0; n < SERVO_CMD_QUEUE_DEPTH; n++) {
            if (xQueueReceive(s_q, &cmd, 0) != pdPASS) {
                break;
            }
            servo_apply(&cmd);
        }

        servo_update((uint32_t)(esp_timer_get_time() / 1000));

        servo_status_t st;
        servo_get_status(&st);

        portENTER_CRITICAL(&s_lock);
        s_status.ready = true;
        s_status.servo = st;
        portEXIT_CRITICAL(&s_lock);
    }
}

esp_err_t actuator_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    s_q = xQueueCreateStatic(SERVO_CMD_QUEUE_DEPTH, sizeof(servo_cmd_t),
                             s_q_storage, &s_q_struct);
    if (s_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = servo_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "servo init failed: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreatePinnedToCore(actuator_task, "actuator", SERVO_TASK_STACK,
                                NULL, SERVO_TASK_PRIO, NULL,
                                SERVO_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    ESP_LOGI(TAG, "task started (core %d, %d ms)", SERVO_TASK_CORE,
             SERVO_PERIOD_MS);
    return ESP_OK;
}

esp_err_t servo_post(const servo_cmd_t *cmd)
{
    if (cmd == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    return (xQueueSend(s_q, cmd, 0) == pdPASS) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void actuator_get_status(actuator_status_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_lock);
}
