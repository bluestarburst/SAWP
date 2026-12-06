idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_common esp_driver_usb_serial_jtag esp_timer
)
