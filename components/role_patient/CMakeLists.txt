idf_component_register(
    SRCS "role_patient.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer driver esp_adc freertos proto radio display nvs_flash
)
