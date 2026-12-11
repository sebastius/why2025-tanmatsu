idf_component_register(
    SRCS main.c bench.c prof.c cache_tune.c player.c stream.c http.c api.c vtt.c dl.c jpg.c net.c gfx.c fonts_packed.c theme.c ui.c
    PRIV_REQUIRES badge-bsp ffmpeg pthread esp_mm esp_driver_gpio esp_driver_i2s esp_driver_gptimer esp_driver_jpeg esp_http_client
                  espressif__cjson esp_lcd esp_driver_ppa esp_timer fatfs nvs_flash esp_wifi esp_netif esp-tls mbedtls
    INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-variable -Wno-unused-function -Wno-sign-compare -Wno-format-truncation)
if(DEFINED ENV{MEDIACCC_AUTOTEST})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MEDIACCC_AUTOTEST)
    if("$ENV{MEDIACCC_AUTOTEST}" STREQUAL "stream")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE MEDIACCC_AUTOTEST_STREAM)
    endif()
endif()

