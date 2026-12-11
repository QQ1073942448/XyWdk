cmake_minimum_required(VERSION 3.18)
project(hello_driver LANGUAGES C CXX)

if(NOT TARGET XyWdk::Driver)
    add_subdirectory(../.. "${CMAKE_CURRENT_BINARY_DIR}/XyWdk")
endif()

xyos_add_driver(hello_driver
    SOURCES Driver.cpp
    SUFFIX  ".sys"
)
