cmake_minimum_required(VERSION 3.20)
project(CamTransmitterObs LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(camtransmitter-obs SHARED CamTransmitterObs.cpp)

target_include_directories(camtransmitter-obs PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include/libobs"
)

target_link_libraries(camtransmitter-obs PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/obs.lib"
)

set_target_properties(camtransmitter-obs PROPERTIES
    PREFIX ""
    SUFFIX ".dll"
    OUTPUT_NAME "camtransmitter-obs"
)
