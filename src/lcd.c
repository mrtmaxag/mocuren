#include "lcd.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "lcd_config.h"
#include "lcd_font.h"
#include "lcd_images.h"
#include "pngle.h"
#include "speaker.h"
#include "spk_net.h"
#include "stt_ws.h"
#include "wifi_sta.h"

static const char *TAG = "lcd";

typedef enum {
    LCD_OP_SHOW = 0,
    LCD_OP_STATUS,
    LCD_OP_BLANK,
    LCD_OP_ROTATE,
} lcd_op_t;

typedef struct {
    uint8_t op;
    uint8_t rotation;
    char name[LCD_IMG_NAME_MAX + 1];
} lcd_cmd_t;

typedef struct {
    bool size_ok;
    bool done;
    const char *err;
} lcd_png_ctx_t;

/* Panel, framebuffer and display task state. */
static esp_lcd_panel_io_handle_t s_io;
static uint8_t *s_fb;
static pngle_t *s_png;
static lcd_png_ctx_t s_png_ctx;
static uint8_t *s_png_buf;

static bool s_started;
static bool s_ready;
static lcd_mode_t s_mode = LCD_MODE_STATUS;
static bool s_busy;
static char s_image[LCD_IMG_NAME_MAX + 1];
static char s_last_error[64];
static uint8_t s_brightness = LCD_BL_DEFAULT;
static uint8_t s_rotation = LCD_DEFAULT_ROTATION;

static SemaphoreHandle_t s_state_lock;
static StaticSemaphore_t s_state_lock_storage;
/* Written once during init, then shared with the SPI ISR. */
static SemaphoreHandle_t volatile s_flush_sem;
static StaticSemaphore_t s_flush_sem_storage;

static QueueHandle_t s_queue;
static StaticQueue_t s_queue_struct;
static uint8_t s_queue_storage[LCD_CMD_QUEUE_DEPTH * sizeof(lcd_cmd_t)]
    __attribute__((aligned(4)));

static void lcd_lock_state(void)
{
    if (s_state_lock != NULL) {
        (void)xSemaphoreTake(s_state_lock, portMAX_DELAY);
    }
}

static void lcd_unlock_state(void)
{
    if (s_state_lock != NULL) {
        (void)xSemaphoreGive(s_state_lock);
    }
}

static lcd_mode_t lcd_get_mode(void)
{
    lcd_lock_state();
    const lcd_mode_t mode = s_mode;
    lcd_unlock_state();
    return mode;
}

static uint8_t lcd_nvs_load_u8(const char *key, uint8_t fallback, uint8_t max)
{
    nvs_handle_t h;
    if (nvs_open(LCD_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return fallback;
    }
    uint8_t value = fallback;
    const esp_err_t err = nvs_get_u8(h, key, &value);
    nvs_close(h);
    if (err != ESP_OK || value > max) {
        return fallback;
    }
    return value;
}

static void lcd_nvs_save_u8(const char *key, uint8_t value)
{
    nvs_handle_t h;
    if (nvs_open(LCD_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    esp_err_t err = nvs_set_u8(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS save %s: %s", key, esp_err_to_name(err));
    }
}

/* ------------------------------------------------------------------ */
/*  Backlight                                                          */
/* ------------------------------------------------------------------ */

static esp_err_t lcd_backlight_apply(uint8_t percent)
{
    uint32_t duty = ((uint32_t)percent * 255u + 50u) / 100u;
#if LCD_BL_INVERT
    duty = 255u - duty;
#endif
    esp_err_t err = ledc_set_duty(LCD_BL_LEDC_MODE,
                                  (ledc_channel_t)LCD_BL_LEDC_CHANNEL, duty);
    if (err == ESP_OK) {
        err = ledc_update_duty(LCD_BL_LEDC_MODE,
                               (ledc_channel_t)LCD_BL_LEDC_CHANNEL);
    }
    return err;
}

static esp_err_t lcd_backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LCD_BL_LEDC_MODE,
        .duty_resolution = (ledc_timer_bit_t)LCD_BL_DUTY_RES,
        .timer_num = (ledc_timer_t)LCD_BL_LEDC_TIMER,
        .freq_hz = LCD_BL_PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        return err;
    }

    const ledc_channel_config_t channel = {
        .gpio_num = LCD_PIN_BL,
        .speed_mode = LCD_BL_LEDC_MODE,
        .channel = (ledc_channel_t)LCD_BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = (ledc_timer_t)LCD_BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    err = ledc_channel_config(&channel);
    if (err != ESP_OK) {
        return err;
    }
    return lcd_backlight_apply(0);
}

/* ------------------------------------------------------------------ */
/*  GC9A01 panel                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t delay_ms;
    uint8_t data[12];
} lcd_init_cmd_t;

/* Vendor setup sequence for the 240x240 GC9A01 (same sequence used by the
 * ESP-IDF GC9A01 component). MADCTL/COLMOD are sent separately so rotation
 * and colour format remain under our control. */
static const lcd_init_cmd_t s_gc9a01_init[] = {
    {0xfe, 0, 0, {0}},
    {0xef, 0, 0, {0}},
    {0xeb, 1, 0, {0x14}},
    {0x84, 1, 0, {0x60}},
    {0x85, 1, 0, {0xff}},
    {0x86, 1, 0, {0xff}},
    {0x87, 1, 0, {0xff}},
    {0x8e, 1, 0, {0xff}},
    {0x8f, 1, 0, {0xff}},
    {0x88, 1, 0, {0x0a}},
    {0x89, 1, 0, {0x23}},
    {0x8a, 1, 0, {0x00}},
    {0x8b, 1, 0, {0x80}},
    {0x8c, 1, 0, {0x01}},
    {0x8d, 1, 0, {0x03}},
    {0x90, 4, 0, {0x08, 0x08, 0x08, 0x08}},
    {0xff, 3, 0, {0x60, 0x01, 0x04}},
    {0xc3, 1, 0, {0x13}},
    {0xc4, 1, 0, {0x13}},
    {0xc9, 1, 0, {0x30}},
    {0xbe, 1, 0, {0x11}},
    {0xe1, 2, 0, {0x10, 0x0e}},
    {0xdf, 3, 0, {0x21, 0x0c, 0x02}},
    {0xf0, 6, 0, {0x45, 0x09, 0x08, 0x08, 0x26, 0x2a}},
    {0xf1, 6, 0, {0x43, 0x70, 0x72, 0x36, 0x37, 0x6f}},
    {0xf2, 6, 0, {0x45, 0x09, 0x08, 0x08, 0x26, 0x2a}},
    {0xf3, 6, 0, {0x43, 0x70, 0x72, 0x36, 0x37, 0x6f}},
    {0xed, 2, 0, {0x1b, 0x0b}},
    {0xae, 1, 0, {0x77}},
    {0xcd, 1, 0, {0x63}},
    {0x70, 9, 0, {0x07, 0x07, 0x04, 0x0e, 0x0f, 0x09, 0x07, 0x08, 0x03}},
    {0xe8, 1, 0, {0x34}},
    {0x60, 8, 0, {0x38, 0x0b, 0x6d, 0x6d, 0x39, 0xf0, 0x6d, 0x6d}},
    {0x61, 8, 0, {0x38, 0xf4, 0x6d, 0x6d, 0x38, 0xf7, 0x6d, 0x6d}},
    {0x62, 12, 0, {0x38, 0x0d, 0x71, 0xed, 0x70, 0x70, 0x38, 0x0f,
                   0x71, 0xef, 0x70, 0x70}},
    {0x63, 12, 0, {0x38, 0x11, 0x71, 0xf1, 0x70, 0x70, 0x38, 0x13,
                   0x71, 0xf3, 0x70, 0x70}},
    {0x64, 7, 0, {0x28, 0x29, 0xf1, 0x01, 0xf1, 0x00, 0x07}},
    {0x66, 10, 0, {0x3c, 0x00, 0xcd, 0x67, 0x45, 0x45, 0x10,
                   0x00, 0x00, 0x00}},
    {0x67, 10, 0, {0x00, 0x3c, 0x00, 0x00, 0x00, 0x01, 0x54,
                   0x10, 0x32, 0x98}},
    {0x74, 7, 0, {0x10, 0x45, 0x80, 0x00, 0x00, 0x4e, 0x00}},
    {0x98, 2, 0, {0x3e, 0x07}},
    {0x99, 2, 0, {0x3e, 0x07}},
};

static uint8_t lcd_madctl_value(uint8_t rotation)
{
    switch (rotation & 3u) {
    case 1:
        return LCD_MADCTL_ROT1;
    case 2:
        return LCD_MADCTL_ROT2;
    case 3:
        return LCD_MADCTL_ROT3;
    default:
        return LCD_MADCTL_ROT0;
    }
}

static esp_err_t lcd_apply_rotation(uint8_t rotation)
{
    const uint8_t madctl = lcd_madctl_value(rotation);
    return esp_lcd_panel_io_tx_param(s_io, 0x36, &madctl, 1);
}

static bool IRAM_ATTR lcd_color_done_cb(esp_lcd_panel_io_handle_t io,
                                        esp_lcd_panel_io_event_data_t *edata,
                                        void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    if (s_flush_sem == NULL) {
        return false;
    }
    BaseType_t woken = pdFALSE;
    (void)xSemaphoreGiveFromISR(s_flush_sem, &woken);
    return woken == pdTRUE;
}

static esp_err_t lcd_panel_init(uint8_t rotation)
{
    const spi_bus_config_t bus = {
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = LCD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_SPI_MAX_TRANSFER,
    };
    esp_err_t err = spi_bus_initialize(LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_SPI_CLOCK_HZ,
        .trans_queue_depth = 2,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .flags = {
            .psram_dma_direct = LCD_PSRAM_DMA_DIRECT,
        },
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST,
                                   &io_config, &s_io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi: %s", esp_err_to_name(err));
        return err;
    }

    const esp_lcd_panel_io_callbacks_t callbacks = {
        .on_color_trans_done = lcd_color_done_cb,
    };
    err = esp_lcd_panel_io_register_event_callbacks(s_io, &callbacks, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register LCD callbacks: %s", esp_err_to_name(err));
        return err;
    }

    /* Hard reset: RST is active low. */
    const gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << LCD_PIN_RST,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&rst_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reset GPIO: %s", esp_err_to_name(err));
        return err;
    }
    (void)gpio_set_level(LCD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    (void)gpio_set_level(LCD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    (void)gpio_set_level(LCD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    err = esp_lcd_panel_io_tx_param(s_io, 0x11, NULL, 0); /* sleep out */
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(120));

    err = lcd_apply_rotation(rotation);
    if (err != ESP_OK) {
        return err;
    }
    static const uint8_t colmod_rgb565 = 0x05;
    err = esp_lcd_panel_io_tx_param(s_io, 0x3a, &colmod_rgb565, 1);
    if (err != ESP_OK) {
        return err;
    }

    for (size_t i = 0; i < sizeof(s_gc9a01_init) / sizeof(s_gc9a01_init[0]);
         i++) {
        const lcd_init_cmd_t *c = &s_gc9a01_init[i];
        err = esp_lcd_panel_io_tx_param(s_io, c->cmd, c->data, c->len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "init cmd 0x%02x: %s", c->cmd,
                     esp_err_to_name(err));
            return err;
        }
        if (c->delay_ms != 0) {
            vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
        }
    }

#if LCD_INVERT_COLORS
    err = esp_lcd_panel_io_tx_param(s_io, 0x21, NULL, 0); /* inversion on */
    if (err != ESP_OK) {
        return err;
    }
#endif
    err = esp_lcd_panel_io_tx_param(s_io, 0x29, NULL, 0); /* display on */
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(20));

    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  Framebuffer drawing                                                */
/* ------------------------------------------------------------------ */

static void fb_fill(uint16_t color)
{
    const uint8_t hi = (uint8_t)(color >> 8);
    const uint8_t lo = (uint8_t)(color & 0xff);
    for (size_t i = 0; i < LCD_FB_BYTES; i += 2) {
        s_fb[i] = hi;
        s_fb[i + 1] = lo;
    }
}

static inline void fb_pixel(int x, int y, uint16_t color)
{
    if (x < 0 || x >= LCD_WIDTH || y < 0 || y >= LCD_HEIGHT) {
        return;
    }
    const size_t i = ((size_t)y * LCD_WIDTH + (size_t)x) * 2u;
    s_fb[i] = (uint8_t)(color >> 8);
    s_fb[i + 1] = (uint8_t)(color & 0xff);
}

static void draw_char(int x, int y, char ch, uint8_t scale, uint16_t color)
{
    unsigned char uc = (unsigned char)ch;
    if (uc < 32 || uc > 127) {
        uc = '?';
    }
    const uint8_t *glyph = lcd_font8x8[uc];
    for (int row = 0; row < 8; row++) {
        const uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            if ((bits & (1u << col)) == 0) {
                continue;
            }
            for (int sy = 0; sy < scale; sy++) {
                for (int sx = 0; sx < scale; sx++) {
                    fb_pixel(x + col * scale + sx, y + row * scale + sy, color);
                }
            }
        }
    }
}

static void draw_text_centered(int y, const char *text, uint8_t scale,
                               uint16_t color)
{
    const int width = (int)(strlen(text) * 8u * scale);
    int x = (LCD_WIDTH - width) / 2;
    if (x < 0) {
        x = 0;
    }
    for (size_t i = 0; text[i] != '\0'; i++) {
        draw_char(x + (int)i * 8 * scale, y, text[i], scale, color);
    }
}

static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xf8) << 8) |
                      ((uint16_t)(g & 0xfc) << 3) |
                      (uint16_t)(b >> 3));
}

/* ------------------------------------------------------------------ */
/*  PNG decoder                                                        */
/* ------------------------------------------------------------------ */

static void png_init_cb(pngle_t *pngle, uint32_t w, uint32_t h)
{
    lcd_png_ctx_t *ctx = (lcd_png_ctx_t *)pngle_get_user_data(pngle);
    if (ctx == NULL) {
        return;
    }
    ctx->size_ok = (w == LCD_WIDTH && h == LCD_HEIGHT);
    if (!ctx->size_ok) {
        ctx->err = "PNG must be 240x240";
    }
}

static void png_draw_cb(pngle_t *pngle, uint32_t x, uint32_t y, uint32_t w,
                        uint32_t h, const uint8_t rgba[4])
{
    lcd_png_ctx_t *ctx = (lcd_png_ctx_t *)pngle_get_user_data(pngle);
    if (ctx == NULL || !ctx->size_ok || ctx->err != NULL) {
        return;
    }

    const uint8_t a = rgba[3];
    if (a == 0) {
        return;
    }

    uint8_t r = rgba[0];
    uint8_t g = rgba[1];
    uint8_t b = rgba[2];
    if (a != 255) {
        r = (uint8_t)(((unsigned)r * a) / 255u);
        g = (uint8_t)(((unsigned)g * a) / 255u);
        b = (uint8_t)(((unsigned)b * a) / 255u);
    }
    const uint16_t color = rgb565(r, g, b);

    for (uint32_t dy = 0; dy < h; dy++) {
        for (uint32_t dx = 0; dx < w; dx++) {
            fb_pixel((int)(x + dx), (int)(y + dy), color);
        }
    }
}

static void png_done_cb(pngle_t *pngle)
{
    lcd_png_ctx_t *ctx = (lcd_png_ctx_t *)pngle_get_user_data(pngle);
    if (ctx != NULL) {
        ctx->done = true;
    }
}

static bool lcd_decode_png_file(const char *path, char *err, size_t err_len)
{
    if (s_png == NULL || s_png_buf == NULL) {
        (void)snprintf(err, err_len, "decoder unavailable");
        return false;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        (void)snprintf(err, err_len, "open failed");
        return false;
    }

    memset(&s_png_ctx, 0, sizeof(s_png_ctx));
    pngle_reset(s_png);

    const char *msg = NULL;
    size_t used = 0;
    for (;;) {
        if (used == LCD_PNG_BUF_BYTES) {
            msg = "PNG too large";
            break;
        }

        const size_t got =
            fread(s_png_buf + used, 1, LCD_PNG_BUF_BYTES - used, fp);
        if (got > 0) {
            used += got;
        }

        if (used > 0) {
            const int fed = pngle_feed(s_png, s_png_buf, used);
            if (fed < 0) {
                msg = pngle_error(s_png);
                break;
            }
            if (fed > 0) {
                const size_t n = (size_t)fed;
                if (n < used) {
                    memmove(s_png_buf, s_png_buf + n, used - n);
                }
                used -= n;
            }
        }

        if (got == 0) {
            if (ferror(fp)) {
                msg = "read error";
            } else if (used != 0) {
                msg = "truncated PNG";
            }
            break;
        }
    }
    (void)fclose(fp);

    if (msg == NULL && s_png_ctx.err != NULL) {
        msg = s_png_ctx.err;
    }
    if (msg == NULL && !s_png_ctx.done) {
        msg = "truncated PNG";
    }
    if (msg != NULL) {
        (void)snprintf(err, err_len, "%s", msg);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/*  Screen composition and panel flush                                 */
/* ------------------------------------------------------------------ */

static const char *lcd_activity_name(void)
{
    speaker_status_t spk;
    speaker_get_status(&spk);
    if ((spk.ready && spk.state != SPK_STATE_IDLE) ||
        spk_net_source() != SPK_SRC_NONE) {
        return "playing";
    }

    if (stt_ws_is_enabled()) {
        const stt_ws_state_t state = stt_ws_get_state();
        if (state == STT_WS_ARMED || state == STT_WS_STREAMING) {
            return "listening";
        }
    }
    return "idle";
}

static void render_status_screen(void)
{
    fb_fill(0x0000);

    draw_text_centered(48, "ESP32-S3", 1, 0x7bef);

    char ip[16];
    if (!wifi_sta_get_ip(ip, sizeof(ip))) {
        (void)snprintf(ip, sizeof(ip), "no network");
    }
    const uint8_t ip_scale =
        (strlen(ip) * 8u * 2u <= 216u) ? 2u : 1u;
    draw_text_centered(72 + (ip_scale == 1 ? 4 : 0), ip, ip_scale, 0xffff);

    char rssi_line[32];
    const int8_t rssi = wifi_sta_get_rssi();
    if (rssi > -127) {
        (void)snprintf(rssi_line, sizeof(rssi_line), "RSSI %d dBm",
                       (int)rssi);
    } else {
        (void)snprintf(rssi_line, sizeof(rssi_line), "RSSI --");
    }
    draw_text_centered(112, rssi_line, 2, 0xffff);

    const char *state = lcd_activity_name();
    uint16_t color = 0x07e0; /* idle: green */
    if (strcmp(state, "playing") == 0) {
        color = 0xfd20; /* amber */
    } else if (strcmp(state, "listening") == 0) {
        color = 0x07ff; /* cyan */
    }
    draw_text_centered(152, state, 2, color);
}

static esp_err_t lcd_flush(void)
{
    if (s_io == NULL || s_fb == NULL || s_flush_sem == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    (void)xSemaphoreTake(s_flush_sem, 0);

    const uint8_t caset[4] = {0, 0, (uint8_t)((LCD_WIDTH - 1) >> 8),
                              (uint8_t)((LCD_WIDTH - 1) & 0xff)};
    const uint8_t raset[4] = {0, 0, (uint8_t)((LCD_HEIGHT - 1) >> 8),
                              (uint8_t)((LCD_HEIGHT - 1) & 0xff)};
    esp_err_t err = esp_lcd_panel_io_tx_param(s_io, 0x2a, caset, 4);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_lcd_panel_io_tx_param(s_io, 0x2b, raset, 4);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_lcd_panel_io_tx_color(s_io, 0x2c, s_fb, LCD_FB_BYTES);
    if (err != ESP_OK) {
        return err;
    }
    if (xSemaphoreTake(s_flush_sem, pdMS_TO_TICKS(1000)) != pdPASS) {
        ESP_LOGW(TAG, "flush timeout");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static void lcd_set_error(const char *text)
{
    lcd_lock_state();
    if (text == NULL) {
        s_last_error[0] = '\0';
    } else {
        (void)snprintf(s_last_error, sizeof(s_last_error), "%s", text);
    }
    lcd_unlock_state();
}

static void lcd_do_show(const char *name)
{
    char err[64] = "";
    bool ok = false;

    lcd_lock_state();
    s_busy = true;
    lcd_unlock_state();

    if (!lcd_image_name_valid(name)) {
        (void)snprintf(err, sizeof(err), "bad image name");
    } else if (lcd_images_lock() != ESP_OK) {
        (void)snprintf(err, sizeof(err), "storage unavailable");
    } else {
        char path[40];
        lcd_image_path(name, path, sizeof(path));
        fb_fill(0x0000);
        ok = lcd_decode_png_file(path, err, sizeof(err));
        lcd_images_unlock();
    }

    lcd_lock_state();
    s_busy = false;
    if (ok) {
        s_mode = LCD_MODE_IMAGE;
        (void)snprintf(s_image, sizeof(s_image), "%s", name);
        s_last_error[0] = '\0';
    } else {
        s_mode = LCD_MODE_STATUS;
        s_image[0] = '\0';
        (void)snprintf(s_last_error, sizeof(s_last_error), "%s",
                       err[0] != '\0' ? err : "decode failed");
    }
    lcd_unlock_state();

    if (!ok) {
        render_status_screen();
    }
    const esp_err_t flush_err = lcd_flush();
    if (flush_err != ESP_OK) {
        ESP_LOGW(TAG, "flush after show: %s", esp_err_to_name(flush_err));
        lcd_set_error("display flush failed");
    }
}

static void lcd_do_status(void)
{
    lcd_lock_state();
    s_mode = LCD_MODE_STATUS;
    s_image[0] = '\0';
    s_last_error[0] = '\0';
    lcd_unlock_state();

    render_status_screen();
    const esp_err_t err = lcd_flush();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "flush status: %s", esp_err_to_name(err));
    }
}

static void lcd_do_blank(void)
{
    lcd_lock_state();
    s_mode = LCD_MODE_BLANK;
    s_image[0] = '\0';
    s_last_error[0] = '\0';
    lcd_unlock_state();

    fb_fill(0x0000);
    const esp_err_t err = lcd_flush();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "flush blank: %s", esp_err_to_name(err));
    }
}

static void lcd_do_rotate(uint8_t rotation)
{
    const esp_err_t rot_err = lcd_apply_rotation(rotation);
    if (rot_err != ESP_OK) {
        ESP_LOGW(TAG, "set rotation: %s", esp_err_to_name(rot_err));
        lcd_set_error("rotation failed");
    }

    const lcd_mode_t mode = lcd_get_mode();
    if (mode == LCD_MODE_STATUS) {
        render_status_screen();
    } else if (mode == LCD_MODE_BLANK) {
        fb_fill(0x0000);
    }
    const esp_err_t flush_err = lcd_flush();
    if (flush_err != ESP_OK) {
        ESP_LOGW(TAG, "flush after rotate: %s", esp_err_to_name(flush_err));
    }
}

static void lcd_task(void *arg)
{
    (void)arg;

    for (;;) {
        const lcd_mode_t mode = lcd_get_mode();
        const TickType_t wait =
            (mode == LCD_MODE_STATUS)
                ? pdMS_TO_TICKS(LCD_STATUS_PERIOD_MS)
                : portMAX_DELAY;

        lcd_cmd_t cmd;
        if (xQueueReceive(s_queue, &cmd, wait) == pdPASS) {
            switch ((lcd_op_t)cmd.op) {
            case LCD_OP_SHOW:
                lcd_do_show(cmd.name);
                break;
            case LCD_OP_STATUS:
                lcd_do_status();
                break;
            case LCD_OP_BLANK:
                lcd_do_blank();
                break;
            case LCD_OP_ROTATE:
                lcd_do_rotate(cmd.rotation);
                break;
            default:
                break;
            }
        } else if (mode == LCD_MODE_STATUS) {
            render_status_screen();
            const esp_err_t err = lcd_flush();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "flush status: %s", esp_err_to_name(err));
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

static esp_err_t lcd_queue_cmd(const lcd_cmd_t *cmd)
{
    if (s_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_queue, cmd, 0) != pdPASS) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t lcd_start(void)
{
    if (s_started) {
        return s_ready ? ESP_OK : ESP_FAIL;
    }
    s_started = true;

    esp_err_t err = lcd_images_mount();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "image store unavailable: %s", esp_err_to_name(err));
    }

    s_state_lock = xSemaphoreCreateMutexStatic(&s_state_lock_storage);
    s_flush_sem = xSemaphoreCreateBinaryStatic(&s_flush_sem_storage);
    s_queue = xQueueCreateStatic(LCD_CMD_QUEUE_DEPTH, sizeof(lcd_cmd_t),
                                 s_queue_storage, &s_queue_struct);
    if (s_state_lock == NULL || s_flush_sem == NULL || s_queue == NULL) {
        ESP_LOGE(TAG, "RTOS object allocation failed");
        return ESP_ERR_NO_MEM;
    }

    const uint8_t brightness =
        lcd_nvs_load_u8("bright", LCD_BL_DEFAULT, 100);
    const uint8_t rotation =
        lcd_nvs_load_u8("rot", LCD_DEFAULT_ROTATION, 3);

    s_fb = (uint8_t *)heap_caps_aligned_alloc(
        LCD_FB_ALIGN, LCD_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_fb == NULL) {
        ESP_LOGE(TAG, "PSRAM framebuffer allocation failed (%u bytes)",
                 (unsigned)LCD_FB_BYTES);
        return ESP_ERR_NO_MEM;
    }

    s_png_buf = (uint8_t *)heap_caps_malloc(
        LCD_PNG_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_png_buf == NULL) {
        ESP_LOGW(TAG, "PNG read buffer allocation failed");
    }

    err = lcd_backlight_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "backlight init: %s", esp_err_to_name(err));
    }

    err = lcd_panel_init(rotation);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel init failed: %s", esp_err_to_name(err));
        return err;
    }

    if (s_png_buf != NULL) {
        s_png = pngle_new();
        if (s_png == NULL) {
            ESP_LOGW(TAG, "PNG decoder allocation failed");
        } else {
            pngle_set_init_callback(s_png, png_init_cb);
            pngle_set_draw_callback(s_png, png_draw_cb);
            pngle_set_done_callback(s_png, png_done_cb);
            pngle_set_user_data(s_png, &s_png_ctx);
        }
    }

    lcd_lock_state();
    s_brightness = brightness;
    s_rotation = rotation;
    s_mode = LCD_MODE_STATUS;
    s_image[0] = '\0';
    s_last_error[0] = '\0';
    lcd_unlock_state();

    /* Paint the first dashboard frame before turning the backlight on. */
    render_status_screen();
    const esp_err_t flush_err = lcd_flush();
    if (flush_err != ESP_OK) {
        ESP_LOGW(TAG, "first flush: %s", esp_err_to_name(flush_err));
    }
    const esp_err_t bl_err = lcd_backlight_apply(brightness);
    if (bl_err != ESP_OK) {
        ESP_LOGW(TAG, "backlight set: %s", esp_err_to_name(bl_err));
    }

    const BaseType_t created = xTaskCreatePinnedToCore(
        lcd_task, "lcd", LCD_TASK_STACK_BYTES, NULL, LCD_TASK_PRIO, NULL,
        LCD_TASK_CORE);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "display task create failed");
        return ESP_ERR_NO_MEM;
    }

    lcd_lock_state();
    s_ready = true;
    lcd_unlock_state();

    ESP_LOGI(TAG, "GC9A01 %dx%d, SPI %d Hz, fb %u B in PSRAM, rot %u, "
                  "brightness %u%%",
             LCD_WIDTH, LCD_HEIGHT, LCD_SPI_CLOCK_HZ, (unsigned)LCD_FB_BYTES,
             (unsigned)rotation, (unsigned)brightness);
    ESP_LOGI(TAG, "free heap after display init: internal=%u PSRAM=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ESP_OK;
}

bool lcd_is_ready(void)
{
    lcd_lock_state();
    const bool ready = s_ready;
    lcd_unlock_state();
    return ready;
}

esp_err_t lcd_show_image(const char *name)
{
    if (name == NULL || !lcd_image_name_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lcd_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_png == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const esp_err_t exists = lcd_image_exists(name);
    if (exists != ESP_OK) {
        return exists;
    }

    lcd_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.op = LCD_OP_SHOW;
    (void)snprintf(cmd.name, sizeof(cmd.name), "%s", name);
    return lcd_queue_cmd(&cmd);
}

esp_err_t lcd_show_status(void)
{
    if (!lcd_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    lcd_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.op = LCD_OP_STATUS;
    return lcd_queue_cmd(&cmd);
}

esp_err_t lcd_blank(void)
{
    if (!lcd_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    lcd_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.op = LCD_OP_BLANK;
    return lcd_queue_cmd(&cmd);
}

esp_err_t lcd_set_brightness(int percent)
{
    if (percent < 0 || percent > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lcd_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = lcd_backlight_apply((uint8_t)percent);
    if (err != ESP_OK) {
        return err;
    }
    lcd_lock_state();
    s_brightness = (uint8_t)percent;
    lcd_unlock_state();
    lcd_nvs_save_u8("bright", (uint8_t)percent);
    return ESP_OK;
}

int lcd_get_brightness(void)
{
    lcd_lock_state();
    const int value = s_brightness;
    lcd_unlock_state();
    return value;
}

esp_err_t lcd_set_rotation(int rotation)
{
    if (rotation < 0 || rotation > 3) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lcd_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    lcd_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.op = LCD_OP_ROTATE;
    cmd.rotation = (uint8_t)rotation;
    const esp_err_t err = lcd_queue_cmd(&cmd);
    if (err != ESP_OK) {
        return err;
    }
    lcd_lock_state();
    s_rotation = (uint8_t)rotation;
    lcd_unlock_state();
    lcd_nvs_save_u8("rot", (uint8_t)rotation);
    return ESP_OK;
}

int lcd_get_rotation(void)
{
    lcd_lock_state();
    const int value = s_rotation;
    lcd_unlock_state();
    return value;
}

const char *lcd_mode_name(uint8_t mode)
{
    switch ((lcd_mode_t)mode) {
    case LCD_MODE_STATUS:
        return "status";
    case LCD_MODE_IMAGE:
        return "image";
    case LCD_MODE_BLANK:
        return "blank";
    default:
        return "?";
    }
}

void lcd_get_status(lcd_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));

    lcd_lock_state();
    out->ready = s_ready;
    out->mode = (uint8_t)s_mode;
    out->busy = s_busy;
    (void)snprintf(out->image, sizeof(out->image), "%s", s_image);
    (void)snprintf(out->last_error, sizeof(out->last_error), "%s",
                   s_last_error);
    out->brightness = s_brightness;
    out->rotation = s_rotation;
    lcd_unlock_state();

    out->storage_ready = lcd_images_ready();
    if (out->storage_ready) {
        uint32_t total = 0;
        uint32_t used = 0;
        if (lcd_images_info(&total, &used) == ESP_OK) {
            out->storage_total = total;
            out->storage_used = used;
        }
    }

    if (!wifi_sta_get_ip(out->ip, sizeof(out->ip))) {
        (void)snprintf(out->ip, sizeof(out->ip), "no network");
    }
    out->rssi = wifi_sta_get_rssi();
    (void)snprintf(out->state, sizeof(out->state), "%s",
                   lcd_activity_name());
}
