cmake_minimum_required(VERSION 3.20)
project(sn2lan-plugin VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

enable_testing()

include(${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/sn2-plugin.cmake)

if(WIN32)
  add_library(sn2_lan SHARED
    src/plugin.cpp
    src/hooks.cpp
    src/tunnel.cpp
    src/control.cpp
    src/protocol.cpp
    src/config.cpp
    src/log.cpp
  )
  sn2_add_plugin(sn2_lan)
  target_include_directories(sn2_lan PRIVATE src sdk/include)
  target_link_libraries(sn2_lan PRIVATE ws2_32)
  target_compile_options(sn2_lan PRIVATE -Wno-cast-function-type)
  set_target_properties(sn2_lan PROPERTIES OUTPUT_NAME "sn2-lan")
endif()

# Protocol framing is platform independent; the test runs anywhere.
add_executable(test_protocol tests/test_protocol.cpp src/protocol.cpp)
target_include_directories(test_protocol PRIVATE src)
# The test is written with assert(); keep it active in Release builds.
target_compile_options(test_protocol PRIVATE -UNDEBUG)
add_test(NAME protocol COMMAND test_protocol)
