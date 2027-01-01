idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES board netmgr ups_hid nut_server snmp outputs mqttlink webui display tailnet outagelog history nvs_flash fleet crashlog diaglog improv auth battdate esp_driver_uart app_update bootloader_support
)
