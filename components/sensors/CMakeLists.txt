idf_component_register(
    SRCS "fluid_sensors.c"
    INCLUDE_DIRS "include"
    REQUIRES fluid_logic
    PRIV_REQUIRES driver freertos esp_timer esp_system log
)
