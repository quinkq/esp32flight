# The SD card: a lasting copy of the weather station's readings (weather-station fork)
idf_component_register(
    SRCS "sd_card.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES fatfs esp_timer readings-store outdoor-link
)
