idf_component_register(
    SRCS "main.c" "radio.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES ieee802154 esp_timer esp_hw_support esp_driver_rmt esp_driver_gpio
)
