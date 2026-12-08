# Device extras for miniaudio: channel names, buffer sizes, latency, clock sources, settings window and
# dropouts through one set of functions on every backend. See README.md in this folder.
#
# This file is pulled in from the root CMakeLists.txt when MINIAUDIO_DEVICE_EXT is ON. It is self-contained,
# so that the folder can be carried over to another miniaudio version by copying it.

add_library(miniaudio_device_ext STATIC
    miniaudio_device_ext.c
    miniaudio_device_ext.h
)

target_include_directories(miniaudio_device_ext PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries     (miniaudio_device_ext PUBLIC miniaudio)

if(WIN32)
    target_link_libraries(miniaudio_device_ext PRIVATE shell32)
endif()

# With the ASIO backend in the build, ASIO devices get the driver's own answers.
if(TARGET miniaudio_asio)
    target_compile_definitions(miniaudio_device_ext PUBLIC MA_DEVICE_EXT_ASIO)
    target_link_libraries     (miniaudio_device_ext PUBLIC miniaudio_asio)
    message(STATUS "miniaudio: device extras enabled, with ASIO.")
else()
    message(STATUS "miniaudio: device extras enabled.")
endif()

if(MINIAUDIO_BUILD_TESTS)
    # Single translation unit, like every other miniaudio test. ASIO is left out of it on purpose: what the
    # layer does on an ASIO device is tested with the ASIO backend, against its simulated driver.
    add_executable(miniaudio_device_ext_test tests/device_ext_test.c)
    if(WIN32)
        target_link_libraries(miniaudio_device_ext_test PRIVATE shell32)
    endif()
    if(TARGET miniaudio_common_options)
        target_link_libraries(miniaudio_device_ext_test PRIVATE miniaudio_common_options)
    endif()

    add_test(NAME miniaudio_device_ext COMMAND miniaudio_device_ext_test)
endif()
