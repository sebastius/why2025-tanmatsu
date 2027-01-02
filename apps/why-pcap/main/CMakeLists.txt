idf_component_register(SRCS main.c
    PRIV_REQUIRES badge-bsp why-radio esp_wifi esp_netif nvs_flash esp_timer esp_ringbuf
    INCLUDE_DIRS ".")
