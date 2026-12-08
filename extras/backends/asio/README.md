ASIO backend for miniaudio
==========================
This folder adds support for Steinberg ASIO drivers to miniaudio on Windows: low latency playback, capture
and full duplex on professional audio interfaces, with access to every input and output channel of the
device.

It is an optional add-on. miniaudio.h is not modified, and miniaudio builds and behaves exactly as before
on every platform when this backend is not used.


Requirements
------------
- Windows, and a C++ compiler for `miniaudio_asio.cpp` (the ASIO driver interface is a C++ COM interface).
  Tested with Visual Studio 2022, 32-bit and 64-bit. Your own code can stay in C.
- The **Steinberg ASIO SDK**, which is **not included** here and must not be added to this repository.
  Download it from https://www.steinberg.net/developers/ and extract it anywhere on your machine. Only
  three headers from its `common` folder are used (`asio.h`, `asiosys.h`, `iasiodrv.h`); none of the SDK's
  source files are compiled.

### License

The files in this folder are released under the same terms as miniaudio: public domain (Unlicense) or MIT
No Attribution, whichever you prefer (see the `LICENSE` file at the root of the repository). They contain
no code from the ASIO SDK.

The ASIO SDK itself is Steinberg's, and its license applies to anything you build with it. It offers two
options, and you have to pick one before you distribute a program built with this backend:

- **The Steinberg ASIO license (proprietary).** Before publishing, you need the ASIO SDK License Agreement
  signed by Steinberg. It comes with rules on how the ASIO name and logo are used.
- **GPL version 3.** No agreement to sign, but the program you distribute then has to be GPLv3 itself.

Publishing this source code without the SDK requires neither. This is a summary, not legal advice: read
the `LICENSE.txt` and the licensing agreement which come with the SDK.

"ASIO" is a trademark of Steinberg Media Technologies GmbH.


Building
--------
### With CMake

    cmake -B build -DMINIAUDIO_ASIO=ON -DMINIAUDIO_ASIO_SDK_DIR="C:/path/to/ASIO-SDK"
    cmake --build build

`MINIAUDIO_ASIO_SDK_DIR` can point at the SDK's root folder or directly at the folder containing `common`.
Alternatively, set the `ASIOSDK_DIR` environment variable. This produces a `miniaudio_asio` library target
which you link alongside `miniaudio`.

`MINIAUDIO_ASIO` is OFF by default. When it is OFF, or on any platform other than Windows, nothing in this
folder is built and the SDK is not needed.

### Without CMake

Add `miniaudio_asio.cpp` to your project, compiled as C++, with the SDK's `common` folder in the include
path. Link against `ole32`, `advapi32` and `user32` (done automatically with Visual Studio).

To keep the file in a build where ASIO is not wanted, define `MA_NO_ASIO`. Everything still compiles and
links without the SDK, and `ma_asio_context_init()` reports that the backend is unavailable.


Usage
-----
```c
#include "miniaudio.h"
#include "extras/backends/asio/miniaudio_asio.h"

ma_backend backends[] = { ma_backend_custom, ma_backend_wasapi };  /* ASIO first, WASAPI as a fallback. */

ma_context_config contextConfig = ma_context_config_init();
contextConfig.custom.onContextInit = ma_asio_context_init;

ma_context context;
ma_context_init(backends, 2, &contextConfig, &context);
```

That is the only ASIO-specific code needed. Devices are then enumerated, initialized, started and stopped
with the regular miniaudio API. If no ASIO driver is installed, or ASIO is compiled out, miniaudio silently
moves on to the next backend in the list.

`examples/asio_example.c` is a complete program: it lists the installed drivers, opens one with all of its
channels, meters every input and can play a tone on a chosen output.

### Things to know

| Topic | Behaviour |
| --- | --- |
| Devices | Each installed ASIO driver appears once as a playback device and once as a capture device, with the same ID. |
| Channels | Set `playback.channels` / `capture.channels` to 0 to get every channel of the driver. Asking for fewer uses the first N. |
| Duplex | Capture and playback must be on the same driver. |
| One driver, one device | An ASIO driver can only be opened once. A second device on the same driver fails with `MA_BUSY`, and the first one is not disturbed. To use the inputs and the outputs of one interface, open a single duplex device rather than a playback device and a capture device. |
| Several drivers | Up to `MA_ASIO_MAX_DEVICES` (4) devices on different drivers can be open at once. |
| Buffer size | With no period size in the device config, the size chosen in the driver's control panel is used. Otherwise the closest size the driver supports. |
| Sample rate | A rate the driver supports is applied to the driver. Otherwise the driver keeps its rate and miniaudio resamples. |
| Default device | ASIO has no default driver. With no device ID, the first driver which actually opens is used, which skips drivers whose hardware is unplugged. |
| Settings changed by the user | When the user changes the rate or buffer size in the driver's panel, the backend restarts the driver by itself and audio carries on. The application keeps its device, format, sample rate and callback, and receives `ma_device_notification_type_rerouted`. The user's choice wins over the buffer size and rate the application asked for. |
| Hardware unplugged | The device goes silent. Stopping and starting it again reopens the driver once the hardware is back. |
| Loopback | Not supported by ASIO. `ma_device_init()` returns `MA_DEVICE_TYPE_NOT_SUPPORTED`. |
| Share mode | ASIO is always exclusive. Both share modes are accepted. |
| Notifications | `started`, `stopped` and `rerouted` are sent. ASIO has no way of knowing about unplugging or a change of default device, so the others are not. |

### Driver settings

miniaudio's own API has no notion of the things below, so they are extra functions declared in
`miniaudio_asio.h`. An application which also runs on other backends or platforms can use the
[device extras](../../device_ext/README.md) instead: the same information through functions which work on
any device, with the driver's answers on ASIO and stand-ins elsewhere. They exist on every platform: where ASIO is not available they return
`MA_INVALID_OPERATION`, so code using them stays portable. Do not call them from inside the data callback.

| Function | What it gives |
| --- | --- |
| `ma_asio_get_channel_name()` | The driver's name for an input or output, such as "Analogue 1". |
| `ma_asio_get_buffer_size_range()` | The smallest, largest and currently selected buffer size, and which sizes in between are valid. |
| `ma_asio_get_clock_sources()` | The clock sources of the interface (internal, S/PDIF, word clock...) and which one is selected. |
| `ma_asio_device_set_clock_source()` | Selects a clock source. |
| `ma_asio_device_get_latency()` | The input and output latency reported by the driver. |
| `ma_asio_device_show_control_panel()` | Opens the manufacturer's settings window. See below. |
| `ma_asio_device_set_event_callback()` | Calls a function when the driver reports a dropout, a change of latency, a loss of synchronization, a reset request, a restart, or the loss of the driver. |
| `ma_asio_device_get_dropout_count()` | How many times the driver reported it could not keep up (clicks, gaps). |
| `ma_asio_device_get_sample_position()` | The driver's own clock: frames processed and the matching system time. |
| `ma_asio_device_set_automatic_restart()`, `ma_asio_device_restart()`, `ma_asio_device_is_reset_requested()` | For applications which prefer to decide themselves when the driver is restarted after a settings change. |
| `ma_asio_device_has_capability()` | Whether the driver has the optional hardware controls below, and whether it reports dropouts. |
| `ma_asio_device_set_input_monitor()` | Direct monitoring of an input on an output, done by the hardware. |
| `ma_asio_device_set_channel_gain()`, `ma_asio_device_get_channel_meter()` | Hardware gain and level meter of an input or output. |
| `ma_asio_get_driver_version()` | The driver's version number. |

The hardware controls are optional in ASIO and most drivers do not implement them: check with
`ma_asio_device_has_capability()`, and expect `MA_NOT_IMPLEMENTED`. They have only been tested against the
simulated driver.

The three `ma_asio_get_*()` queries take a context and a device ID, and work on any enumerated driver
whether it is open or not. Each also has a `ma_asio_device_get_*()` form taking an open device.

**The control panel.** `ma_asio_device_show_control_panel()` asks the driver to open the settings window
supplied by its manufacturer. It never blocks: it returns at once and the window opens shortly after, even
with drivers whose panel is a modal dialog. Audio keeps running meanwhile. This is the only manufacturer
window ASIO gives access to. Depending on the manufacturer it is their complete mixer application or a small
dialog with the buffer size; a separate application such as a mixer or routing program which the driver does
not open itself is outside of ASIO, and has to be launched by the application like any other program.

### Limitations

- Big-endian and DSD sample types are not supported (they do not occur with PCM drivers on Windows).
- All channels of one direction must use the same sample type, which is the case for every driver we know of.
- DSD audio, time code and transport control are not exposed.
- There is no way to select a channel offset (for example "inputs 5 to 8 only"): open more channels and
  ignore the ones you do not need.
- Full duplex goes through miniaudio's own duplex ring buffer, like every other callback based backend in
  this version of miniaudio. This adds some latency on top of what the driver reports.
- Not tested with MinGW.


Tests
-----
    cmake -B build -DMINIAUDIO_ASIO=ON -DMINIAUDIO_ASIO_SDK_DIR="C:/path/to/ASIO-SDK" -DMINIAUDIO_BUILD_TESTS=ON
    cmake --build build --config Release
    ctest --test-dir build -C Release -R miniaudio_asio

`tests/asio_test.cpp` needs no audio hardware and no installed driver. It plugs a simulated ASIO driver
into the backend and checks, sample by sample, that audio reaches the right channel in the right order for
every supported sample type, in playback, capture and duplex, up to 30 channels, including duplex with a
different number of inputs and outputs (4 in / 6 out for example). It also covers channel
count, sample rate and buffer size negotiation, several devices at once, unplugged drivers, error paths,
the driver settings functions, a control panel which stays open (modal), the restart after a change of
settings (including unplugged hardware coming back), events, hardware controls, the limits of ASIO seen
through miniaudio's API, what the device extras layer answers on an ASIO device, and the threading rule described below.

To check against real hardware, build with `-DMINIAUDIO_BUILD_EXAMPLES=ON` and run `miniaudio_asio_example`.


How it works
------------
**A custom backend, not a patch.** The backend plugs into miniaudio through its documented custom backend
interface (`ma_backend_custom`) and only uses miniaudio's public API. It follows the layout miniaudio itself
is adopting for external backends (`extras/backends/<name>/miniaudio_<name>.*`).

**One thread per driver.** ASIO drivers are single-threaded COM objects. They can only be created from a
thread in a single-threaded apartment, and `ma_context_init()` puts the calling thread in the multithreaded
one, from which creating an ASIO driver fails. Each open driver therefore gets a dedicated thread which
creates it, makes every control call to it, and pumps window messages for it. Work is handed to that thread
as window messages, which is what keeps everything responsive while a modal control panel is open. See
"Driver Thread" in
`miniaudio_asio.cpp`.

**Callback slots.** ASIO callbacks carry no user data, so a callback cannot tell which device it is for.
Each open device is assigned one of a fixed number of slots, and each slot has its own set of callback
functions.

**Sample conversion.** ASIO delivers one buffer per channel in the driver's sample type. miniaudio wants
one interleaved buffer. The backend converts between the two in the audio callback, without allocating.

**Driver loader.** Drivers are found in the registry and created through COM. Both steps sit behind
`ma_asio_set_driver_loader()`, which is what lets the tests substitute a simulated driver.


Keeping this fork up to date with miniaudio
-------------------------------------------
The whole backend lives in this folder. The only change outside of it is a block of five lines at the very
end of the root `CMakeLists.txt`:

```cmake
option(MINIAUDIO_ASIO "..." OFF)
if(MINIAUDIO_ASIO)
    add_subdirectory(extras/backends/asio)
endif()
```

The fork keeps `master` identical to upstream, and carries the backend on the `asio` branch. To move to a
new miniaudio release:

    git fetch upstream --tags
    git checkout master && git merge --ff-only upstream/master
    git checkout asio   && git rebase master
    # build and run the tests as described above

A conflict can only come from the five lines in `CMakeLists.txt`, and is resolved by keeping them at the
end of the file. If CMake is not used at all, copying this folder into any miniaudio tree is enough.

### miniaudio 0.12

The next major version of miniaudio replaces the custom backend callbacks with a backend "vtable", and
changes how a backend is handed its data. The code specific to the current interface is the "Backend
Callbacks" section at the end of `miniaudio_asio.cpp` and the `ma_asio_context_init()` function. Everything
above it (driver thread, loader, slots, sample conversion, driver helpers) does not depend on it. Porting
means rewriting that last section against `extras/backends/template` from the 0.12 tree.
