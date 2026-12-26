file(GLOB app_sources *.c *.cpp *.S)

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "." "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    REQUIRES
        esp_driver_i2s
        esp_driver_spi
        esp_driver_i2c
        esp_driver_ledc
        esp_driver_gpio
        esp_lcd
        esp_rom
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        esp_http_client
        esp_timer
        nvs_flash
        lwip
        esp_partition
        spiffs
        app_update
        esp-tflite-micro
        esp_websocket_client
        ESPMicroSpeechFeatures
)
