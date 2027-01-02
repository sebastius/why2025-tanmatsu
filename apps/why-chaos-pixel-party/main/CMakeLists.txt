idf_component_register(
    SRCS main.c edit.c btstate.c gfx.c gfx_badge.c view.c store.c ble_common.c ble_beacon.c ble_painter.c
    INCLUDE_DIRS "."
    PRIV_REQUIRES cpc-core badge-bsp bt nvs_flash esp_timer esp_mm esp_lcd fatfs esp_hw_support efuse esp_app_format)
# Stack guard (CPP 0.2.1): a function with a stack frame above 2048 bytes is a build error. Main task 16 KB,
# BLE task 6 KB, NimBLE host task 4 KB (callbacks), notify task 4 KB. Largest frame today: about 350 bytes.
target_compile_options(${COMPONENT_LIB} PRIVATE -Werror=frame-larger-than=2048)
