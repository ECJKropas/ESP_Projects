# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file LICENSE.rst or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION ${CMAKE_VERSION}) # this file comes with cmake

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "/Users/cjkim/.espressif/v6.1/esp-idf/components/bootloader/subproject")
  file(MAKE_DIRECTORY "/Users/cjkim/.espressif/v6.1/esp-idf/components/bootloader/subproject")
endif()
file(MAKE_DIRECTORY
  "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader"
  "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix"
  "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix/tmp"
  "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix/src/bootloader-stamp"
  "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix/src"
  "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix/src/bootloader-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix/src/bootloader-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "/Users/cjkim/github_pro/ESP_Projects/EBookReader/build_sd_local/bootloader-prefix/src/bootloader-stamp${cfgdir}") # cfgdir has leading slash
endif()
