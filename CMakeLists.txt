cmake_minimum_required(VERSION 3.16)
# Colored  Compiler Output with ninja
add_compile_options (-fdiagnostics-color=always)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wireless_esp_dap)
