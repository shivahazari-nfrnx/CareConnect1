idf_component_register(
    SRCS "radio_hal.cpp"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_timer proto freertos nvs_flash
)
