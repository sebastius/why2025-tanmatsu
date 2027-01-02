file(GLOB fonts "../fonts/*.ttf")
idf_component_register(
    SRCS main.c home.c edit.c look.c sync.c lang.c ui.c store.c dav.c web.c shot.c doc.c md.c font.c gfx.c theme.c
         qrcodegen.c plat_badge.c net.c selfreg.c
    PRIV_REQUIRES badge-bsp esp_mm esp_http_client esp_lcd esp_driver_ppa esp_timer fatfs nvs_flash esp_wifi esp_netif
                  esp-tls mbedtls esp_rom lwip esp_driver_uart esp_driver_usb_serial_jtag
    INCLUDE_DIRS "."
    EMBED_FILES ${fonts} ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png
    EMBED_TXTFILES web.html)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-sign-compare
                       -Wno-format-truncation -Wno-misleading-indentation)
# The brightness of the WHY2025 badge goes through ESP-Hosted (see badge-bsp's badge_bsp_backlight.c)
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,-u,esp_hosted_send_custom_data")
if(LOGBOOK_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LOGBOOK_TEST=1)
endif()
