idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_wifi esp_event esp_netif nvs_flash tcp_transport esp_driver_gpio esp_timer esp_driver_usb_serial_jtag)
