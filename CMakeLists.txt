cmake_minimum_required(VERSION 3.20)
project(candledb LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# gnu11, not c11: the POSIX path uses fdatasync, nanosleep and F_OFD_SETLKW,
# which strict ISO mode hides.
set(CMAKE_C_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(CANDLEDB_AVX512   "Target AVX-512 instead of AVX2"          OFF)
option(CANDLEDB_AUDIT    "Compile in the structural audit hook"    OFF)
option(CANDLEDB_SANITIZE "Build with AddressSanitizer (+UBSan)"    OFF)
set(CANDLEDB_TEST_CACHE "" CACHE STRING "Page-cache size for the test binary")

# ---------------------------------------------------------------- library ---
add_library(candledb STATIC src/candledb.c)
target_include_directories(candledb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

if(MSVC)
    target_compile_options(candledb PUBLIC /W4)
    if(CANDLEDB_AVX512)
        target_compile_options(candledb PUBLIC /arch:AVX512)
        target_compile_definitions(candledb PUBLIC _CANDLEDB_COMPILE_AVX512)
    else()
        target_compile_options(candledb PUBLIC /arch:AVX2)
    endif()
else()
    target_compile_options(candledb PUBLIC -Wall -Wextra -msse4.2)
    if(CANDLEDB_AVX512)
        target_compile_options(candledb PUBLIC -mavx2 -mavx512f)
        target_compile_definitions(candledb PUBLIC _CANDLEDB_COMPILE_AVX512)
    else()
        target_compile_options(candledb PUBLIC -mavx2)
    endif()
endif()

if(CANDLEDB_AUDIT)
    target_compile_definitions(candledb PUBLIC CANDLEDB_AUDIT)
endif()

if(CANDLEDB_SANITIZE)
    if(MSVC)
        # CMake's Debug defaults enable runtime checks incompatible with ASan.
        string(REGEX REPLACE "/RTC[1su]+" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
        target_compile_options(candledb PUBLIC /fsanitize=address)
        target_link_options(candledb PUBLIC /INCREMENTAL:NO)
    else()
        target_compile_options(candledb PUBLIC
            -fsanitize=address,undefined -fno-sanitize-recover=undefined
            -fno-omit-frame-pointer -g)
        target_link_options(candledb PUBLIC -fsanitize=address,undefined)
    endif()
endif()

# ------------------------------------------------------------------- tests ---
# CTest uses a per-build tmp/ so different variants never share test databases.
add_executable(test_candledb src/test_candledb.c)
target_link_libraries(test_candledb PRIVATE candledb)

if(CANDLEDB_TEST_CACHE)
    target_compile_definitions(test_candledb PRIVATE TEST_CACHE=${CANDLEDB_TEST_CACHE}u)
endif()

if(MSVC)
    target_compile_definitions(test_candledb PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

include(CTest)
if(BUILD_TESTING)
    add_test(NAME suite
             COMMAND test_candledb
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(suite PROPERTIES LABELS candledb TIMEOUT 120)
    if(CANDLEDB_SANITIZE AND NOT MSVC)
        add_executable(ubsan_failure_probe tests/ubsan-failure.c)
        target_link_libraries(ubsan_failure_probe PRIVATE candledb)
        add_test(NAME ubsan_failure
                 COMMAND "${CMAKE_COMMAND}"
                         "-DPROBE=$<TARGET_FILE:ubsan_failure_probe>"
                         "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/tmp/ubsan-failure/$<CONFIG>"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ubsan-failure.cmake")
        set_tests_properties(ubsan_failure PROPERTIES LABELS candledb TIMEOUT 30)
    endif()
    find_program(POWERSHELL_EXECUTABLE NAMES pwsh)
    if(POWERSHELL_EXECUTABLE)
        add_test(NAME dd_adoption
                 COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -File
                         "${CMAKE_CURRENT_SOURCE_DIR}/tests/dd-adoption.ps1")
        set_tests_properties(dd_adoption PROPERTIES LABELS adoption TIMEOUT 120)
    else()
        message(STATUS "PowerShell not found; skipping dd adoption test (C suite remains enabled)")
    endif()
endif()
