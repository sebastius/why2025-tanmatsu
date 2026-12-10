idf_component_register(
    SRCS main.c selfreg.c gfx.c fonts_packed.c theme.c ui.c term.c store.c net.c sshconn.c screens.c tsnet.c
    PRIV_REQUIRES badge-bsp esp_lcd esp_driver_ppa esp_mm esp_timer fatfs nvs_flash esp_wifi esp_netif libvterm qrcodegen libssh microlink
    INCLUDE_DIRS "."
    EMBED_FILES ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png)
