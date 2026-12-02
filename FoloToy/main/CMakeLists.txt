set(nationwide_dir "${CMAKE_CURRENT_LIST_DIR}/../../Nationwide/firmware")

idf_component_register(
    SRCS "main.cpp" "passport_board.cpp" "passport_display.cpp" "passport_packet.cpp"
         "cw2017_battery_monitor.cc"
         "${nationwide_dir}/nationwide_link.cpp" "${nationwide_dir}/wifi_setup.cpp"
         "${nationwide_dir}/network_menu.cpp"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "${nationwide_dir}"
    PRIV_REQUIRES esp_adc esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_ledc esp_driver_spi
                  esp_event esp_http_server esp_hw_support esp_lcd esp_netif esp_wifi lwip nvs_flash
)

target_add_binary_data(${COMPONENT_LIB} "${nationwide_dir}/network_font.bin" BINARY)
target_add_binary_data(${COMPONENT_LIB} "${nationwide_dir}/network_latin_passport.bin" BINARY
                       RENAME_TO network_latin_font_bin)
