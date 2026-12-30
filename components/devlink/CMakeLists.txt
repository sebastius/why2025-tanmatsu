# Test hook for our own apps (not for release builds): screenshots and key presses over the USB serial console.
# Build an app with it:  EXTRA_COMPONENT_DIRS=<repo>/components/devlink  (see tools/devlink.py)
idf_component_register(SRCS "devlink.c"
                       PRIV_REQUIRES esp_lcd esp_driver_usb_serial_jtag badgeteam__badge-bsp
                       WHOLE_ARCHIVE)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_lcd_panel_draw_bitmap")
