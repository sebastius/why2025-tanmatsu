idf_component_register(
    SRCS main.c gfx.c fonts_data.c theme.c ui.c term.c store.c net.c sshconn.c screens.c tsnet.c
    PRIV_REQUIRES badge-bsp esp_lcd esp_driver_ppa esp_mm esp_timer fatfs nvs_flash esp_wifi esp_netif libvterm qrcodegen libssh microlink
    INCLUDE_DIRS ".")
