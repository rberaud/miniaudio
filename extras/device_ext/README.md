Device extras for miniaudio
==========================
One set of functions for what a professional audio application shows about its device, on every backend
and every platform:

- the name of each input and output;
- the buffer sizes the device accepts;
- the latency;
- the clock sources;
- the settings window of the driver or of the system;
- dropouts (the clicks and gaps heard when audio could not be delivered in time), counted and reported as
  they happen.

miniaudio's own API has no notion of these. The [ASIO backend](../backends/asio/README.md) gets them from
the driver, through functions which only exist for ASIO. This layer gives them through functions which work
on any `ma_device`: the real answer where the backend has one, a stand-in where it does not, and in every
case it says which of the two you got. An application writes one code path and can still tell its user
"estimated" when it matters.

miniaudio.h is not modified. The layer is plain C (C89, also valid C++), depends on nothing but miniaudio,
and builds wherever miniaudio does.


What each backend really answers
--------------------------------
| | ASIO | WASAPI (Windows) | AAudio (Android) | PulseAudio, JACK | Every other backend |
| --- | --- | --- | --- | --- | --- |
| Channel names | driver | stand-in | stand-in | stand-in | stand-in: "Input 1", "Output 2" |
| Buffer size range | driver | system | stand-in | stand-in | stand-in: the current size is the only choice |
| Latency | driver | system, when the device's driver gives Windows a figure; stand-in otherwise | stand-in | stand-in | stand-in: the size of the device buffer |
| Clock sources | driver | stand-in | stand-in | stand-in | stand-in: a single "Internal" source |
| Settings window | manufacturer's control panel | Windows sound settings | none | none | none (DirectSound and WinMM: Windows sound settings) |
| Dropouts | driver, when it reports them; estimated otherwise | estimated | counted by the system | reported by the system | estimated |

PulseAudio reports dropouts for playback only: a capture-only device is estimated. JACK reports those of
the whole server, which is what every one of its clients hears, and reports one per missed cycle: a single
long stall counts for several.

`ma_device_ext_get_source()` returns the cell of this table for a given device: `backend` (the real answer),
`estimated` (a stand-in) or `none`.

**Estimated dropouts.** Where the system has no counter, dropouts are estimated by timing the data callback:
two consecutive calls further apart than twice what the whole device buffer can last. This is deliberately
cautious: it catches the long dropouts, the ones caused by an application or a machine which stalls, and
misses the short ones a driver would see. Read a count of zero as "nothing long enough to be sure of".


Usage
-----
```c
#include "miniaudio.h"
#include "extras/device_ext/miniaudio_device_ext.h"

/* After ma_device_init(). */
char name[MA_DEVICE_EXT_NAME_CAP];
ma_device_ext_source source;
ma_device_ext_get_channel_name(&device, ma_device_type_capture, 0, name, sizeof(name), &source);

ma_uint32 inputLatency, outputLatency;
ma_device_ext_get_latency(&device, &inputLatency, &outputLatency, &source);
if (source == ma_device_ext_source_estimated) { /* Show it as approximate. */ }

if (ma_device_ext_get_source(&device, ma_device_ext_feature_settings_window) != ma_device_ext_source_none) {
    ma_device_ext_show_settings(&device);   /* Never blocks. */
}

/* Dropouts and other events. Attach before starting the device, detach after stopping it. */
ma_device_ext_monitor monitor;
ma_device_ext_monitor_init(&device, on_event, pMyData, &monitor);
ma_device_start(&device);
...
ma_uint32 dropouts = ma_device_ext_monitor_get_dropout_count(&monitor);
...
ma_device_stop(&device);
ma_device_ext_monitor_uninit(&monitor);
```

The monitor places itself between miniaudio and the device's data and notification callbacks, which keep
being called exactly as before. The event function is called from whichever thread the event comes from,
which can be the audio thread: set a flag and return.


Building
--------
### With CMake

    cmake -B build -DMINIAUDIO_DEVICE_EXT=ON
    cmake --build build

This produces a `miniaudio_device_ext` library target. When `MINIAUDIO_ASIO` is ON as well, it is built
with ASIO support and links the ASIO backend.

### Without CMake

Add `miniaudio_device_ext.c` to your project. On Windows, link `shell32`.

Define `MA_DEVICE_EXT_ASIO` to get the driver's answers on ASIO devices. This requires `miniaudio_asio.cpp`
in the build. Without the define, nothing in this folder refers to ASIO.


Tests
-----
    cmake -B build -DMINIAUDIO_DEVICE_EXT=ON -DMINIAUDIO_BUILD_TESTS=ON
    cmake --build build --config Release
    ctest --test-dir build -C Release -R miniaudio_device_ext

`tests/device_ext_test.c` runs on every platform. Its first part uses miniaudio's null backend, which needs
no audio hardware: stand-in answers, estimated dropouts (the test stalls its own callback), start and stop
not being mistaken for a dropout, callbacks put back when the monitor is detached. Its second part opens the
default playback device of the machine's real audio system and checks what that backend is supposed to
answer, then stalls one callback for a second and prints what gets reported; it is skipped, and says so, on
a machine without audio. Pass the name of a backend to the test program to exercise another one than the
default, for example `miniaudio_device_ext_test JACK`.

The parts which estimate dropouts measure real time. On a machine which itself freezes for a third of a
second during the test, they count that freeze and fail; this was seen once, on the first run after
starting a virtual machine.

What the layer answers on an ASIO device is tested with the ASIO backend, against its simulated driver.

Where it has been run:

| Platform | Backend exercised | Result |
| --- | --- | --- |
| Windows 11, Visual Studio 2022, 32 and 64 bit | null, WASAPI (real device), ASIO (simulated driver) | passes |
| Linux, gcc (WSL 2, Ubuntu 22.04), C89 pedantic and C++ | null, PulseAudio (the WSLg server), JACK (jackd with its dummy driver), ALSA (through its PulseAudio plugin) | passes; none of these is a real sound card, so the figures say nothing about real hardware |
| Linux, ALSA on a real sound card; PipeWire | - | not run |
| Android 14, x86_64 emulator, NDK clang | null, AAudio | passes |
| Android arm64 | - | compiles; not run on a device |
| macOS, iOS, BSD, Web | - | not compiled, not run |


License
-------
Same terms as miniaudio: public domain (Unlicense) or MIT No Attribution, whichever you prefer. See the
`LICENSE` file at the root of the repository.

When built with `MA_DEVICE_EXT_ASIO`, the program also contains the ASIO backend, and the license of the
Steinberg ASIO SDK applies to it: see the [ASIO backend](../backends/asio/README.md).


Keeping it up to date with miniaudio
------------------------------------
The whole layer lives in this folder. The only change outside of it is a block at the end of the root
`CMakeLists.txt`, after the one for the ASIO backend:

```cmake
option(MINIAUDIO_DEVICE_EXT "..." OFF)
if(MINIAUDIO_DEVICE_EXT)
    add_subdirectory(extras/device_ext)
endif()
```

The stand-ins only use miniaudio's public API. The real answers for WASAPI, AAudio, PulseAudio and JACK
read the backend's own handles from the `ma_device` structure (`pDevice->wasapi`, `pDevice->aaudio`,
`pDevice->pulse`, `pDevice->jack`), and the monitor swaps `pDevice->onData` and `pDevice->onNotification`.
miniaudio 0.12 reorganizes that structure, so these parts are what will need rework when porting: the
sections named "WASAPI", "AAudio", "PulseAudio and JACK" and "Monitor" in `miniaudio_device_ext.c`.
