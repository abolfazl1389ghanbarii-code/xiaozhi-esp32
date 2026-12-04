idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp-sr esp32-camera nvs_flash esp_adc esp_driver_gpio esp_wifi esp_event esp_netif esp_psram esp_timer esp_http_server
)
