set(WIFI_SOURCES "")
set(WIFI_FILES "")
if(CONFIG_MODULE_WIFI)
    set(WIFI_SOURCES "accesspoint.c" "dns.c" "webserver.c")
    set(WIFI_FILES "webgui.html.gz")    # created by update_webgui.py
endif()

idf_component_register(SRCS "ble_hidd_demo_main.c"
                            "esp_hidd_prf_api.c"
                            "hid_dev.c"
                            "hid_device_le_prf.c"
                            "eventlog.c"
                            "hosts.c"
                            "link.c"
                            ${WIFI_SOURCES}
                    EMBED_FILES ${WIFI_FILES}
                    INCLUDE_DIRS "."
                    REQUIRES esp_hid
		    PRIV_REQUIRES bt esp_wifi esp_http_server esp_netif esp_event esp_timer esp_rom nvs_flash spi_flash lwip app_update esp_driver_uart esp_driver_gpio)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-const-variable)
