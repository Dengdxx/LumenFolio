idf_component_register(SRCS "board_ble.cpp" "main.cpp" "playlist.cpp" "widget.cpp" "widget_format.cpp" "template_payload.cpp" "weather_policy.cpp" "weather.cpp" "bulletin.cpp" "board_init.cpp" "board_led.cpp" "led_fsm.cpp" "board_wifi.cpp" "board_i2c.cpp" "board_power.cpp" "board_sd.cpp" "board_keys.cpp" "board_sleep.cpp" "console.cpp" "device_name.cpp" "device_name_http.cpp" "device_status.cpp" "display_reference.cpp" "embedded_frame.cpp" "factory_reset.cpp" "frame_browse.cpp" "request_auth.cpp" "reset_marker.cpp" "storage_name.cpp" "storage_reset_policy.cpp" "transfer_light.cpp" "wifi_config.cpp" "usb_disk.cpp" "usb_descriptors.cpp" "epd_self_test.cpp" "key_self_test.cpp"
                    INCLUDE_DIRS "."
                    PRIV_INCLUDE_DIRS "usb"
                    REQUIRES epd709 epd_fb esp_driver_rmt esp_driver_i2c esp_driver_usb_serial_jtag esp_adc fatfs esp_driver_sdmmc sdmmc ota esp_http_server esp_wifi esp_netif esp_event nvs_flash esp_timer epd_frame shtc3
                    PRIV_REQUIRES esp_pm bt lwip esp_hw_support esp_http_client mbedtls esp_rom esp_coex espressif__tinyusb
                    EMBED_FILES "bulletin_font.bin" "shutdown_frame.bin" "factory_reset_frame.bin")

idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/usb")

option(LUMEN_EPD_SELF_TEST "上电只运行 EPD 硬件自检" OFF)
if(LUMEN_EPD_SELF_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LUMEN_EPD_SELF_TEST=1)
endif()

option(LUMEN_KEY_SELF_TEST "上电只运行按键 GPIO 自检" OFF)
if(LUMEN_KEY_SELF_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LUMEN_KEY_SELF_TEST=1)
endif()

option(LUMEN_BLE_POWER_TEST "启用 BLE 浅睡功耗对照测试" OFF)
if(LUMEN_BLE_POWER_TEST)
    target_sources(${COMPONENT_LIB} PRIVATE ble_power_test.cpp)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LUMEN_BLE_POWER_TEST=1)
endif()
