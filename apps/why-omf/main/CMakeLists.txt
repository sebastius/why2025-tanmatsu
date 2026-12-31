idf_component_register(
    SRCS main.c net.c
    PRIV_REQUIRES badge-bsp openomf omfsdl enet fatfs nvs_flash esp_timer esp_pm
    INCLUDE_DIRS ".")
# Network play: WiFi is started by the first ENet host (net.c)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=enet_host_create" "-u __wrap_enet_host_create")
# OMF_AUTODEMO=1 ./build.sh: skips the intro and starts DEMO by itself (for testing).
if(DEFINED ENV{OMF_AUTODEMO})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE OMF_AUTODEMO)
endif()
