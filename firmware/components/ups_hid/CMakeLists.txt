idf_component_register(
    SRCS "ups_hid.c" "hid_parser.c" "ups_profiles.c" "ups_varmap.c" "tripplite_legacy.c" "megatec.c" "powerpanel.c" "apc_smart.c" "apc_modbus.c" "ups_vartab.c" "ups_vars.c" "ups_nutstatus.c"
    INCLUDE_DIRS "include"
    REQUIRES usb board esp_timer mbedtls
)
