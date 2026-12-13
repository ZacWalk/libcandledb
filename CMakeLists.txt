cmake_minimum_required(VERSION 3.21)

project(candledb LANGUAGES C)

# A single-file, embeddable time-series store for financial market data: src/candledb.c and its header src/candledb.h
# are the whole of it, over the C library and the OS file APIs. It builds with MSVC on Windows and GCC on Linux, for
# x64, and leaves the CRT choice to its consumer. Its tests - the C suite, and a C++23 program that uses the header as
# the applications that link libcandledb do - are built only when it is the top-level project.

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# gnu11, not c11: the POSIX path uses fdatasync, nanosleep and F_OFD_SETLKW, which strict ISO mode hides.
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Only when built directly; a consumer that fetches libcandledb does not want its tests, nor a C++ compiler for them.
if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
endif()
set(CANDLEDB_TESTS OFF)
if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
    set(CANDLEDB_TESTS ON)
    enable_language(CXX)
endif()

# Release and RelWithDebInfo are compiled for speed with full inlining. CMake's MSVC RelWithDebInfo downgrades
# /O2's implied /Ob2 to /Ob1, which limits inlining to functions marked inline; replace /Ob1 with /Ob2 rather than
# appending (which triggers D9025) for C and C++ before any library is added.
if(MSVC)
    foreach(_candledb_lang IN ITEMS C CXX)
        if(DEFINED CMAKE_${_candledb_lang}_FLAGS_RELWITHDEBINFO)
            string(REGEX REPLACE "(^| )/Ob1( |$)" "\\1/Ob2\\2"
                CMAKE_${_candledb_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_candledb_lang}_FLAGS_RELWITHDEBINFO}")
        endif()
    endforeach()
endif()

# libcandledb depends on nothing but the C library; cmake/dd-dependencies.json is where a pin would go.
option(DD_SIBLINGS "Build a dependency from the sibling checkout its declaration names, where one exists" ON)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dependencies.cmake")
dd_load_dependencies("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-dependencies.json")

# The asan presets (.\dd.ps1 asan, ./dd asan) instrument every target here: AddressSanitizer, and with GCC
# UndefinedBehaviorSanitizer made fatal. The on-disk structs are packed and the fixed-width leaves cast integers out
# of them, so misaligned and out-of-bounds access are the failures that matter most.
option(CANDLEDB_SANITIZE "Build libcandledb and its tests with AddressSanitizer (and UBSan with GCC)" OFF)
if(CANDLEDB_SANITIZE)
    if(MSVC)
        # ASan cannot be combined with the run-time checks CMake's Debug flags ask for.
        foreach(_candledb_lang IN ITEMS C CXX)
            string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_${_candledb_lang}_FLAGS_DEBUG "${CMAKE_${_candledb_lang}_FLAGS_DEBUG}")
        endforeach()
        add_compile_options(/fsanitize=address)
        add_link_options(/INCREMENTAL:NO)
    else()
        add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    endif()
endif()

# Warnings are /W4 with MSVC and -Wall -Wextra with GCC, and every target builds without one. They are
# libcandledb's own: a consumer's targets keep theirs.
function(candledb_options target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 ${ARGN})
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

# The library is compiled for AVX2, as it always has been. Like the warnings, these flags are its own, not its
# consumers'.
function(candledb_library target)
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    candledb_options(${target})
    if(MSVC)
        target_compile_options(${target} PRIVATE /arch:AVX2)
    else()
        target_compile_options(${target} PRIVATE -msse4.2 -mavx2)
    endif()
endfunction()

add_library(candledb STATIC src/candledb.c src/candledb.h)
add_library(libcandledb::candledb ALIAS candledb)
candledb_library(candledb)

if(CANDLEDB_TESTS)
    # The audit build: CANDLEDB_AUDIT walks the handle's page cache and hash table at the exit of every mutating call
    # (docs/testing.md), so a leaked pin or a stale hash entry fails the call that leaked it.
    add_library(candledb_audit STATIC src/candledb.c)
    candledb_library(candledb_audit)
    target_compile_definitions(candledb_audit PRIVATE CANDLEDB_AUDIT)

    add_executable(test_candledb src/test_candledb.c src/candledb_internal.h)
    target_link_libraries(test_candledb PRIVATE candledb)
    add_executable(test_candledb_audit src/test_candledb.c)
    target_link_libraries(test_candledb_audit PRIVATE candledb_audit)
    foreach(_candledb_test IN ITEMS test_candledb test_candledb_audit)
        candledb_options(${_candledb_test})
        if(MSVC)
            target_compile_definitions(${_candledb_test} PRIVATE _CRT_SECURE_NO_WARNINGS)
        endif()
    endforeach()

    add_executable(test_candledb_cxx tests/cxx_api.cpp)
    target_compile_features(test_candledb_cxx PRIVATE cxx_std_23)
    target_link_libraries(test_candledb_cxx PRIVATE libcandledb::candledb)
    candledb_options(test_candledb_cxx /EHsc)

    # Each test runs in a folder of its own in the build tree and keeps the databases it makes in tmp/ there, so no
    # two tests share a file however CTest schedules them.
    function(candledb_add_test name)
        set(directory "${CMAKE_CURRENT_BINARY_DIR}/tests/${name}")
        file(MAKE_DIRECTORY "${directory}")
        add_test(NAME ${name} COMMAND ${ARGN} WORKING_DIRECTORY "${directory}")
    endfunction()

    candledb_add_test(candledb_suite test_candledb)
    candledb_add_test(candledb_audit test_candledb_audit)
    # A leaked page pin goes unseen in the suite's 32 MiB cache, and fails some later write with CANDLEDB_FULL once
    # the clock sweep runs out of victims; caches of 16 and 32 pages find it at once.
    candledb_add_test(candledb_cache16 test_candledb --cache 16)
    candledb_add_test(candledb_cache32 test_candledb --cache 32)
    candledb_add_test(candledb_cxx test_candledb_cxx)
    set_tests_properties(candledb_suite PROPERTIES LABELS "candledb;headless" TIMEOUT 300)
    set_tests_properties(candledb_audit PROPERTIES LABELS "candledb;headless;audit" TIMEOUT 300)
    set_tests_properties(candledb_cache16 candledb_cache32 PROPERTIES LABELS "candledb;headless;lowmem" TIMEOUT 300)
    set_tests_properties(candledb_cxx PROPERTIES LABELS "candledb;headless" TIMEOUT 60)

    if(CANDLEDB_SANITIZE AND NOT MSVC)
        # A sanitizer run is only worth having if a finding fails it: a signed overflow must fail CTest and show its
        # diagnostic, even when UBSAN_OPTIONS would let it recover.
        add_executable(ubsan_failure_probe tests/ubsan-failure.c)
        candledb_options(ubsan_failure_probe)
        add_test(NAME candledb_ubsan_failure
                 COMMAND "${CMAKE_COMMAND}"
                         "-DPROBE=$<TARGET_FILE:ubsan_failure_probe>"
                         "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/tests/candledb_ubsan_failure"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ubsan-failure.cmake")
        set_tests_properties(candledb_ubsan_failure PROPERTIES LABELS "candledb;headless" TIMEOUT 60)
    endif()
endif()
