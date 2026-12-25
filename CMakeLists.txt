cmake_minimum_required(VERSION 3.16)

set(PROJECT_VER "0.1.0")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# build only the components required by main
idf_build_set_property(MINIMAL_BUILD ON)

project(esp32-dual-rs485-conv)
