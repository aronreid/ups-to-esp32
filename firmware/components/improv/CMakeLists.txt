idf_component_register(
    SRCS "improv.c"
    INCLUDE_DIRS "include"
    REQUIRES netmgr ota esp_driver_uart esp_timer esp_app_format board
)
