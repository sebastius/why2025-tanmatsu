idf_component_register(
    SRCS main.c sched.c store.c selfreg.c gfx.c fonts_packed.c theme.c ui.c net.c
    PRIV_REQUIRES badge-bsp esp_mm esp_http_client espressif__cjson esp_lcd esp_driver_ppa esp_timer fatfs nvs_flash esp_wifi esp_netif esp-tls mbedtls
    INCLUDE_DIRS "."
    EMBED_FILES ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-sign-compare)
