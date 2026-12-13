cmake_minimum_required(VERSION 3.20)

project(multipath
    VERSION 0.1.0
    DESCRIPTION "Latency-aware multipath UDP gateway for embedded Linux"
    LANGUAGES CXX)

# ---------------------------------------------------------------- options
option(MULTIPATH_BUILD_TESTS "Build unit tests"        ON)
option(MULTIPATH_SANITIZE    "Enable ASan + UBSan"     OFF)
option(MULTIPATH_WERROR      "Treat warnings as errors" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)          # for clangd / IDE
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

find_package(Threads REQUIRED)

# ---------------------------------------------------------------- warnings
# One shared INTERFACE target keeps flags in sync for lib, apps and tests.
add_library(multipath_warnings INTERFACE)
target_compile_options(multipath_warnings INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:
        -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wcast-align>)
if(MULTIPATH_WERROR)
    target_compile_options(multipath_warnings INTERFACE
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Werror>)
endif()

# ---------------------------------------------------------------- core lib
# CONFIGURE_DEPENDS: adding a .cpp under src/ is picked up on the next build
# without re-running cmake by hand.
file(GLOB_RECURSE MULTIPATH_CORE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

if(MULTIPATH_CORE_SOURCES)
    add_library(multipath_core STATIC ${MULTIPATH_CORE_SOURCES})
    set(MULTIPATH_CORE_SCOPE PUBLIC)
    message(STATUS "multipath_core: ${CMAKE_CURRENT_SOURCE_DIR}/src")
else()
    # No implementation yet: keep the target linkable so apps/tests can be
    # added before the first .cpp lands.
    add_library(multipath_core INTERFACE)
    set(MULTIPATH_CORE_SCOPE INTERFACE)
    message(STATUS "multipath_core: no src/*.cpp yet (INTERFACE placeholder)")
endif()

target_include_directories(multipath_core ${MULTIPATH_CORE_SCOPE}
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    # Also expose the project root so sources may use either
    #   #include "protocal.hpp"          (preferred)
    #   #include "include/protocal.hpp"  (explicit)
    "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(multipath_core ${MULTIPATH_CORE_SCOPE}
    multipath_warnings Threads::Threads)

# ---------------------------------------------------------------- sanitizers
if(MULTIPATH_SANITIZE)
    add_library(multipath_sanitize INTERFACE)
    target_compile_options(multipath_sanitize INTERFACE
        -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(multipath_sanitize INTERFACE
        -fsanitize=address,undefined)
    target_link_libraries(multipath_core INTERFACE multipath_sanitize)
    message(STATUS "sanitizers: ASan + UBSan enabled")
endif()

# ---------------------------------------------------------------- apps
# app/<name>.cpp -> executable <name>. Nothing is built until sources exist.
file(GLOB MULTIPATH_APP_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/app/*.cpp")

if(MULTIPATH_APP_SOURCES)
    set(MULTIPATH_APP_TARGETS "")
    foreach(src IN LISTS MULTIPATH_APP_SOURCES)
        get_filename_component(app_name "${src}" NAME_WE)
        add_executable(${app_name} "${src}")
        target_link_libraries(${app_name} PRIVATE multipath_core)
        list(APPEND MULTIPATH_APP_TARGETS ${app_name})
        message(STATUS "app: ${app_name} <- ${src}")
    endforeach()
else()
    message(STATUS "app: no app/*.cpp yet (nothing to build)")
endif()

# ---------------------------------------------------------------- tests
if(MULTIPATH_BUILD_TESTS)
    enable_testing()
    file(GLOB_RECURSE MULTIPATH_TEST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")

    if(MULTIPATH_TEST_SOURCES)
        add_executable(multipath_tests ${MULTIPATH_TEST_SOURCES})
        target_link_libraries(multipath_tests PRIVATE multipath_core)
        add_test(NAME unit COMMAND multipath_tests)
        message(STATUS "tests: ${CMAKE_CURRENT_SOURCE_DIR}/tests")
    else()
        message(STATUS "tests: no tests/*.cpp yet (ctest will have nothing to run)")
    endif()
endif()

# ---------------------------------------------------------------- install
if(MULTIPATH_APP_SOURCES)
    install(TARGETS ${MULTIPATH_APP_TARGETS} RUNTIME DESTINATION bin)
endif()
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
    DESTINATION include
    FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")

# ---------------------------------------------------------------- summary
message(STATUS "----------------------------------------------------------")
message(STATUS "multipath ${PROJECT_VERSION}")
message(STATUS "  build type : ${CMAKE_BUILD_TYPE}")
message(STATUS "  compiler   : ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  tests      : ${MULTIPATH_BUILD_TESTS}")
message(STATUS "  sanitizers : ${MULTIPATH_SANITIZE}")
message(STATUS "  -Werror    : ${MULTIPATH_WERROR}")
message(STATUS "----------------------------------------------------------")
