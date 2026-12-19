idf_component_register(
    SRCS "role_relay.cpp" "relay_store.cpp"
    INCLUDE_DIRS "include"
    REQUIRES freertos esp_timer driver nvs_flash proto radio display
)
