idf_component_register(
    SRCS main.c fw.c flash.c appfs.c selfreg.c gfx.c fonts_packed.c theme.c ui.c net.c
    PRIV_REQUIRES badge-bsp esp_mm esp_http_client espressif__cjson esp_lcd esp_driver_ppa esp_driver_gpio esp_timer fatfs nvs_flash esp_wifi esp_netif esp-tls mbedtls esp_rom usb espressif__esp-serial-flasher espressif__usb_host_cdc_acm espressif__usb_host_ch34x_vcp
    INCLUDE_DIRS "."
    EMBED_FILES ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-sign-compare -Wno-format-truncation)
