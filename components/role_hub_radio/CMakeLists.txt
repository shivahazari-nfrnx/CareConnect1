idf_component_register(
    SRCS "role_hub_radio.cpp" "hub_serial.cpp"
    INCLUDE_DIRS "include"
    REQUIRES freertos esp_timer driver proto radio display
)
