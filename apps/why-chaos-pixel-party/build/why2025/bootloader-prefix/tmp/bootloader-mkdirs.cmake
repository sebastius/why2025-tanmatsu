# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file Copyright.txt or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION ${CMAKE_VERSION}) # this file comes with cmake

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "/home/deby13/esp/esp-idf-v6.0.2/components/bootloader/subproject")
  file(MAKE_DIRECTORY "/home/deby13/esp/esp-idf-v6.0.2/components/bootloader/subproject")
endif()
file(MAKE_DIRECTORY
  "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader"
  "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix"
  "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix/tmp"
  "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix/src/bootloader-stamp"
  "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix/src"
  "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix/src/bootloader-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix/src/bootloader-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "/home/deby13/Documents/Dev/ClaudeDev/cpp-sebastius-pr/tanmatsu/apps/why-chaos-pixel-party/build/why2025/bootloader-prefix/src/bootloader-stamp${cfgdir}") # cfgdir has leading slash
endif()
