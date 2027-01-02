cmake_minimum_required(VERSION 3.16)
# Matter light for the WHY2025 badge, built on esp-matter ($ESP_MATTER_PATH).
if(NOT DEFINED ENV{ESP_MATTER_PATH})
    message(FATAL_ERROR "Set ESP_MATTER_PATH to an esp-matter checkout (see README.md)")
endif()
set(ESP_MATTER_PATH $ENV{ESP_MATTER_PATH})
set(MATTER_SDK_PATH ${ESP_MATTER_PATH}/connectedhomeip/connectedhomeip)
set(PROJECT_VER "0.1.0")
set(PROJECT_VER_NUMBER 1)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(EXTRA_COMPONENT_DIRS
    "${MATTER_SDK_PATH}/config/esp32/components"
    "${ESP_MATTER_PATH}/components")

# Matter's BLE code includes esp_hosted.h: point it at the Tanmatsu ESP-Hosted host
idf_build_set_property(COMPILE_OPTIONS "-I${CMAKE_CURRENT_LIST_DIR}/managed_components/nicolaielectronics__esp-hosted-tanmatsu/host;-I${CMAKE_CURRENT_LIST_DIR}/managed_components/nicolaielectronics__esp-hosted-tanmatsu/host/api/include" APPEND)

project(application)

idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H;-Wno-overloaded-virtual" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security" APPEND)
