set(main_sources
    main.c timer.c tcp_server.c usbip_server.c DAP_handle.c
    uart_bridge.c wifi_handle.c rgb_led.c)

if(CONFIG_USE_WEBSOCKET_DAP)
    list(APPEND main_sources "websocket_server.c")
endif()

idf_component_register(
    SRCS ${main_sources}
    INCLUDE_DIRS "." ".."
    REQUIRES DAP USBIP elaphureLink corsacOTA esp_event esp_netif esp_wifi freertos
             lwip mbedtls mdns nvs_flash wpa_supplicant led_strip
)

if(CONFIG_WLAN_EAP_CA_CERT_EMBED)
    target_add_binary_data(${COMPONENT_LIB} "${CONFIG_WLAN_EAP_CA_CERT_PATH}" TEXT)
endif()
