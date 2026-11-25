idf_component_register(
    SRCS "main.cpp" "watcher_audio.cpp" "watcher_display.cpp" "passport_packet.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_adc esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_ledc esp_driver_rmt esp_driver_spi
                  esp_event esp_netif esp_wifi nvs_flash
)
