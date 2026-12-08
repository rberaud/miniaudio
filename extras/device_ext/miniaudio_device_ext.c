/*
Device extras for miniaudio. See miniaudio_device_ext.h.

Plain C, also valid C++. Everything specific to one backend is in its own section, and every section falls
back on the "Stand-ins" section, which only uses what miniaudio knows about a device.

License
-------
Same terms as miniaudio: public domain (Unlicense) or MIT No Attribution, whichever you prefer. See the
LICENSE file at the root of the repository.
*/
#ifndef miniaudio_device_ext_c
#define miniaudio_device_ext_c

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <shellapi.h>
    #if defined(_MSC_VER)
        #pragma comment(lib, "shell32.lib")
    #endif
#else
    #include <time.h>
    #include <sys/time.h>
#endif

#include "miniaudio_device_ext.h"

#ifndef MA_NO_DEVICE_IO

#if defined(MA_DEVICE_EXT_ASIO)
    #include "../backends/asio/miniaudio_asio.h"
#endif

#include <string.h>


/**************************************************************************************************************

Helpers

**************************************************************************************************************/
static void ma_device_ext__set_source(ma_device_ext_source* pSource, ma_device_ext_source source)
{
    if (pSource != NULL) {
        *pSource = source;
    }
}

static void ma_device_ext__copy_string(char* pDst, size_t dstCap, const char* pSrc)
{
    size_t i = 0;

    if (pDst == NULL || dstCap == 0) {
        return;
    }

    while (i + 1 < dstCap && pSrc[i] != '\0') {
        pDst[i] = pSrc[i];
        i += 1;
    }

    pDst[i] = '\0';
}

/* Writes "<prefix><number>", such as "Input 12". */
static void ma_device_ext__format_name(char* pDst, size_t dstCap, const char* pPrefix, ma_uint32 number)
{
    char digits[16];
    char name[MA_DEVICE_EXT_NAME_CAP];
    size_t digitCount = 0;
    size_t len = 0;

    do {
        digits[digitCount] = (char)('0' + (number % 10));
        digitCount += 1;
        number /= 10;
    } while (number != 0);

    while (pPrefix[len] != '\0' && len < sizeof(name) - sizeof(digits) - 1) {
        name[len] = pPrefix[len];
        len += 1;
    }

    while (digitCount > 0) {
        digitCount -= 1;
        name[len] = digits[digitCount];
        len += 1;
    }

    name[len] = '\0';

    ma_device_ext__copy_string(pDst, dstCap, name);
}

static ma_bool32 ma_device_ext__has_playback(const ma_device* pDevice)
{
    return pDevice->type == ma_device_type_playback || pDevice->type == ma_device_type_duplex;
}

static ma_bool32 ma_device_ext__has_capture(const ma_device* pDevice)
{
    return pDevice->type == ma_device_type_capture || pDevice->type == ma_device_type_duplex || pDevice->type == ma_device_type_loopback;
}

static ma_bool32 ma_device_ext__is_valid(const ma_device* pDevice)
{
    /* A device which was never initialized, or was uninitialized, has no context. */
    return pDevice != NULL && pDevice->pContext != NULL && ma_device_get_state(pDevice) != ma_device_state_uninitialized;
}

/* A monotonic clock, in seconds. */
static double ma_device_ext__now(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;

    if (frequency.QuadPart == 0) {
        QueryPerformanceFrequency(&frequency);  /* Benign race: every thread writes the same value. */
    }

    QueryPerformanceCounter(&counter);

    return (double)counter.QuadPart / (double)frequency.QuadPart;
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (double)ts.tv_sec + ((double)ts.tv_nsec / 1000000000.0);
#else
    /* Strict C89 builds, where the monotonic clock is not declared. Same fallback as miniaudio's own timer. */
    struct timeval tv;

    gettimeofday(&tv, NULL);

    return (double)tv.tv_sec + ((double)tv.tv_usec / 1000000.0);
#endif
}


/**************************************************************************************************************

ASIO

Everything is answered by the driver, through the ASIO backend.

**************************************************************************************************************/
static ma_bool32 ma_device_ext__is_asio(ma_device* pDevice)
{
#if defined(MA_DEVICE_EXT_ASIO)
    return ma_asio_is_asio_device(pDevice);
#else
    (void)pDevice;
    return MA_FALSE;
#endif
}


/**************************************************************************************************************

WASAPI

The audio engine of Windows knows the latency of a stream and the periods it accepts. miniaudio keeps the
IAudioClient of the stream in the device, which is all that is needed to ask. Only the two methods used
here are declared, to stay clear of the Windows audio headers, which not every toolchain has.

**************************************************************************************************************/
#if defined(_WIN32) && defined(MA_SUPPORT_WASAPI)
#define MA_DEVICE_EXT_HAS_WASAPI

typedef struct ma_device_ext_IAudioClient ma_device_ext_IAudioClient;

typedef struct
{
    void* QueryInterface;
    void* AddRef;
    void* Release;
    void* Initialize;
    void* GetBufferSize;
    HRESULT (STDMETHODCALLTYPE * GetStreamLatency)(ma_device_ext_IAudioClient* pThis, LONGLONG* pLatency);
    void* GetCurrentPadding;
    void* IsFormatSupported;
    void* GetMixFormat;
    HRESULT (STDMETHODCALLTYPE * GetDevicePeriod)(ma_device_ext_IAudioClient* pThis, LONGLONG* pDefaultPeriod, LONGLONG* pMinimumPeriod);
} ma_device_ext_IAudioClientVtbl;

struct ma_device_ext_IAudioClient
{
    ma_device_ext_IAudioClientVtbl* lpVtbl;
};

static ma_bool32 ma_device_ext__is_wasapi(ma_device* pDevice)
{
    return pDevice->pContext->backend == ma_backend_wasapi;
}

/* Durations are in units of 100 nanoseconds. */
static ma_uint32 ma_device_ext__frames_from_reference_time(LONGLONG duration, ma_uint32 sampleRate)
{
    if (duration <= 0) {
        return 0;
    }

    return (ma_uint32)(((duration * (LONGLONG)sampleRate) + 5000000) / 10000000);
}

/*
The latency of a stream is the device buffer, which miniaudio fills, plus what the audio engine and the
hardware add behind it. The second part is what GetStreamLatency() is for, but a driver is free to leave it
at zero and many do. In that case MA_UNAVAILABLE is returned, and the caller falls back on the stand-in
rather than present a figure with a part missing as the system's answer.

miniaudio replaces the IAudioClient when the default device changes under the application. It does so with
this lock held, so holding it here keeps the client alive for the duration of the call.
*/
static ma_result ma_device_ext__get_latency__wasapi(ma_device* pDevice, ma_uint32* pInputLatency, ma_uint32* pOutputLatency)
{
    ma_device_ext_IAudioClient* pClient;
    LONGLONG latency;
    ma_bool32 isMissing = MA_FALSE;

    *pInputLatency  = 0;
    *pOutputLatency = 0;

    ma_mutex_lock(&pDevice->wasapi.rerouteLock);
    {
        pClient = (ma_device_ext_IAudioClient*)pDevice->wasapi.pAudioClientPlayback;
        if (ma_device_ext__has_playback(pDevice)) {
            latency = 0;
            if (pClient != NULL && SUCCEEDED(pClient->lpVtbl->GetStreamLatency(pClient, &latency)) && latency > 0) {
                *pOutputLatency = pDevice->wasapi.actualBufferSizeInFramesPlayback + ma_device_ext__frames_from_reference_time(latency, pDevice->playback.internalSampleRate);
            } else {
                isMissing = MA_TRUE;
            }
        }

        pClient = (ma_device_ext_IAudioClient*)pDevice->wasapi.pAudioClientCapture;
        if (ma_device_ext__has_capture(pDevice)) {
            latency = 0;
            if (pClient != NULL && SUCCEEDED(pClient->lpVtbl->GetStreamLatency(pClient, &latency)) && latency > 0) {
                *pInputLatency = pDevice->capture.internalPeriodSizeInFrames + ma_device_ext__frames_from_reference_time(latency, pDevice->capture.internalSampleRate);
            } else {
                isMissing = MA_TRUE;
            }
        }
    }
    ma_mutex_unlock(&pDevice->wasapi.rerouteLock);

    return (isMissing) ? MA_UNAVAILABLE : MA_SUCCESS;
}

static ma_result ma_device_ext__get_buffer_size_range__wasapi(ma_device* pDevice, ma_device_ext_buffer_size_range* pRange)
{
    ma_device_ext_IAudioClient* pClient;
    LONGLONG defaultPeriod = 0;
    LONGLONG minimumPeriod = 0;
    ma_uint32 sampleRate;
    ma_uint32 currentSize;
    HRESULT hr = E_FAIL;

    if (ma_device_ext__has_playback(pDevice)) {
        sampleRate  = pDevice->playback.internalSampleRate;
        currentSize = pDevice->playback.internalPeriodSizeInFrames;
    } else {
        sampleRate  = pDevice->capture.internalSampleRate;
        currentSize = pDevice->capture.internalPeriodSizeInFrames;
    }

    ma_mutex_lock(&pDevice->wasapi.rerouteLock);
    {
        pClient = (ma_device_ext_IAudioClient*)((ma_device_ext__has_playback(pDevice)) ? pDevice->wasapi.pAudioClientPlayback : pDevice->wasapi.pAudioClientCapture);
        if (pClient != NULL) {
            hr = pClient->lpVtbl->GetDevicePeriod(pClient, &defaultPeriod, &minimumPeriod);
        }
    }
    ma_mutex_unlock(&pDevice->wasapi.rerouteLock);

    if (FAILED(hr) || defaultPeriod <= 0 || minimumPeriod <= 0) {
        return MA_UNAVAILABLE;
    }

    pRange->minSizeInFrames       = ma_device_ext__frames_from_reference_time(minimumPeriod, sampleRate);
    pRange->preferredSizeInFrames = ma_device_ext__frames_from_reference_time(defaultPeriod, sampleRate);
    pRange->currentSizeInFrames   = currentSize;
    pRange->maxSizeInFrames       = (currentSize > pRange->preferredSizeInFrames) ? currentSize : pRange->preferredSizeInFrames;
    pRange->granularity           = (pRange->maxSizeInFrames > pRange->minSizeInFrames) ? 1 : 0;

    return MA_SUCCESS;
}
#endif  /* WASAPI */


/**************************************************************************************************************

AAudio (Android)

Android counts the times a stream ran dry (playback) or overflowed (capture). miniaudio keeps the streams
in the device. The function is looked up by name in the library miniaudio has already loaded, so nothing
here needs the Android headers.

**************************************************************************************************************/
#if defined(MA_SUPPORT_AAUDIO)
#define MA_DEVICE_EXT_HAS_AAUDIO
#include <dlfcn.h>

typedef int (* ma_device_ext_AAudioStream_getXRunCount_proc)(void* pStream);

static ma_result ma_device_ext__get_dropout_count__aaudio(ma_device* pDevice, ma_uint32* pCount)
{
    static ma_device_ext_AAudioStream_getXRunCount_proc getXRunCount = NULL;    /* Benign race: every thread finds the same function. */
    ma_uint32 count = 0;
    void* pStream;
    int xrunCount;

    if (pDevice->pContext->backend != ma_backend_aaudio) {
        return MA_INVALID_OPERATION;
    }

    if (getXRunCount == NULL) {
        void* hAAudio = (void*)pDevice->pContext->aaudio.hAAudio;

        getXRunCount = (ma_device_ext_AAudioStream_getXRunCount_proc)dlsym((hAAudio != NULL) ? hAAudio : RTLD_DEFAULT, "AAudioStream_getXRunCount");
        if (getXRunCount == NULL) {
            return MA_NOT_IMPLEMENTED;
        }
    }

    pStream = pDevice->aaudio.pStreamPlayback;
    if (pStream != NULL && (xrunCount = getXRunCount(pStream)) > 0) {
        count += (ma_uint32)xrunCount;
    }

    pStream = pDevice->aaudio.pStreamCapture;
    if (pStream != NULL && (xrunCount = getXRunCount(pStream)) > 0) {
        count += (ma_uint32)xrunCount;
    }

    *pCount = count;

    return MA_SUCCESS;
}
#endif


/**************************************************************************************************************

PulseAudio and JACK

Neither keeps a count, but both tell a client when its audio ran dry, through a function the client
registers: PulseAudio per playback stream (it has nothing of the kind for capture), JACK for the whole
server. miniaudio does not register one, so the slot is free. The function which registers it is looked up
by name in the library miniaudio has already loaded, so nothing here needs the PulseAudio or JACK headers.

Both only accept the registration safely while the device is stopped, which is when a monitor is attached.

**************************************************************************************************************/
#if defined(MA_SUPPORT_PULSEAUDIO) || defined(MA_SUPPORT_JACK)
#define MA_DEVICE_EXT_HAS_DROPOUT_HOOK
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

static void ma_device_ext__on_backend_dropout(ma_device_ext_monitor* pMonitor);     /* In the monitor section. */

static ma_proc ma_device_ext__find_symbol(ma_handle hLibrary, const char* pName)
{
#if defined(_WIN32)
    if (hLibrary == NULL) {
        return NULL;
    }

    return (ma_proc)GetProcAddress((HMODULE)hLibrary, pName);
#else
    ma_proc proc = NULL;
    void* pSymbol;

    if (hLibrary == NULL) {
    #if defined(RTLD_DEFAULT)
        hLibrary = (ma_handle)RTLD_DEFAULT;     /* miniaudio was built with MA_NO_RUNTIME_LINKING: the library is linked in. */
    #else
        return NULL;
    #endif
    }

    pSymbol = dlsym((void*)hLibrary, pName);
    memcpy(&proc, &pSymbol, sizeof(proc));      /* ISO C has no cast from an object pointer to a function pointer. */

    return proc;
#endif
}

#if defined(MA_SUPPORT_PULSEAUDIO)
typedef void (* ma_device_ext_pa_stream_notify_proc)(void* pStream, void* pUserData);
typedef void (* ma_device_ext_pa_stream_set_underflow_callback_proc)(void* pStream, ma_device_ext_pa_stream_notify_proc callback, void* pUserData);

static void ma_device_ext__on_underflow__pulse(void* pStream, void* pUserData)
{
    (void)pStream;
    ma_device_ext__on_backend_dropout((ma_device_ext_monitor*)pUserData);
}
#endif

#if defined(MA_SUPPORT_JACK)
typedef int (* ma_device_ext_jack_xrun_proc)(void* pUserData);
typedef int (* ma_device_ext_jack_set_xrun_callback_proc)(void* pClient, ma_device_ext_jack_xrun_proc callback, void* pUserData);

static int ma_device_ext__on_xrun__jack(void* pUserData)
{
    ma_device_ext__on_backend_dropout((ma_device_ext_monitor*)pUserData);
    return 0;
}
#endif

/* Whether the system reports dropouts for this device. */
static ma_bool32 ma_device_ext__has_dropout_hook(ma_device* pDevice)
{
#if defined(MA_SUPPORT_PULSEAUDIO)
    if (pDevice->pContext->backend == ma_backend_pulseaudio) {
        return pDevice->pulse.pStreamPlayback != NULL && ma_device_ext__find_symbol(pDevice->pContext->pulse.pulseSO, "pa_stream_set_underflow_callback") != NULL;
    }
#endif
#if defined(MA_SUPPORT_JACK)
    if (pDevice->pContext->backend == ma_backend_jack) {
        return pDevice->jack.pClient != NULL && ma_device_ext__find_symbol(pDevice->pContext->jack.jackSO, "jack_set_xrun_callback") != NULL;
    }
#endif

    return MA_FALSE;
}

/* Has the system report the dropouts of the device to the monitor. NULL puts things back as they were. */
static ma_bool32 ma_device_ext__set_dropout_hook(ma_device* pDevice, ma_device_ext_monitor* pMonitor)
{
    if (!ma_device_ext__has_dropout_hook(pDevice)) {
        return MA_FALSE;
    }

#if defined(MA_SUPPORT_PULSEAUDIO)
    if (pDevice->pContext->backend == ma_backend_pulseaudio) {
        ma_proc proc = ma_device_ext__find_symbol(pDevice->pContext->pulse.pulseSO, "pa_stream_set_underflow_callback");

        ((ma_device_ext_pa_stream_set_underflow_callback_proc)proc)(pDevice->pulse.pStreamPlayback, (pMonitor != NULL) ? ma_device_ext__on_underflow__pulse : NULL, pMonitor);

        return MA_TRUE;
    }
#endif
#if defined(MA_SUPPORT_JACK)
    if (pDevice->pContext->backend == ma_backend_jack) {
        ma_proc proc = ma_device_ext__find_symbol(pDevice->pContext->jack.jackSO, "jack_set_xrun_callback");

        /* Refused by JACK when the client is active, which is the case of a device which was not stopped. */
        return ((ma_device_ext_jack_set_xrun_callback_proc)proc)(pDevice->jack.pClient, (pMonitor != NULL) ? ma_device_ext__on_xrun__jack : NULL, pMonitor) == 0;
    }
#endif

    return MA_FALSE;
}
#endif  /* PulseAudio, JACK */


/*
The number of dropouts counted by the system for the device, on the backends which have such a counter and
can be asked at any time, including from the data callback. ASIO is not one of them: its driver reports
dropouts as events, which the ASIO backend counts.
*/
static ma_result ma_device_ext__get_backend_dropout_count(ma_device* pDevice, ma_uint32* pCount)
{
    *pCount = 0;

#if defined(MA_DEVICE_EXT_HAS_AAUDIO)
    return ma_device_ext__get_dropout_count__aaudio(pDevice, pCount);
#else
    (void)pDevice;
    return MA_NOT_IMPLEMENTED;
#endif
}


/**************************************************************************************************************

Windows sound settings

**************************************************************************************************************/
#if defined(_WIN32)
static ma_bool32 ma_device_ext__uses_windows_sound_settings(ma_device* pDevice)
{
    ma_backend backend = pDevice->pContext->backend;

    return backend == ma_backend_wasapi || backend == ma_backend_dsound || backend == ma_backend_winmm;
}

static ma_result ma_device_ext__show_windows_sound_settings(void)
{
    /* ShellExecute() returns as soon as the request is handed over. A value above 32 means it was. */
    if ((INT_PTR)ShellExecuteW(NULL, L"open", L"ms-settings:sound", NULL, NULL, SW_SHOWNORMAL) > 32) {
        return MA_SUCCESS;
    }

    /* Before Windows 10. */
    if ((INT_PTR)ShellExecuteW(NULL, L"open", L"control.exe", L"mmsys.cpl", NULL, SW_SHOWNORMAL) > 32) {
        return MA_SUCCESS;
    }

    return MA_ERROR;
}
#endif


/**************************************************************************************************************

Stand-ins

What can be said about any device from what miniaudio knows.

**************************************************************************************************************/
static ma_uint32 ma_device_ext__buffer_size_in_frames(ma_uint32 periodSizeInFrames, ma_uint32 periods)
{
    return periodSizeInFrames * ((periods == 0) ? 1 : periods);
}

static void ma_device_ext__get_latency__estimated(ma_device* pDevice, ma_uint32* pInputLatency, ma_uint32* pOutputLatency)
{
    *pInputLatency  = 0;
    *pOutputLatency = 0;

    /* Playback: a frame waits behind everything already in the device buffer. Capture: a frame waits for its period to fill up. */
    if (ma_device_ext__has_playback(pDevice)) {
        *pOutputLatency = ma_device_ext__buffer_size_in_frames(pDevice->playback.internalPeriodSizeInFrames, pDevice->playback.internalPeriods);
    }
    if (ma_device_ext__has_capture(pDevice)) {
        *pInputLatency = pDevice->capture.internalPeriodSizeInFrames;
    }
}

static void ma_device_ext__get_buffer_size_range__estimated(ma_device* pDevice, ma_device_ext_buffer_size_range* pRange)
{
    ma_uint32 size = (ma_device_ext__has_playback(pDevice)) ? pDevice->playback.internalPeriodSizeInFrames : pDevice->capture.internalPeriodSizeInFrames;

    pRange->minSizeInFrames       = size;
    pRange->maxSizeInFrames       = size;
    pRange->preferredSizeInFrames = size;
    pRange->currentSizeInFrames   = size;
    pRange->granularity           = 0;
}


/**************************************************************************************************************

Queries

**************************************************************************************************************/
MA_API ma_device_ext_source ma_device_ext_get_source(ma_device* pDevice, ma_device_ext_feature feature)
{
    if (!ma_device_ext__is_valid(pDevice)) {
        return ma_device_ext_source_none;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (ma_device_ext__is_asio(pDevice)) {
        if (feature == ma_device_ext_feature_dropouts) {
            return (ma_asio_device_has_capability(pDevice, ma_asio_capability_dropout_reporting)) ? ma_device_ext_source_backend : ma_device_ext_source_estimated;
        }

        return ma_device_ext_source_backend;
    }
#endif

    switch (feature)
    {
        case ma_device_ext_feature_channel_names:
        case ma_device_ext_feature_clock_sources:
        {
            return ma_device_ext_source_estimated;
        }

        case ma_device_ext_feature_dropouts:
        {
            ma_uint32 count;

            if (ma_device_ext__get_backend_dropout_count(pDevice, &count) == MA_SUCCESS) {
                return ma_device_ext_source_backend;
            }

        #if defined(MA_DEVICE_EXT_HAS_DROPOUT_HOOK)
            if (ma_device_ext__has_dropout_hook(pDevice)) {
                return ma_device_ext_source_backend;
            }
        #endif

            return ma_device_ext_source_estimated;
        }

        /* Whether the system answers depends on the device, so the way to know is to ask. */
        case ma_device_ext_feature_buffer_size_range:
        {
            ma_device_ext_buffer_size_range range;
            ma_device_ext_source source = ma_device_ext_source_none;

            ma_device_ext_get_buffer_size_range(pDevice, &range, &source);

            return source;
        }

        case ma_device_ext_feature_latency:
        {
            ma_device_ext_source source = ma_device_ext_source_none;

            ma_device_ext_get_latency(pDevice, NULL, NULL, &source);

            return source;
        }

        case ma_device_ext_feature_settings_window:
        {
        #if defined(_WIN32)
            if (ma_device_ext__uses_windows_sound_settings(pDevice)) {
                return ma_device_ext_source_backend;
            }
        #endif
            return ma_device_ext_source_none;
        }

        default: break;
    }

    return ma_device_ext_source_none;
}

MA_API ma_result ma_device_ext_get_channel_name(ma_device* pDevice, ma_device_type deviceType, ma_uint32 channelIndex, char* pName, size_t nameCap, ma_device_ext_source* pSource)
{
    ma_device_ext__set_source(pSource, ma_device_ext_source_none);

    if (pName != NULL && nameCap > 0) {
        pName[0] = '\0';
    }

    if (pName == NULL || nameCap == 0 || (deviceType != ma_device_type_playback && deviceType != ma_device_type_capture)) {
        return MA_INVALID_ARGS;
    }
    if (!ma_device_ext__is_valid(pDevice)) {
        return MA_INVALID_OPERATION;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (ma_device_ext__is_asio(pDevice)) {
        ma_result result = ma_asio_device_get_channel_name(pDevice, deviceType, channelIndex, pName, nameCap);
        if (result == MA_SUCCESS) {
            ma_device_ext__set_source(pSource, ma_device_ext_source_backend);
        }

        return result;
    }
#endif

    if (deviceType == ma_device_type_playback) {
        if (!ma_device_ext__has_playback(pDevice) || channelIndex >= pDevice->playback.internalChannels) {
            return MA_INVALID_ARGS;
        }

        ma_device_ext__format_name(pName, nameCap, "Output ", channelIndex + 1);
    } else {
        if (!ma_device_ext__has_capture(pDevice) || channelIndex >= pDevice->capture.internalChannels) {
            return MA_INVALID_ARGS;
        }

        ma_device_ext__format_name(pName, nameCap, "Input ", channelIndex + 1);
    }

    ma_device_ext__set_source(pSource, ma_device_ext_source_estimated);

    return MA_SUCCESS;
}

MA_API ma_result ma_device_ext_get_buffer_size_range(ma_device* pDevice, ma_device_ext_buffer_size_range* pRange, ma_device_ext_source* pSource)
{
    ma_device_ext__set_source(pSource, ma_device_ext_source_none);

    if (pRange == NULL) {
        return MA_INVALID_ARGS;
    }

    memset(pRange, 0, sizeof(*pRange));

    if (!ma_device_ext__is_valid(pDevice)) {
        return MA_INVALID_OPERATION;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (ma_device_ext__is_asio(pDevice)) {
        ma_asio_buffer_size_range range;
        ma_result result = ma_asio_device_get_buffer_size_range(pDevice, &range);
        if (result != MA_SUCCESS) {
            return result;
        }

        pRange->minSizeInFrames       = range.minSizeInFrames;
        pRange->maxSizeInFrames       = range.maxSizeInFrames;
        pRange->preferredSizeInFrames = range.preferredSizeInFrames;
        pRange->currentSizeInFrames   = (ma_device_ext__has_playback(pDevice)) ? pDevice->playback.internalPeriodSizeInFrames : pDevice->capture.internalPeriodSizeInFrames;
        pRange->granularity           = range.granularity;

        ma_device_ext__set_source(pSource, ma_device_ext_source_backend);

        return MA_SUCCESS;
    }
#endif

#if defined(MA_DEVICE_EXT_HAS_WASAPI)
    if (ma_device_ext__is_wasapi(pDevice) && ma_device_ext__get_buffer_size_range__wasapi(pDevice, pRange) == MA_SUCCESS) {
        ma_device_ext__set_source(pSource, ma_device_ext_source_backend);
        return MA_SUCCESS;
    }
#endif

    ma_device_ext__get_buffer_size_range__estimated(pDevice, pRange);
    ma_device_ext__set_source(pSource, ma_device_ext_source_estimated);

    return MA_SUCCESS;
}

MA_API ma_result ma_device_ext_get_latency(ma_device* pDevice, ma_uint32* pInputLatencyInFrames, ma_uint32* pOutputLatencyInFrames, ma_device_ext_source* pSource)
{
    ma_uint32 inputLatency  = 0;
    ma_uint32 outputLatency = 0;
    ma_device_ext_source source = ma_device_ext_source_none;
    ma_result result = MA_SUCCESS;

    if (!ma_device_ext__is_valid(pDevice)) {
        result = MA_INVALID_OPERATION;
    } else {
    #if defined(MA_DEVICE_EXT_ASIO)
        if (ma_device_ext__is_asio(pDevice)) {
            result = ma_asio_device_get_latency(pDevice, &inputLatency, &outputLatency);
            if (result == MA_SUCCESS) {
                source = ma_device_ext_source_backend;
            }
        } else
    #endif
        {
        #if defined(MA_DEVICE_EXT_HAS_WASAPI)
            if (ma_device_ext__is_wasapi(pDevice) && ma_device_ext__get_latency__wasapi(pDevice, &inputLatency, &outputLatency) == MA_SUCCESS) {
                source = ma_device_ext_source_backend;
            } else
        #endif
            {
                ma_device_ext__get_latency__estimated(pDevice, &inputLatency, &outputLatency);
                source = ma_device_ext_source_estimated;
            }
        }
    }

    if (result != MA_SUCCESS) {
        inputLatency  = 0;
        outputLatency = 0;
    }

    if (pInputLatencyInFrames != NULL) {
        *pInputLatencyInFrames = inputLatency;
    }
    if (pOutputLatencyInFrames != NULL) {
        *pOutputLatencyInFrames = outputLatency;
    }

    ma_device_ext__set_source(pSource, source);

    return result;
}

MA_API ma_result ma_device_ext_get_clock_sources(ma_device* pDevice, ma_device_ext_clock_source* pClockSources, ma_uint32 clockSourceCap, ma_uint32* pClockSourceCount, ma_device_ext_source* pSource)
{
    ma_device_ext__set_source(pSource, ma_device_ext_source_none);

    if (pClockSourceCount != NULL) {
        *pClockSourceCount = 0;
    }

    if (pClockSources == NULL && clockSourceCap > 0) {
        return MA_INVALID_ARGS;
    }
    if (!ma_device_ext__is_valid(pDevice)) {
        return MA_INVALID_OPERATION;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (ma_device_ext__is_asio(pDevice)) {
        ma_asio_clock_source sources[MA_ASIO_MAX_CLOCK_SOURCES];
        ma_uint32 count = 0;
        ma_uint32 i;
        ma_result result;

        result = ma_asio_device_get_clock_sources(pDevice, sources, MA_ASIO_MAX_CLOCK_SOURCES, &count);
        if (result != MA_SUCCESS) {
            return result;
        }

        for (i = 0; i < count && i < clockSourceCap && i < MA_ASIO_MAX_CLOCK_SOURCES; i += 1) {
            pClockSources[i].index     = sources[i].index;
            pClockSources[i].isCurrent = sources[i].isCurrent;
            ma_device_ext__copy_string(pClockSources[i].name, sizeof(pClockSources[i].name), sources[i].name);
        }

        if (pClockSourceCount != NULL) {
            *pClockSourceCount = count;
        }

        ma_device_ext__set_source(pSource, ma_device_ext_source_backend);

        return MA_SUCCESS;
    }
#endif

    if (clockSourceCap > 0) {
        pClockSources[0].index     = 0;
        pClockSources[0].isCurrent = MA_TRUE;
        ma_device_ext__copy_string(pClockSources[0].name, sizeof(pClockSources[0].name), "Internal");
    }

    if (pClockSourceCount != NULL) {
        *pClockSourceCount = 1;
    }

    ma_device_ext__set_source(pSource, ma_device_ext_source_estimated);

    return MA_SUCCESS;
}

MA_API ma_result ma_device_ext_set_clock_source(ma_device* pDevice, ma_uint32 clockSourceIndex)
{
    if (!ma_device_ext__is_valid(pDevice)) {
        return MA_INVALID_OPERATION;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (ma_device_ext__is_asio(pDevice)) {
        return ma_asio_device_set_clock_source(pDevice, clockSourceIndex);
    }
#endif

    /* The single stand-in source is always selected. */
    return (clockSourceIndex == 0) ? MA_SUCCESS : MA_INVALID_ARGS;
}

MA_API ma_result ma_device_ext_show_settings(ma_device* pDevice)
{
    if (!ma_device_ext__is_valid(pDevice)) {
        return MA_INVALID_OPERATION;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (ma_device_ext__is_asio(pDevice)) {
        return ma_asio_device_show_control_panel(pDevice);
    }
#endif

#if defined(_WIN32)
    if (ma_device_ext__uses_windows_sound_settings(pDevice)) {
        return ma_device_ext__show_windows_sound_settings();
    }
#endif

    return MA_NOT_IMPLEMENTED;
}


/**************************************************************************************************************

Monitor

miniaudio's callbacks carry the device but nothing which could lead back to the monitor, the user data of
the device belonging to the application. Monitors are therefore kept in a small table and looked up by
device. The table is only written when a monitor is attached or detached, which happens while its device
is stopped; the lock is there for the other devices, which may be running.

**************************************************************************************************************/
static ma_device_ext_monitor* g_maDeviceExtMonitors[MA_DEVICE_EXT_MAX_MONITORS];
static ma_spinlock g_maDeviceExtMonitorLock;

static ma_device_ext_monitor* ma_device_ext__find_monitor(const ma_device* pDevice)
{
    ma_device_ext_monitor* pMonitor = NULL;
    ma_uint32 i;

    ma_spinlock_lock(&g_maDeviceExtMonitorLock);
    {
        for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS; i += 1) {
            if (g_maDeviceExtMonitors[i] != NULL && g_maDeviceExtMonitors[i]->pDevice == pDevice) {
                pMonitor = g_maDeviceExtMonitors[i];
                break;
            }
        }
    }
    ma_spinlock_unlock(&g_maDeviceExtMonitorLock);

    return pMonitor;
}

static void ma_device_ext__fire_event(ma_device_ext_monitor* pMonitor, ma_device_ext_event_type type)
{
    ma_device_ext_event_proc onEvent = pMonitor->onEvent;

    if (onEvent != NULL) {
        onEvent(pMonitor->pDevice, type, pMonitor->pUserData);
    }
}

/*
How long two callbacks have to be apart for it to be counted as a dropout: twice the time the whole device
buffer lasts, for the direction which has the least.

Once would be enough if every system drained its buffer steadily and miniaudio always knew the buffer's
real size. Neither holds everywhere. Measured on the Android emulator, whose audio is taken in bursts:
gaps slightly longer than the buffer are routine there, while Android's own counter stays at zero. A count
which goes up when nothing was heard is worse than one which misses a short dropout, hence the margin.
*/
static double ma_device_ext__calculate_threshold(const ma_device* pDevice)
{
    double threshold = 0;

    if (ma_device_ext__has_playback(pDevice) && pDevice->playback.internalSampleRate > 0) {
        threshold = (double)ma_device_ext__buffer_size_in_frames(pDevice->playback.internalPeriodSizeInFrames, pDevice->playback.internalPeriods) / pDevice->playback.internalSampleRate;
    }

    if (ma_device_ext__has_capture(pDevice) && pDevice->capture.internalSampleRate > 0) {
        double thresholdCapture = (double)ma_device_ext__buffer_size_in_frames(pDevice->capture.internalPeriodSizeInFrames, pDevice->capture.internalPeriods) / pDevice->capture.internalSampleRate;
        if (threshold == 0 || thresholdCapture < threshold) {
            threshold = thresholdCapture;
        }
    }

    if (threshold == 0) {
        return 0;   /* Nothing is known about the buffer. Nothing is counted. */
    }

    return (threshold * 2) + 0.001;
}

static void ma_device_ext__on_data(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount)
{
    ma_device_ext_monitor* pMonitor = ma_device_ext__find_monitor(pDevice);
    double now;

    if (pMonitor == NULL) {
        return;
    }

    now = ma_device_ext__now();

    if (pMonitor->needsResync) {
        /* First callback after a start, or after the device underneath changed: there is nothing to compare against yet. */
        pMonitor->needsResync        = MA_FALSE;
        pMonitor->thresholdInSeconds = ma_device_ext__calculate_threshold(pDevice);
    } else if (pMonitor->thresholdInSeconds > 0 && (now - pMonitor->lastCallbackTime) > pMonitor->thresholdInSeconds) {
        pMonitor->timingDropoutCount += 1;

        if (!pMonitor->usesBackendCounter) {
            pMonitor->dropoutCount += 1;
            ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_dropout);
        }
    }

    pMonitor->lastCallbackTime = now;

    /* Where the system keeps count, its count is the one which is reported. */
    if (pMonitor->usesBackendCounter) {
        ma_uint32 backendCount;

        if (ma_device_ext__get_backend_dropout_count(pDevice, &backendCount) == MA_SUCCESS) {
            if (backendCount > pMonitor->lastBackendCount) {
                pMonitor->dropoutCount += (backendCount - pMonitor->lastBackendCount);
                ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_dropout);
            }

            pMonitor->lastBackendCount = backendCount;  /* Also covers the counter starting over when the system replaces the stream. */
        }
    }

    if (pMonitor->onDataOriginal != NULL) {
        pMonitor->onDataOriginal(pDevice, pOutput, pInput, frameCount);
    }
}

static void ma_device_ext__on_notification(const ma_device_notification* pNotification)
{
    ma_device_ext_monitor* pMonitor = ma_device_ext__find_monitor(pNotification->pDevice);

    if (pMonitor == NULL) {
        return;
    }

    /* Each of these is followed by a gap in the callbacks which is not a dropout. */
    pMonitor->needsResync = MA_TRUE;

    /* With ASIO the backend reports the restart itself, with more detail. */
    if (pNotification->type == ma_device_notification_type_rerouted && !pMonitor->isASIO) {
        ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_settings_changed);
    }

    if (pMonitor->onNotificationOriginal != NULL) {
        pMonitor->onNotificationOriginal(pNotification);
    }
}

#if defined(MA_DEVICE_EXT_HAS_DROPOUT_HOOK)
/* PulseAudio calls this from the thread which runs the data callback, JACK from a thread of its own. */
static void ma_device_ext__on_backend_dropout(ma_device_ext_monitor* pMonitor)
{
    /*
    Only while audio is flowing. A stream which is being stopped is left to run dry on purpose, and JACK
    reports the dropouts of the whole server, whether or not this device is playing.
    */
    if (pMonitor == NULL || pMonitor->pDevice == NULL || pMonitor->needsResync || ma_device_get_state(pMonitor->pDevice) != ma_device_state_started) {
        return;
    }

    pMonitor->dropoutCount += 1;
    ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_dropout);
}
#endif

#if defined(MA_DEVICE_EXT_ASIO)
static void ma_device_ext__on_asio_event(ma_device* pDevice, ma_asio_event_type type, void* pUserData)
{
    ma_device_ext_monitor* pMonitor = (ma_device_ext_monitor*)pUserData;

    (void)pDevice;

    switch (type)
    {
        case ma_asio_event_type_dropout:
        {
            /* When dropouts are being estimated the driver is one which does not report them. Should it do so anyway, they are not counted twice. */
            if (!pMonitor->isWatchingCallbacks) {
                ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_dropout);
            }
        } break;

        case ma_asio_event_type_latency_changed: ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_latency_changed);  break;
        case ma_asio_event_type_resync:          ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_resync);           break;
        case ma_asio_event_type_restarted:       ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_settings_changed); break;
        case ma_asio_event_type_lost:            ma_device_ext__fire_event(pMonitor, ma_device_ext_event_type_lost);             break;
        default: break; /* A reset request is followed by "restarted" or "lost", which are what matter to an application. */
    }
}
#endif

MA_API ma_result ma_device_ext_monitor_init(ma_device* pDevice, ma_device_ext_event_proc onEvent, void* pUserData, ma_device_ext_monitor* pMonitor)
{
    ma_result result = MA_OUT_OF_RANGE;
    ma_uint32 i;

    if (pMonitor == NULL) {
        return MA_INVALID_ARGS;
    }

    memset(pMonitor, 0, sizeof(*pMonitor));

    if (!ma_device_ext__is_valid(pDevice)) {
        return MA_INVALID_ARGS;
    }

    pMonitor->pDevice                = pDevice;
    pMonitor->onEvent                = onEvent;
    pMonitor->pUserData              = pUserData;
    pMonitor->onDataOriginal         = pDevice->onData;
    pMonitor->onNotificationOriginal = pDevice->onNotification;
    pMonitor->isASIO                 = ma_device_ext__is_asio(pDevice);
    pMonitor->usesBackendCounter     = ma_device_ext__get_backend_dropout_count(pDevice, &pMonitor->lastBackendCount) == MA_SUCCESS;
    pMonitor->isWatchingCallbacks    = !(pMonitor->isASIO && ma_device_ext_get_source(pDevice, ma_device_ext_feature_dropouts) == ma_device_ext_source_backend);
    pMonitor->needsResync            = MA_TRUE;

    ma_spinlock_lock(&g_maDeviceExtMonitorLock);
    {
        for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS; i += 1) {
            if (g_maDeviceExtMonitors[i] != NULL && g_maDeviceExtMonitors[i]->pDevice == pDevice) {
                result = MA_BUSY;
                break;
            }
        }

        if (result != MA_BUSY) {
            for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS; i += 1) {
                if (g_maDeviceExtMonitors[i] == NULL) {
                    g_maDeviceExtMonitors[i] = pMonitor;
                    result = MA_SUCCESS;
                    break;
                }
            }
        }
    }
    ma_spinlock_unlock(&g_maDeviceExtMonitorLock);

    if (result != MA_SUCCESS) {
        memset(pMonitor, 0, sizeof(*pMonitor));
        return result;
    }

#if defined(MA_DEVICE_EXT_HAS_DROPOUT_HOOK)
    /* Where the system reports dropouts, its reports are what is counted. Should it refuse, they are estimated. */
    if (ma_device_ext__set_dropout_hook(pDevice, pMonitor)) {
        pMonitor->hasDropoutHook     = MA_TRUE;
        pMonitor->usesBackendCounter = MA_TRUE;
    }
#endif

    if (pMonitor->isWatchingCallbacks) {
        pDevice->onData = ma_device_ext__on_data;
    }

    pDevice->onNotification = ma_device_ext__on_notification;

#if defined(MA_DEVICE_EXT_ASIO)
    if (pMonitor->isASIO) {
        ma_asio_device_set_event_callback(pDevice, ma_device_ext__on_asio_event, pMonitor);
    }
#endif

    return MA_SUCCESS;
}

MA_API void ma_device_ext_monitor_uninit(ma_device_ext_monitor* pMonitor)
{
    ma_device* pDevice;
    ma_uint32 i;

    if (pMonitor == NULL || pMonitor->pDevice == NULL) {
        return;
    }

    pDevice = pMonitor->pDevice;

#if defined(MA_DEVICE_EXT_ASIO)
    if (pMonitor->isASIO) {
        ma_asio_device_set_event_callback(pDevice, NULL, NULL);
    }
#endif

#if defined(MA_DEVICE_EXT_HAS_DROPOUT_HOOK)
    if (pMonitor->hasDropoutHook) {
        ma_device_ext__set_dropout_hook(pDevice, NULL);
    }
#endif

    /* Only what is still ours is put back. */
    if (pDevice->onData == ma_device_ext__on_data) {
        pDevice->onData = pMonitor->onDataOriginal;
    }
    if (pDevice->onNotification == ma_device_ext__on_notification) {
        pDevice->onNotification = pMonitor->onNotificationOriginal;
    }

    ma_spinlock_lock(&g_maDeviceExtMonitorLock);
    {
        for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS; i += 1) {
            if (g_maDeviceExtMonitors[i] == pMonitor) {
                g_maDeviceExtMonitors[i] = NULL;
            }
        }
    }
    ma_spinlock_unlock(&g_maDeviceExtMonitorLock);

    pMonitor->pDevice = NULL;
}

MA_API ma_uint32 ma_device_ext_monitor_get_dropout_count(ma_device_ext_monitor* pMonitor)
{
    if (pMonitor == NULL || pMonitor->pDevice == NULL) {
        return 0;
    }

#if defined(MA_DEVICE_EXT_ASIO)
    if (pMonitor->isASIO && !pMonitor->isWatchingCallbacks) {
        return ma_asio_device_get_dropout_count(pMonitor->pDevice);
    }
#endif

    return pMonitor->dropoutCount;
}

#endif  /* MA_NO_DEVICE_IO */
#endif  /* miniaudio_device_ext_c */
