set(sources "mageai.c")
set(dependencies json vfs esp_driver_usb_serial_jtag esp_driver_uart esp_driver_gpio esp_driver_spi esp_driver_i2c esp_driver_i2s esp_lcd esp_app_format esp_timer mbedtls esp_wifi esp_event esp_netif esp_http_client esp_http_server tcp_transport nvs_flash lwip fatfs sdmmc esp_driver_sdmmc esp_rom)

if(CONFIG_MAGEAI_DISPLAY_BOARD)
    list(APPEND sources "board_battery.c" "es3c40p_screen.c" "es3c40p_strings.c" "es3c40p_audio.c" "es3c40p_wifi.c" "es3c40p_portal.c"
        "es3c40p_relay.c" "relay_e2ee.c" "mageai_studio.c" "mageai_pairing.c" "mageai_app_import.c" "app_package.c" "tile_stack.c" "chat_markdown.c"
        "third_party/md4c/md4c.c" "fonts/mageai_cjk_11.c" "fonts/mageai_cjk_14.c" "fonts/mageai_cjk_14_bold.c"
        "fonts/mageai_cjk_17.c" "fonts/mageai_kana_14.c" "fonts/relay_symbols.c" "fonts/mageai_chat_mono.c")
    set(app_import_page EMBED_TXTFILES "app_import.html")
endif()

if(CONFIG_MAGEAI_ES3C40P)
    list(APPEND sources "sd_media.c" "sd_media_file.c")
endif()

if(CONFIG_MAGEAI_YIXING_Y2)
    list(APPEND sources "yixing_y2_battery.c" "yixing_y2_battery_estimate.c")
endif()

if(CONFIG_MAGEAI_OTA_UPDATES)
    list(APPEND sources "mageai_ota.c")
endif()

idf_component_register(SRCS ${sources} INCLUDE_DIRS "." REQUIRES ${dependencies} PRIV_REQUIRES esp_adc esp_driver_ledc esp_pm app_update
    ${app_import_page})

if(MAGEAI_USB_NOTE_QA AND CONFIG_MAGEAI_YIXING_Y2 AND CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MAGEAI_USB_NOTE_QA=1)
endif()

if(CONFIG_MAGEAI_DISPLAY_BOARD)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=lwip_connect")
endif()

if(CONFIG_MAGEAI_OTA_UPDATES)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,-u,mageai_image_board")
endif()

if(CONFIG_MAGEAI_DISPLAY_BOARD)
    set(import_header "${CMAKE_CURRENT_BINARY_DIR}/import_gzip.h")
    add_custom_command(OUTPUT "${import_header}"
        COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/compress_import.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/app_import.html" "${import_header}"
        DEPENDS compress_import.py app_import.html VERBATIM)
    target_sources(${COMPONENT_LIB} PRIVATE "${import_header}")
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()
