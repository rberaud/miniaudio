/*
ASIO backend for miniaudio.

This is an optional, Windows-only backend which talks to Steinberg ASIO drivers. It is implemented as a
miniaudio custom backend (`ma_backend_custom`) and lives entirely outside of miniaudio.h, so miniaudio
itself is unchanged and still builds everywhere without ASIO.

Requirements
------------
The Steinberg ASIO SDK is NOT distributed with miniaudio. You need to download it yourself from
https://www.steinberg.net/developers/ and add its `common` folder to your include path when compiling
miniaudio_asio.cpp (only the headers `asio.h`, `asiosys.h` and `iasiodrv.h` are used, none of the SDK's
source files need to be compiled). Use of the SDK is subject to Steinberg's license terms.

miniaudio_asio.cpp must be compiled as C++ because the ASIO driver interface is a C++ COM interface. This
header is plain C and can be included from both C and C++.

Usage
-----
    #include "miniaudio.h"
    #include "extras/backends/asio/miniaudio_asio.h"

    ma_backend backends[] = { ma_backend_custom, ma_backend_wasapi };   // ASIO first, WASAPI as a fallback.
    ma_context_config contextConfig = ma_context_config_init();
    contextConfig.custom.onContextInit = ma_asio_context_init;

    ma_context_init(backends, 2, &contextConfig, &context);

From there, devices are enumerated, initialized, started and stopped exactly as with any other backend.
Each installed ASIO driver is exposed as one playback device and one capture device sharing the same ID.

When ASIO is not available (non-Windows build, `MA_NO_ASIO` defined, or no ASIO driver is installed),
`ma_asio_context_init()` returns `MA_NO_BACKEND` and miniaudio moves on to the next backend in the list.

Things to know
--------------
  - Channel counts. Set `playback.channels` / `capture.channels` to 0 in the device config to get every
    channel of the driver. If you ask for fewer channels than the driver has, the first N are used.
  - A duplex device must use the same ASIO driver for both capture and playback.
  - An ASIO driver can only be opened once. A second device on the same driver fails with MA_BUSY.
  - At most MA_ASIO_MAX_DEVICES devices (on different drivers) can be open at the same time.
  - If no period size is requested in the device config, the driver's preferred buffer size is used (the
    one selected in the driver's control panel). Otherwise the closest size supported by the driver is used.
  - If the driver does not support the requested sample rate, its current rate is kept and miniaudio
    resamples.
  - Every call into a driver is made from a thread owned by the backend, so the regular miniaudio functions can
    be called from any thread as usual. Do not call the ma_asio_device_*() functions from the data callback.

Build options
-------------
  - MA_NO_ASIO      Disables the backend. Everything still compiles and links, but
                    `ma_asio_context_init()` always returns MA_NO_BACKEND. The ASIO SDK is not needed.
  - MA_ENABLE_ASIO  Enables the backend when `MA_ENABLE_ONLY_SPECIFIC_BACKENDS` is defined.
*/
#ifndef miniaudio_asio_h
#define miniaudio_asio_h

#include "../../../miniaudio.h"

#ifndef MA_NO_DEVICE_IO
#ifdef __cplusplus
extern "C" {
#endif

/* The maximum number of ASIO devices which can be open at the same time, across all contexts. */
#define MA_ASIO_MAX_DEVICES 4

/*
The context initialization callback. Assign this to `ma_context_config.custom.onContextInit` and include
`ma_backend_custom` in the list of backends passed to `ma_context_init()`.

Returns MA_NO_BACKEND when ASIO is disabled at compile time or when no ASIO driver is installed.
*/
MA_API ma_result ma_asio_context_init(ma_context* pContext, const ma_context_config* pConfig, ma_backend_callbacks* pCallbacks);

/* Returns MA_TRUE if this build was compiled with ASIO support. This does not say whether a driver is installed. */
MA_API ma_bool32 ma_asio_is_enabled(void);

/* Returns MA_TRUE if the device was initialized by the ASIO backend. */
MA_API ma_bool32 ma_asio_is_asio_device(const ma_device* pDevice);

/* Opens the driver's own control panel. Returns MA_INVALID_OPERATION if the device is not an ASIO device. */
MA_API ma_result ma_asio_device_show_control_panel(ma_device* pDevice);

/* Retrieves the latencies reported by the driver, in frames. Either output can be NULL. */
MA_API ma_result ma_asio_device_get_latency(ma_device* pDevice, ma_uint32* pInputLatencyInFrames, ma_uint32* pOutputLatencyInFrames);

/*
Returns MA_TRUE once the driver has asked to be reset, which happens when the user changes the sample rate
or the buffer size from the driver's control panel, or when the hardware is reconfigured. The device keeps
its current settings until it is uninitialized and initialized again, which is the application's decision.
*/
MA_API ma_bool32 ma_asio_device_is_reset_requested(ma_device* pDevice);


/*
Driver loader.

By default, ASIO drivers are discovered through the registry (HKEY_LOCAL_MACHINE\SOFTWARE\ASIO) and
instantiated through COM. A custom loader replaces both steps. This exists so the backend can be tested
against a simulated driver without any hardware, and for hosts which discover drivers in another way.

The loader is global. Set it before initializing a context, and do not change it while a device is open.
*/
typedef struct ma_asio_driver_loader
{
    /* Returns the number of available drivers. */
    ma_uint32 (* onGetDriverCount)(void* pUserData);

    /* Outputs the display name and the unique ID of the driver at the given index. Both are null terminated strings. */
    ma_result (* onGetDriverInfo)(void* pUserData, ma_uint32 driverIndex, char* pName, size_t nameCap, char* pID, size_t idCap);

    /*
    Instantiates the driver with the given ID. On output, `*ppDriver` must be a pointer to an object
    implementing the `IASIO` interface from the ASIO SDK. The backend takes ownership of one reference and
    calls `Release()` when it is done.
    */
    ma_result (* onCreateDriver)(void* pUserData, const char* pID, void** ppDriver);

    void* pUserData;
} ma_asio_driver_loader;

/* Sets the driver loader. Pass NULL to restore the default one. Does nothing when ASIO is disabled. */
MA_API void ma_asio_set_driver_loader(const ma_asio_driver_loader* pLoader);

#ifdef __cplusplus
}
#endif
#endif  /* MA_NO_DEVICE_IO */
#endif  /* miniaudio_asio_h */
