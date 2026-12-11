# The PC emulator: tab5-pc's build of tiny386 (firmware/tab5_386/src, which compiles each core file of vendor/tiny386
# through a wrapper), without its Tab5 parts (the Wi-Fi driver, the side panels' fonts, the code copied into PSRAM).
set(T5 ${CMAKE_CURRENT_LIST_DIR}/../../tab5-pc)
set(SRC ${T5}/firmware/tab5_386/src)
file(GLOB CORE ${SRC}/t386_*.c)
idf_component_register(
	SRCS ${CORE} ${SRC}/host.c ${SRC}/bios_rom.c
	INCLUDE_DIRS ${SRC} ${T5}/vendor/tiny386
	REQUIRES esp_timer esp_mm esp_hw_support hal soc driver esp_driver_uart esp_driver_ppa sdmmc fatfs esp_driver_sdmmc
)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -w)
