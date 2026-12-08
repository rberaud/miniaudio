/*
Device extras for miniaudio: one set of functions for the things a professional audio application shows
about its device, on every backend.

    - the name of each input and output;
    - the buffer sizes the device accepts;
    - the latency;
    - the clock sources;
    - the settings window of the driver or of the system;
    - dropouts (the clicks and gaps heard when audio could not be delivered in time), counted and reported
      as they happen.

miniaudio's own API has no notion of these. With the ASIO backend (extras/backends/asio) the driver answers
them. This layer gives the same answers through functions which work on any `ma_device`, whatever its
backend and platform:

    - the real answer where the backend has one;
    - a stand-in computed from what miniaudio knows where it does not;
    - and it always says which of the two you got, through `ma_device_ext_source`.

An application therefore writes one code path, and can still tell its user "estimated" when it matters.

miniaudio.h is not modified. This is plain C, has no dependency other than miniaudio, and builds wherever
miniaudio does.

What each backend really answers
--------------------------------
                          ASIO        WASAPI      every other backend
    channel names         driver      stand-in    stand-in ("Input 1", "Output 2")
    buffer size range     driver      system      stand-in (the current size is the only choice)
    latency               driver      system (**) stand-in (computed from the buffer size)
    clock sources         driver      stand-in    stand-in (a single "Internal" source)
    settings window       driver      system      none (the Windows backends open the Windows sound settings)
    dropouts              driver (*)  estimated   estimated; AAudio (Android), PulseAudio and JACK: system (***)

    (*)  When the driver reports them, which is optional in ASIO. Estimated otherwise.
    (***) AAudio counts them. PulseAudio reports them for playback only: a capture-only device is estimated.
          JACK reports those of the whole server, which every client hears.
    (**) When the device's driver gives Windows a figure, which many do not. Stand-in otherwise.

Estimated dropouts
------------------
miniaudio does not hand dropouts to the application. Where the system has no counter of its own, they are
estimated by timing the data callback: when two consecutive calls are further apart than twice what the
whole device buffer can last, the device is taken to have run dry (playback) or overflowed (capture).

This is deliberately cautious. It catches the long dropouts, the ones caused by an application or a
machine which stalls, and misses the short ones a driver would see. It is an estimate and is labelled as
one: treat a count of zero as "nothing long enough to be sure of", not as a guarantee. See
ma_device_ext_monitor.

Build options
-------------
  - MA_DEVICE_EXT_ASIO   Forward to the ASIO backend for ASIO devices. Requires miniaudio_asio.cpp to be
                         part of the build (it can itself be compiled with MA_NO_ASIO). Without this option
                         nothing here refers to ASIO.

License
-------
Same terms as miniaudio: public domain (Unlicense) or MIT No Attribution, whichever you prefer. See the
LICENSE file at the root of the repository.
*/
#ifndef miniaudio_device_ext_h
#define miniaudio_device_ext_h

#include "../../miniaudio.h"

#ifndef MA_NO_DEVICE_IO
#ifdef __cplusplus
extern "C" {
#endif

/* Where an answer comes from. */
typedef enum
{
    ma_device_ext_source_none = 0,      /* There is no answer on this backend. */
    ma_device_ext_source_estimated,     /* A stand-in computed by this layer from what miniaudio knows. */
    ma_device_ext_source_backend        /* The real answer, from the driver or the operating system. */
} ma_device_ext_source;

typedef enum
{
    ma_device_ext_feature_channel_names,
    ma_device_ext_feature_buffer_size_range,
    ma_device_ext_feature_latency,
    ma_device_ext_feature_clock_sources,
    ma_device_ext_feature_settings_window,
    ma_device_ext_feature_dropouts
} ma_device_ext_feature;

/*
Says, for one device, where the answers to one of the features above come from. This is what to use to
decide whether to show a control at all (settings window), or to label a value as estimated.
*/
MA_API ma_device_ext_source ma_device_ext_get_source(ma_device* pDevice, ma_device_ext_feature feature);


/* The size of the buffer needed to receive a channel or clock source name, including the null terminator. */
#define MA_DEVICE_EXT_NAME_CAP 64

/*
Retrieves the name of an input (`deviceType` is ma_device_type_capture) or an output (ma_device_type_playback).
`channelIndex` is 0 based. Returns MA_INVALID_ARGS when there is no such channel.

With ASIO, `channelIndex` counts the channels of the interface, whether or not the device opened them. On
the other backends it counts the channels of the device as opened, and the name is "Input N" or "Output N".

`pSource` is optional in every function of this file.
*/
MA_API ma_result ma_device_ext_get_channel_name(ma_device* pDevice, ma_device_type deviceType, ma_uint32 channelIndex, char* pName, size_t nameCap, ma_device_ext_source* pSource);


/*
The buffer sizes the device accepts, in frames at the device's own sample rate
(`playback.internalSampleRate` / `capture.internalSampleRate`). This is what `periodSizeInFrames` in the
device config is matched against.

`granularity` says which sizes between the minimum and the maximum are valid:
  - greater than 0: every size reachable from the minimum in steps of that many frames;
  - -1: powers of two only;
  - 0: no choice.
*/
typedef struct ma_device_ext_buffer_size_range
{
    ma_uint32 minSizeInFrames;
    ma_uint32 maxSizeInFrames;
    ma_uint32 preferredSizeInFrames;    /* What the driver or the system would pick by itself. */
    ma_uint32 currentSizeInFrames;      /* What the device is running at. */
    ma_int32 granularity;
} ma_device_ext_buffer_size_range;

/*
ASIO: the driver's range. WASAPI: from the shortest period the audio engine accepts to its default period;
larger buffers are accepted too, and exclusive mode is what gets close to the minimum. Elsewhere: the
current size as the only choice.
*/
MA_API ma_result ma_device_ext_get_buffer_size_range(ma_device* pDevice, ma_device_ext_buffer_size_range* pRange, ma_device_ext_source* pSource);


/*
Retrieves the input and output latency in frames, at the device's own sample rate. Either output can be
NULL. A direction the device does not have reports 0.

ASIO: what the driver reports. WASAPI: the device buffer plus what the audio engine reports behind it, when
the device's driver supplies that figure. Elsewhere, and on WASAPI when it does not: the size of the device
buffer, which is the part of the latency miniaudio knows about; the real figure is higher.

In all cases this excludes what miniaudio itself adds: the duplex ring buffer of a duplex device, and
resampling.
*/
MA_API ma_result ma_device_ext_get_latency(ma_device* pDevice, ma_uint32* pInputLatencyInFrames, ma_uint32* pOutputLatencyInFrames, ma_device_ext_source* pSource);


/* A source the device can synchronize its sample clock to. */
typedef struct ma_device_ext_clock_source
{
    ma_uint32 index;                /* What to pass to ma_device_ext_set_clock_source(). */
    char name[MA_DEVICE_EXT_NAME_CAP];
    ma_bool32 isCurrent;
} ma_device_ext_clock_source;

/*
Retrieves the clock sources. Up to `clockSourceCap` entries are written, and `pClockSourceCount` receives
how many there are, which can be more. Pass NULL and 0 to only get the count. Backends other than ASIO
report a single source named "Internal".
*/
MA_API ma_result ma_device_ext_get_clock_sources(ma_device* pDevice, ma_device_ext_clock_source* pClockSources, ma_uint32 clockSourceCap, ma_uint32* pClockSourceCount, ma_device_ext_source* pSource);

/* Selects a clock source. Returns MA_INVALID_ARGS for an index which does not exist. */
MA_API ma_result ma_device_ext_set_clock_source(ma_device* pDevice, ma_uint32 clockSourceIndex);


/*
Opens the settings window for the device, without blocking.

ASIO: the control panel supplied by the manufacturer of the interface. WASAPI, DirectSound and WinMM: the
sound settings of Windows. Elsewhere: nothing, and MA_NOT_IMPLEMENTED is returned; check with
ma_device_ext_get_source(pDevice, ma_device_ext_feature_settings_window) to know beforehand.
*/
MA_API ma_result ma_device_ext_show_settings(ma_device* pDevice);


/*
Monitor: dropouts and other events.

A monitor watches one device. It counts dropouts, and calls a function when something happens. It is a
structure owned by the application, which must stay at the same address for as long as it is attached.

    ma_device_ext_monitor monitor;
    ma_device_init(..., &device);
    ma_device_ext_monitor_init(&device, on_event, pMyData, &monitor);     // Before ma_device_start().
    ma_device_start(&device);
    ...
    printf("%u dropouts\n", ma_device_ext_monitor_get_dropout_count(&monitor));
    ...
    ma_device_stop(&device);
    ma_device_ext_monitor_uninit(&monitor);                               // Before ma_device_uninit().
    ma_device_uninit(&device);

Initialize and uninitialize the monitor while the device is stopped. To do its work the monitor places
itself between miniaudio and the device's data and notification callbacks (which keep being called exactly
as before), and with ASIO it takes over the event callback of ma_asio_device_set_event_callback().

The event callback is called from whichever thread the event comes from, which can be the audio thread:
return quickly, and do not call miniaudio functions on the device from inside it. Setting a flag is the
intended use.
*/
typedef enum
{
    ma_device_ext_event_type_dropout,           /* Audio was lost: a click or a gap. */
    ma_device_ext_event_type_latency_changed,   /* The latency has changed. Read it again. ASIO only. */
    ma_device_ext_event_type_resync,            /* The device lost its synchronization. ASIO only. */
    ma_device_ext_event_type_settings_changed,  /* The device underneath was restarted or replaced: sample rate, buffer size and latency may have changed. */
    ma_device_ext_event_type_lost               /* The device stopped working and is silent. ASIO only; other backends use miniaudio's notifications. */
} ma_device_ext_event_type;

typedef void (* ma_device_ext_event_proc)(ma_device* pDevice, ma_device_ext_event_type type, void* pUserData);

/* At most this many monitors can be attached at the same time. */
#define MA_DEVICE_EXT_MAX_MONITORS 16

typedef struct ma_device_ext_monitor
{
    ma_device* pDevice;
    ma_device_ext_event_proc onEvent;
    void* pUserData;

    /* Private. */
    ma_device_data_proc onDataOriginal;
    ma_device_notification_proc onNotificationOriginal;
    ma_bool32 isASIO;
    ma_bool32 isWatchingCallbacks;              /* The monitor sits in front of the data callback. */
    ma_bool32 usesBackendCounter;               /* The system counts or reports dropouts itself, and that is what is reported. */
    ma_bool32 hasDropoutHook;                   /* The system was asked to report dropouts to this monitor (PulseAudio, JACK). */
    ma_uint32 lastBackendCount;
    volatile ma_uint32 dropoutCount;
    volatile ma_uint32 timingDropoutCount;      /* What timing the callbacks finds, whether or not it is what gets reported. */
    volatile ma_uint32 needsResync;
    double lastCallbackTime;
    double thresholdInSeconds;
} ma_device_ext_monitor;

/*
Attaches a monitor to a device. `onEvent` can be NULL to only count dropouts. Returns MA_BUSY when the
device already has a monitor, and MA_OUT_OF_RANGE when MA_DEVICE_EXT_MAX_MONITORS are attached.
*/
MA_API ma_result ma_device_ext_monitor_init(ma_device* pDevice, ma_device_ext_event_proc onEvent, void* pUserData, ma_device_ext_monitor* pMonitor);

/* Detaches the monitor and puts the device's callbacks back. */
MA_API void ma_device_ext_monitor_uninit(ma_device_ext_monitor* pMonitor);

/*
Returns the number of dropouts since the monitor was attached (with a driver which reports them: since the
device was opened). ma_device_ext_get_source(pDevice, ma_device_ext_feature_dropouts) says whether they are
reported by the driver or estimated.
*/
MA_API ma_uint32 ma_device_ext_monitor_get_dropout_count(ma_device_ext_monitor* pMonitor);

#ifdef __cplusplus
}
#endif
#endif  /* MA_NO_DEVICE_IO */
#endif  /* miniaudio_device_ext_h */
