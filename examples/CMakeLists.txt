cmake_minimum_required(VERSION 3.21)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(candledb_quickstart LANGUAGES C)
    add_subdirectory(.. candledb EXCLUDE_FROM_ALL)
endif()

add_executable(candledb_quickstart quickstart.c)
dd_c_target(candledb_quickstart)
target_link_libraries(candledb_quickstart PRIVATE libcandledb::candledb libcandledb::candledb_os)
