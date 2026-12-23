#include "stt_wake.h"

#include <cstdint>
#include <cstring>
#include <new>

extern "C" {
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "frontend.h"
#include "frontend_util.h"
#include "speaker.h"
#include "speaker_config.h"
#include "stt_config.h"
#include "stt_ws.h"
}

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "stream_hub.h"

#include "tensorflow/lite/c/common.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/micro_utils.h"
#include "tensorflow/lite/schema/schema_generated.h"

static const char *TAG = "stt";

static struct FrontendState s_frontend;
static bool s_frontend_ready;

static tflite::MicroMutableOpResolver<20> s_resolver;
static tflite::MicroInterpreter *s_interp;
static tflite::MicroAllocator *s_ma;
static tflite::MicroResourceVariables *s_mrv;
static uint8_t *s_tensor_arena;
static uint8_t *s_var_arena;
static size_t s_tensor_arena_bytes;
static uint32_t s_arena_caps;
static bool s_logged_first_invoke;

static uint8_t s_prob_window[STT_SLIDING_WINDOW];
static size_t s_prob_index;
static size_t s_stride_step;
static int32_t s_ignore_windows = -100;

static const uint8_t *s_model_data;
static esp_partition_mmap_handle_t s_model_mmap;
static bool s_ready;

static bool frontend_begin(void)
{
    struct FrontendConfig cfg;
    FrontendFillConfigWithDefaults(&cfg);
    cfg.window.size_ms = 30;
    cfg.window.step_size_ms = 10;
    cfg.filterbank.num_channels = 40;
    cfg.filterbank.lower_band_limit = 125.0f;
    cfg.filterbank.upper_band_limit = 7500.0f;
    cfg.noise_reduction.smoothing_bits = 10;
    cfg.noise_reduction.even_smoothing = 0.025f;
    cfg.noise_reduction.odd_smoothing = 0.06f;
    cfg.noise_reduction.min_signal_remaining = 0.05f;
    cfg.pcan_gain_control.enable_pcan = true;
    cfg.pcan_gain_control.strength = 0.95f;
    cfg.pcan_gain_control.offset = 80.0f;
    cfg.pcan_gain_control.gain_bits = 21;
    cfg.log_scale.enable_log = true;
    cfg.log_scale.scale_shift = 6;

    if (!FrontendPopulateState(&cfg, &s_frontend, AUDIO_SAMPLE_RATE_HZ)) {
        ESP_LOGE(TAG, "microfrontend init failed");
        return false;
    }
    s_frontend_ready = true;
    return true;
}

static bool register_ops(void)
{
    bool ok = true;
    ok &= s_resolver.AddCallOnce() == kTfLiteOk;
    ok &= s_resolver.AddVarHandle() == kTfLiteOk;
    ok &= s_resolver.AddReshape() == kTfLiteOk;
    ok &= s_resolver.AddReadVariable() == kTfLiteOk;
    ok &= s_resolver.AddStridedSlice() == kTfLiteOk;
    ok &= s_resolver.AddConcatenation() == kTfLiteOk;
    ok &= s_resolver.AddAssignVariable() == kTfLiteOk;
    ok &= s_resolver.AddConv2D() == kTfLiteOk;
    ok &= s_resolver.AddMul() == kTfLiteOk;
    ok &= s_resolver.AddAdd() == kTfLiteOk;
    ok &= s_resolver.AddMean() == kTfLiteOk;
    ok &= s_resolver.AddFullyConnected() == kTfLiteOk;
    ok &= s_resolver.AddLogistic() == kTfLiteOk;
    ok &= s_resolver.AddQuantize() == kTfLiteOk;
    ok &= s_resolver.AddDepthwiseConv2D() == kTfLiteOk;
    ok &= s_resolver.AddAveragePool2D() == kTfLiteOk;
    ok &= s_resolver.AddMaxPool2D() == kTfLiteOk;
    ok &= s_resolver.AddPad() == kTfLiteOk;
    ok &= s_resolver.AddPack() == kTfLiteOk;
    ok &= s_resolver.AddSplitV() == kTfLiteOk;
    if (!ok) {
        ESP_LOGE(TAG, "one or more TFLite ops are unavailable");
    }
    return ok;
}

static void free_arena(void)
{
    if (s_interp != nullptr) {
        delete s_interp;
        s_interp = nullptr;
    }
    s_ma = nullptr;
    s_mrv = nullptr;
    if (s_tensor_arena != nullptr) {
        heap_caps_free(s_tensor_arena);
        s_tensor_arena = nullptr;
    }
    if (s_var_arena != nullptr) {
        heap_caps_free(s_var_arena);
        s_var_arena = nullptr;
    }
}

static bool interpreter_begin(const tflite::Model *model, size_t arena_bytes, uint32_t caps)
{
    s_tensor_arena = (uint8_t *)heap_caps_malloc(arena_bytes, caps | MALLOC_CAP_8BIT);
    if (s_tensor_arena == nullptr) {
        return false;
    }
    s_var_arena = (uint8_t *)heap_caps_malloc(STT_VAR_ARENA_BYTES,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_var_arena == nullptr) {
        free_arena();
        return false;
    }

    s_ma = tflite::MicroAllocator::Create(s_var_arena, STT_VAR_ARENA_BYTES);
    if (s_ma == nullptr) {
        free_arena();
        return false;
    }
    s_mrv = tflite::MicroResourceVariables::Create(s_ma, 20);
    if (s_mrv == nullptr) {
        free_arena();
        return false;
    }

    s_interp = new (std::nothrow) tflite::MicroInterpreter(
        model, s_resolver, s_tensor_arena, arena_bytes, s_mrv);
    if (s_interp == nullptr || s_interp->AllocateTensors() != kTfLiteOk) {
        ESP_LOGW(TAG, "tensor arena %u bytes at caps 0x%08x failed",
                 (unsigned)arena_bytes, (unsigned)caps);
        free_arena();
        return false;
    }
    s_tensor_arena_bytes = arena_bytes;
    s_arena_caps = caps;
    return true;
}

static bool validate_tensors(void)
{
    TfLiteTensor *input = s_interp->input(0);
    TfLiteTensor *output = s_interp->output(0);
    if (input == nullptr || input->dims == nullptr || input->dims->size != 3 ||
        input->dims->data[0] != 1 || input->dims->data[2] != 40 ||
        input->type != kTfLiteInt8) {
        ESP_LOGE(TAG, "unexpected model input (need int8 [1,stride,40])");
        return false;
    }
    if (output == nullptr || output->dims == nullptr || output->dims->size != 2 ||
        output->dims->data[0] != 1 || output->dims->data[1] != 1 ||
        output->type != kTfLiteUInt8) {
        ESP_LOGE(TAG, "unexpected model output (need uint8 [1,1])");
        return false;
    }
    ESP_LOGI(TAG, "model input stride=%d, arena=%u bytes (%s)",
             (int)input->dims->data[1], (unsigned)s_tensor_arena_bytes,
             (s_arena_caps & MALLOC_CAP_SPIRAM) ? "PSRAM" : "internal");
    return true;
}

static void infer_features(const int8_t *features)
{
    if (s_interp == nullptr) {
        return;
    }

    TfLiteTensor *input = s_interp->input(0);
    const size_t stride = (size_t)input->dims->data[1];
    int8_t *dst = tflite::GetTensorData<int8_t>(input);
    if (dst == nullptr) {
        return;
    }

    memcpy(dst + s_stride_step * 40, features, 40);
    s_stride_step++;
    if (s_stride_step < stride) {
        return;
    }
    s_stride_step = 0;

    int64_t invoke_start = esp_timer_get_time();
    if (s_interp->Invoke() != kTfLiteOk) {
        ESP_LOGW(TAG, "invoke failed");
        return;
    }
    if (!s_logged_first_invoke) {
        s_logged_first_invoke = true;
        ESP_LOGI(TAG, "first invoke: %lld us, arena=%u bytes (%s)",
                 (long long)(esp_timer_get_time() - invoke_start),
                 (unsigned)s_tensor_arena_bytes,
                 (s_arena_caps & MALLOC_CAP_SPIRAM) ? "PSRAM" : "internal");
    }

    TfLiteTensor *output = s_interp->output(0);
    uint8_t probability = output->data.uint8[0];
    s_prob_window[s_prob_index] = probability;
    s_prob_index = (s_prob_index + 1) % STT_SLIDING_WINDOW;

    if (s_ignore_windows < 0) {
        s_ignore_windows++;
        return;
    }

    uint32_t sum = 0;
    for (size_t i = 0; i < STT_SLIDING_WINDOW; i++) {
        sum += s_prob_window[i];
    }
    const uint32_t threshold =
        (uint32_t)(STT_PROB_CUTOFF * 255.0f * STT_SLIDING_WINDOW);
    if (sum > threshold) {
        ESP_LOGI(TAG, "WAKE detected (avg %.2f)", (double)sum /
                 (double)(STT_SLIDING_WINDOW * 255));
        s_ignore_windows = -100;
        memset(s_prob_window, 0, sizeof(s_prob_window));
        stt_ws_notify_wake();
#if SPK_ENABLE && SPK_WAKE_BEEP
        /* Short confirmation beep; enqueued, never blocks the wake task. */
        if (speaker_is_ready()) {
            (void)speaker_tone(SPK_WAKE_HZ, SPK_WAKE_MS, SPK_WAKE_AMP);
        }
#endif
    }
}

static void feed_pcm(const int16_t *samples, size_t count)
{
    if (!s_ready || !s_frontend_ready) {
        return;
    }

    size_t offset = 0;
    while (offset < count) {
        size_t consumed = 0;
        struct FrontendOutput output =
            FrontendProcessSamples(&s_frontend, samples + offset, count - offset,
                                   &consumed);
        offset += consumed;

        if (output.size == 0) {
            break;
        }
        if (output.size != 40) {
            ESP_LOGW(TAG, "unexpected frontend feature count %u",
                     (unsigned)output.size);
            break;
        }

        int8_t features[40];
        for (size_t i = 0; i < 40; i++) {
            int32_t value = ((int32_t)output.values[i] * 256 + 333) / 666;
            value += INT8_MIN;
            if (value > INT8_MAX) {
                value = INT8_MAX;
            } else if (value < INT8_MIN) {
                value = INT8_MIN;
            }
            features[i] = (int8_t)value;
        }
        infer_features(features);

        if (consumed == 0) {
            break;
        }
    }
}

static void stt_wake_task(void *arg)
{
    (void)arg;
    stream_hub_t *hub = stream_hub_get();
    static audio_block_t block;

    for (;;) {
        if (xQueueReceive(hub->stt_q, &block, portMAX_DELAY) != pdPASS) {
            continue;
        }
        /* Keep the STT ring fed even while the model is busy: the VAD needs
         * the same blocks and the wake detection below may arm a capture for
         * the block that is already in the ring. */
        stt_ws_on_audio(block.pcm, block.samples);
        feed_pcm(block.pcm, block.samples);

        /* WakeNet/TFLite can keep this core busy for close to a full 20 ms
         * block. Yield briefly so IDLE1 runs and the task watchdog is fed;
         * without this the WDT reports IDLE1 starvation even though detection
         * works. */
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

esp_err_t stt_wake_start(void)
{
#if !STT_ENABLE
    ESP_LOGW(TAG, "STT disabled at compile time");
    return ESP_ERR_NOT_SUPPORTED;
#endif

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, STT_MODEL_PARTITION);
    if (part == nullptr) {
        ESP_LOGE(TAG, "model partition \"%s\" not found; flash model/%s.tflite",
                 STT_MODEL_PARTITION, STT_MODEL_NAME);
        return ESP_ERR_NOT_FOUND;
    }

    const void *mapped = nullptr;
    if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &mapped,
                           &s_model_mmap) != ESP_OK ||
        mapped == nullptr) {
        ESP_LOGE(TAG, "model partition mmap failed");
        return ESP_FAIL;
    }
    s_model_data = (const uint8_t *)mapped;

    const tflite::Model *model = tflite::GetModel(s_model_data);
    if (model == nullptr || model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "model partition does not contain a valid TFLite model");
        return ESP_ERR_INVALID_VERSION;
    }

    if (!frontend_begin() || !register_ops()) {
        return ESP_FAIL;
    }

    bool up = interpreter_begin(model, STT_TENSOR_ARENA_BYTES, MALLOC_CAP_INTERNAL);
    if (!up) {
        up = interpreter_begin(model, STT_TENSOR_ARENA_FALLBACK_BYTES,
                               MALLOC_CAP_INTERNAL);
    }
    if (!up) {
        up = interpreter_begin(model, STT_TENSOR_ARENA_FALLBACK_BYTES,
                               MALLOC_CAP_SPIRAM);
    }
    if (!up || !validate_tensors()) {
        free_arena();
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(stt_wake_task, "stt_wake",
                                            STT_TASK_STACK_BYTES, nullptr,
                                            STT_TASK_PRIO, nullptr,
                                            STT_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "wake task create failed");
        free_arena();
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    stream_hub_get()->stt_enabled = true;
    ESP_LOGI(TAG, "wake word \"%s\" ready (cutoff %.2f, window %d)",
             STT_MODEL_NAME, (double)STT_PROB_CUTOFF, STT_SLIDING_WINDOW);
    ESP_LOGI(TAG, "free heap: internal=%u psram=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ESP_OK;
}

bool stt_wake_is_ready(void)
{
    return s_ready;
}
