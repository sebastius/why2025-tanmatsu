idf_component_register(SRCS "app_main.cpp" "app_driver.cpp" "lamp.c"
                       PRIV_INCLUDE_DIRS "." "${ESP_MATTER_PATH}/examples/common/utils"
                       PRIV_REQUIRES badge-bsp esp_wifi esp_netif nvs_flash esp_matter pax-gfx tanmatsu-wifi wifi-manager esp_driver_uart)
target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")
