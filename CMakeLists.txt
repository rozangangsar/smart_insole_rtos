# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(INSOLE_SIDE "RIGHT" CACHE STRING "Smart insole side: RIGHT or LEFT")
set(INSOLE_PROFILE "PRODUCTION8" CACHE STRING "PRODUCTION8 or TRIAL4")
project(smart_insole_rtos)
