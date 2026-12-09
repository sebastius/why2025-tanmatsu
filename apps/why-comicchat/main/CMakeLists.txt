idf_component_register(
    SRCS main.cpp selfreg.c gfx.c fonts_data.c fonts_extra.c theme.c ui.c store.c net.c
         compat/sprite.cpp
         comic/comic.cpp comic/render.cpp comic/art.cpp comic/art_index.cpp comic/art_blob.cpp comic/ccfont.cpp comic/font_data_why2025.cpp comic/font_data_tanmatsu.cpp
         comic/hyph.cpp comic/hyph_data.cpp comic/irc.cpp comic/lounge.cpp
    PRIV_REQUIRES badge-bsp esp_http_client espressif__esp_websocket_client espressif__cjson esp_lcd esp_driver_ppa esp_mm esp_timer fatfs nvs_flash esp_wifi esp_netif esp-tls mbedtls
    INCLUDE_DIRS "." "compat" "comic"
    EMBED_FILES ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-sign-compare)
