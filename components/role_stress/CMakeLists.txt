idf_component_register(
    SRCS "role_stress.cpp"
    INCLUDE_DIRS "include"
    REQUIRES freertos esp_timer esp_hw_support driver proto radio display
)
