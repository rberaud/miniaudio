/*
ASIO backend for miniaudio. See miniaudio_asio.h for documentation.

This file must be compiled as C++, with the `common` folder of the Steinberg ASIO SDK in the include path.
It only depends on the public API of miniaudio.h. The coding style follows the rest of miniaudio as far as
C++ allows. Only the "Backend Callbacks" section and ma_asio_context_init() depend on the custom backend
interface of this version of miniaudio, which keeps a port to a future backend interface contained.

License
-------
Same terms as miniaudio: public domain (Unlicense) or MIT No Attribution, whichever you prefer. See the
LICENSE file at the root of the repository.
This covers this file only. The Steinberg ASIO SDK it is compiled against has its own license, which
applies to anything built with it: see the README in extras/backends/asio.
*/
#ifndef miniaudio_asio_cpp
#define miniaudio_asio_cpp

#include "miniaudio_asio.h"

#ifndef MA_NO_DEVICE_IO

#if defined(_WIN32)
    #define MA_SUPPORT_ASIO
#endif

#if defined(MA_SUPPORT_ASIO) && !defined(MA_NO_ASIO) && (!defined(MA_ENABLE_ONLY_SPECIFIC_BACKENDS) || defined(MA_ENABLE_ASIO))
    #define MA_HAS_ASIO
#endif

#if defined(MA_HAS_ASIO)
#ifndef __cplusplus
    #error "miniaudio_asio.cpp must be compiled as C++ because the ASIO driver interface is a C++ COM interface."
#endif

#if defined(__has_include)
    #if !__has_include("iasiodrv.h")
        #error "The Steinberg ASIO SDK was not found. Download it from https://www.steinberg.net/developers/ and add its 'common' folder to the include path, or define MA_NO_ASIO to build without ASIO."
    #endif
#endif

#include <windows.h>
#include <objbase.h>
#include <string.h>

#include "iasiodrv.h"   /* From the ASIO SDK. Also brings in asiosys.h and asio.h. */

#if defined(_MSC_VER)
    #pragma comment(lib, "ole32.lib")
    #pragma comment(lib, "advapi32.lib")
    #pragma comment(lib, "user32.lib")
#endif

#define MA_ASIO_REGISTRY_PATH       "SOFTWARE\\ASIO"
#define MA_ASIO_ERROR_MESSAGE_CAP   256     /* The SDK says 124 characters. Be generous in case a driver is not. */
#define MA_ASIO_DRIVER_NAME_CAP     256

/*****************************************************************************************************
Driver Thread

ASIO drivers are single-threaded COM objects: they can only be instantiated from a thread which is in a
single-threaded apartment, and they expect that thread to stay alive and to keep processing window
messages for as long as they exist. None of this can be assumed of the threads miniaudio calls a backend
from. In particular, ma_context_init() puts the calling thread in the multithreaded apartment, from which
instantiating an ASIO driver fails outright.

So every driver gets a thread of its own. The driver is created, configured, started, stopped and released
from that thread only. Other threads hand it work and wait for the result. The one exception is
outputReady(), which ASIO defines as being called from the driver's audio callback.

Work is handed over as window messages to a hidden window owned by the thread, rather than through events.
This matters for the driver's control panel: many drivers display it as a modal dialog, which means their
controlPanel() method does not return until the user closes the window. A modal dialog still dispatches
window messages though, so work keeps being processed while the panel is open, and a device can be stopped,
started or queried with the user still looking at the panel.
*****************************************************************************************************/
typedef void (* ma_asio_thread_proc)(void* pUserData);

#define MA_ASIO_WM_RUN  (WM_APP + 1)    /* wParam is a ma_asio_thread_proc, lParam its user data. */
#define MA_ASIO_WM_QUIT (WM_APP + 2)

typedef struct ma_asio_thread
{
    HANDLE hThread;
    DWORD threadID;
    HWND hWnd;              /* Message-only window. Receives the work to do. */
    HANDLE hReadyEvent;     /* Signalled once the thread is ready to receive work, or has failed to get there. */
} ma_asio_thread;

static LRESULT CALLBACK ma_asio_thread__window_proc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == MA_ASIO_WM_RUN) {
        ((ma_asio_thread_proc)wParam)((void*)lParam);
        return 1;
    }

    if (msg == MA_ASIO_WM_QUIT) {
        DestroyWindow(hWnd);    /* Discards any work which was posted and not yet processed. */
        PostQuitMessage(0);
        return 1;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static DWORD WINAPI ma_asio_thread__main(LPVOID pParam)
{
    ma_asio_thread* pThread = (ma_asio_thread*)pParam;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HWND hWnd;
    MSG msg;

    /* A predefined window class with our own window procedure, which saves registering a class. */
    hWnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    if (hWnd != NULL) {
        SetWindowLongPtrW(hWnd, GWLP_WNDPROC, (LONG_PTR)ma_asio_thread__window_proc);
    }

    pThread->hWnd = hWnd;
    SetEvent(pThread->hReadyEvent);

    if (hWnd != NULL) {
        /* Drivers rely on window messages being processed for their control panel and for their own housekeeping. */
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (SUCCEEDED(hr)) {
        CoUninitialize();
    }

    return 0;
}

static ma_result ma_asio_thread_init(ma_asio_thread* pThread)
{
    memset(pThread, 0, sizeof(*pThread));

    pThread->hReadyEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (pThread->hReadyEvent == NULL) {
        return MA_ERROR;
    }

    pThread->hThread = CreateThread(NULL, 0, ma_asio_thread__main, pThread, 0, &pThread->threadID);
    if (pThread->hThread == NULL) {
        CloseHandle(pThread->hReadyEvent);
        memset(pThread, 0, sizeof(*pThread));
        return MA_ERROR;
    }

    WaitForSingleObject(pThread->hReadyEvent, INFINITE);

    if (pThread->hWnd == NULL) {
        WaitForSingleObject(pThread->hThread, INFINITE);
        CloseHandle(pThread->hThread);
        CloseHandle(pThread->hReadyEvent);
        memset(pThread, 0, sizeof(*pThread));
        return MA_ERROR;
    }

    return MA_SUCCESS;
}

static void ma_asio_thread_uninit(ma_asio_thread* pThread)
{
    if (pThread->hThread == NULL) {
        return;
    }

    SendMessageW(pThread->hWnd, MA_ASIO_WM_QUIT, 0, 0);
    WaitForSingleObject(pThread->hThread, INFINITE);

    CloseHandle(pThread->hThread);
    CloseHandle(pThread->hReadyEvent);
    memset(pThread, 0, sizeof(*pThread));
}

/* Runs the given function on the driver thread and waits for it to return. */
static void ma_asio_thread_run(ma_asio_thread* pThread, ma_asio_thread_proc proc, void* pUserData)
{
    /* Already on the driver thread. This is the case when a driver calls back into the host from one of its own methods. */
    if (GetCurrentThreadId() == pThread->threadID) {
        proc(pUserData);
        return;
    }

    /* Returns without having run anything should the thread have died, so a caller can never be left hanging. */
    SendMessageW(pThread->hWnd, MA_ASIO_WM_RUN, (WPARAM)proc, (LPARAM)pUserData);
}

/* Queues the given function for the driver thread and returns immediately. The user data must outlive the thread. */
static ma_bool32 ma_asio_thread_post(ma_asio_thread* pThread, ma_asio_thread_proc proc, void* pUserData)
{
    return PostMessageW(pThread->hWnd, MA_ASIO_WM_RUN, (WPARAM)proc, (LPARAM)pUserData) != 0;
}


typedef struct ma_asio_device_state
{
    ma_device* pDevice;
    IASIO* pDriver;
    char driverID[256];
    ma_asio_thread thread;              /* Every call into the driver goes through this thread. */
    ma_bool32 areBuffersCreated;
    ma_bool32 isOutputReadySupported;
    volatile LONG isStarted;
    volatile LONG isResetRequested;
    volatile LONG isControlPanelOpen;   /* Set while the driver is inside controlPanel(), which for a modal panel is until the user closes it. */
    volatile LONG isConfiguring;        /* Set while the driver is being opened and set up. Requests the driver makes in response to our own calls are ignored. */
    volatile LONG isRestartQueued;
    ma_bool32 isRestarting;             /* Opening again after a reset request, as opposed to opening for the first time. */
    ma_bool32 isBufferSizeFromDriver;   /* The user picked a buffer size in the driver's panel after the device was opened. It wins over what the application asked for. */
    long preferredSizeAtOpen;
    volatile LONG isRestartDeferred;    /* A restart was asked for while a modal control panel was open. It runs when the panel closes. */
    volatile LONG isAutomaticRestartDisabled;
    volatile LONG wantsStarted;         /* What the application asked for, as opposed to isStarted which is what the driver is doing. */
    volatile LONG dropoutCount;
    ma_asio_event_proc onEvent;
    void* pEventUserData;

    /* What the device was opened with, which is what a restart applies again. */
    ma_device_type deviceType;
    ma_performance_profile performanceProfile;
    ma_device_descriptor requestedDescriptorPlayback;
    ma_device_descriptor requestedDescriptorCapture;
    ma_device_id requestedDeviceID;     /* The driver which was actually opened, so that a default device stays on the same driver. */
    ma_uint32 bufferSizeInFrames;
    ma_uint32 channelsCapture;
    ma_uint32 channelsPlayback;
    ASIOSampleType sampleTypeCapture;
    ASIOSampleType sampleTypePlayback;
    ma_format formatCapture;
    ma_format formatPlayback;
    ASIOBufferInfo* pBufferInfos;       /* Capture channels first, followed by playback channels. */
    void* pIntermediaryBufferCapture;   /* Interleaved, in formatCapture. */
    void* pIntermediaryBufferPlayback;  /* Interleaved, in formatPlayback. */
    ASIOCallbacks callbacks;
} ma_asio_device_state;

/*
ASIO callbacks do not carry a user data pointer, so there is no way of knowing which device a callback is
for other than by giving each device its own set of callback functions. This is what the slots are for.
*/
static ma_spinlock g_maAsioLock = 0;
static ma_asio_device_state* g_maAsioSlots[MA_ASIO_MAX_DEVICES];
static ma_asio_driver_loader g_maAsioLoader;
static ma_bool32 g_maAsioHasCustomLoader = MA_FALSE;

/* Copies a string, truncating it if it does not fit. The destination is always null terminated. */
static void ma_asio_string_copy(char* pDst, size_t dstCap, const char* pSrc)
{
    size_t i;

    if (pDst == NULL || dstCap == 0) {
        return;
    }

    for (i = 0; i + 1 < dstCap && pSrc != NULL && pSrc[i] != '\0'; i += 1) {
        pDst[i] = pSrc[i];
    }

    pDst[i] = '\0';
}


/*****************************************************************************************************
Default Driver Loader (Registry + COM)
*****************************************************************************************************/
static ma_bool32 ma_asio_registry_read_string(HKEY hKey, const char* pValueName, char* pDst, size_t dstCap)
{
    DWORD type = 0;
    DWORD sizeInBytes = (DWORD)dstCap - 1;

    pDst[0] = '\0';

    if (RegQueryValueExA(hKey, pValueName, NULL, &type, (LPBYTE)pDst, &sizeInBytes) != ERROR_SUCCESS || type != REG_SZ) {
        pDst[0] = '\0';
        return MA_FALSE;
    }

    pDst[sizeInBytes] = '\0';   /* The registry does not guarantee null termination. */

    return pDst[0] != '\0';
}

/* Retrieves the Nth valid driver from the registry. Entries without a CLSID are not counted. */
static ma_result ma_asio_registry_get_driver(ma_uint32 driverIndex, char* pName, size_t nameCap, char* pID, size_t idCap)
{
    HKEY hKeyASIO;
    DWORD iSubKey;
    ma_uint32 validCount = 0;
    ma_result result = MA_NO_DEVICE;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, MA_ASIO_REGISTRY_PATH, 0, KEY_READ, &hKeyASIO) != ERROR_SUCCESS) {
        return MA_NO_DEVICE;
    }

    for (iSubKey = 0; ; iSubKey += 1) {
        char subKeyName[MA_ASIO_DRIVER_NAME_CAP];
        char clsid[64];
        char description[MA_ASIO_DRIVER_NAME_CAP];
        DWORD subKeyNameLen = (DWORD)sizeof(subKeyName);
        HKEY hKeyDriver;
        ma_bool32 hasCLSID;

        if (RegEnumKeyExA(hKeyASIO, iSubKey, subKeyName, &subKeyNameLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }

        if (RegOpenKeyExA(hKeyASIO, subKeyName, 0, KEY_READ, &hKeyDriver) != ERROR_SUCCESS) {
            continue;
        }

        hasCLSID = ma_asio_registry_read_string(hKeyDriver, "CLSID", clsid, sizeof(clsid));
        ma_asio_registry_read_string(hKeyDriver, "Description", description, sizeof(description));
        RegCloseKey(hKeyDriver);

        if (!hasCLSID) {
            continue;
        }

        if (validCount == driverIndex) {
            if (pName != NULL) {
                ma_asio_string_copy(pName, nameCap, (description[0] != '\0') ? description : subKeyName);
            }
            if (pID != NULL) {
                ma_asio_string_copy(pID, idCap, clsid);
            }

            result = MA_SUCCESS;
            break;
        }

        validCount += 1;
    }

    RegCloseKey(hKeyASIO);

    return result;
}

static ma_uint32 ma_asio_default_loader__get_driver_count(void* pUserData)
{
    ma_uint32 count = 0;

    (void)pUserData;

    while (ma_asio_registry_get_driver(count, NULL, 0, NULL, 0) == MA_SUCCESS) {
        count += 1;
    }

    return count;
}

static ma_result ma_asio_default_loader__get_driver_info(void* pUserData, ma_uint32 driverIndex, char* pName, size_t nameCap, char* pID, size_t idCap)
{
    (void)pUserData;

    return ma_asio_registry_get_driver(driverIndex, pName, nameCap, pID, idCap);
}

static ma_result ma_asio_default_loader__create_driver(void* pUserData, const char* pID, void** ppDriver)
{
    WCHAR idW[64];
    CLSID clsid;
    HRESULT hr;

    (void)pUserData;

    *ppDriver = NULL;

    if (MultiByteToWideChar(CP_ACP, 0, pID, -1, idW, (int)(sizeof(idW) / sizeof(idW[0]))) == 0) {
        return MA_INVALID_ARGS;
    }

    if (FAILED(CLSIDFromString(idW, &clsid))) {
        return MA_INVALID_ARGS;
    }

    /* ASIO drivers are unusual COM objects in that the interface ID is the same as the class ID. */
    hr = CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, clsid, ppDriver);
    if (FAILED(hr) || *ppDriver == NULL) {
        *ppDriver = NULL;
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    return MA_SUCCESS;
}

static ma_asio_driver_loader ma_asio_get_loader(void)
{
    ma_asio_driver_loader loader;

    ma_spinlock_lock(&g_maAsioLock);
    {
        if (g_maAsioHasCustomLoader) {
            loader = g_maAsioLoader;
        } else {
            loader.onGetDriverCount = ma_asio_default_loader__get_driver_count;
            loader.onGetDriverInfo  = ma_asio_default_loader__get_driver_info;
            loader.onCreateDriver   = ma_asio_default_loader__create_driver;
            loader.pUserData        = NULL;
        }
    }
    ma_spinlock_unlock(&g_maAsioLock);

    return loader;
}


/*****************************************************************************************************
Slots
*****************************************************************************************************/
static ma_asio_device_state* ma_asio_find_state_by_device(const ma_device* pDevice)
{
    ma_asio_device_state* pState = NULL;
    int iSlot;

    if (pDevice == NULL) {
        return NULL;
    }

    ma_spinlock_lock(&g_maAsioLock);
    {
        for (iSlot = 0; iSlot < MA_ASIO_MAX_DEVICES; iSlot += 1) {
            if (g_maAsioSlots[iSlot] != NULL && g_maAsioSlots[iSlot]->pDevice == pDevice) {
                pState = g_maAsioSlots[iSlot];
                break;
            }
        }
    }
    ma_spinlock_unlock(&g_maAsioLock);

    return pState;
}

static ma_asio_device_state* ma_asio_find_state_by_driver_id(const char* pID)
{
    ma_asio_device_state* pState = NULL;
    int iSlot;

    ma_spinlock_lock(&g_maAsioLock);
    {
        for (iSlot = 0; iSlot < MA_ASIO_MAX_DEVICES; iSlot += 1) {
            if (g_maAsioSlots[iSlot] != NULL && strcmp(g_maAsioSlots[iSlot]->driverID, pID) == 0) {
                pState = g_maAsioSlots[iSlot];
                break;
            }
        }
    }
    ma_spinlock_unlock(&g_maAsioLock);

    return pState;
}

static int ma_asio_acquire_slot(ma_asio_device_state* pState)
{
    int iAcquiredSlot = -1;
    int iSlot;

    ma_spinlock_lock(&g_maAsioLock);
    {
        /* A device which is being restarted already has one. */
        for (iSlot = 0; iSlot < MA_ASIO_MAX_DEVICES; iSlot += 1) {
            if (g_maAsioSlots[iSlot] == pState) {
                iAcquiredSlot = iSlot;
                break;
            }
        }

        for (iSlot = 0; iSlot < MA_ASIO_MAX_DEVICES && iAcquiredSlot < 0; iSlot += 1) {
            if (g_maAsioSlots[iSlot] == NULL) {
                g_maAsioSlots[iSlot] = pState;
                iAcquiredSlot = iSlot;
            }
        }
    }
    ma_spinlock_unlock(&g_maAsioLock);

    return iAcquiredSlot;
}

static void ma_asio_release_slot(ma_asio_device_state* pState)
{
    int iSlot;

    ma_spinlock_lock(&g_maAsioLock);
    {
        for (iSlot = 0; iSlot < MA_ASIO_MAX_DEVICES; iSlot += 1) {
            if (g_maAsioSlots[iSlot] == pState) {
                g_maAsioSlots[iSlot] = NULL;
            }
        }
    }
    ma_spinlock_unlock(&g_maAsioLock);
}


/*****************************************************************************************************
Sample Formats

ASIO delivers one buffer per channel, each in the driver's native sample type. miniaudio wants a single
interleaved buffer in one of its own formats. The functions below convert between the two. Only little
endian sample types are supported since this backend only runs on Windows.
*****************************************************************************************************/
static ma_format ma_asio_format_from_sample_type(ASIOSampleType sampleType)
{
    switch (sampleType)
    {
        case ASIOSTInt16LSB:   return ma_format_s16;
        case ASIOSTInt24LSB:   return ma_format_s24;
        case ASIOSTInt32LSB:   return ma_format_s32;
        case ASIOSTFloat32LSB: return ma_format_f32;
        case ASIOSTFloat64LSB: return ma_format_f32;    /* Converted. miniaudio has no 64-bit float format. */
        case ASIOSTInt32LSB16: return ma_format_s32;    /* Shifted. */
        case ASIOSTInt32LSB18: return ma_format_s32;
        case ASIOSTInt32LSB20: return ma_format_s32;
        case ASIOSTInt32LSB24: return ma_format_s32;
        default:               return ma_format_unknown;
    }
}

/* For the 32-bit types which only carry 16, 18, 20 or 24 significant bits in their low bits. */
static int ma_asio_get_sample_type_shift(ASIOSampleType sampleType)
{
    switch (sampleType)
    {
        case ASIOSTInt32LSB16: return 16;
        case ASIOSTInt32LSB18: return 14;
        case ASIOSTInt32LSB20: return 12;
        case ASIOSTInt32LSB24: return 8;
        default:               return 0;
    }
}

/* Copies one ASIO channel buffer into one channel of an interleaved miniaudio buffer. */
static void ma_asio_read_channel(void* pInterleaved, ma_uint32 channelIndex, ma_uint32 channelCount, const void* pChannelBuffer, ASIOSampleType sampleType, ma_uint32 frameCount)
{
    ma_uint32 iFrame;

    switch (sampleType)
    {
        case ASIOSTInt16LSB:
        {
            ma_int16* pDst = (ma_int16*)pInterleaved + channelIndex;
            const ma_int16* pSrc = (const ma_int16*)pChannelBuffer;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame * channelCount] = pSrc[iFrame];
            }
        } break;

        case ASIOSTInt24LSB:
        {
            ma_uint8* pDst = (ma_uint8*)pInterleaved + (channelIndex * 3);
            const ma_uint8* pSrc = (const ma_uint8*)pChannelBuffer;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[0] = pSrc[0];
                pDst[1] = pSrc[1];
                pDst[2] = pSrc[2];
                pDst += channelCount * 3;
                pSrc += 3;
            }
        } break;

        case ASIOSTInt32LSB:
        {
            ma_int32* pDst = (ma_int32*)pInterleaved + channelIndex;
            const ma_int32* pSrc = (const ma_int32*)pChannelBuffer;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame * channelCount] = pSrc[iFrame];
            }
        } break;

        case ASIOSTFloat32LSB:
        {
            float* pDst = (float*)pInterleaved + channelIndex;
            const float* pSrc = (const float*)pChannelBuffer;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame * channelCount] = pSrc[iFrame];
            }
        } break;

        case ASIOSTFloat64LSB:
        {
            float* pDst = (float*)pInterleaved + channelIndex;
            const double* pSrc = (const double*)pChannelBuffer;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame * channelCount] = (float)pSrc[iFrame];
            }
        } break;

        case ASIOSTInt32LSB16:
        case ASIOSTInt32LSB18:
        case ASIOSTInt32LSB20:
        case ASIOSTInt32LSB24:
        {
            int shift = ma_asio_get_sample_type_shift(sampleType);
            ma_int32* pDst = (ma_int32*)pInterleaved + channelIndex;
            const ma_uint32* pSrc = (const ma_uint32*)pChannelBuffer;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame * channelCount] = (ma_int32)(pSrc[iFrame] << shift);
            }
        } break;

        default: break; /* Unsupported types are rejected at device initialization time. */
    }
}

/* Copies one channel of an interleaved miniaudio buffer into one ASIO channel buffer. */
static void ma_asio_write_channel(void* pChannelBuffer, const void* pInterleaved, ma_uint32 channelIndex, ma_uint32 channelCount, ASIOSampleType sampleType, ma_uint32 frameCount)
{
    ma_uint32 iFrame;

    switch (sampleType)
    {
        case ASIOSTInt16LSB:
        {
            ma_int16* pDst = (ma_int16*)pChannelBuffer;
            const ma_int16* pSrc = (const ma_int16*)pInterleaved + channelIndex;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame] = pSrc[iFrame * channelCount];
            }
        } break;

        case ASIOSTInt24LSB:
        {
            ma_uint8* pDst = (ma_uint8*)pChannelBuffer;
            const ma_uint8* pSrc = (const ma_uint8*)pInterleaved + (channelIndex * 3);
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[0] = pSrc[0];
                pDst[1] = pSrc[1];
                pDst[2] = pSrc[2];
                pDst += 3;
                pSrc += channelCount * 3;
            }
        } break;

        case ASIOSTInt32LSB:
        {
            ma_int32* pDst = (ma_int32*)pChannelBuffer;
            const ma_int32* pSrc = (const ma_int32*)pInterleaved + channelIndex;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame] = pSrc[iFrame * channelCount];
            }
        } break;

        case ASIOSTFloat32LSB:
        {
            float* pDst = (float*)pChannelBuffer;
            const float* pSrc = (const float*)pInterleaved + channelIndex;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame] = pSrc[iFrame * channelCount];
            }
        } break;

        case ASIOSTFloat64LSB:
        {
            double* pDst = (double*)pChannelBuffer;
            const float* pSrc = (const float*)pInterleaved + channelIndex;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame] = (double)pSrc[iFrame * channelCount];
            }
        } break;

        case ASIOSTInt32LSB16:
        case ASIOSTInt32LSB18:
        case ASIOSTInt32LSB20:
        case ASIOSTInt32LSB24:
        {
            int shift = ma_asio_get_sample_type_shift(sampleType);
            ma_int32* pDst = (ma_int32*)pChannelBuffer;
            const ma_int32* pSrc = (const ma_int32*)pInterleaved + channelIndex;
            for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
                pDst[iFrame] = pSrc[iFrame * channelCount] >> shift;
            }
        } break;

        default: break; /* Unsupported types are rejected at device initialization time. */
    }
}

static size_t ma_asio_get_bytes_per_sample(ASIOSampleType sampleType)
{
    switch (sampleType)
    {
        case ASIOSTInt16LSB:   return 2;
        case ASIOSTInt24LSB:   return 3;
        case ASIOSTFloat64LSB: return 8;
        default:               return 4;
    }
}


/*****************************************************************************************************
Driver Helpers
*****************************************************************************************************/
static ma_uint32 ma_asio_choose_buffer_size(ma_uint32 desiredSize, long minSize, long maxSize, long preferredSize, long granularity)
{
    if (minSize <= 0 || maxSize < minSize) {
        return (ma_uint32)((preferredSize > 0) ? preferredSize : 0);
    }

    /* No explicit request, or the driver only supports a single size. Go with what the driver prefers. */
    if (desiredSize == 0 || granularity == 0 || minSize == maxSize) {
        if (preferredSize >= minSize && preferredSize <= maxSize) {
            return (ma_uint32)preferredSize;
        } else {
            return (ma_uint32)minSize;
        }
    }

    if (desiredSize <= (ma_uint32)minSize) {
        return (ma_uint32)minSize;
    }
    if (desiredSize >= (ma_uint32)maxSize) {
        return (ma_uint32)maxSize;
    }

    if (granularity < 0) {
        /* Powers of two, starting from the minimum size. Pick the closest. */
        ma_uint32 candidate = (ma_uint32)minSize;
        ma_uint32 best = candidate;

        while (candidate <= (ma_uint32)maxSize) {
            ma_uint32 distanceBest      = (best      > desiredSize) ? (best      - desiredSize) : (desiredSize - best);
            ma_uint32 distanceCandidate = (candidate > desiredSize) ? (candidate - desiredSize) : (desiredSize - candidate);
            if (distanceCandidate < distanceBest) {
                best = candidate;
            }

            candidate *= 2;
        }

        return best;
    } else {
        ma_uint32 steps = (desiredSize - (ma_uint32)minSize + ((ma_uint32)granularity / 2)) / (ma_uint32)granularity;
        ma_uint32 size  = (ma_uint32)minSize + (steps * (ma_uint32)granularity);

        if (size > (ma_uint32)maxSize) {
            size -= (ma_uint32)granularity;
        }

        return size;
    }
}

static void ma_asio_get_driver_error_message(IASIO* pDriver, char* pMessage, size_t messageCap)
{
    char message[MA_ASIO_ERROR_MESSAGE_CAP];

    memset(message, 0, sizeof(message));
    pDriver->getErrorMessage(message);
    message[sizeof(message) - 1] = '\0';

    ma_asio_string_copy(pMessage, messageCap, message);
}

/* Instantiates and initializes the driver with the given ID. The driver must not already be open. */
static ma_result ma_asio_open_driver(ma_log* pLog, const ma_asio_driver_loader* pLoader, const char* pID, IASIO** ppDriver)
{
    ma_result result;
    void* pDriverVoid = NULL;
    IASIO* pDriver;

    *ppDriver = NULL;

    result = pLoader->onCreateDriver(pLoader->pUserData, pID, &pDriverVoid);
    if (result != MA_SUCCESS || pDriverVoid == NULL) {
        ma_log_postf(pLog, MA_LOG_LEVEL_DEBUG, "[ASIO] Failed to load driver %s.", pID);
        return (result != MA_SUCCESS) ? result : MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    pDriver = (IASIO*)pDriverVoid;

    /* The handle is used by drivers as the parent window of any dialog they may want to display. */
    if (pDriver->init((void*)GetDesktopWindow()) != ASIOTrue) {
        char message[MA_ASIO_ERROR_MESSAGE_CAP];
        ma_asio_get_driver_error_message(pDriver, message, sizeof(message));
        ma_log_postf(pLog, MA_LOG_LEVEL_DEBUG, "[ASIO] Failed to initialize driver %s. %s", pID, message);

        pDriver->Release();
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    *ppDriver = pDriver;

    return MA_SUCCESS;
}

/*
Opens the driver identified by the given device ID. When the device ID is NULL, the first driver which
initializes successfully is used, which is what "the default device" means for this backend. ASIO has no
notion of a default driver, and it is common for installed drivers to have their hardware unplugged.
*/
static ma_result ma_asio_open_driver_by_device_id(ma_log* pLog, const ma_device_id* pDeviceID, char* pID, size_t idCap, IASIO** ppDriver)
{
    ma_asio_driver_loader loader = ma_asio_get_loader();
    ma_uint32 driverCount;
    ma_uint32 iDriver;

    *ppDriver = NULL;

    if (pDeviceID != NULL) {
        /* Checked before writing to the output, which for a device being restarted is the very ID being looked up. */
        ma_bool32 isInUse = (ma_asio_find_state_by_driver_id(pDeviceID->custom.s) != NULL);

        ma_asio_string_copy(pID, idCap, pDeviceID->custom.s);

        if (isInUse) {
            ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Driver %s is already in use by another device. An ASIO driver can only be opened once.", pID);
            return MA_BUSY;
        }

        return ma_asio_open_driver(pLog, &loader, pID, ppDriver);
    }

    driverCount = loader.onGetDriverCount(loader.pUserData);
    for (iDriver = 0; iDriver < driverCount; iDriver += 1) {
        char name[MA_ASIO_DRIVER_NAME_CAP];

        if (loader.onGetDriverInfo(loader.pUserData, iDriver, name, sizeof(name), pID, idCap) != MA_SUCCESS) {
            continue;
        }

        if (ma_asio_find_state_by_driver_id(pID) != NULL) {
            continue;   /* Already in use. */
        }

        if (ma_asio_open_driver(pLog, &loader, pID, ppDriver) == MA_SUCCESS) {
            return MA_SUCCESS;
        }
    }

    pID[0] = '\0';

    return MA_NO_DEVICE;
}

/* Retrieves the sample type shared by the first `channelCount` channels. Fails if they differ or are not supported. */
static ma_result ma_asio_get_sample_type(ma_log* pLog, IASIO* pDriver, ma_bool32 isInput, ma_uint32 channelCount, ASIOSampleType* pSampleType)
{
    ma_uint32 iChannel;

    *pSampleType = ASIOSTFloat32LSB;

    for (iChannel = 0; iChannel < channelCount; iChannel += 1) {
        ASIOChannelInfo channelInfo;

        memset(&channelInfo, 0, sizeof(channelInfo));
        channelInfo.channel = (long)iChannel;
        channelInfo.isInput = isInput ? ASIOTrue : ASIOFalse;

        if (pDriver->getChannelInfo(&channelInfo) != ASE_OK) {
            ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to retrieve information about %s channel %u.", isInput ? "input" : "output", iChannel);
            return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
        }

        if (ma_asio_format_from_sample_type(channelInfo.type) == ma_format_unknown) {
            ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Unsupported sample type %ld on %s channel %u.", (long)channelInfo.type, isInput ? "input" : "output", iChannel);
            return MA_FORMAT_NOT_SUPPORTED;
        }

        if (iChannel == 0) {
            *pSampleType = channelInfo.type;
        } else if (*pSampleType != channelInfo.type) {
            ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] %s channels with different sample types are not supported.", isInput ? "Input" : "Output");
            return MA_FORMAT_NOT_SUPPORTED;
        }
    }

    return MA_SUCCESS;
}


/*****************************************************************************************************
Driver Callbacks
*****************************************************************************************************/
static void ma_asio_on_buffer_switch(int iSlot, long doubleBufferIndex)
{
    ma_asio_device_state* pState = g_maAsioSlots[iSlot];
    ma_uint32 iChannel;
    ma_bool32 isStarted;

    if (pState == NULL || !pState->areBuffersCreated || doubleBufferIndex < 0 || doubleBufferIndex > 1) {
        return;
    }

    isStarted = (InterlockedCompareExchange(&pState->isStarted, 1, 1) == 1);

    if (isStarted) {
        for (iChannel = 0; iChannel < pState->channelsCapture; iChannel += 1) {
            ma_asio_read_channel(pState->pIntermediaryBufferCapture, iChannel, pState->channelsCapture, pState->pBufferInfos[iChannel].buffers[doubleBufferIndex], pState->sampleTypeCapture, pState->bufferSizeInFrames);
        }

        ma_device_handle_backend_data_callback(pState->pDevice, pState->pIntermediaryBufferPlayback, pState->pIntermediaryBufferCapture, pState->bufferSizeInFrames);

        for (iChannel = 0; iChannel < pState->channelsPlayback; iChannel += 1) {
            ma_asio_write_channel(pState->pBufferInfos[pState->channelsCapture + iChannel].buffers[doubleBufferIndex], pState->pIntermediaryBufferPlayback, iChannel, pState->channelsPlayback, pState->sampleTypePlayback, pState->bufferSizeInFrames);
        }
    } else {
        /* The driver is running but the device is not. This happens around start and stop. Output silence. */
        for (iChannel = 0; iChannel < pState->channelsPlayback; iChannel += 1) {
            memset(pState->pBufferInfos[pState->channelsCapture + iChannel].buffers[doubleBufferIndex], 0, pState->bufferSizeInFrames * ma_asio_get_bytes_per_sample(pState->sampleTypePlayback));
        }
    }

    if (pState->channelsPlayback > 0 && pState->isOutputReadySupported) {
        pState->pDriver->outputReady();
    }
}

static void ma_asio_thread_proc__restart(void* pUserData);

/*
Sends one of miniaudio's own device notifications, the way miniaudio does it internally. With a callback
based backend, miniaudio leaves some of them to the backend.
*/
static void ma_asio_post_device_notification(ma_device* pDevice, ma_device_notification_type type)
{
    if (pDevice->onNotification != NULL) {
        ma_device_notification notification;
        memset(&notification, 0, sizeof(notification));
        notification.pDevice = pDevice;
        notification.type    = type;
        pDevice->onNotification(&notification);
    }

    /* The older way of being told a device has stopped. */
    if (type == ma_device_notification_type_stopped && pDevice->onStop != NULL) {
        pDevice->onStop(pDevice);
    }
}

static void ma_asio_fire_event(ma_asio_device_state* pState, ma_asio_event_type type)
{
    ma_asio_event_proc onEvent;
    void* pUserData;

    ma_spinlock_lock(&g_maAsioLock);
    {
        onEvent   = pState->onEvent;
        pUserData = pState->pEventUserData;
    }
    ma_spinlock_unlock(&g_maAsioLock);

    if (onEvent != NULL) {
        onEvent(pState->pDevice, type, pUserData);
    }
}

/*
The driver needs to be closed and opened again for new settings to apply. Nothing can be done about it from
inside a driver callback, so the work is queued for the driver thread.
*/
static void ma_asio_on_reset_requested(ma_asio_device_state* pState)
{
    /* Drivers also send this in response to the sample rate we set while opening them. That is not news. */
    if (pState->isConfiguring) {
        return;
    }

    InterlockedExchange(&pState->isResetRequested, 1);
    ma_asio_fire_event(pState, ma_asio_event_type_reset_requested);

    if (!pState->isAutomaticRestartDisabled && InterlockedExchange(&pState->isRestartQueued, 1) == 0) {
        if (!ma_asio_thread_post(&pState->thread, ma_asio_thread_proc__restart, pState)) {
            InterlockedExchange(&pState->isRestartQueued, 0);
        }
    }
}

static void ma_asio_on_sample_rate_did_change(int iSlot)
{
    ma_asio_device_state* pState = g_maAsioSlots[iSlot];

    if (pState != NULL) {
        ma_asio_on_reset_requested(pState);
    }
}

static long ma_asio_on_message(int iSlot, long selector, long value)
{
    ma_asio_device_state* pState = g_maAsioSlots[iSlot];

    switch (selector)
    {
        case kAsioSelectorSupported:
        {
            if (value == kAsioEngineVersion || value == kAsioResetRequest || value == kAsioResyncRequest || value == kAsioLatenciesChanged || value == kAsioOverload) {
                return 1;
            }

            return 0;
        }

        case kAsioEngineVersion:
        {
            return 2;
        }

        case kAsioResetRequest:
        {
            if (pState != NULL) {
                ma_asio_on_reset_requested(pState);
            }

            return 1;
        }

        case kAsioResyncRequest:
        {
            if (pState != NULL) {
                ma_asio_fire_event(pState, ma_asio_event_type_resync);
            }

            return 1;
        }

        case kAsioLatenciesChanged:
        {
            if (pState != NULL) {
                ma_asio_fire_event(pState, ma_asio_event_type_latency_changed);
            }

            return 1;
        }

        /* The driver could not get its audio in or out in time. What the listener hears is a click or a gap. */
        case kAsioOverload:
        {
            if (pState != NULL) {
                InterlockedIncrement(&pState->dropoutCount);
                ma_asio_fire_event(pState, ma_asio_event_type_dropout);
            }

            return 1;
        }

        /* Returning 0 to a buffer size change tells the driver to follow up with a reset request instead. */
        default: return 0;
    }
}

template <int iSlot>
struct ma_asio_trampoline
{
    static void bufferSwitch(long doubleBufferIndex, ASIOBool directProcess)
    {
        (void)directProcess;
        ma_asio_on_buffer_switch(iSlot, doubleBufferIndex);
    }

    static void sampleRateDidChange(ASIOSampleRate sampleRate)
    {
        (void)sampleRate;
        ma_asio_on_sample_rate_did_change(iSlot);
    }

    static long asioMessage(long selector, long value, void* pMessage, double* pOpt)
    {
        (void)pMessage;
        (void)pOpt;
        return ma_asio_on_message(iSlot, selector, value);
    }

    static ASIOTime* bufferSwitchTimeInfo(ASIOTime* pParams, long doubleBufferIndex, ASIOBool directProcess)
    {
        (void)directProcess;
        ma_asio_on_buffer_switch(iSlot, doubleBufferIndex);
        return pParams;
    }

    static void fill(ASIOCallbacks* pCallbacks)
    {
        pCallbacks->bufferSwitch         = bufferSwitch;
        pCallbacks->sampleRateDidChange  = sampleRateDidChange;
        pCallbacks->asioMessage          = asioMessage;
        pCallbacks->bufferSwitchTimeInfo = bufferSwitchTimeInfo;
    }
};

static void ma_asio_fill_callbacks(int iSlot, ASIOCallbacks* pCallbacks)
{
    /* One case per slot. Update this if MA_ASIO_MAX_DEVICES changes. */
    switch (iSlot)
    {
        case 0: ma_asio_trampoline<0>::fill(pCallbacks); break;
        case 1: ma_asio_trampoline<1>::fill(pCallbacks); break;
        case 2: ma_asio_trampoline<2>::fill(pCallbacks); break;
        case 3: ma_asio_trampoline<3>::fill(pCallbacks); break;
        default: break;
    }
}

typedef char ma_asio_static_assert_slot_count[(MA_ASIO_MAX_DEVICES == 4) ? 1 : -1];


/*****************************************************************************************************
Backend Callbacks
*****************************************************************************************************/
static ma_result ma_context_enumerate_devices__asio(ma_context* pContext, ma_enum_devices_callback_proc callback, void* pUserData)
{
    ma_asio_driver_loader loader = ma_asio_get_loader();
    ma_uint32 driverCount = loader.onGetDriverCount(loader.pUserData);
    ma_device_type deviceTypes[2] = { ma_device_type_playback, ma_device_type_capture };
    ma_uint32 iDeviceType;
    ma_uint32 iDriver;

    /*
    Drivers are not loaded here. Loading an ASIO driver is slow, and some drivers display a dialog when their
    hardware is not connected. The consequence is that every driver is reported for both playback and
    capture, whether or not it actually has outputs and inputs.
    */
    for (iDeviceType = 0; iDeviceType < 2; iDeviceType += 1) {
        for (iDriver = 0; iDriver < driverCount; iDriver += 1) {
            ma_device_info deviceInfo;

            memset(&deviceInfo, 0, sizeof(deviceInfo));

            if (loader.onGetDriverInfo(loader.pUserData, iDriver, deviceInfo.name, sizeof(deviceInfo.name), deviceInfo.id.custom.s, sizeof(deviceInfo.id.custom.s)) != MA_SUCCESS) {
                continue;
            }

            deviceInfo.isDefault = (iDriver == 0);

            if (callback(pContext, deviceTypes[iDeviceType], &deviceInfo, pUserData) == MA_FALSE) {
                return MA_SUCCESS;
            }
        }
    }

    return MA_SUCCESS;
}

/* Fills out device information from a driver which is already loaded and initialized. */
static ma_result ma_asio_get_device_info_from_driver(IASIO* pDriver, const char* pDriverID, ma_device_type deviceType, ma_device_info* pDeviceInfo)
{
    static const ma_uint32 sampleRates[] = { 48000, 44100, 32000, 24000, 22050, 88200, 96000, 176400, 192000, 16000, 11025, 8000, 352800, 384000 };
    ma_asio_driver_loader loader = ma_asio_get_loader();
    ASIOChannelInfo channelInfo;
    ma_format format = ma_format_unknown;
    long inputChannels = 0;
    long outputChannels = 0;
    ma_uint32 channels;
    ma_uint32 driverCount;
    ma_uint32 iDriver;
    size_t iSampleRate;

    if (deviceType != ma_device_type_playback && deviceType != ma_device_type_capture) {
        return MA_DEVICE_TYPE_NOT_SUPPORTED;
    }

    /* ID and name. The name comes from the loader so that it matches what enumeration reports. */
    memset(&pDeviceInfo->id, 0, sizeof(pDeviceInfo->id));
    ma_asio_string_copy(pDeviceInfo->id.custom.s, sizeof(pDeviceInfo->id.custom.s), pDriverID);
    ma_asio_string_copy(pDeviceInfo->name, sizeof(pDeviceInfo->name), pDriverID);
    pDeviceInfo->isDefault = MA_FALSE;

    driverCount = loader.onGetDriverCount(loader.pUserData);
    for (iDriver = 0; iDriver < driverCount; iDriver += 1) {
        char name[MA_ASIO_DRIVER_NAME_CAP];
        char id[256];

        if (loader.onGetDriverInfo(loader.pUserData, iDriver, name, sizeof(name), id, sizeof(id)) == MA_SUCCESS && strcmp(id, pDriverID) == 0) {
            ma_asio_string_copy(pDeviceInfo->name, sizeof(pDeviceInfo->name), name);
            pDeviceInfo->isDefault = (iDriver == 0);
            break;
        }
    }

    /* Native data formats. One per supported sample rate. The sample format and channel count are fixed by the driver. */
    pDeviceInfo->nativeDataFormatCount = 0;

    if (pDriver->getChannels(&inputChannels, &outputChannels) != ASE_OK) {
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    channels = (ma_uint32)((deviceType == ma_device_type_capture) ? inputChannels : outputChannels);
    if (channels == 0) {
        return MA_DEVICE_TYPE_NOT_SUPPORTED;
    }
    if (channels > MA_MAX_CHANNELS) {
        channels = MA_MAX_CHANNELS;
    }

    memset(&channelInfo, 0, sizeof(channelInfo));
    channelInfo.channel = 0;
    channelInfo.isInput = (deviceType == ma_device_type_capture) ? ASIOTrue : ASIOFalse;
    if (pDriver->getChannelInfo(&channelInfo) == ASE_OK) {
        format = ma_asio_format_from_sample_type(channelInfo.type);
    }

    if (format == ma_format_unknown) {
        return MA_SUCCESS;  /* A driver this backend cannot open. Report it with no native format rather than hiding it. */
    }

    for (iSampleRate = 0; iSampleRate < sizeof(sampleRates) / sizeof(sampleRates[0]); iSampleRate += 1) {
        if (pDriver->canSampleRate((ASIOSampleRate)sampleRates[iSampleRate]) == ASE_OK) {
            pDeviceInfo->nativeDataFormats[pDeviceInfo->nativeDataFormatCount].format     = format;
            pDeviceInfo->nativeDataFormats[pDeviceInfo->nativeDataFormatCount].channels   = channels;
            pDeviceInfo->nativeDataFormats[pDeviceInfo->nativeDataFormatCount].sampleRate = sampleRates[iSampleRate];
            pDeviceInfo->nativeDataFormats[pDeviceInfo->nativeDataFormatCount].flags      = 0;
            pDeviceInfo->nativeDataFormatCount += 1;
        }
    }

    /* Some drivers refuse every rate from canSampleRate() when locked to an external clock. Report the current rate. */
    if (pDeviceInfo->nativeDataFormatCount == 0) {
        ASIOSampleRate currentSampleRate = 0;
        if (pDriver->getSampleRate(&currentSampleRate) == ASE_OK && currentSampleRate > 0) {
            pDeviceInfo->nativeDataFormats[0].format     = format;
            pDeviceInfo->nativeDataFormats[0].channels   = channels;
            pDeviceInfo->nativeDataFormats[0].sampleRate = (ma_uint32)(currentSampleRate + 0.5);
            pDeviceInfo->nativeDataFormats[0].flags      = 0;
            pDeviceInfo->nativeDataFormatCount = 1;
        }
    }

    return MA_SUCCESS;
}

/* Everything a piece of work handed to the driver thread may need. Each job only uses the members relevant to it. */
typedef struct ma_asio_job
{
    ma_asio_device_state* pState;
    ma_device* pDevice;
    const ma_device_config* pConfig;
    ma_device_descriptor* pDescriptorPlayback;
    ma_device_descriptor* pDescriptorCapture;
    ma_log* pLog;
    const ma_device_id* pDeviceID;
    ma_device_type deviceType;
    ma_device_info* pDeviceInfo;
    long inputLatency;
    long outputLatency;
    IASIO* pDriver;                         /* The driver a query applies to. */
    ma_asio_thread_proc queryProc;          /* The query to run once the driver has been loaded. */
    ma_uint32 channelIndex;
    char* pName;
    size_t nameCap;
    ma_asio_buffer_size_range* pBufferSizeRange;
    ma_asio_clock_source* pClockSources;
    ma_uint32 clockSourceCap;
    ma_uint32 clockSourceCount;
    ma_uint32 clockSourceIndex;
    long futureSelector;
    void* pFutureParams;
    ma_uint64 samplePosition;
    ma_uint64 systemTimeInNanoseconds;
    ma_int32 driverVersion;
    ma_result result;
} ma_asio_job;

static ma_result ma_asio_start_driver(ma_asio_device_state* pState, ma_log* pLog);
static ma_result ma_asio_device_restart_on_driver_thread(ma_asio_device_state* pState);

static void ma_asio_job__get_device_info_from_open_driver(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    if (pJob->pState->pDriver == NULL) {
        pJob->result = MA_UNAVAILABLE;
        return;
    }

    pJob->result = ma_asio_get_device_info_from_driver(pJob->pState->pDriver, pJob->pState->driverID, pJob->deviceType, pJob->pDeviceInfo);
}

/* Loads the driver, queries it and releases it. */
static void ma_asio_job__get_device_info(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    IASIO* pDriver = NULL;
    char driverID[256];

    pJob->result = ma_asio_open_driver_by_device_id(pJob->pLog, pJob->pDeviceID, driverID, sizeof(driverID), &pDriver);
    if (pJob->result == MA_SUCCESS) {
        pJob->result = ma_asio_get_device_info_from_driver(pDriver, driverID, pJob->deviceType, pJob->pDeviceInfo);
        pDriver->Release();
    }
}

static ma_result ma_context_get_device_info__asio(ma_context* pContext, ma_device_type deviceType, const ma_device_id* pDeviceID, ma_device_info* pDeviceInfo)
{
    ma_asio_thread thread;
    ma_asio_job job;
    ma_result result;

    memset(&job, 0, sizeof(job));
    job.pLog        = ma_context_get_log(pContext);
    job.pDeviceID   = pDeviceID;
    job.deviceType  = deviceType;
    job.pDeviceInfo = pDeviceInfo;
    job.result      = MA_ERROR;

    /* The driver may already be open, in which case it must not be instantiated a second time. */
    if (pDeviceID != NULL) {
        job.pState = ma_asio_find_state_by_driver_id(pDeviceID->custom.s);
        if (job.pState != NULL) {
            ma_asio_thread_run(&job.pState->thread, ma_asio_job__get_device_info_from_open_driver, &job);
            return job.result;
        }
    }

    /* Otherwise the driver is loaded for the duration of the query, on a thread which only lives that long. */
    result = ma_asio_thread_init(&thread);
    if (result != MA_SUCCESS) {
        return result;
    }

    ma_asio_thread_run(&thread, ma_asio_job__get_device_info, &job);
    ma_asio_thread_uninit(&thread);

    return job.result;
}

/* Lets miniaudio describe an open device straight from its driver, which also gives the default device its real name. */
static ma_result ma_device_get_info__asio(ma_device* pDevice, ma_device_type deviceType, ma_device_info* pDeviceInfo)
{
    ma_asio_job job;

    memset(&job, 0, sizeof(job));
    job.pState      = ma_asio_find_state_by_device(pDevice);
    job.deviceType  = deviceType;
    job.pDeviceInfo = pDeviceInfo;
    job.result      = MA_ERROR;

    if (job.pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    ma_asio_thread_run(&job.pState->thread, ma_asio_job__get_device_info_from_open_driver, &job);

    return job.result;
}

/* Stops and releases the driver, and frees what was allocated for it. The state itself stays usable for opening the driver again. */
static void ma_asio_close_driver(ma_asio_device_state* pState)
{
    const ma_allocation_callbacks* pAllocationCallbacks = &ma_device_get_context(pState->pDevice)->allocationCallbacks;

    if (pState->pDriver != NULL) {
        if (InterlockedExchange(&pState->isStarted, 0) == 1) {
            pState->pDriver->stop();
        }

        if (pState->areBuffersCreated) {
            pState->pDriver->disposeBuffers();
            pState->areBuffersCreated = MA_FALSE;
        }

        pState->pDriver->Release();
        pState->pDriver = NULL;
    }

    /* No more callbacks from here on, so these are no longer in use. */
    ma_free(pState->pBufferInfos, pAllocationCallbacks);
    ma_free(pState->pIntermediaryBufferCapture, pAllocationCallbacks);
    ma_free(pState->pIntermediaryBufferPlayback, pAllocationCallbacks);
    pState->pBufferInfos                = NULL;
    pState->pIntermediaryBufferCapture  = NULL;
    pState->pIntermediaryBufferPlayback = NULL;
    pState->channelsCapture             = 0;
    pState->channelsPlayback            = 0;
}

static void ma_asio_job__close_driver(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    ma_asio_device_state* pState = pJob->pState;

    pJob->result = MA_SUCCESS;

    /*
    This can run from inside the message loop of a modal control panel, in which case the driver is still
    executing its controlPanel() method further up the stack and cannot be released yet.
    */
    if (pState->isControlPanelOpen) {
        pJob->result = MA_BUSY;
        return;
    }

    ma_asio_close_driver(pState);
}

static void ma_asio_device_state_uninit(ma_asio_device_state* pState, const ma_allocation_callbacks* pAllocationCallbacks)
{
    ma_asio_job job;

    if (pState == NULL) {
        return;
    }

    memset(&job, 0, sizeof(job));
    job.pState = pState;

    if (pState->thread.hThread != NULL) {
        /* A driver showing a modal control panel can only be released once the user has closed it. */
        for (;;) {
            ma_asio_thread_run(&pState->thread, ma_asio_job__close_driver, &job);
            if (job.result != MA_BUSY) {
                break;
            }

            Sleep(20);
        }
    }

    /* The slot can only be released once the driver is gone, since that is what guarantees no more callbacks. */
    ma_asio_release_slot(pState);

    ma_asio_thread_uninit(&pState->thread);

    ma_free(pState, pAllocationCallbacks);
}

/* Opens and configures the driver. On failure, cleaning up is left to the caller. */
static ma_result ma_asio_device_init_on_driver_thread(ma_asio_device_state* pState, ma_device* pDevice, ma_device_descriptor* pDescriptorPlayback, ma_device_descriptor* pDescriptorCapture)
{
    ma_log* pLog = ma_device_get_log(pDevice);
    const ma_allocation_callbacks* pAllocationCallbacks = &ma_device_get_context(pDevice)->allocationCallbacks;
    ma_bool32 isCapture  = (pState->deviceType == ma_device_type_capture  || pState->deviceType == ma_device_type_duplex);
    ma_bool32 isPlayback = (pState->deviceType == ma_device_type_playback || pState->deviceType == ma_device_type_duplex);
    const ma_device_descriptor* pDescriptorPrimary;
    const ma_device_id* pDeviceID;
    ma_result result;
    int iSlot;
    long inputChannels = 0;
    long outputChannels = 0;
    long minSize = 0;
    long maxSize = 0;
    long preferredSize = 0;
    long granularity = 0;
    ma_uint32 requestedSampleRate;
    ma_uint32 requestedBufferSize;
    ASIOSampleRate sampleRate = 0;
    ma_uint32 iChannel;
    ASIOError error;

    if (!isCapture && !isPlayback) {
        return MA_DEVICE_TYPE_NOT_SUPPORTED;    /* Loopback. */
    }

    /* An ASIO driver is a single object with both inputs and outputs, so a duplex device has to be on a single driver. */
    pDescriptorPrimary = isPlayback ? pDescriptorPlayback : pDescriptorCapture;
    pDeviceID = pDescriptorPrimary->pDeviceID;

    if (pState->deviceType == ma_device_type_duplex) {
        if (pDescriptorPlayback->pDeviceID != NULL && pDescriptorCapture->pDeviceID != NULL) {
            if (strcmp(pDescriptorPlayback->pDeviceID->custom.s, pDescriptorCapture->pDeviceID->custom.s) != 0) {
                ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] A duplex device must use the same driver for capture and playback.");
                return MA_INVALID_ARGS;
            }
        } else if (pDeviceID == NULL) {
            pDeviceID = pDescriptorCapture->pDeviceID;
        }
    }

    result = ma_asio_open_driver_by_device_id(pLog, pDeviceID, pState->driverID, sizeof(pState->driverID), &pState->pDriver);
    if (result != MA_SUCCESS) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to open driver.");
        return result;
    }

    iSlot = ma_asio_acquire_slot(pState);
    if (iSlot < 0) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Too many ASIO devices are open. The limit is %d.", MA_ASIO_MAX_DEVICES);
        return MA_BUSY;
    }

    ma_asio_fill_callbacks(iSlot, &pState->callbacks);

    /* Channels. */
    if (pState->pDriver->getChannels(&inputChannels, &outputChannels) != ASE_OK) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to retrieve channel counts.");
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    if ((isCapture && inputChannels <= 0) || (isPlayback && outputChannels <= 0)) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] The driver has no %s channels.", (isCapture && inputChannels <= 0) ? "input" : "output");
        return MA_DEVICE_TYPE_NOT_SUPPORTED;
    }

    if (isCapture) {
        pState->channelsCapture = (ma_uint32)inputChannels;
        if (pDescriptorCapture->channels != 0 && pDescriptorCapture->channels < pState->channelsCapture) {
            pState->channelsCapture = pDescriptorCapture->channels;
        }
        if (pState->channelsCapture > MA_MAX_CHANNELS) {
            pState->channelsCapture = MA_MAX_CHANNELS;
        }
    }

    if (isPlayback) {
        pState->channelsPlayback = (ma_uint32)outputChannels;
        if (pDescriptorPlayback->channels != 0 && pDescriptorPlayback->channels < pState->channelsPlayback) {
            pState->channelsPlayback = pDescriptorPlayback->channels;
        }
        if (pState->channelsPlayback > MA_MAX_CHANNELS) {
            pState->channelsPlayback = MA_MAX_CHANNELS;
        }
    }

    /* Sample rate. Use the requested rate if the driver can do it. Otherwise keep the current one and let miniaudio resample. */
    requestedSampleRate = pDescriptorPrimary->sampleRate;

    /*
    A restart follows a change made on the driver's side, usually by the user in its control panel. Putting
    the sample rate back to what the application asked for would undo what the user just did, and get
    another reset request in return. The driver's rate is kept and miniaudio converts.
    */
    if (pState->isRestarting) {
        requestedSampleRate = 0;
    }

    if (requestedSampleRate != 0 && pState->pDriver->canSampleRate((ASIOSampleRate)requestedSampleRate) == ASE_OK) {
        pState->pDriver->getSampleRate(&sampleRate);
        if ((ma_uint32)(sampleRate + 0.5) != requestedSampleRate) {
            pState->pDriver->setSampleRate((ASIOSampleRate)requestedSampleRate);
        }
    }

    sampleRate = 0;
    if (pState->pDriver->getSampleRate(&sampleRate) != ASE_OK || sampleRate < 1) {
        /* The driver does not know its sample rate, which happens when it has never been configured. Pick one for it. */
        static const ma_uint32 fallbackSampleRates[] = { 48000, 44100 };
        size_t iFallback;

        sampleRate = 0;
        for (iFallback = 0; iFallback < sizeof(fallbackSampleRates) / sizeof(fallbackSampleRates[0]); iFallback += 1) {
            if (pState->pDriver->setSampleRate((ASIOSampleRate)fallbackSampleRates[iFallback]) == ASE_OK) {
                sampleRate = (ASIOSampleRate)fallbackSampleRates[iFallback];
                break;
            }
        }

        if (sampleRate < 1) {
            ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to determine the sample rate of the driver.");
            return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
        }
    }

    /* Buffer size. With no explicit request the driver's preferred size is used, which is what the user selected in its control panel. */
    if (pState->pDriver->getBufferSize(&minSize, &maxSize, &preferredSize, &granularity) != ASE_OK) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to retrieve supported buffer sizes.");
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    requestedBufferSize = 0;
    if (pDescriptorPrimary->periodSizeInFrames != 0 || pDescriptorPrimary->periodSizeInMilliseconds != 0) {
        requestedBufferSize = ma_calculate_buffer_size_in_frames_from_descriptor(pDescriptorPrimary, (ma_uint32)(sampleRate + 0.5), pState->performanceProfile);
    }

    /* Same reasoning for the buffer size: once the user has selected one in the driver's panel, that is the one to use. */
    if (pState->isRestarting && preferredSize != pState->preferredSizeAtOpen) {
        pState->isBufferSizeFromDriver = MA_TRUE;
    }
    if (pState->isBufferSizeFromDriver) {
        requestedBufferSize = 0;
    }

    pState->preferredSizeAtOpen = preferredSize;

    pState->bufferSizeInFrames = ma_asio_choose_buffer_size(requestedBufferSize, minSize, maxSize, preferredSize, granularity);
    if (pState->bufferSizeInFrames == 0) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] The driver reported an invalid buffer size.");
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    /* Sample formats. */
    if (isCapture) {
        result = ma_asio_get_sample_type(pLog, pState->pDriver, MA_TRUE, pState->channelsCapture, &pState->sampleTypeCapture);
        if (result != MA_SUCCESS) {
            return result;
        }

        pState->formatCapture = ma_asio_format_from_sample_type(pState->sampleTypeCapture);
    }

    if (isPlayback) {
        result = ma_asio_get_sample_type(pLog, pState->pDriver, MA_FALSE, pState->channelsPlayback, &pState->sampleTypePlayback);
        if (result != MA_SUCCESS) {
            return result;
        }

        pState->formatPlayback = ma_asio_format_from_sample_type(pState->sampleTypePlayback);
    }

    /* Buffers. */
    pState->pBufferInfos = (ASIOBufferInfo*)ma_calloc(sizeof(ASIOBufferInfo) * (pState->channelsCapture + pState->channelsPlayback), pAllocationCallbacks);
    if (pState->pBufferInfos == NULL) {
        return MA_OUT_OF_MEMORY;
    }

    for (iChannel = 0; iChannel < pState->channelsCapture; iChannel += 1) {
        pState->pBufferInfos[iChannel].isInput    = ASIOTrue;
        pState->pBufferInfos[iChannel].channelNum = (long)iChannel;
    }
    for (iChannel = 0; iChannel < pState->channelsPlayback; iChannel += 1) {
        pState->pBufferInfos[pState->channelsCapture + iChannel].isInput    = ASIOFalse;
        pState->pBufferInfos[pState->channelsCapture + iChannel].channelNum = (long)iChannel;
    }

    if (isCapture) {
        pState->pIntermediaryBufferCapture = ma_calloc((size_t)pState->bufferSizeInFrames * pState->channelsCapture * ma_get_bytes_per_sample(pState->formatCapture), pAllocationCallbacks);
        if (pState->pIntermediaryBufferCapture == NULL) {
            return MA_OUT_OF_MEMORY;
        }
    }

    if (isPlayback) {
        pState->pIntermediaryBufferPlayback = ma_calloc((size_t)pState->bufferSizeInFrames * pState->channelsPlayback * ma_get_bytes_per_sample(pState->formatPlayback), pAllocationCallbacks);
        if (pState->pIntermediaryBufferPlayback == NULL) {
            return MA_OUT_OF_MEMORY;
        }
    }

    error = pState->pDriver->createBuffers(pState->pBufferInfos, (long)(pState->channelsCapture + pState->channelsPlayback), (long)pState->bufferSizeInFrames, &pState->callbacks);
    if (error != ASE_OK) {
        char message[MA_ASIO_ERROR_MESSAGE_CAP];
        ma_asio_get_driver_error_message(pState->pDriver, message, sizeof(message));
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to create buffers of %u frames (error %ld). %s", pState->bufferSizeInFrames, (long)error, message);
        return MA_FAILED_TO_OPEN_BACKEND_DEVICE;
    }

    pState->areBuffersCreated = MA_TRUE;

    /* Drivers which support this want to be told as soon as the output buffer has been filled. It lowers latency. */
    pState->isOutputReadySupported = (isPlayback && pState->pDriver->outputReady() == ASE_OK);

    /* Tell miniaudio what it actually got. */
    if (isCapture) {
        pDescriptorCapture->format             = pState->formatCapture;
        pDescriptorCapture->channels           = pState->channelsCapture;
        pDescriptorCapture->sampleRate         = (ma_uint32)(sampleRate + 0.5);
        pDescriptorCapture->periodSizeInFrames = pState->bufferSizeInFrames;
        pDescriptorCapture->periodCount        = 2; /* ASIO is double buffered. */
        ma_channel_map_init_standard(ma_standard_channel_map_default, pDescriptorCapture->channelMap, sizeof(pDescriptorCapture->channelMap) / sizeof(pDescriptorCapture->channelMap[0]), pDescriptorCapture->channels);
    }

    if (isPlayback) {
        pDescriptorPlayback->format             = pState->formatPlayback;
        pDescriptorPlayback->channels           = pState->channelsPlayback;
        pDescriptorPlayback->sampleRate         = (ma_uint32)(sampleRate + 0.5);
        pDescriptorPlayback->periodSizeInFrames = pState->bufferSizeInFrames;
        pDescriptorPlayback->periodCount        = 2;
        ma_channel_map_init_standard(ma_standard_channel_map_default, pDescriptorPlayback->channelMap, sizeof(pDescriptorPlayback->channelMap) / sizeof(pDescriptorPlayback->channelMap[0]), pDescriptorPlayback->channels);
    }

    return MA_SUCCESS;
}

static void ma_asio_job__device_init(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    InterlockedExchange(&pJob->pState->isConfiguring, 1);
    pJob->result = ma_asio_device_init_on_driver_thread(pJob->pState, pJob->pDevice, pJob->pDescriptorPlayback, pJob->pDescriptorCapture);
    InterlockedExchange(&pJob->pState->isConfiguring, 0);
}

static ma_result ma_device_init__asio(ma_device* pDevice, const ma_device_config* pConfig, ma_device_descriptor* pDescriptorPlayback, ma_device_descriptor* pDescriptorCapture)
{
    const ma_allocation_callbacks* pAllocationCallbacks = &ma_device_get_context(pDevice)->allocationCallbacks;
    ma_asio_device_state* pState;
    ma_asio_job job;
    ma_result result;

    pState = (ma_asio_device_state*)ma_calloc(sizeof(*pState), pAllocationCallbacks);
    if (pState == NULL) {
        return MA_OUT_OF_MEMORY;
    }

    pState->pDevice            = pDevice;
    pState->deviceType         = pConfig->deviceType;
    pState->performanceProfile = pConfig->performanceProfile;

    /* The request is kept as it was made, which is what a restart of the driver starts from again. */
    if (pDescriptorPlayback != NULL) {
        pState->requestedDescriptorPlayback = *pDescriptorPlayback;
    }
    if (pDescriptorCapture != NULL) {
        pState->requestedDescriptorCapture = *pDescriptorCapture;
    }

    result = ma_asio_thread_init(&pState->thread);
    if (result != MA_SUCCESS) {
        ma_log_postf(ma_device_get_log(pDevice), MA_LOG_LEVEL_ERROR, "[ASIO] Failed to create the driver thread.");
        ma_free(pState, pAllocationCallbacks);
        return result;
    }

    memset(&job, 0, sizeof(job));
    job.pState              = pState;
    job.pDevice             = pDevice;
    job.pDescriptorPlayback = pDescriptorPlayback;
    job.pDescriptorCapture  = pDescriptorCapture;
    job.result              = MA_ERROR;

    ma_asio_thread_run(&pState->thread, ma_asio_job__device_init, &job);

    if (job.result != MA_SUCCESS) {
        ma_asio_device_state_uninit(pState, pAllocationCallbacks);
        return job.result;
    }

    memset(&pState->requestedDeviceID, 0, sizeof(pState->requestedDeviceID));
    ma_asio_string_copy(pState->requestedDeviceID.custom.s, sizeof(pState->requestedDeviceID.custom.s), pState->driverID);
    pState->requestedDescriptorPlayback.pDeviceID = &pState->requestedDeviceID;
    pState->requestedDescriptorCapture.pDeviceID  = &pState->requestedDeviceID;

    return MA_SUCCESS;
}

static ma_result ma_device_uninit__asio(ma_device* pDevice)
{
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    ma_asio_device_state_uninit(pState, &ma_device_get_context(pDevice)->allocationCallbacks);

    return MA_SUCCESS;
}

static ma_result ma_asio_start_driver(ma_asio_device_state* pState, ma_log* pLog)
{
    ma_uint32 iChannel;
    ASIOError error;

    /* Make sure nothing left over from a previous run gets played. */
    for (iChannel = 0; iChannel < pState->channelsPlayback; iChannel += 1) {
        size_t sizeInBytes = pState->bufferSizeInFrames * ma_asio_get_bytes_per_sample(pState->sampleTypePlayback);
        memset(pState->pBufferInfos[pState->channelsCapture + iChannel].buffers[0], 0, sizeInBytes);
        memset(pState->pBufferInfos[pState->channelsCapture + iChannel].buffers[1], 0, sizeInBytes);
    }

    InterlockedExchange(&pState->isStarted, 1);

    error = pState->pDriver->start();
    if (error != ASE_OK) {
        InterlockedExchange(&pState->isStarted, 0);
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to start the driver (error %ld).", (long)error);
        return MA_FAILED_TO_START_BACKEND_DEVICE;
    }

    return MA_SUCCESS;
}

static void ma_asio_job__device_start(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    ma_asio_device_state* pState = pJob->pState;

    InterlockedExchange(&pState->wantsStarted, 1);

    /*
    The driver is gone, which means an earlier restart failed, typically because the hardware was unplugged.
    Starting the device is the application asking for audio again, so this is the time to give it another go.
    A successful restart starts the driver by itself.
    */
    if (pState->pDriver == NULL) {
        if (pState->isControlPanelOpen || pState->isConfiguring) {
            pJob->result = MA_BUSY;
            return;
        }

        pJob->result = ma_asio_device_restart_on_driver_thread(pState);
        if (pJob->result != MA_SUCCESS) {
            InterlockedExchange(&pState->wantsStarted, 0);
            pJob->result = MA_FAILED_TO_START_BACKEND_DEVICE;
        }

        return;
    }

    pJob->result = ma_asio_start_driver(pState, pJob->pLog);
    if (pJob->result != MA_SUCCESS) {
        InterlockedExchange(&pState->wantsStarted, 0);
    }
}

static void ma_asio_job__device_stop(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    ma_asio_device_state* pState = pJob->pState;
    ASIOError error;

    InterlockedExchange(&pState->wantsStarted, 0);
    InterlockedExchange(&pState->isStarted, 0);

    /* Nothing to stop when the driver is gone. */
    if (pState->pDriver == NULL) {
        pJob->result = MA_SUCCESS;
        return;
    }

    error = pState->pDriver->stop();
    if (error != ASE_OK) {
        ma_log_postf(pJob->pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to stop the driver (error %ld).", (long)error);
        pJob->result = MA_FAILED_TO_STOP_BACKEND_DEVICE;
        return;
    }

    pJob->result = MA_SUCCESS;
}

/*
Closes the driver and opens it again with what the device was originally opened with, then tells miniaudio
about the new sample rate, buffer size and so on so it can rebuild its conversion. The application keeps
its device, its own format and its callback. This is how ASIO expects a host to apply a change of settings.
*/
static ma_result ma_asio_device_restart_on_driver_thread(ma_asio_device_state* pState)
{
    ma_device* pDevice = pState->pDevice;
    ma_log* pLog = ma_device_get_log(pDevice);
    ma_device_descriptor descriptorPlayback = pState->requestedDescriptorPlayback;
    ma_device_descriptor descriptorCapture  = pState->requestedDescriptorCapture;
    ma_result result;

    InterlockedExchange(&pState->isConfiguring, 1);

    ma_asio_close_driver(pState);

    /* Otherwise the driver would be seen as already in use, by this very device. */
    pState->driverID[0] = '\0';

    pState->isRestarting = MA_TRUE;
    result = ma_asio_device_init_on_driver_thread(pState, pDevice, &descriptorPlayback, &descriptorCapture);
    pState->isRestarting = MA_FALSE;
    if (result == MA_SUCCESS) {
        result = ma_device_post_init(pDevice, pState->deviceType, &descriptorPlayback, &descriptorCapture);
    }

    /* The buffer miniaudio passes captured audio through on its way to the callback is sized for the driver's buffer size. */
    if (result == MA_SUCCESS && pState->deviceType == ma_device_type_duplex) {
        ma_duplex_rb_uninit(&pDevice->duplexRB);
        result = ma_duplex_rb_init(pDevice->capture.format, pDevice->capture.channels, pDevice->sampleRate, pDevice->capture.internalSampleRate, pDevice->capture.internalPeriodSizeInFrames, &ma_device_get_context(pDevice)->allocationCallbacks, &pDevice->duplexRB);
    }

    /*
    miniaudio also holds on to a little audio between calls, to hand the application blocks of a constant
    size. What is in there was captured before the restart and would come out as a short burst of old sound.
    These are put back to the state miniaudio gives them when a device is initialized.
    */
    if (result == MA_SUCCESS) {
        if (pDevice->capture.pIntermediaryBuffer != NULL) {
            ma_silence_pcm_frames(pDevice->capture.pIntermediaryBuffer, pDevice->capture.intermediaryBufferCap, pDevice->capture.format, pDevice->capture.channels);
            pDevice->capture.intermediaryBufferLen = pDevice->capture.intermediaryBufferCap;
        }
        if (pDevice->playback.pIntermediaryBuffer != NULL) {
            pDevice->playback.intermediaryBufferLen = 0;
        }
    }

    if (result != MA_SUCCESS) {
        ma_log_postf(pLog, MA_LOG_LEVEL_ERROR, "[ASIO] Failed to restart the driver. The device stays silent until it is started again.");

        ma_asio_close_driver(pState);
        ma_asio_string_copy(pState->driverID, sizeof(pState->driverID), pState->requestedDeviceID.custom.s);
        InterlockedExchange(&pState->isConfiguring, 0);

        ma_asio_fire_event(pState, ma_asio_event_type_lost);
        return result;
    }

    InterlockedExchange(&pState->isConfiguring, 0);
    InterlockedExchange(&pState->isResetRequested, 0);

    if (pState->wantsStarted) {
        result = ma_asio_start_driver(pState, pLog);
        if (result != MA_SUCCESS) {
            ma_asio_fire_event(pState, ma_asio_event_type_lost);
            return result;
        }
    }

    ma_log_postf(pLog, MA_LOG_LEVEL_INFO, "[ASIO] Driver restarted: %u Hz, %u frames.", pDevice->sampleRate, pState->bufferSizeInFrames);

    /* What miniaudio's own backends tell an application when the device under it has been swapped for a differently configured one. */
    ma_asio_post_device_notification(pDevice, ma_device_notification_type_rerouted);

    ma_asio_fire_event(pState, ma_asio_event_type_restarted);

    return MA_SUCCESS;
}

/* Posted to the driver thread when the driver asks for a reset. */
static void ma_asio_thread_proc__restart(void* pUserData)
{
    ma_asio_device_state* pState = (ma_asio_device_state*)pUserData;

    InterlockedExchange(&pState->isRestartQueued, 0);

    if (pState->isAutomaticRestartDisabled || pState->isConfiguring) {
        return;
    }

    /* The driver cannot be released from under its own control panel. The restart happens when the panel closes. */
    if (pState->isControlPanelOpen) {
        InterlockedExchange(&pState->isRestartDeferred, 1);
        return;
    }

    ma_asio_device_restart_on_driver_thread(pState);
}

static void ma_asio_job__restart(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    if (pJob->pState->isControlPanelOpen || pJob->pState->isConfiguring) {
        pJob->result = MA_BUSY;
        return;
    }

    pJob->result = ma_asio_device_restart_on_driver_thread(pJob->pState);
}

/* Posted to the driver thread rather than run as a job, because a modal control panel does not return until it is closed. */
static void ma_asio_thread_proc__show_control_panel(void* pUserData)
{
    ma_asio_device_state* pState = (ma_asio_device_state*)pUserData;

    /* The device may have been closed in the meantime, and a panel which is already open is not opened twice. */
    if (pState->pDriver == NULL || pState->isControlPanelOpen) {
        return;
    }

    InterlockedExchange(&pState->isControlPanelOpen, 1);
    {
        /* Not every driver has a control panel. */
        if (pState->pDriver->controlPanel() != ASE_OK) {
            ma_log_postf(ma_device_get_log(pState->pDevice), MA_LOG_LEVEL_WARNING, "[ASIO] The driver did not open a control panel.");
        }
    }
    InterlockedExchange(&pState->isControlPanelOpen, 0);

    /* The user changed something in the panel while it was open. */
    if (InterlockedExchange(&pState->isRestartDeferred, 0) == 1 && !pState->isAutomaticRestartDisabled) {
        ma_asio_device_restart_on_driver_thread(pState);
    }
}

static void ma_asio_job__get_sample_position(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    ASIOSamples samplePosition;
    ASIOTimeStamp timeStamp;

    if (pJob->pState->pDriver == NULL) {
        pJob->result = MA_UNAVAILABLE;
        return;
    }

    memset(&samplePosition, 0, sizeof(samplePosition));
    memset(&timeStamp, 0, sizeof(timeStamp));

    if (pJob->pState->pDriver->getSamplePosition(&samplePosition, &timeStamp) != ASE_OK) {
        pJob->result = MA_UNAVAILABLE;  /* The driver has no position to give, which is the case when it is not running. */
        return;
    }

#if NATIVE_INT64
    pJob->samplePosition          = (ma_uint64)samplePosition;
    pJob->systemTimeInNanoseconds = (ma_uint64)timeStamp;
#else
    pJob->samplePosition          = ((ma_uint64)samplePosition.hi << 32) | (ma_uint64)samplePosition.lo;
    pJob->systemTimeInNanoseconds = ((ma_uint64)timeStamp.hi      << 32) | (ma_uint64)timeStamp.lo;
#endif

    pJob->result = MA_SUCCESS;
}

/* The optional features of ASIO all go through the driver's future() method, which most drivers only implement in part. */
static void ma_asio_job__future(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    if (pJob->pState->pDriver == NULL) {
        pJob->result = MA_UNAVAILABLE;
        return;
    }

    pJob->result = (pJob->pState->pDriver->future(pJob->futureSelector, pJob->pFutureParams) == ASE_SUCCESS) ? MA_SUCCESS : MA_NOT_IMPLEMENTED;
}

static void ma_asio_job__get_driver_version(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    pJob->driverVersion = (ma_int32)pJob->pDriver->getDriverVersion();
    pJob->result = MA_SUCCESS;
}

static void ma_asio_job__get_channel_name(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    ASIOChannelInfo channelInfo;

    memset(&channelInfo, 0, sizeof(channelInfo));
    channelInfo.channel = (long)pJob->channelIndex;
    channelInfo.isInput = (pJob->deviceType == ma_device_type_capture) ? ASIOTrue : ASIOFalse;

    if (pJob->pDriver->getChannelInfo(&channelInfo) != ASE_OK) {
        pJob->result = MA_INVALID_ARGS;     /* No such channel. */
        return;
    }

    channelInfo.name[sizeof(channelInfo.name) - 1] = '\0';
    ma_asio_string_copy(pJob->pName, pJob->nameCap, channelInfo.name);
    pJob->result = MA_SUCCESS;
}

static void ma_asio_job__get_buffer_size_range(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    long minSize = 0;
    long maxSize = 0;
    long preferredSize = 0;
    long granularity = 0;

    if (pJob->pDriver->getBufferSize(&minSize, &maxSize, &preferredSize, &granularity) != ASE_OK || preferredSize <= 0) {
        pJob->result = MA_ERROR;
        return;
    }

    pJob->pBufferSizeRange->minSizeInFrames       = (ma_uint32)((minSize > 0) ? minSize : 0);
    pJob->pBufferSizeRange->maxSizeInFrames       = (ma_uint32)((maxSize > 0) ? maxSize : 0);
    pJob->pBufferSizeRange->preferredSizeInFrames = (ma_uint32)preferredSize;
    pJob->pBufferSizeRange->granularity           = (ma_int32)granularity;
    pJob->result = MA_SUCCESS;
}

static void ma_asio_job__get_clock_sources(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    ASIOClockSource clockSources[MA_ASIO_MAX_CLOCK_SOURCES];
    long clockSourceCount = MA_ASIO_MAX_CLOCK_SOURCES;
    long iClockSource;

    memset(clockSources, 0, sizeof(clockSources));

    if (pJob->pDriver->getClockSources(clockSources, &clockSourceCount) != ASE_OK) {
        pJob->result = MA_ERROR;
        return;
    }

    if (clockSourceCount < 0) {
        clockSourceCount = 0;
    }
    if (clockSourceCount > MA_ASIO_MAX_CLOCK_SOURCES) {
        clockSourceCount = MA_ASIO_MAX_CLOCK_SOURCES;
    }

    for (iClockSource = 0; iClockSource < clockSourceCount && (ma_uint32)iClockSource < pJob->clockSourceCap; iClockSource += 1) {
        ma_asio_clock_source* pClockSource = &pJob->pClockSources[iClockSource];

        clockSources[iClockSource].name[sizeof(clockSources[iClockSource].name) - 1] = '\0';

        pClockSource->index     = (ma_uint32)clockSources[iClockSource].index;
        pClockSource->isCurrent = (clockSources[iClockSource].isCurrentSource != ASIOFalse) ? MA_TRUE : MA_FALSE;
        ma_asio_string_copy(pClockSource->name, sizeof(pClockSource->name), clockSources[iClockSource].name);
    }

    pJob->clockSourceCount = (ma_uint32)clockSourceCount;
    pJob->result = MA_SUCCESS;
}

static void ma_asio_job__set_clock_source(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    if (pJob->pState->pDriver == NULL) {
        pJob->result = MA_UNAVAILABLE;
        return;
    }

    pJob->result = (pJob->pState->pDriver->setClockSource((long)pJob->clockSourceIndex) == ASE_OK) ? MA_SUCCESS : MA_INVALID_ARGS;
}

/* Loads the driver, runs the query against it and releases it. */
static void ma_asio_job__query_temporary_driver(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;
    IASIO* pDriver = NULL;
    char driverID[256];

    pJob->result = ma_asio_open_driver_by_device_id(pJob->pLog, pJob->pDeviceID, driverID, sizeof(driverID), &pDriver);
    if (pJob->result == MA_SUCCESS) {
        pJob->pDriver = pDriver;
        pJob->result  = MA_ERROR;
        pJob->queryProc(pJob);
        pDriver->Release();
    }
}

static void ma_asio_job__query_open_driver(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    if (pJob->pState->pDriver == NULL) {
        pJob->result = MA_UNAVAILABLE;
        return;
    }

    pJob->pDriver = pJob->pState->pDriver;
    pJob->queryProc(pJob);
}

/*
Runs a query against a driver. The caller fills in the members of the job which the query needs. The driver
is identified either by an open device, or by a context and a device ID, in which case the driver may or
may not currently be open.
*/
static ma_result ma_asio_run_query(ma_context* pContext, const ma_device_id* pDeviceID, ma_device* pDevice, ma_asio_thread_proc queryProc, ma_asio_job* pJob)
{
    ma_asio_thread thread;
    ma_result result;

    pJob->queryProc = queryProc;
    pJob->result    = MA_ERROR;
    pJob->pState    = NULL;

    if (pDevice != NULL) {
        pJob->pState = ma_asio_find_state_by_device(pDevice);
        if (pJob->pState == NULL) {
            return MA_INVALID_OPERATION;
        }
    } else {
        if (pContext == NULL || pDeviceID == NULL) {
            return MA_INVALID_ARGS;
        }

        pJob->pState = ma_asio_find_state_by_driver_id(pDeviceID->custom.s);
    }

    /* A driver which is open is queried in place: it must not be instantiated a second time. */
    if (pJob->pState != NULL) {
        ma_asio_thread_run(&pJob->pState->thread, ma_asio_job__query_open_driver, pJob);
        return pJob->result;
    }

    pJob->pLog      = ma_context_get_log(pContext);
    pJob->pDeviceID = pDeviceID;

    result = ma_asio_thread_init(&thread);
    if (result != MA_SUCCESS) {
        return result;
    }

    ma_asio_thread_run(&thread, ma_asio_job__query_temporary_driver, pJob);
    ma_asio_thread_uninit(&thread);

    return pJob->result;
}

static void ma_asio_job__get_latency(void* pUserData)
{
    ma_asio_job* pJob = (ma_asio_job*)pUserData;

    if (pJob->pState->pDriver == NULL) {
        pJob->result = MA_UNAVAILABLE;
        return;
    }

    pJob->result = (pJob->pState->pDriver->getLatencies(&pJob->inputLatency, &pJob->outputLatency) == ASE_OK) ? MA_SUCCESS : MA_ERROR;
}

/* Runs a job which only needs the device on the device's driver thread. */
static ma_result ma_asio_device_run_job(ma_device* pDevice, ma_asio_thread_proc proc, ma_asio_job* pJob)
{
    memset(pJob, 0, sizeof(*pJob));
    pJob->pState  = ma_asio_find_state_by_device(pDevice);
    pJob->pDevice = pDevice;
    pJob->result  = MA_ERROR;

    if (pJob->pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    pJob->pLog = ma_device_get_log(pDevice);

    ma_asio_thread_run(&pJob->pState->thread, proc, pJob);

    return pJob->result;
}

static ma_result ma_device_start__asio(ma_device* pDevice)
{
    ma_asio_job job;
    return ma_asio_device_run_job(pDevice, ma_asio_job__device_start, &job);
}

static ma_result ma_device_stop__asio(ma_device* pDevice)
{
    ma_asio_job job;
    ma_result result;

    result = ma_asio_device_run_job(pDevice, ma_asio_job__device_stop, &job);

    /* miniaudio sends the "started" notification itself, and leaves this one to the backend. */
    if (result == MA_SUCCESS) {
        ma_asio_post_device_notification(pDevice, ma_device_notification_type_stopped);
    }

    return result;
}

static ma_result ma_context_uninit__asio(ma_context* pContext)
{
    (void)pContext;

    return MA_SUCCESS;
}
#endif  /* MA_HAS_ASIO */


/*****************************************************************************************************
Public API
*****************************************************************************************************/
MA_API ma_result ma_asio_context_init(ma_context* pContext, const ma_context_config* pConfig, ma_backend_callbacks* pCallbacks)
{
#if defined(MA_HAS_ASIO)
    ma_asio_driver_loader loader;

    (void)pConfig;

    if (pContext == NULL || pCallbacks == NULL) {
        return MA_INVALID_ARGS;
    }

    /* With no driver installed there is nothing this backend can do. Let miniaudio fall through to the next one. */
    loader = ma_asio_get_loader();
    if (loader.onGetDriverCount(loader.pUserData) == 0) {
        return MA_NO_BACKEND;
    }

    pCallbacks->onContextInit             = ma_asio_context_init;
    pCallbacks->onContextUninit           = ma_context_uninit__asio;
    pCallbacks->onContextEnumerateDevices = ma_context_enumerate_devices__asio;
    pCallbacks->onContextGetDeviceInfo    = ma_context_get_device_info__asio;
    pCallbacks->onDeviceInit              = ma_device_init__asio;
    pCallbacks->onDeviceUninit            = ma_device_uninit__asio;
    pCallbacks->onDeviceStart             = ma_device_start__asio;
    pCallbacks->onDeviceStop              = ma_device_stop__asio;
    pCallbacks->onDeviceRead              = NULL;   /* Not used. ASIO is asynchronous. */
    pCallbacks->onDeviceWrite             = NULL;
    pCallbacks->onDeviceDataLoop          = NULL;
    pCallbacks->onDeviceGetInfo           = ma_device_get_info__asio;

    return MA_SUCCESS;
#else
    (void)pContext;
    (void)pConfig;
    (void)pCallbacks;

    return MA_NO_BACKEND;
#endif
}

MA_API ma_bool32 ma_asio_is_enabled(void)
{
#if defined(MA_HAS_ASIO)
    return MA_TRUE;
#else
    return MA_FALSE;
#endif
}

MA_API ma_bool32 ma_asio_is_asio_device(const ma_device* pDevice)
{
#if defined(MA_HAS_ASIO)
    return ma_asio_find_state_by_device(pDevice) != NULL;
#else
    (void)pDevice;
    return MA_FALSE;
#endif
}

MA_API ma_result ma_asio_device_show_control_panel(ma_device* pDevice)
{
#if defined(MA_HAS_ASIO)
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    return ma_asio_thread_post(&pState->thread, ma_asio_thread_proc__show_control_panel, pState) ? MA_SUCCESS : MA_ERROR;
#else
    (void)pDevice;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_bool32 ma_asio_device_is_control_panel_open(ma_device* pDevice)
{
#if defined(MA_HAS_ASIO)
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_FALSE;
    }

    return InterlockedCompareExchange(&pState->isControlPanelOpen, 1, 1) == 1;
#else
    (void)pDevice;
    return MA_FALSE;
#endif
}

#if defined(MA_HAS_ASIO)
static ma_result ma_asio_get_channel_name_ex(ma_context* pContext, const ma_device_id* pDeviceID, ma_device* pDevice, ma_device_type deviceType, ma_uint32 channelIndex, char* pName, size_t nameCap)
{
    ma_asio_job job;

    if (deviceType != ma_device_type_playback && deviceType != ma_device_type_capture) {
        return MA_INVALID_ARGS;
    }

    memset(&job, 0, sizeof(job));
    job.deviceType   = deviceType;
    job.channelIndex = channelIndex;
    job.pName        = pName;
    job.nameCap      = nameCap;

    return ma_asio_run_query(pContext, pDeviceID, pDevice, ma_asio_job__get_channel_name, &job);
}

static ma_result ma_asio_get_buffer_size_range_ex(ma_context* pContext, const ma_device_id* pDeviceID, ma_device* pDevice, ma_asio_buffer_size_range* pRange)
{
    ma_asio_job job;

    memset(&job, 0, sizeof(job));
    job.pBufferSizeRange = pRange;

    return ma_asio_run_query(pContext, pDeviceID, pDevice, ma_asio_job__get_buffer_size_range, &job);
}

static ma_result ma_asio_get_clock_sources_ex(ma_context* pContext, const ma_device_id* pDeviceID, ma_device* pDevice, ma_asio_clock_source* pClockSources, ma_uint32 clockSourceCap, ma_uint32* pClockSourceCount)
{
    ma_asio_job job;
    ma_result result;

    if (pClockSources == NULL) {
        clockSourceCap = 0;
    }

    memset(&job, 0, sizeof(job));
    job.pClockSources  = pClockSources;
    job.clockSourceCap = clockSourceCap;

    result = ma_asio_run_query(pContext, pDeviceID, pDevice, ma_asio_job__get_clock_sources, &job);
    if (result == MA_SUCCESS && pClockSourceCount != NULL) {
        *pClockSourceCount = job.clockSourceCount;
    }

    return result;
}
#endif

MA_API ma_result ma_asio_get_channel_name(ma_context* pContext, const ma_device_id* pDeviceID, ma_device_type deviceType, ma_uint32 channelIndex, char* pName, size_t nameCap)
{
    if (pName == NULL || nameCap == 0) {
        return MA_INVALID_ARGS;
    }

    pName[0] = '\0';

#if defined(MA_HAS_ASIO)
    return ma_asio_get_channel_name_ex(pContext, pDeviceID, NULL, deviceType, channelIndex, pName, nameCap);
#else
    (void)pContext; (void)pDeviceID; (void)deviceType; (void)channelIndex;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_get_channel_name(ma_device* pDevice, ma_device_type deviceType, ma_uint32 channelIndex, char* pName, size_t nameCap)
{
    if (pName == NULL || nameCap == 0) {
        return MA_INVALID_ARGS;
    }

    pName[0] = '\0';

    if (pDevice == NULL) {
        return MA_INVALID_ARGS;
    }

#if defined(MA_HAS_ASIO)
    return ma_asio_get_channel_name_ex(NULL, NULL, pDevice, deviceType, channelIndex, pName, nameCap);
#else
    (void)deviceType; (void)channelIndex;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_get_buffer_size_range(ma_context* pContext, const ma_device_id* pDeviceID, ma_asio_buffer_size_range* pRange)
{
    if (pRange == NULL) {
        return MA_INVALID_ARGS;
    }

    memset(pRange, 0, sizeof(*pRange));

#if defined(MA_HAS_ASIO)
    return ma_asio_get_buffer_size_range_ex(pContext, pDeviceID, NULL, pRange);
#else
    (void)pContext; (void)pDeviceID;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_get_buffer_size_range(ma_device* pDevice, ma_asio_buffer_size_range* pRange)
{
    if (pRange == NULL) {
        return MA_INVALID_ARGS;
    }

    memset(pRange, 0, sizeof(*pRange));

    if (pDevice == NULL) {
        return MA_INVALID_ARGS;
    }

#if defined(MA_HAS_ASIO)
    return ma_asio_get_buffer_size_range_ex(NULL, NULL, pDevice, pRange);
#else
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_get_clock_sources(ma_context* pContext, const ma_device_id* pDeviceID, ma_asio_clock_source* pClockSources, ma_uint32 clockSourceCap, ma_uint32* pClockSourceCount)
{
    if (pClockSourceCount != NULL) {
        *pClockSourceCount = 0;
    }

#if defined(MA_HAS_ASIO)
    return ma_asio_get_clock_sources_ex(pContext, pDeviceID, NULL, pClockSources, clockSourceCap, pClockSourceCount);
#else
    (void)pContext; (void)pDeviceID; (void)pClockSources; (void)clockSourceCap;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_get_clock_sources(ma_device* pDevice, ma_asio_clock_source* pClockSources, ma_uint32 clockSourceCap, ma_uint32* pClockSourceCount)
{
    if (pClockSourceCount != NULL) {
        *pClockSourceCount = 0;
    }

    if (pDevice == NULL) {
        return MA_INVALID_ARGS;
    }

#if defined(MA_HAS_ASIO)
    return ma_asio_get_clock_sources_ex(NULL, NULL, pDevice, pClockSources, clockSourceCap, pClockSourceCount);
#else
    (void)pClockSources; (void)clockSourceCap;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_set_clock_source(ma_device* pDevice, ma_uint32 clockSourceIndex)
{
#if defined(MA_HAS_ASIO)
    ma_asio_job job;
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    memset(&job, 0, sizeof(job));
    job.pState           = pState;
    job.clockSourceIndex = clockSourceIndex;
    job.result           = MA_ERROR;

    ma_asio_thread_run(&pState->thread, ma_asio_job__set_clock_source, &job);

    return job.result;
#else
    (void)pDevice; (void)clockSourceIndex;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_get_latency(ma_device* pDevice, ma_uint32* pInputLatencyInFrames, ma_uint32* pOutputLatencyInFrames)
{
#if defined(MA_HAS_ASIO)
    ma_asio_job job;
    ma_result result;
#endif


    if (pInputLatencyInFrames != NULL) {
        *pInputLatencyInFrames = 0;
    }
    if (pOutputLatencyInFrames != NULL) {
        *pOutputLatencyInFrames = 0;
    }

#if defined(MA_HAS_ASIO)
    result = ma_asio_device_run_job(pDevice, ma_asio_job__get_latency, &job);
    if (result != MA_SUCCESS) {
        return result;
    }

    if (pInputLatencyInFrames != NULL) {
        *pInputLatencyInFrames = (ma_uint32)job.inputLatency;
    }
    if (pOutputLatencyInFrames != NULL) {
        *pOutputLatencyInFrames = (ma_uint32)job.outputLatency;
    }

    return MA_SUCCESS;
#else
    (void)pDevice;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_bool32 ma_asio_device_is_reset_requested(ma_device* pDevice)
{
#if defined(MA_HAS_ASIO)
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_FALSE;
    }

    return InterlockedCompareExchange(&pState->isResetRequested, 1, 1) == 1;
#else
    (void)pDevice;
    return MA_FALSE;
#endif
}

#if defined(MA_HAS_ASIO)
/* Runs a job the caller has already filled in on the driver thread of an open device. */
static ma_result ma_asio_device_run_prepared_job(ma_device* pDevice, ma_asio_thread_proc proc, ma_asio_job* pJob)
{
    pJob->pState = ma_asio_find_state_by_device(pDevice);
    if (pJob->pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    pJob->pDevice = pDevice;
    pJob->pLog    = ma_device_get_log(pDevice);
    pJob->result  = MA_ERROR;

    ma_asio_thread_run(&pJob->pState->thread, proc, pJob);

    return pJob->result;
}

static ma_result ma_asio_device_future(ma_device* pDevice, long selector, void* pParams)
{
    ma_asio_job job;

    memset(&job, 0, sizeof(job));
    job.futureSelector = selector;
    job.pFutureParams  = pParams;

    return ma_asio_device_run_prepared_job(pDevice, ma_asio_job__future, &job);
}
#endif

MA_API ma_result ma_asio_device_set_event_callback(ma_device* pDevice, ma_asio_event_proc onEvent, void* pUserData)
{
#if defined(MA_HAS_ASIO)
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    ma_spinlock_lock(&g_maAsioLock);
    {
        pState->onEvent        = onEvent;
        pState->pEventUserData = pUserData;
    }
    ma_spinlock_unlock(&g_maAsioLock);

    return MA_SUCCESS;
#else
    (void)pDevice; (void)onEvent; (void)pUserData;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_uint32 ma_asio_device_get_dropout_count(ma_device* pDevice)
{
#if defined(MA_HAS_ASIO)
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return 0;
    }

    return (ma_uint32)InterlockedCompareExchange(&pState->dropoutCount, 0, 0);
#else
    (void)pDevice;
    return 0;
#endif
}

MA_API ma_result ma_asio_device_set_automatic_restart(ma_device* pDevice, ma_bool32 isEnabled)
{
#if defined(MA_HAS_ASIO)
    ma_asio_device_state* pState = ma_asio_find_state_by_device(pDevice);

    if (pState == NULL) {
        return MA_INVALID_OPERATION;
    }

    InterlockedExchange(&pState->isAutomaticRestartDisabled, isEnabled ? 0 : 1);

    return MA_SUCCESS;
#else
    (void)pDevice; (void)isEnabled;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_restart(ma_device* pDevice)
{
#if defined(MA_HAS_ASIO)
    ma_asio_job job;

    memset(&job, 0, sizeof(job));

    return ma_asio_device_run_prepared_job(pDevice, ma_asio_job__restart, &job);
#else
    (void)pDevice;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_get_sample_position(ma_device* pDevice, ma_uint64* pSamplePosition, ma_uint64* pSystemTimeInNanoseconds)
{
#if defined(MA_HAS_ASIO)
    ma_asio_job job;
    ma_result result;
#endif

    if (pSamplePosition != NULL) {
        *pSamplePosition = 0;
    }
    if (pSystemTimeInNanoseconds != NULL) {
        *pSystemTimeInNanoseconds = 0;
    }

#if defined(MA_HAS_ASIO)
    memset(&job, 0, sizeof(job));

    result = ma_asio_device_run_prepared_job(pDevice, ma_asio_job__get_sample_position, &job);
    if (result != MA_SUCCESS) {
        return result;
    }

    if (pSamplePosition != NULL) {
        *pSamplePosition = job.samplePosition;
    }
    if (pSystemTimeInNanoseconds != NULL) {
        *pSystemTimeInNanoseconds = job.systemTimeInNanoseconds;
    }

    return MA_SUCCESS;
#else
    (void)pDevice;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_bool32 ma_asio_device_has_capability(ma_device* pDevice, ma_asio_capability capability)
{
#if defined(MA_HAS_ASIO)
    long selector;

    switch (capability)
    {
        case ma_asio_capability_input_monitor:     selector = kAsioCanInputMonitor;   break;
        case ma_asio_capability_input_gain:        selector = kAsioCanInputGain;      break;
        case ma_asio_capability_input_meter:       selector = kAsioCanInputMeter;     break;
        case ma_asio_capability_output_gain:       selector = kAsioCanOutputGain;     break;
        case ma_asio_capability_output_meter:      selector = kAsioCanOutputMeter;    break;
        case ma_asio_capability_dropout_reporting: selector = kAsioCanReportOverload; break;
        default: return MA_FALSE;
    }

    return ma_asio_device_future(pDevice, selector, NULL) == MA_SUCCESS;
#else
    (void)pDevice; (void)capability;
    return MA_FALSE;
#endif
}

MA_API ma_result ma_asio_device_set_input_monitor(ma_device* pDevice, ma_int32 inputChannel, ma_uint32 outputChannel, ma_uint32 gain, ma_uint32 pan, ma_bool32 isEnabled)
{
#if defined(MA_HAS_ASIO)
    ASIOInputMonitor inputMonitor;

    memset(&inputMonitor, 0, sizeof(inputMonitor));
    inputMonitor.input  = (long)inputChannel;
    inputMonitor.output = (long)outputChannel;
    inputMonitor.gain   = (long)((gain < (ma_uint32)MA_ASIO_GAIN_MAX) ? gain : (ma_uint32)MA_ASIO_GAIN_MAX);
    inputMonitor.pan    = (long)((pan < (ma_uint32)MA_ASIO_PAN_RIGHT) ? pan : (ma_uint32)MA_ASIO_PAN_RIGHT);
    inputMonitor.state  = isEnabled ? ASIOTrue : ASIOFalse;

    return ma_asio_device_future(pDevice, kAsioSetInputMonitor, &inputMonitor);
#else
    (void)pDevice; (void)inputChannel; (void)outputChannel; (void)gain; (void)pan; (void)isEnabled;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_set_channel_gain(ma_device* pDevice, ma_device_type deviceType, ma_uint32 channelIndex, ma_uint32 gain)
{
#if defined(MA_HAS_ASIO)
    ASIOChannelControls channelControls;

    if (deviceType != ma_device_type_playback && deviceType != ma_device_type_capture) {
        return MA_INVALID_ARGS;
    }

    memset(&channelControls, 0, sizeof(channelControls));
    channelControls.channel = (long)channelIndex;
    channelControls.isInput = (deviceType == ma_device_type_capture) ? ASIOTrue : ASIOFalse;
    channelControls.gain    = (long)((gain < (ma_uint32)MA_ASIO_GAIN_MAX) ? gain : (ma_uint32)MA_ASIO_GAIN_MAX);

    return ma_asio_device_future(pDevice, (deviceType == ma_device_type_capture) ? kAsioSetInputGain : kAsioSetOutputGain, &channelControls);
#else
    (void)pDevice; (void)deviceType; (void)channelIndex; (void)gain;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_device_get_channel_meter(ma_device* pDevice, ma_device_type deviceType, ma_uint32 channelIndex, ma_uint32* pLevel)
{
#if defined(MA_HAS_ASIO)
    ASIOChannelControls channelControls;
    ma_result result;
#endif

    if (pLevel == NULL) {
        return MA_INVALID_ARGS;
    }

    *pLevel = 0;

#if defined(MA_HAS_ASIO)
    if (deviceType != ma_device_type_playback && deviceType != ma_device_type_capture) {
        return MA_INVALID_ARGS;
    }

    memset(&channelControls, 0, sizeof(channelControls));
    channelControls.channel = (long)channelIndex;
    channelControls.isInput = (deviceType == ma_device_type_capture) ? ASIOTrue : ASIOFalse;

    result = ma_asio_device_future(pDevice, (deviceType == ma_device_type_capture) ? kAsioGetInputMeter : kAsioGetOutputMeter, &channelControls);
    if (result != MA_SUCCESS) {
        return result;
    }

    *pLevel = (channelControls.meter > 0) ? (ma_uint32)channelControls.meter : 0;

    return MA_SUCCESS;
#else
    (void)pDevice; (void)deviceType; (void)channelIndex;
    return MA_INVALID_OPERATION;
#endif
}

MA_API ma_result ma_asio_get_driver_version(ma_context* pContext, const ma_device_id* pDeviceID, ma_int32* pVersion)
{
#if defined(MA_HAS_ASIO)
    ma_asio_job job;
    ma_result result;
#endif

    if (pVersion == NULL) {
        return MA_INVALID_ARGS;
    }

    *pVersion = 0;

#if defined(MA_HAS_ASIO)
    memset(&job, 0, sizeof(job));

    result = ma_asio_run_query(pContext, pDeviceID, NULL, ma_asio_job__get_driver_version, &job);
    if (result == MA_SUCCESS) {
        *pVersion = job.driverVersion;
    }

    return result;
#else
    (void)pContext; (void)pDeviceID;
    return MA_INVALID_OPERATION;
#endif
}

MA_API void ma_asio_set_driver_loader(const ma_asio_driver_loader* pLoader)
{
#if defined(MA_HAS_ASIO)
    ma_spinlock_lock(&g_maAsioLock);
    {
        if (pLoader != NULL) {
            g_maAsioLoader = *pLoader;
            g_maAsioHasCustomLoader = MA_TRUE;
        } else {
            g_maAsioHasCustomLoader = MA_FALSE;
        }
    }
    ma_spinlock_unlock(&g_maAsioLock);
#else
    (void)pLoader;
#endif
}

#endif  /* MA_NO_DEVICE_IO */
#endif  /* miniaudio_asio_cpp */
