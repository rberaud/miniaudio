/*
Automated tests for the device extras layer.

Runs on every platform. The first part uses miniaudio's null backend, which needs no audio hardware and
behaves the same everywhere: it checks the stand-in answers and the estimation of dropouts. The second part
opens the default playback device of the machine's real backend, if there is one, and checks whatever that
backend is supposed to answer for real. It is skipped, and says so, on a machine without audio.

What the layer answers on an ASIO device is tested with the ASIO backend, in
extras/backends/asio/tests/asio_test.cpp.

Like every other miniaudio test, this is compiled as a single translation unit.

License
-------
Same terms as miniaudio: public domain (Unlicense) or MIT No Attribution, whichever you prefer. See the
LICENSE file at the root of the repository.
*/
#include "../../../miniaudio.c"
#include "../miniaudio_device_ext.c"

#include <stdio.h>

static int g_checkCount   = 0;
static int g_failureCount = 0;

#define CHECK(condition) \
    do { \
        g_checkCount += 1; \
        if (!(condition)) { \
            g_failureCount += 1; \
            printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        } \
    } while (0)

#define CHECK_RESULT(expression, expected) \
    do { \
        ma_result checkResult_ = (expression); \
        g_checkCount += 1; \
        if (checkResult_ != (expected)) { \
            g_failureCount += 1; \
            printf("  FAILED %s:%d: %s returned %d (%s), expected %s\n", __FILE__, __LINE__, #expression, (int)checkResult_, ma_result_description(checkResult_), #expected); \
        } \
    } while (0)

typedef struct
{
    volatile ma_uint32 callbackCount;
    volatile ma_uint32 stallOnCallback;         /* The callback with this number sleeps, as an overloaded application would. 0 for none. */
    ma_uint32 stallInMilliseconds;
    volatile ma_uint32 eventCounts[8];
    volatile ma_uint32 notificationCount;
} test_state;

static void data_callback(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount)
{
    test_state* pState = (test_state*)pDevice->pUserData;

    (void)pOutput;
    (void)pInput;
    (void)frameCount;

    pState->callbackCount += 1;

    if (pState->stallOnCallback != 0 && pState->callbackCount == pState->stallOnCallback) {
        ma_sleep(pState->stallInMilliseconds);
    }
}

static void notification_callback(const ma_device_notification* pNotification)
{
    test_state* pState = (test_state*)pNotification->pDevice->pUserData;

    pState->notificationCount += 1;
}

static void event_callback(ma_device* pDevice, ma_device_ext_event_type type, void* pUserData)
{
    test_state* pState = (test_state*)pUserData;

    (void)pDevice;

    pState->eventCounts[type] += 1;
}

static const char* source_name(ma_device_ext_source source)
{
    switch (source)
    {
        case ma_device_ext_source_backend:   return "from the system";
        case ma_device_ext_source_estimated: return "stand-in";
        default:                             return "not available";
    }
}


static void test_stand_ins(void)
{
    ma_backend backends[] = { ma_backend_null };
    ma_context context;
    ma_device device;
    ma_device_config config;
    test_state state;
    ma_device_ext_source source;
    char name[MA_DEVICE_EXT_NAME_CAP];
    char shortName[4];
    ma_device_ext_buffer_size_range range;
    ma_device_ext_clock_source clockSources[2];
    ma_uint32 clockSourceCount;
    ma_uint32 inputLatency;
    ma_uint32 outputLatency;

    printf("Stand-in answers (null backend)\n");

    memset(&state, 0, sizeof(state));

    CHECK_RESULT(ma_context_init(backends, 1, NULL, &context), MA_SUCCESS);

    config = ma_device_config_init(ma_device_type_duplex);
    config.playback.format    = ma_format_f32;
    config.playback.channels  = 6;
    config.capture.format     = ma_format_f32;
    config.capture.channels   = 4;
    config.sampleRate         = 48000;
    config.periodSizeInFrames = 480;
    config.periods            = 3;
    config.dataCallback       = data_callback;
    config.pUserData          = &state;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);

    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_channel_names)     == ma_device_ext_source_estimated);
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_buffer_size_range) == ma_device_ext_source_estimated);
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_latency)           == ma_device_ext_source_estimated);
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_clock_sources)     == ma_device_ext_source_estimated);
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_settings_window)   == ma_device_ext_source_none);
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_dropouts)          == ma_device_ext_source_estimated);
    CHECK(ma_device_ext_get_source(NULL,    ma_device_ext_feature_latency)           == ma_device_ext_source_none);

    /* Channel names. */
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_capture, 0, name, sizeof(name), &source), MA_SUCCESS);
    CHECK(strcmp(name, "Input 1") == 0 && source == ma_device_ext_source_estimated);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_capture, device.capture.internalChannels - 1, name, sizeof(name), NULL), MA_SUCCESS);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_capture, device.capture.internalChannels, name, sizeof(name), &source), MA_INVALID_ARGS);
    CHECK(name[0] == '\0' && source == ma_device_ext_source_none);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_playback, 1, name, sizeof(name), NULL), MA_SUCCESS);
    CHECK(strcmp(name, "Output 2") == 0);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_playback, 0, shortName, sizeof(shortName), NULL), MA_SUCCESS);
    CHECK(strcmp(shortName, "Out") == 0);    /* Truncated, and terminated. */
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_duplex, 0, name, sizeof(name), NULL), MA_INVALID_ARGS);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_playback, 0, NULL, 0, NULL), MA_INVALID_ARGS);

    /* Buffer sizes: the current one is the only choice. */
    CHECK_RESULT(ma_device_ext_get_buffer_size_range(&device, &range, &source), MA_SUCCESS);
    CHECK(source == ma_device_ext_source_estimated);
    CHECK(range.currentSizeInFrames == device.playback.internalPeriodSizeInFrames && range.currentSizeInFrames != 0);
    CHECK(range.minSizeInFrames == range.currentSizeInFrames && range.maxSizeInFrames == range.currentSizeInFrames && range.preferredSizeInFrames == range.currentSizeInFrames);
    CHECK(range.granularity == 0);
    CHECK_RESULT(ma_device_ext_get_buffer_size_range(&device, NULL, NULL), MA_INVALID_ARGS);

    /* Latency: what is known of it. */
    CHECK_RESULT(ma_device_ext_get_latency(&device, &inputLatency, &outputLatency, &source), MA_SUCCESS);
    CHECK(source == ma_device_ext_source_estimated);
    CHECK(outputLatency == device.playback.internalPeriodSizeInFrames * device.playback.internalPeriods);
    CHECK(inputLatency  == device.capture.internalPeriodSizeInFrames);
    CHECK_RESULT(ma_device_ext_get_latency(&device, NULL, NULL, NULL), MA_SUCCESS);

    /* One clock. */
    CHECK_RESULT(ma_device_ext_get_clock_sources(&device, NULL, 0, &clockSourceCount, NULL), MA_SUCCESS);
    CHECK(clockSourceCount == 1);
    CHECK_RESULT(ma_device_ext_get_clock_sources(&device, clockSources, 2, &clockSourceCount, &source), MA_SUCCESS);
    CHECK(clockSourceCount == 1 && source == ma_device_ext_source_estimated);
    CHECK(clockSources[0].index == 0 && clockSources[0].isCurrent == MA_TRUE && strcmp(clockSources[0].name, "Internal") == 0);
    CHECK_RESULT(ma_device_ext_get_clock_sources(&device, NULL, 2, &clockSourceCount, NULL), MA_INVALID_ARGS);
    CHECK_RESULT(ma_device_ext_set_clock_source(&device, 0), MA_SUCCESS);
    CHECK_RESULT(ma_device_ext_set_clock_source(&device, 1), MA_INVALID_ARGS);

    /* No settings window, and a clear answer. */
    CHECK_RESULT(ma_device_ext_show_settings(&device), MA_NOT_IMPLEMENTED);

    ma_device_uninit(&device);

    /* A device which is gone gets clean refusals. */
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_latency) == ma_device_ext_source_none);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_playback, 0, name, sizeof(name), NULL), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_device_ext_get_buffer_size_range(&device, &range, NULL), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_device_ext_get_latency(&device, &inputLatency, &outputLatency, NULL), MA_INVALID_OPERATION);
    CHECK(inputLatency == 0 && outputLatency == 0);
    CHECK_RESULT(ma_device_ext_get_clock_sources(&device, clockSources, 2, &clockSourceCount, NULL), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_device_ext_set_clock_source(&device, 0), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_device_ext_show_settings(&device), MA_INVALID_OPERATION);

    ma_context_uninit(&context);
}

static void test_estimated_dropouts(void)
{
    ma_backend backends[] = { ma_backend_null };
    ma_context context;
    ma_device device;
    ma_device_config config;
    test_state state;
    ma_device_ext_monitor monitor;
    ma_device_ext_monitor monitor2;
    ma_uint32 callbackCount;

    printf("Estimated dropouts (null backend)\n");

    memset(&state, 0, sizeof(state));

    CHECK_RESULT(ma_context_init(backends, 1, NULL, &context), MA_SUCCESS);

    /* A device buffer of 3 x 50 milliseconds. Generous, so that a busy test machine does not produce dropouts of its own. */
    config = ma_device_config_init(ma_device_type_playback);
    config.playback.format          = ma_format_f32;
    config.playback.channels        = 2;
    config.sampleRate               = 48000;
    config.periodSizeInFrames       = 2400;
    config.periods                  = 3;
    config.dataCallback             = data_callback;
    config.notificationCallback     = notification_callback;
    config.pUserData                = &state;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);

    CHECK_RESULT(ma_device_ext_monitor_init(&device, event_callback, &state, &monitor), MA_SUCCESS);
    CHECK_RESULT(ma_device_ext_monitor_init(&device, event_callback, &state, &monitor2), MA_BUSY);     /* One monitor per device. */
    CHECK_RESULT(ma_device_ext_monitor_init(NULL, event_callback, &state, &monitor2), MA_INVALID_ARGS);
    CHECK_RESULT(ma_device_ext_monitor_init(&device, event_callback, &state, NULL), MA_INVALID_ARGS);
    CHECK(ma_device_ext_monitor_get_dropout_count(&monitor) == 0);
    CHECK(ma_device_ext_monitor_get_dropout_count(NULL) == 0);

    /* Running normally: nothing is reported, and the application's callbacks are the ones being called. */
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    ma_sleep(500);
    CHECK(state.callbackCount > 0);
    CHECK(state.notificationCount == 1);    /* Started. */
    CHECK(ma_device_ext_monitor_get_dropout_count(&monitor) == 0);
    CHECK(state.eventCounts[ma_device_ext_event_type_dropout] == 0);

    /* The application takes longer over one callback than the device has audio for. */
    state.stallInMilliseconds = 400;
    state.stallOnCallback     = state.callbackCount + 2;
    ma_sleep(1000);
    CHECK(ma_device_ext_monitor_get_dropout_count(&monitor) == 1);
    CHECK(state.eventCounts[ma_device_ext_event_type_dropout] == 1);
    state.stallOnCallback = 0;

    /* Stopping and starting leaves a long gap between two callbacks. It is not a dropout. */
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    ma_sleep(400);
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    ma_sleep(400);
    CHECK(ma_device_ext_monitor_get_dropout_count(&monitor) == 1);
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    CHECK(state.notificationCount == 4);    /* Started, stopped, started, stopped: all of them still reach the application. */

    /* Detached: the device is as it was, and nothing is counted any more. */
    ma_device_ext_monitor_uninit(&monitor);
    ma_device_ext_monitor_uninit(&monitor);     /* Twice is harmless. */
    ma_device_ext_monitor_uninit(NULL);
    CHECK(device.onData == data_callback);
    CHECK(device.onNotification == notification_callback);
    CHECK(ma_device_ext_monitor_get_dropout_count(&monitor) == 0);

    callbackCount = state.callbackCount;
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    ma_sleep(300);
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    CHECK(state.callbackCount > callbackCount);

    /* A monitor with no event function only counts. And the slot of the first one was given back. */
    CHECK_RESULT(ma_device_ext_monitor_init(&device, NULL, NULL, &monitor), MA_SUCCESS);
    state.stallInMilliseconds = 400;
    state.stallOnCallback     = state.callbackCount + 3;
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    ma_sleep(1000);
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    CHECK(ma_device_ext_monitor_get_dropout_count(&monitor) == 1);
    CHECK(state.eventCounts[ma_device_ext_event_type_dropout] == 1);
    ma_device_ext_monitor_uninit(&monitor);

    ma_device_uninit(&device);
    ma_context_uninit(&context);
}

static void test_monitor_limit(void)
{
    ma_backend backends[] = { ma_backend_null };
    ma_context context;
    ma_device devices[MA_DEVICE_EXT_MAX_MONITORS + 1];
    ma_device_ext_monitor monitors[MA_DEVICE_EXT_MAX_MONITORS + 1];
    test_state state;
    ma_uint32 i;

    printf("More devices than there are monitors\n");

    memset(&state, 0, sizeof(state));

    CHECK_RESULT(ma_context_init(backends, 1, NULL, &context), MA_SUCCESS);

    for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS + 1; i += 1) {
        ma_device_config config = ma_device_config_init(ma_device_type_playback);
        config.dataCallback = data_callback;
        config.pUserData    = &state;
        CHECK_RESULT(ma_device_init(&context, &config, &devices[i]), MA_SUCCESS);
    }

    for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS; i += 1) {
        CHECK_RESULT(ma_device_ext_monitor_init(&devices[i], NULL, NULL, &monitors[i]), MA_SUCCESS);
    }

    /* One too many: a clear refusal, and the device is left alone. */
    CHECK_RESULT(ma_device_ext_monitor_init(&devices[MA_DEVICE_EXT_MAX_MONITORS], NULL, NULL, &monitors[MA_DEVICE_EXT_MAX_MONITORS]), MA_OUT_OF_RANGE);
    CHECK(devices[MA_DEVICE_EXT_MAX_MONITORS].onData == data_callback);

    ma_device_ext_monitor_uninit(&monitors[3]);
    CHECK_RESULT(ma_device_ext_monitor_init(&devices[MA_DEVICE_EXT_MAX_MONITORS], NULL, NULL, &monitors[MA_DEVICE_EXT_MAX_MONITORS]), MA_SUCCESS);

    for (i = 0; i < MA_DEVICE_EXT_MAX_MONITORS + 1; i += 1) {
        ma_device_ext_monitor_uninit(&monitors[i]);
        ma_device_uninit(&devices[i]);
    }

    ma_context_uninit(&context);
}

/* The machine's own audio system, whichever it is. Needs a working playback device, and is skipped without one. */
static void test_real_backend(const char* pBackendName)
{
    ma_context context;
    ma_device device;
    ma_device_config config;
    test_state state;
    ma_device_ext_monitor monitor;
    ma_device_ext_source source;
    ma_device_ext_buffer_size_range range;
    ma_uint32 inputLatency;
    ma_uint32 outputLatency;
    char name[MA_DEVICE_EXT_NAME_CAP];
    ma_bool32 isWASAPI;
    ma_bool32 reportsDropouts;
    ma_backend backend = ma_backend_null;
    ma_uint32 dropoutsBefore;
    ma_uint32 timingBefore;

    printf("The audio system of this machine\n");

    memset(&state, 0, sizeof(state));

    if (pBackendName != NULL && ma_get_backend_from_name(pBackendName, &backend) != MA_SUCCESS) {
        printf("  FAILED: \"%s\" is not the name of a backend.\n", pBackendName);
        g_failureCount += 1;
        return;
    }

    if (ma_context_init((pBackendName != NULL) ? &backend : NULL, (pBackendName != NULL) ? 1 : 0, NULL, &context) != MA_SUCCESS) {
        printf("  SKIPPED: no audio system could be initialized.\n");
        return;
    }

    if (context.backend == ma_backend_null) {
        printf("  SKIPPED: no audio system other than the null backend is available.\n");
        ma_context_uninit(&context);
        return;
    }

    config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.dataCallback    = data_callback;     /* Leaves the output silent. */
    config.pUserData       = &state;
    if (ma_device_init(&context, &config, &device) != MA_SUCCESS) {
        printf("  SKIPPED: %s is available but has no playback device which can be opened.\n", ma_get_backend_name(context.backend));
        ma_context_uninit(&context);
        return;
    }

    isWASAPI        = (context.backend == ma_backend_wasapi);
    reportsDropouts = (context.backend == ma_backend_aaudio || context.backend == ma_backend_pulseaudio || context.backend == ma_backend_jack);

    printf("  Backend: %s. Device: %s, %u Hz, %u channels.\n", ma_get_backend_name(context.backend), device.playback.name, device.playback.internalSampleRate, device.playback.internalChannels);

    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_playback, 0, name, sizeof(name), &source), MA_SUCCESS);
    CHECK(strcmp(name, "Output 1") == 0 && source == ma_device_ext_source_estimated);
    CHECK_RESULT(ma_device_ext_get_channel_name(&device, ma_device_type_capture, 0, name, sizeof(name), NULL), MA_INVALID_ARGS);    /* A playback device has no inputs. */

    CHECK_RESULT(ma_device_ext_get_buffer_size_range(&device, &range, &source), MA_SUCCESS);
    printf("  Buffer sizes: %u to %u frames, preferred %u, current %u (%s).\n", range.minSizeInFrames, range.maxSizeInFrames, range.preferredSizeInFrames, range.currentSizeInFrames, source_name(source));
    CHECK(source == ((isWASAPI) ? ma_device_ext_source_backend : ma_device_ext_source_estimated));
    CHECK(range.minSizeInFrames != 0 && range.minSizeInFrames <= range.preferredSizeInFrames && range.preferredSizeInFrames <= range.maxSizeInFrames);
    CHECK(range.currentSizeInFrames == device.playback.internalPeriodSizeInFrames);
    CHECK(source == ma_device_ext_get_source(&device, ma_device_ext_feature_buffer_size_range));

    CHECK_RESULT(ma_device_ext_get_latency(&device, &inputLatency, &outputLatency, &source), MA_SUCCESS);
    printf("  Output latency: %u frames, %.1f ms (%s).\n", outputLatency, (outputLatency * 1000.0) / device.playback.internalSampleRate, source_name(source));
    /* Windows only has a figure when the driver supplies one, and many do not: either answer is right there, as long as it is labelled. */
    CHECK(source == ma_device_ext_source_estimated || (isWASAPI && source == ma_device_ext_source_backend));
    CHECK(outputLatency >= device.playback.internalPeriodSizeInFrames && outputLatency < device.playback.internalSampleRate);    /* At least the buffer, and less than a second. */
    CHECK(inputLatency == 0);
    CHECK(source == ma_device_ext_get_source(&device, ma_device_ext_feature_latency));

    /* The settings window is not opened here: it would land on the screen of whoever runs the tests. */
#if defined(_WIN32)
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_settings_window) == ma_device_ext_source_backend);
#else
    CHECK(ma_device_ext_get_source(&device, ma_device_ext_feature_settings_window) == ma_device_ext_source_none);
    CHECK_RESULT(ma_device_ext_show_settings(&device), MA_NOT_IMPLEMENTED);
#endif

    /* Two seconds of silence on a real device. The count is printed, not checked: a real dropout on a busy machine is not a defect of the test. */
    CHECK_RESULT(ma_device_ext_monitor_init(&device, event_callback, &state, &monitor), MA_SUCCESS);
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    ma_sleep(2000);
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    CHECK(state.callbackCount > 0);
    source = ma_device_ext_get_source(&device, ma_device_ext_feature_dropouts);
    CHECK(source == ((reportsDropouts) ? ma_device_ext_source_backend : ma_device_ext_source_estimated));
    printf("  %u callbacks in 2 seconds. Dropouts: %u (%s). Timing the callbacks finds %u.\n", state.callbackCount, ma_device_ext_monitor_get_dropout_count(&monitor), source_name(source), monitor.timingDropoutCount);
    CHECK(state.eventCounts[ma_device_ext_event_type_dropout] <= ma_device_ext_monitor_get_dropout_count(&monitor));

    /*
    The same again with a callback which stalls for a second, as an overloaded application would: a real
    dropout, though of silence. Printed, not checked: how a system reacts to it is its own business.
    */
    dropoutsBefore = ma_device_ext_monitor_get_dropout_count(&monitor);
    timingBefore   = monitor.timingDropoutCount;
    state.stallInMilliseconds = 1000;
    state.stallOnCallback     = state.callbackCount + 10;
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    ma_sleep(2500);
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    printf("  After a callback stalled for 1 second. Dropouts: %u (%s). Timing the callbacks finds %u.\n", ma_device_ext_monitor_get_dropout_count(&monitor) - dropoutsBefore, source_name(source), monitor.timingDropoutCount - timingBefore);
    CHECK(state.eventCounts[ma_device_ext_event_type_dropout] <= ma_device_ext_monitor_get_dropout_count(&monitor));

    ma_device_ext_monitor_uninit(&monitor);

    ma_device_uninit(&device);
    ma_context_uninit(&context);
}

int main(int argc, char** argv)
{
    test_stand_ins();
    test_estimated_dropouts();
    test_monitor_limit();
    test_real_backend((argc > 1) ? argv[1] : NULL);     /* The name of a backend, to test another one than the machine's default. */

    printf("\n%d checks, %d failed.\n", g_checkCount, g_failureCount);

    return (g_failureCount == 0) ? 0 : 1;
}
