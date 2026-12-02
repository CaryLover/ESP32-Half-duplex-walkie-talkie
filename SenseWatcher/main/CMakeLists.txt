set(nationwide_dir "${CMAKE_CURRENT_LIST_DIR}/../../Nationwide/firmware")

idf_component_register(
    SRCS "main.cpp" "watcher_audio.cpp" "watcher_display.cpp" "passport_packet.cpp"
         "${nationwide_dir}/nationwide_link.cpp" "${nationwide_dir}/wifi_setup.cpp"
         "${nationwide_dir}/network_menu.cpp"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "${nationwide_dir}"
    PRIV_REQUIRES esp_adc esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_ledc esp_driver_rmt esp_driver_spi
                  esp_event esp_http_server esp_hw_support esp_netif esp_wifi lwip mqtt nvs_flash
)

target_add_binary_data(${COMPONENT_LIB} "${nationwide_dir}/network_font.bin" BINARY)
target_add_binary_data(${COMPONENT_LIB} "${nationwide_dir}/network_latin_watcher.bin" BINARY
                       RENAME_TO network_latin_font_bin)
