cmake_minimum_required(VERSION 3.16)
# USB mice and keyboards: the port kit's tpk_badge_hid (submodule apps/tanmatsu-port-kit; Unlicense OR CC0 / MIT)
list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../tanmatsu-port-kit/components/tpk_badge_hid)
# TH_PROFILE=1 TH_AUTOTEST=1 ./build.sh: the port kit's sampling profiler (GPL-3.0: for local builds only, never
# published) records 30 s of the first level into /sd/th/profile.bin.
if(DEFINED ENV{TH_PROFILE})
    list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../tanmatsu-port-kit/components/tpk_profiler)
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(application)
