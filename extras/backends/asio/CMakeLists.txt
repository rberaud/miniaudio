# ASIO backend for miniaudio. Windows only. See README.md in this folder.
#
# This file is pulled in from the root CMakeLists.txt when MINIAUDIO_ASIO is ON. It is self-contained on
# purpose, so that the whole backend can be carried over to another miniaudio version by copying this folder.
#
# The Steinberg ASIO SDK is not part of miniaudio. Point MINIAUDIO_ASIO_SDK_DIR (CMake variable) or
# ASIOSDK_DIR (environment variable) at the folder where you extracted it.

if(NOT WIN32)
    message(STATUS "miniaudio: ASIO is only available on Windows. The ASIO backend will not be built.")
    return()
endif()

set(MINIAUDIO_ASIO_SDK_DIR "" CACHE PATH "Path to the Steinberg ASIO SDK (the folder containing 'common/iasiodrv.h', or its parent)")

# NO_CACHE is deliberately not used so the result shows up in cmake-gui, but the lookup is redone whenever the SDK path changes.
unset(MINIAUDIO_ASIO_SDK_INCLUDE_DIR CACHE)
find_path(MINIAUDIO_ASIO_SDK_INCLUDE_DIR
    NAMES iasiodrv.h
    HINTS "${MINIAUDIO_ASIO_SDK_DIR}" "$ENV{ASIOSDK_DIR}"
    PATH_SUFFIXES common ASIOSDK/common asiosdk/common
    NO_DEFAULT_PATH
)

if(NOT MINIAUDIO_ASIO_SDK_INCLUDE_DIR)
    message(FATAL_ERROR
        "miniaudio: MINIAUDIO_ASIO is ON but the Steinberg ASIO SDK was not found.\n"
        "The SDK is not distributed with miniaudio. Download it from https://www.steinberg.net/developers/, "
        "extract it anywhere, then either pass -DMINIAUDIO_ASIO_SDK_DIR=<path> to CMake or set the ASIOSDK_DIR "
        "environment variable.\n"
        "To build miniaudio without ASIO, set MINIAUDIO_ASIO to OFF.")
endif()

message(STATUS "miniaudio: ASIO backend enabled. SDK headers: ${MINIAUDIO_ASIO_SDK_INCLUDE_DIR}")

add_library(miniaudio_asio STATIC
    miniaudio_asio.cpp
    miniaudio_asio.h
)

target_include_directories(miniaudio_asio PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(miniaudio_asio SYSTEM PRIVATE "${MINIAUDIO_ASIO_SDK_INCLUDE_DIR}")
target_link_libraries     (miniaudio_asio PUBLIC  miniaudio)
target_link_libraries     (miniaudio_asio PRIVATE ole32 advapi32 user32)

if(MINIAUDIO_BUILD_TESTS)
    # Single translation unit, like every other miniaudio test. Uses a simulated driver, so no hardware is needed.
    add_executable(miniaudio_asio_test tests/asio_test.cpp)
    target_include_directories(miniaudio_asio_test SYSTEM PRIVATE "${MINIAUDIO_ASIO_SDK_INCLUDE_DIR}")
    target_link_libraries(miniaudio_asio_test PRIVATE ole32 advapi32 user32 shell32)
    if(TARGET miniaudio_common_options)
        target_link_libraries(miniaudio_asio_test PRIVATE miniaudio_common_options)
    endif()

    add_test(NAME miniaudio_asio COMMAND miniaudio_asio_test)
endif()

if(MINIAUDIO_BUILD_EXAMPLES)
    # Plain C program linking against the backend. Needs real hardware to do anything useful.
    add_executable(miniaudio_asio_example examples/asio_example.c)
    target_link_libraries(miniaudio_asio_example PRIVATE miniaudio_asio)
endif()
