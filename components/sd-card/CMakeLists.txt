# The SD card: a lasting copy of the weather station's readings, the event
# log and, while switched on, the serial log (weather-station fork)
idf_component_register(
    SRCS "sd_card.c"
    INCLUDE_DIRS "include"
    REQUIRES readings-store
    PRIV_REQUIRES fatfs esp_timer nvs_flash outdoor-link
)
