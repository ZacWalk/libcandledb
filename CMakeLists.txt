cmake_minimum_required(VERSION 3.21)

project(candledb LANGUAGES C)

# An embeddable time-series store for financial market data, in C17: src/candledb.c is the engine, include/candledb.h
# its interface. The library makes no system call and takes its memory only from its callers: it reaches the file
# system through a host table its caller fills (cdb_host), and candledb_os - a target of its own, fenced by platform -
# fills one from Windows or POSIX for the applications and the tests. It leaves the CRT choice to its consumer. Its
# tests, C on tests/dd_test.h, are built only when it is the top-level project.

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# dd's C settings, the same script in every repository: dd_c_target(target) on every first-party C target.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-c.cmake")

# Only when built directly; a consumer that fetches libcandledb does not want its tests, nor a C++ compiler for the
# header checks.
if(PROJECT_IS_TOP_LEVEL OR DD_WORKSPACE_BUILD)
    include(CTest)
endif()
set(CANDLEDB_TESTS OFF)
if((PROJECT_IS_TOP_LEVEL OR DD_WORKSPACE_BUILD) AND BUILD_TESTING)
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
# UndefinedBehaviorSanitizer made fatal. The engine reads its pages' records by offset and the fixed-width leaves by
# column, so misaligned and out-of-bounds access are the failures that matter most.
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

# The page checksum is CRC-32C: the processor's instruction on x64 where it has SSE4.2, and a table elsewhere and on
# a processor without it. The engine is compiled for the x86-64 baseline, so it runs on every x64 processor; only the
# instruction's fenced file is compiled with SSE4.2 (MSVC needs no option for its intrinsics), and it runs only where
# cdb_cpu_x64.c, compiled for the baseline too, finds the instruction. CMake chooses the files, not conditions in the
# code.
if(CMAKE_C_COMPILER_ARCHITECTURE_ID)
    string(TOLOWER "${CMAKE_C_COMPILER_ARCHITECTURE_ID}" _candledb_target)
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _candledb_target)
endif()
if(_candledb_target MATCHES "^(x64|amd64|x86_64)$")
    set(_candledb_crc src/cdb_crc_sse42.c src/cdb_cpu_x64.c)
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        set_source_files_properties(src/cdb_crc_sse42.c PROPERTIES COMPILE_OPTIONS -msse4.2)
    endif()
else()
    set(_candledb_crc src/cdb_crc_portable.c)
endif()

# The engine, with the structural audit compiled in (cdb_audit_on.c) or out (cdb_audit_off.c).
function(candledb_library target audit)
    add_library(${target} STATIC
        include/candledb.h
        include/dd.h
        src/candledb.c
        src/cdb_base.c
        src/cdb_base.h
        ${_candledb_crc}
        src/cdb_audit_${audit}.c)
    dd_c_target(${target})
    # dd.h is in include/, beside candledb.h, and on the public path with it.
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
endfunction()

candledb_library(candledb off)
add_library(libcandledb::candledb ALIAS candledb)

# The operating system's cdb_host (include/candledb_os.h): Windows or POSIX files, a range lock, a sleep. It calls
# nothing of the engine's, so the tests link it beside either build of the engine.
if(WIN32)
    add_library(candledb_os STATIC include/candledb_os.h src/cdb_os_win.c)
else()
    add_library(candledb_os STATIC include/candledb_os.h src/cdb_os_posix.c)
endif()
add_library(libcandledb::candledb_os ALIAS candledb_os)
dd_c_target(candledb_os)
target_include_directories(candledb_os PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

if(CANDLEDB_TESTS)
    # The audit build walks the handle's page cache and hash table at the end of every mutating call
    # (docs/design.md#tests), so a leaked pin or a stale hash entry fails the call that leaked it.
    candledb_library(candledb_audit on)

    set(candledb_test_sources
        tests/api_tests.c
        tests/basic_tests.c
        tests/candledb_tests_main.c
        tests/cdb_test.c
        tests/cdb_test.h
        tests/crash_tests.c
        tests/dd_test.h
        tests/fault_tests.c
        tests/fixed_tests.c
        tests/host_tests.c
        tests/integrity_tests.c
        tests/keys_tests.c
        tests/memory_tests.c
        tests/os_tests.c
        tests/retention_tests.c
        tests/scan_tests.c
        tests/spill_tests.c
    )
    # The suites over either build of the engine; they reach its checksum and audit hooks (src/cdb_base.h).
    function(candledb_test_program name engine)
        add_executable(${name} ${candledb_test_sources})
        dd_c_target(${name})
        target_link_libraries(${name} PRIVATE ${engine} candledb_os)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    endfunction()
    candledb_test_program(candledb_tests candledb)
    candledb_test_program(candledb_tests_audit candledb_audit)

    # Each test runs in a folder of its own in the build tree, where the os suite makes its files and removes them
    # again, so no two tests share a file however CTest schedules them. The other suites keep their files in memory.
    function(candledb_add_test name)
        set(directory "${CMAKE_CURRENT_BINARY_DIR}/tests/${name}")
        file(MAKE_DIRECTORY "${directory}")
        add_test(NAME ${name} COMMAND ${ARGN} WORKING_DIRECTORY "${directory}")
    endfunction()

    set(candledb_suites basic retention spill keys scan fixed integrity api fault crash memory host os)
    foreach(suite IN LISTS candledb_suites)
        candledb_add_test(candledb-${suite} candledb_tests "${suite}.*")
        set_tests_properties(candledb-${suite} PROPERTIES LABELS "candledb;headless" TIMEOUT 300)
    endforeach()
    candledb_add_test(candledb-audit candledb_tests_audit)
    set_tests_properties(candledb-audit PROPERTIES LABELS "candledb;headless;audit" TIMEOUT 600)
    # A leaked page pin goes unseen in the suites' 32 MiB caches, and fails some later write with DD_LIMIT once the
    # clock sweep runs out of victims; caches of 16 and 32 pages find it at once. The crash suite is slow, and chooses its
    # own cache sizes.
    list(TRANSFORM candledb_suites APPEND ".*" OUTPUT_VARIABLE candledb_lowmem_suites)
    list(REMOVE_ITEM candledb_lowmem_suites "crash.*")
    candledb_add_test(candledb-cache16 candledb_tests --cache 16 ${candledb_lowmem_suites})
    candledb_add_test(candledb-cache32 candledb_tests --cache 32 ${candledb_lowmem_suites})
    set_tests_properties(candledb-cache16 candledb-cache32 PROPERTIES LABELS "candledb;headless;lowmem" TIMEOUT 600)

    # The vendored dd.h and dd_test.h are dd's own (cmake/dd-h.cmake).
    add_test(NAME dd-h COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -P ${PROJECT_SOURCE_DIR}/cmake/dd-h.cmake)
    set_tests_properties(dd-h PROPERTIES LABELS "candledb;headless")

    # dd's allocation-site test (cmake/alloc-sites.cmake, the same script in every repository): no source of the
    # library or of its host calls the C runtime's allocator - its callers provide one - and no file is allowed to.
    add_test(NAME alloc-sites COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR} "-DDIRS=src;include"
        "-DALLOWED=" -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/alloc-sites.cmake)
    # A scan that finds no files still exits 0, so the output must report that it checked at least one.
    set_tests_properties(alloc-sites PROPERTIES LABELS "candledb;headless"
        PASS_REGULAR_EXPRESSION "alloc-sites: [1-9][0-9]* C files checked, none allocates outside the base")

    # Each public header compiled alone, as C and as C++, in a translation unit of its own, so that none leans on what
    # another included before it.
    set(candledb_header_checks)
    foreach(header IN ITEMS candledb.h candledb_os.h dd.h)
        string(MAKE_C_IDENTIFIER "${header}" header_check)
        foreach(ext IN ITEMS c cpp)
            set(check "${CMAKE_CURRENT_BINARY_DIR}/header_checks/${header_check}.${ext}")
            file(CONFIGURE OUTPUT "${check}" CONTENT "#include \"${header}\"\n")
            list(APPEND candledb_header_checks "${check}")
        endforeach()
    endforeach()
    add_library(candledb_header_checks OBJECT ${candledb_header_checks})
    target_link_libraries(candledb_header_checks PRIVATE libcandledb::candledb)
    dd_c_target(candledb_header_checks)
    # The build compiles them; the test compiles any that changed since.
    add_test(NAME candledb-headers COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --config $<CONFIG>
        --target candledb_header_checks)
    set_tests_properties(candledb-headers PROPERTIES LABELS "candledb;headless")

    add_subdirectory(examples)
    candledb_add_test(candledb-quickstart "${CMAKE_COMMAND}" "-DEXAMPLE=$<TARGET_FILE:candledb_quickstart>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/examples/check.cmake")
    set_tests_properties(candledb-quickstart PROPERTIES LABELS "candledb;headless" TIMEOUT 60)

    if(CANDLEDB_SANITIZE AND NOT MSVC)
        # A sanitizer run is only worth having if a finding fails it: a signed overflow must fail CTest and show its
        # diagnostic, even when UBSAN_OPTIONS would let it recover.
        add_executable(ubsan_failure_probe tests/ubsan-failure.c)
        dd_c_target(ubsan_failure_probe)
        add_test(NAME candledb_ubsan_failure
                 COMMAND "${CMAKE_COMMAND}"
                         "-DPROBE=$<TARGET_FILE:ubsan_failure_probe>"
                         "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/tests/candledb_ubsan_failure"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ubsan-failure.cmake")
        set_tests_properties(candledb_ubsan_failure PROPERTIES LABELS "candledb;headless" TIMEOUT 60)
    endif()
endif()