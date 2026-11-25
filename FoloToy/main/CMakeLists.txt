idf_component_register(
    SRCS "main.cpp" "passport_board.cpp" "passport_display.cpp" "passport_packet.cpp"
         "cw2017_battery_monitor.cc"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_adc esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_ledc esp_driver_spi
                  esp_event esp_lcd esp_netif esp_wifi nvs_flash
)
