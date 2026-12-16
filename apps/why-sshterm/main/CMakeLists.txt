idf_component_register(
    SRCS main.c selfreg.c gfx.c fonts_packed.c theme.c ui.c term.c store.c net.c sshconn.c screens.c tsnet.c wgnet.c session.c bell.c wol.c serial.c sftp.c sshimport.c
    PRIV_REQUIRES badge-bsp esp_lcd esp_driver_ppa esp_mm esp_timer fatfs nvs_flash esp_wifi esp_netif libvterm qrcodegen libssh microlink mbedtls lwip esp_driver_uart esp_driver_gpio esp_driver_i2s usb
    INCLUDE_DIRS "."
    EMBED_FILES ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png)

# wgnet.c uses the WireGuard implementation inside MicroLink (its headers are private to that component)
idf_component_get_property(microlink_dir microlink COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${microlink_dir}/components/wireguard_lwip/src"
                                                    "${microlink_dir}/components/wireguard_lwip/src/crypto/refc")
