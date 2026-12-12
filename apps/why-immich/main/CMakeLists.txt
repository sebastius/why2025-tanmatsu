idf_component_register(
    SRCS main.c immich.c pic.c jpg.c gfx.c fonts_packed.c theme.c ui.c net.c
    PRIV_REQUIRES badge-bsp libwebp espressif__esp_jpeg esp_mm esp_driver_gpio esp_driver_jpeg esp_http_client espressif__cjson esp_lcd
                  esp_driver_ppa esp_timer fatfs nvs_flash esp_wifi esp_netif esp-tls mbedtls
    INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-variable -Wno-unused-function -Wno-sign-compare -Wno-format-truncation)
if(DEFINED ENV{IMMICH_AUTOTEST})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE IMMICH_AUTOTEST)
endif()
