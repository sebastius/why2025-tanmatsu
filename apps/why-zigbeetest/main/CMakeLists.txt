idf_component_register(SRCS "main.c" PRIV_REQUIRES badge-bsp nvs_flash esp_driver_uart INCLUDE_DIRS ".")
# WHY_ZB_ROUTER=1 ./build.sh why2025 -B build/why2025-router: a router that joins instead of a coordinator
if(DEFINED ENV{WHY_ZB_ROUTER})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE WHY_ZB_ROUTER)
endif()
