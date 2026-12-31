# SPDX-FileCopyrightText: 2024 Nicolai Electronics
# SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
# SPDX-License-Identifier: CC0-1.0
cmake_minimum_required(VERSION 3.10)
# The port kit's components (annejan/tanmatsu-port-kit, next to this app)
list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../tanmatsu-port-kit/components)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(application)
