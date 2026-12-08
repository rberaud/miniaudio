/*
Demonstrates the ASIO backend, and doubles as a manual check against real hardware.

    asio_example                    Lists the installed ASIO drivers and what each one offers.
    asio_example <index>            Opens the driver at the given index with every input and output channel,
                                    and displays a peak meter for each input. Outputs stay silent.
    asio_example <index> <output>   Same, and plays a quiet sine wave on the given output channel (1 based).

While a driver is open, typing p then Enter opens the control panel supplied by its manufacturer. Change
the buffer size or the sample rate in there and press Enter again: the driver is restarted by the backend
and audio carries on with the new settings.

This is a C program. Only miniaudio_asio.cpp needs to be compiled as C++.

License
-------
Same terms as miniaudio: public domain (Unlicense) or MIT No Attribution, whichever you prefer. See the
LICENSE file at the root of the repository.
This covers this file only. The Steinberg ASIO SDK it is compiled against has its own license, which
applies to anything built with it: see the README in extras/backends/asio.
*/
#include "../miniaudio_asio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_METERED_CHANNELS 64

typedef struct
{
    ma_waveform sine;
    ma_uint32 toneChannel;                      /* 0 based. Only used when hasTone is set. */
    ma_bool32 hasTone;
    ma_uint64 framesProcessed;                  /* Proof that the driver is actually calling us. */
    float inputPeaks[MAX_METERED_CHANNELS];     /* Written by the audio thread, read and reset by the main thread. Good enough for a meter. */
    volatile int restartCount;                  /* Written by the event callback. */
    volatile int isLost;
} example_state;

/* Called from one of the driver's threads. Only takes note of what happened, the main thread does the talking. */
static void event_callback(ma_device* pDevice, ma_asio_event_type type, void* pUserData)
{
    example_state* pState = (example_state*)pUserData;

    (void)pDevice;

    if (type == ma_asio_event_type_restarted) {
        pState->restartCount += 1;
        pState->isLost = 0;
    } else if (type == ma_asio_event_type_lost) {
        pState->isLost = 1;
    }
}

static void data_callback(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount)
{
    example_state* pState = (example_state*)pDevice->pUserData;
    ma_uint32 iFrame;
    ma_uint32 iChannel;

    pState->framesProcessed += frameCount;

    if (pInput != NULL) {
        const float* pInputF32 = (const float*)pInput;
        ma_uint32 channels = pDevice->capture.channels;

        for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
            for (iChannel = 0; iChannel < channels && iChannel < MAX_METERED_CHANNELS; iChannel += 1) {
                float sample = pInputF32[iFrame * channels + iChannel];
                if (sample < 0) {
                    sample = -sample;
                }
                if (sample > pState->inputPeaks[iChannel]) {
                    pState->inputPeaks[iChannel] = sample;
                }
            }
        }
    }

    /* The output buffer is silent on entry. Only the selected channel gets the tone. */
    if (pOutput != NULL && pState->hasTone && pState->toneChannel < pDevice->playback.channels) {
        float* pOutputF32 = (float*)pOutput;
        ma_uint32 channels = pDevice->playback.channels;

        for (iFrame = 0; iFrame < frameCount; iFrame += 1) {
            float sample;
            ma_waveform_read_pcm_frames(&pState->sine, &sample, 1, NULL);
            pOutputF32[iFrame * channels + pState->toneChannel] = sample;
        }
    }
}

static void print_device_list(ma_context* pContext, ma_device_info* pPlaybackInfos, ma_uint32 playbackCount)
{
    ma_uint32 iDevice;

    printf("Installed ASIO drivers:\n");

    for (iDevice = 0; iDevice < playbackCount; iDevice += 1) {
        ma_device_info playbackInfo;
        ma_device_info captureInfo;
        ma_result playbackResult;
        ma_result captureResult;

        printf("  %u: %s\n", iDevice, pPlaybackInfos[iDevice].name);

        /* This loads the driver, which fails when its hardware is not connected. */
        playbackResult = ma_context_get_device_info(pContext, ma_device_type_playback, &pPlaybackInfos[iDevice].id, &playbackInfo);
        captureResult  = ma_context_get_device_info(pContext, ma_device_type_capture,  &pPlaybackInfos[iDevice].id, &captureInfo);

        if (playbackResult != MA_SUCCESS && captureResult != MA_SUCCESS) {
            printf("       Not available (%s). Is the hardware connected?\n", ma_result_description(playbackResult));
            continue;
        }

        if (captureResult == MA_SUCCESS && captureInfo.nativeDataFormatCount > 0) {
            printf("       Inputs:  %u\n", captureInfo.nativeDataFormats[0].channels);
        }

        if (playbackResult == MA_SUCCESS && playbackInfo.nativeDataFormatCount > 0) {
            ma_uint32 iFormat;

            printf("       Outputs: %u\n", playbackInfo.nativeDataFormats[0].channels);
            printf("       Sample rates:");
            for (iFormat = 0; iFormat < playbackInfo.nativeDataFormatCount; iFormat += 1) {
                printf(" %u", playbackInfo.nativeDataFormats[iFormat].sampleRate);
            }
            printf("\n");
        }

        {
            ma_asio_buffer_size_range range;
            ma_asio_clock_source clockSources[MA_ASIO_MAX_CLOCK_SOURCES];
            ma_uint32 clockSourceCount = 0;
            ma_uint32 iClockSource;

            if (ma_asio_get_buffer_size_range(pContext, &pPlaybackInfos[iDevice].id, &range) == MA_SUCCESS) {
                printf("       Buffer size: %u frames, selectable from %u to %u", range.preferredSizeInFrames, range.minSizeInFrames, range.maxSizeInFrames);
                if (range.granularity > 0) {
                    printf(" in steps of %d\n", (int)range.granularity);
                } else if (range.granularity == -1) {
                    printf(" in powers of two\n");
                } else {
                    printf("\n");
                }
            }

            if (ma_asio_get_clock_sources(pContext, &pPlaybackInfos[iDevice].id, clockSources, MA_ASIO_MAX_CLOCK_SOURCES, &clockSourceCount) == MA_SUCCESS) {
                for (iClockSource = 0; iClockSource < clockSourceCount && iClockSource < MA_ASIO_MAX_CLOCK_SOURCES; iClockSource += 1) {
                    printf("       Clock source %u: %s%s\n", clockSources[iClockSource].index, clockSources[iClockSource].name, clockSources[iClockSource].isCurrent ? " (current)" : "");
                }
            }
        }
    }
}

/* Prints the names the driver gives to the channels of an open device. */
static void print_channel_names(ma_device* pDevice, ma_device_type deviceType, const char* pLabel, ma_uint32 channelCount)
{
    ma_uint32 iChannel;

    for (iChannel = 0; iChannel < channelCount; iChannel += 1) {
        char name[MA_ASIO_NAME_CAP];
        if (ma_asio_device_get_channel_name(pDevice, deviceType, iChannel, name, sizeof(name)) == MA_SUCCESS) {
            printf("    %s %2u: %s\n", pLabel, iChannel + 1, name);
        }
    }
}

int main(int argc, char** argv)
{
    ma_backend backends[] = { ma_backend_custom };
    ma_context_config contextConfig;
    ma_context context;
    ma_device_info* pPlaybackInfos;
    ma_uint32 playbackCount;
    ma_device_config deviceConfig;
    ma_device device;
    ma_waveform_config sineConfig;
    ma_result result;
    ma_uint32 deviceIndex;
    ma_uint32 inputLatency;
    ma_uint32 outputLatency;
    ma_bool32 hasInputs = MA_TRUE;
    int restartCountSeen = 0;
    static example_state state;     /* Static so it is zero initialized. */

    if (!ma_asio_is_enabled()) {
        printf("This build of miniaudio does not include ASIO support.\n");
        return 1;
    }

    /* This is all it takes to use ASIO: one callback in the context config, and ma_backend_custom in the list of backends. */
    contextConfig = ma_context_config_init();
    contextConfig.custom.onContextInit = ma_asio_context_init;

    result = ma_context_init(backends, 1, &contextConfig, &context);
    if (result != MA_SUCCESS) {
        printf("No ASIO driver is installed on this computer.\n");
        return 1;
    }

    result = ma_context_get_devices(&context, &pPlaybackInfos, &playbackCount, NULL, NULL);
    if (result != MA_SUCCESS) {
        printf("Failed to list ASIO drivers.\n");
        ma_context_uninit(&context);
        return 1;
    }

    if (argc < 2) {
        print_device_list(&context, pPlaybackInfos, playbackCount);
        printf("\nRun again with a driver index to open it.\n");
        ma_context_uninit(&context);
        return 0;
    }

    deviceIndex = (ma_uint32)atoi(argv[1]);
    if (deviceIndex >= playbackCount) {
        printf("There is no driver at index %u.\n", deviceIndex);
        ma_context_uninit(&context);
        return 1;
    }

    if (argc >= 3 && atoi(argv[2]) >= 1) {
        state.hasTone     = MA_TRUE;
        state.toneChannel = (ma_uint32)atoi(argv[2]) - 1;
    }

    /*
    A channel count of 0 asks for every channel the driver has. The sample rate and period size are left at
    0 as well, which keeps whatever is currently selected in the driver's own control panel.
    */
    deviceConfig = ma_device_config_init(ma_device_type_duplex);
    deviceConfig.capture.pDeviceID  = &pPlaybackInfos[deviceIndex].id;
    deviceConfig.capture.format     = ma_format_f32;
    deviceConfig.capture.channels   = 0;
    deviceConfig.playback.pDeviceID = &pPlaybackInfos[deviceIndex].id;
    deviceConfig.playback.format    = ma_format_f32;
    deviceConfig.playback.channels  = 0;
    deviceConfig.sampleRate         = 0;
    deviceConfig.dataCallback       = data_callback;
    deviceConfig.pUserData          = &state;

    result = ma_device_init(&context, &deviceConfig, &device);
    if (result == MA_DEVICE_TYPE_NOT_SUPPORTED) {
        /* The driver has no inputs. Outputs only then. */
        hasInputs = MA_FALSE;
        deviceConfig.deviceType = ma_device_type_playback;
        result = ma_device_init(&context, &deviceConfig, &device);
    }

    if (result != MA_SUCCESS) {
        printf("Failed to open \"%s\": %s. Is the hardware connected?\n", pPlaybackInfos[deviceIndex].name, ma_result_description(result));
        ma_context_uninit(&context);
        return 1;
    }

    sineConfig = ma_waveform_config_init(ma_format_f32, 1, device.sampleRate, ma_waveform_type_sine, 0.1, 440);
    ma_waveform_init(&sineConfig, &state.sine);

    ma_asio_device_get_latency(&device, &inputLatency, &outputLatency);
    ma_asio_device_set_event_callback(&device, event_callback, &state);

    printf("Opened \"%s\"\n", device.playback.name);
    printf("  Inputs:       %u\n", hasInputs ? device.capture.channels : 0);
    printf("  Outputs:      %u\n", device.playback.channels);
    printf("  Sample rate:  %u Hz\n", device.sampleRate);
    printf("  Buffer size:  %u frames\n", device.playback.internalPeriodSizeInFrames);
    printf("  Latency:      %u frames in, %u frames out\n", inputLatency, outputLatency);
    if (hasInputs) {
        print_channel_names(&device, ma_device_type_capture, "Input ", device.capture.channels);
    }
    print_channel_names(&device, ma_device_type_playback, "Output", device.playback.channels);
    if (state.hasTone) {
        if (state.toneChannel < device.playback.channels) {
            printf("  Playing a 440 Hz tone on output %u.\n", state.toneChannel + 1);
        } else {
            printf("  Output %u does not exist. Nothing will be played.\n", state.toneChannel + 1);
        }
    }

    result = ma_device_start(&device);
    if (result != MA_SUCCESS) {
        printf("Failed to start the device: %s\n", ma_result_description(result));
        ma_device_uninit(&device);
        ma_context_uninit(&context);
        return 1;
    }

    printf("\nPress Enter to print the input levels. Type p then Enter to open the driver's control panel, q then Enter to quit.\n");
    for (;;) {
        char line[64];
        ma_uint32 iChannel;

        if (fgets(line, sizeof(line), stdin) == NULL || line[0] == 'q') {
            break;
        }

        if (line[0] == 'p') {
            /* Does not wait for the panel to be closed: audio and this prompt both keep going. */
            result = ma_asio_device_show_control_panel(&device);
            printf("  Control panel requested: %s\n", ma_result_description(result));
            continue;
        }

        if (ma_asio_device_is_control_panel_open(&device)) {
            printf("  The driver's control panel is open.\n");
        }

        if (state.isLost) {
            printf("  The driver could not be restarted. Is the hardware still connected?\n");
        } else if (state.restartCount != restartCountSeen) {
            restartCountSeen = state.restartCount;
            ma_asio_device_get_latency(&device, &inputLatency, &outputLatency);
            printf("  The driver settings have changed and the driver was restarted: %u Hz, %u frames, latency %u in / %u out.\n",
                device.playback.internalSampleRate, device.playback.internalPeriodSizeInFrames, inputLatency, outputLatency);
        }

        if (ma_asio_device_has_capability(&device, ma_asio_capability_dropout_reporting)) {
            printf("  Dropouts reported by the driver: %u\n", ma_asio_device_get_dropout_count(&device));
        }

        printf("  Audio processed so far: %.1f seconds\n", (double)state.framesProcessed / device.sampleRate);

        if (hasInputs) {
            for (iChannel = 0; iChannel < device.capture.channels && iChannel < MAX_METERED_CHANNELS; iChannel += 1) {
                printf("  Input %2u: peak %.6f\n", iChannel + 1, state.inputPeaks[iChannel]);
                state.inputPeaks[iChannel] = 0;
            }
        }
    }

    ma_device_uninit(&device);
    ma_waveform_uninit(&state.sine);
    ma_context_uninit(&context);

    return 0;
}
