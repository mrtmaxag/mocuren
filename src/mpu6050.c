#include "mpu6050.h"

#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "eye_config.h"

static const char *TAG = "mpu6050";

/* MPU6050 register map (only what this driver needs). */
#define MPU_REG_SMPLRT_DIV   0x19
#define MPU_REG_CONFIG       0x1A
#define MPU_REG_GYRO_CONFIG  0x1B
#define MPU_REG_ACCEL_CONFIG 0x1C
#define MPU_REG_ACCEL_XOUT_H 0x3B
#define MPU_REG_PWR_MGMT_1   0x6B
#define MPU_REG_PWR_MGMT_2   0x6C
#define MPU_REG_WHO_AM_I     0x75

#define MPU_WHO_AM_I_6050    0x68
/* MPU6500/MPU9250 clones answer with their own id and use the same
 * register layout for the accelerometer/gyroscope. */
#define MPU_WHO_AM_I_6500    0x70
#define MPU_WHO_AM_I_9250    0x71
#define MPU_WHO_AM_I_CLONE   0x72
#define MPU_WHO_AM_I_CLONE2  0x98

#define MPU_ACCEL_LSB_PER_G   16384.0f /* +-2 g */
#define MPU_GYRO_LSB_PER_DPS  131.0f   /* +-250 deg/s */

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), EYE_I2C_TIMEOUT_MS);
}

static esp_err_t read_regs(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len,
                                       EYE_I2C_TIMEOUT_MS);
}

static esp_err_t bus_init(void)
{
    if (s_bus != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = EYE_I2C_PORT,
        .sda_io_num = EYE_I2C_SDA_GPIO,
        .scl_io_num = EYE_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags.enable_internal_pullup = true,
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c bus: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static esp_err_t device_add(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = EYE_MPU_ADDR,
        .scl_speed_hz = EYE_I2C_CLK_HZ,
    };

    esp_err_t err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c device: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t mpu6050_probe(void)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t id = 0;
    esp_err_t err = read_regs(MPU_REG_WHO_AM_I, &id, 1);
    if (err != ESP_OK) {
        return err;
    }

    switch (id) {
    case MPU_WHO_AM_I_6050:
        return ESP_OK;
    case MPU_WHO_AM_I_6500:
    case MPU_WHO_AM_I_9250:
    case MPU_WHO_AM_I_CLONE:
    case MPU_WHO_AM_I_CLONE2:
        ESP_LOGW(TAG, "WHO_AM_I 0x%02x: MPU6500-class clone", id);
        return ESP_OK;
    default:
        ESP_LOGW(TAG, "unexpected WHO_AM_I 0x%02x", id);
        return ESP_ERR_NOT_FOUND;
    }
}

esp_err_t mpu6050_configure(void)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Full device reset, then clock from the X-axis gyro PLL. */
    esp_err_t err = write_reg(MPU_REG_PWR_MGMT_1, 0x80);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    err = write_reg(MPU_REG_PWR_MGMT_1, 0x01);
    if (err != ESP_OK) {
        return err;
    }

    struct {
        uint8_t reg;
        uint8_t value;
    } seq[] = {
        {MPU_REG_SMPLRT_DIV, EYE_MPU_SMPLRT_DIV},
        {MPU_REG_CONFIG, EYE_MPU_DLPF_CFG},
        {MPU_REG_GYRO_CONFIG, 0x00},  /* +-250 deg/s */
        {MPU_REG_ACCEL_CONFIG, 0x00}, /* +-2 g */
        {MPU_REG_PWR_MGMT_2, 0x00},   /* all axes on */
    };

    for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        err = write_reg(seq[i].reg, seq[i].value);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "write 0x%02x: %s", seq[i].reg, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t mpu6050_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    esp_err_t err = bus_init();
    if (err != ESP_OK) {
        return err;
    }

    err = device_add();
    if (err != ESP_OK) {
        return err;
    }

    err = mpu6050_probe();
    if (err != ESP_OK) {
        (void)i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return err;
    }

    err = mpu6050_configure();
    if (err != ESP_OK) {
        (void)i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return err;
    }

    ESP_LOGI(TAG, "ready: sda=%d scl=%d %d Hz bus, 200 Hz ODR",
             EYE_I2C_SDA_GPIO, EYE_I2C_SCL_GPIO, EYE_I2C_CLK_HZ / 1000);
    return ESP_OK;
}

esp_err_t mpu6050_recover(void)
{
    if (s_bus == NULL) {
        return mpu6050_init();
    }

    if (s_dev != NULL) {
        (void)i2c_master_bus_reset(s_bus);
    }
    if (s_dev == NULL) {
        esp_err_t err = device_add();
        if (err != ESP_OK) {
            return err;
        }
    }

    esp_err_t err = mpu6050_probe();
    if (err != ESP_OK) {
        return err;
    }
    return mpu6050_configure();
}

esp_err_t mpu6050_read(mpu6050_sample_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t b[14];
    esp_err_t err = read_regs(MPU_REG_ACCEL_XOUT_H, b, sizeof(b));
    if (err != ESP_OK) {
        return err;
    }

    /* Big-endian 16-bit words: ax ay az temp gx gy gz. */
    out->accel[0] = (int16_t)(((uint16_t)b[0] << 8) | b[1]);
    out->accel[1] = (int16_t)(((uint16_t)b[2] << 8) | b[3]);
    out->accel[2] = (int16_t)(((uint16_t)b[4] << 8) | b[5]);
    out->gyro[0] = (int16_t)(((uint16_t)b[8] << 8) | b[9]);
    out->gyro[1] = (int16_t)(((uint16_t)b[10] << 8) | b[11]);
    out->gyro[2] = (int16_t)(((uint16_t)b[12] << 8) | b[13]);

    for (int i = 0; i < 3; i++) {
        out->accel_g[i] = (float)out->accel[i] / MPU_ACCEL_LSB_PER_G;
        out->gyro_dps[i] = (float)out->gyro[i] / MPU_GYRO_LSB_PER_DPS;
    }
    return ESP_OK;
}
