idf_component_register(
    SRCS main.c player.c vis.c gfx.c fonts_packed.c theme.c ui.c
    PRIV_REQUIRES badge-bsp libxmp esp_mm esp_driver_gpio esp_driver_i2s esp_lcd esp_driver_ppa esp_timer fatfs nvs_flash
    INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-variable -Wno-unused-function -Wno-sign-compare -Wno-format-truncation)
