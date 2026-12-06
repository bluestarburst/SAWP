idf_component_register(SRCS "main.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES bt esp_driver_rmt esp_driver_usb_serial_jtag nvs_flash)
