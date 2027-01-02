idf_component_register(SRCS "src/why_radio.c" "src/why_espnow.c" "src/why_sniffer.c" "src/why_sdr.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES freertos esp_common)
