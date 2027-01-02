cmake_minimum_required(VERSION 3.16)

# The release version comes from the one central file, release.json in the project root (see tools/release.py).
# PROJECT_VER ends up in the image's esp_app_desc_t, which the installer and the packaging script read back.
file(READ "${CMAKE_CURRENT_LIST_DIR}/release.json" CPC_RELEASE_JSON)
string(JSON PROJECT_VER GET "${CPC_RELEASE_JSON}" version)
string(JSON CPC_REVISION GET "${CPC_RELEASE_JSON}" revision)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/release.json")

# The hardware-independent CPC core is a component of its own (also built by the desktop tests).
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/cpc-core")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# The AppFS revision for the start screen, as a build-wide definition (component scopes do not see variables).
idf_build_set_property(COMPILE_DEFINITIONS "CPC_REVISION=${CPC_REVISION}" APPEND)
project(application)
