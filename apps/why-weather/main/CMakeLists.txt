idf_component_register(
    SRCS main.c bme680.c gfx.c fonts_data.c theme.c ui.c
    PRIV_REQUIRES badge-bsp esp_driver_gpio esp_driver_i2c esp_mm esp_lcd esp_driver_ppa esp_timer nvs_flash
    INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-sign-compare)
