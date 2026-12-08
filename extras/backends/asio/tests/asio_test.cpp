/*
Automated tests for the ASIO backend.

No audio hardware and no installed ASIO driver is needed. A simulated driver implementing the IASIO
interface is plugged into the backend through ma_asio_set_driver_loader(). The simulated driver does not
have a thread of its own: the test calls pump() to perform buffer switches, which makes every test fully
deterministic.

Each input channel carries a known pattern which encodes both the channel index and the frame index, so a
swapped channel, a dropped frame or a wrong sample conversion are all detected.

Like every other miniaudio test, this is compiled as a single translation unit.
*/
#include "../../../../miniaudio.c"
#include "../miniaudio_asio.cpp"

#include <stdio.h>

#if defined(MA_HAS_ASIO)
#include <vector>
#include <string>
#include <math.h>

static int g_checkCount   = 0;
static int g_failureCount = 0;

#define CHECK(condition) \
    do { \
        g_checkCount += 1; \
        if (!(condition)) { \
            g_failureCount += 1; \
            printf("    FAILED %s(%d): %s\n", __FILE__, __LINE__, #condition); \
        } \
    } while (0)

#define CHECK_RESULT(expression, expected) \
    do { \
        ma_result checkResult = (expression); \
        g_checkCount += 1; \
        if (checkResult != (expected)) { \
            g_failureCount += 1; \
            printf("    FAILED %s(%d): %s returned %d (%s), expected %d\n", __FILE__, __LINE__, #expression, (int)checkResult, ma_result_description(checkResult), (int)(expected)); \
        } \
    } while (0)


/*****************************************************************************************************
Test Pattern

Samples are 16-bit values so that they survive every conversion exactly, or within one 16-bit step.
*****************************************************************************************************/
#define PATTERN_TOLERANCE (1.5f / 32768.0f)

static int pattern_s16(ma_uint32 channel, ma_uint64 frame)
{
    return (int)((channel + 1) * 1000 + (frame % 200) * 4);
}

static float pattern_f32(ma_uint32 channel, ma_uint64 frame)
{
    return (float)pattern_s16(channel, frame) / 32768.0f;
}

static size_t sample_type_size(ASIOSampleType type)
{
    switch (type)
    {
        case ASIOSTInt16LSB: case ASIOSTInt16MSB: return 2;
        case ASIOSTInt24LSB: case ASIOSTInt24MSB: return 3;
        case ASIOSTFloat64LSB: case ASIOSTFloat64MSB: return 8;
        default: return 4;
    }
}

static void encode_sample(ASIOSampleType type, int valueS16, void* pDst)
{
    switch (type)
    {
        case ASIOSTInt16LSB:   { ma_int16 v = (ma_int16)valueS16;           memcpy(pDst, &v, 2); } break;
        case ASIOSTInt24LSB:   { ma_int32 v = valueS16 * 256;               memcpy(pDst, &v, 3); } break;
        case ASIOSTInt32LSB:   { ma_int32 v = valueS16 * 65536;             memcpy(pDst, &v, 4); } break;
        case ASIOSTFloat32LSB: { float    v = (float)valueS16 / 32768.0f;   memcpy(pDst, &v, 4); } break;
        case ASIOSTFloat64LSB: { double   v = (double)valueS16 / 32768.0;   memcpy(pDst, &v, 8); } break;
        case ASIOSTInt32LSB16: { ma_int32 v = valueS16;                     memcpy(pDst, &v, 4); } break;
        case ASIOSTInt32LSB18: { ma_int32 v = valueS16 * 4;                 memcpy(pDst, &v, 4); } break;
        case ASIOSTInt32LSB20: { ma_int32 v = valueS16 * 16;                memcpy(pDst, &v, 4); } break;
        case ASIOSTInt32LSB24: { ma_int32 v = valueS16 * 256;               memcpy(pDst, &v, 4); } break;
        default: break;
    }
}

static float decode_sample(ASIOSampleType type, const void* pSrc)
{
    switch (type)
    {
        case ASIOSTInt16LSB:   { ma_int16 v; memcpy(&v, pSrc, 2); return (float)v / 32768.0f; }
        case ASIOSTInt24LSB:   { ma_int32 v = 0; memcpy(&v, pSrc, 3); if (v & 0x800000) { v |= ~0xFFFFFF; } return (float)v / 8388608.0f; }
        case ASIOSTInt32LSB:   { ma_int32 v; memcpy(&v, pSrc, 4); return (float)((double)v / 2147483648.0); }
        case ASIOSTFloat32LSB: { float    v; memcpy(&v, pSrc, 4); return v; }
        case ASIOSTFloat64LSB: { double   v; memcpy(&v, pSrc, 8); return (float)v; }
        case ASIOSTInt32LSB16: { ma_int32 v; memcpy(&v, pSrc, 4); return (float)v / 32768.0f; }
        case ASIOSTInt32LSB18: { ma_int32 v; memcpy(&v, pSrc, 4); return (float)v / 131072.0f; }
        case ASIOSTInt32LSB20: { ma_int32 v; memcpy(&v, pSrc, 4); return (float)v / 524288.0f; }
        case ASIOSTInt32LSB24: { ma_int32 v; memcpy(&v, pSrc, 4); return (float)v / 8388608.0f; }
        default: return 0;
    }
}


/*****************************************************************************************************
Simulated Driver
*****************************************************************************************************/
class FakeDriver;

/* The number of times a driver was called from a thread other than the one it was created on. Must stay at 0. */
static int g_wrongThreadCallCount = 0;

struct FakeDriverSpec
{
    std::string id;
    std::string name;
    long inputChannels;
    long outputChannels;
    ASIOSampleType sampleType;
    ASIOSampleType lastInputChannelSampleType;  /* Lets one channel differ from the others. */
    double sampleRate;
    std::vector<double> supportedSampleRates;
    long minSize;
    long maxSize;
    long preferredSize;
    long granularity;
    bool initSucceeds;
    bool supportsOutputReady;
    long inputLatency;
    long outputLatency;
    std::vector<std::string> clockSourceNames;
    long currentClockSource;
    bool hasControlPanel;
    bool isControlPanelModal;               /* Like many real drivers: controlPanel() only returns once the panel is closed. */
    volatile LONG closeControlPanel;        /* Stands for the user closing a modal panel. */

    /* Observations. */
    FakeDriver* pLiveInstance;
    int createCount;
    int destroyCount;
    int startCount;
    int stopCount;
    int outputReadyCount;
    int setSampleRateCount;
    volatile int controlPanelCount;
    int setClockSourceCount;
    bool wasCreatedInSingleThreadedApartment;
    DWORD driverThreadID;

    FakeDriverSpec(const char* pID, const char* pName)
        : id(pID), name(pName), inputChannels(8), outputChannels(8), sampleType(ASIOSTInt32LSB), lastInputChannelSampleType(-1),
          sampleRate(48000), minSize(64), maxSize(1024), preferredSize(256), granularity(32), initSucceeds(true), supportsOutputReady(true),
          inputLatency(111), outputLatency(222), currentClockSource(0), hasControlPanel(true), isControlPanelModal(false), closeControlPanel(0),
          pLiveInstance(NULL), createCount(0), destroyCount(0), startCount(0), stopCount(0),
          outputReadyCount(0), setSampleRateCount(0), controlPanelCount(0), setClockSourceCount(0), wasCreatedInSingleThreadedApartment(false), driverThreadID(0)
    {
        supportedSampleRates.push_back(44100);
        supportedSampleRates.push_back(48000);
        supportedSampleRates.push_back(96000);
    }
};

class FakeDriver : public IASIO
{
public:
    FakeDriver(FakeDriverSpec* pSpec)
        : m_refCount(1), m_pSpec(pSpec), m_pCallbacks(NULL), m_bufferSize(0), m_isStarted(false), m_bufferIndex(0), m_inputFrameCounter(0)
    {
        APTTYPE apartmentType;
        APTTYPEQUALIFIER apartmentQualifier;

        m_pSpec->pLiveInstance = this;
        m_pSpec->createCount += 1;

        /* Real ASIO drivers can only be created from a single-threaded apartment, and expect to be used from that thread. */
        m_pSpec->driverThreadID = GetCurrentThreadId();
        m_pSpec->wasCreatedInSingleThreadedApartment = SUCCEEDED(CoGetApartmentType(&apartmentType, &apartmentQualifier)) && (apartmentType == APTTYPE_STA || apartmentType == APTTYPE_MAINSTA);
    }

    virtual ~FakeDriver()
    {
        checkThread();
        m_pSpec->pLiveInstance = NULL;
        m_pSpec->destroyCount += 1;
    }

    /* IUnknown */
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppObject)
    {
        (void)riid;
        *ppObject = NULL;
        return E_NOINTERFACE;
    }

    virtual ULONG STDMETHODCALLTYPE AddRef()
    {
        m_refCount += 1;
        return m_refCount;
    }

    virtual ULONG STDMETHODCALLTYPE Release()
    {
        ULONG refCount = --m_refCount;
        if (refCount == 0) {
            delete this;
        }
        return refCount;
    }

    /* IASIO */
    virtual ASIOBool init(void* pSysHandle)
    {
        checkThread();
        (void)pSysHandle;
        return m_pSpec->initSucceeds ? ASIOTrue : ASIOFalse;
    }

    virtual void getDriverName(char* pName)
    {
        ma_strcpy_s(pName, 32, "Fake");
    }

    virtual long getDriverVersion()
    {
        return 1;
    }

    virtual void getErrorMessage(char* pMessage)
    {
        ma_strcpy_s(pMessage, 124, "Simulated failure.");
    }

    virtual ASIOError start()
    {
        checkThread();
        if (m_pCallbacks == NULL) {
            return ASE_InvalidMode;
        }

        m_isStarted = true;
        m_pSpec->startCount += 1;
        return ASE_OK;
    }

    virtual ASIOError stop()
    {
        checkThread();
        m_isStarted = false;
        m_pSpec->stopCount += 1;
        return ASE_OK;
    }

    virtual ASIOError getChannels(long* pInputChannels, long* pOutputChannels)
    {
        checkThread();
        *pInputChannels  = m_pSpec->inputChannels;
        *pOutputChannels = m_pSpec->outputChannels;
        return ASE_OK;
    }

    virtual ASIOError getLatencies(long* pInputLatency, long* pOutputLatency)
    {
        checkThread();
        *pInputLatency  = m_pSpec->inputLatency;
        *pOutputLatency = m_pSpec->outputLatency;
        return ASE_OK;
    }

    virtual ASIOError getBufferSize(long* pMinSize, long* pMaxSize, long* pPreferredSize, long* pGranularity)
    {
        checkThread();
        *pMinSize       = m_pSpec->minSize;
        *pMaxSize       = m_pSpec->maxSize;
        *pPreferredSize = m_pSpec->preferredSize;
        *pGranularity   = m_pSpec->granularity;
        return ASE_OK;
    }

    virtual ASIOError canSampleRate(ASIOSampleRate sampleRate)
    {
        for (size_t i = 0; i < m_pSpec->supportedSampleRates.size(); i += 1) {
            if (m_pSpec->supportedSampleRates[i] == sampleRate) {
                return ASE_OK;
            }
        }

        return ASE_NoClock;
    }

    virtual ASIOError getSampleRate(ASIOSampleRate* pSampleRate)
    {
        checkThread();
        *pSampleRate = m_pSpec->sampleRate;
        return (m_pSpec->sampleRate > 0) ? ASE_OK : ASE_NoClock;
    }

    virtual ASIOError setSampleRate(ASIOSampleRate sampleRate)
    {
        checkThread();
        if (canSampleRate(sampleRate) != ASE_OK) {
            return ASE_NoClock;
        }

        m_pSpec->sampleRate = sampleRate;
        m_pSpec->setSampleRateCount += 1;
        return ASE_OK;
    }

    virtual ASIOError getClockSources(ASIOClockSource* pClocks, long* pSourceCount)
    {
        checkThread();
        long cap = *pSourceCount;
        long count = (long)m_pSpec->clockSourceNames.size();

        for (long i = 0; i < count && i < cap; i += 1) {
            pClocks[i].index             = i;
            pClocks[i].associatedChannel = -1;
            pClocks[i].associatedGroup   = -1;
            pClocks[i].isCurrentSource   = (i == m_pSpec->currentClockSource) ? ASIOTrue : ASIOFalse;
            ma_strcpy_s(pClocks[i].name, sizeof(pClocks[i].name), m_pSpec->clockSourceNames[(size_t)i].c_str());
        }

        *pSourceCount = count;
        return ASE_OK;
    }

    virtual ASIOError setClockSource(long reference)
    {
        checkThread();
        if (reference < 0 || reference >= (long)m_pSpec->clockSourceNames.size()) {
            return ASE_InvalidParameter;
        }

        m_pSpec->currentClockSource = reference;
        m_pSpec->setClockSourceCount += 1;
        return ASE_OK;
    }

    virtual ASIOError getSamplePosition(ASIOSamples* pPosition, ASIOTimeStamp* pTimeStamp)
    {
        memset(pPosition, 0, sizeof(*pPosition));
        memset(pTimeStamp, 0, sizeof(*pTimeStamp));
        return ASE_OK;
    }

    virtual ASIOError getChannelInfo(ASIOChannelInfo* pInfo)
    {
        checkThread();
        long channelCount = pInfo->isInput ? m_pSpec->inputChannels : m_pSpec->outputChannels;
        if (pInfo->channel < 0 || pInfo->channel >= channelCount) {
            return ASE_InvalidParameter;
        }

        pInfo->isActive     = ASIOFalse;
        pInfo->channelGroup = 0;
        pInfo->type         = getSampleType(pInfo->isInput != ASIOFalse, pInfo->channel);
        snprintf(pInfo->name, sizeof(pInfo->name), "%s %ld", pInfo->isInput ? "In" : "Out", pInfo->channel + 1);
        return ASE_OK;
    }

    virtual ASIOError createBuffers(ASIOBufferInfo* pBufferInfos, long channelCount, long bufferSize, ASIOCallbacks* pCallbacks)
    {
        checkThread();
        if (bufferSize < m_pSpec->minSize || bufferSize > m_pSpec->maxSize) {
            return ASE_InvalidMode;
        }

        m_channels.clear();
        m_channels.resize((size_t)channelCount);

        for (long i = 0; i < channelCount; i += 1) {
            Channel& channel = m_channels[(size_t)i];
            channel.isInput    = (pBufferInfos[i].isInput != ASIOFalse);
            channel.channelNum = pBufferInfos[i].channelNum;
            channel.type       = getSampleType(channel.isInput, channel.channelNum);
            channel.buffers[0].assign((size_t)bufferSize * sample_type_size(channel.type), 0x55);   /* Garbage, to prove the backend clears it. */
            channel.buffers[1].assign((size_t)bufferSize * sample_type_size(channel.type), 0x55);

            pBufferInfos[i].buffers[0] = &channel.buffers[0][0];
            pBufferInfos[i].buffers[1] = &channel.buffers[1][0];
        }

        m_bufferSize = bufferSize;
        m_pCallbacks = pCallbacks;
        return ASE_OK;
    }

    virtual ASIOError disposeBuffers()
    {
        checkThread();
        m_channels.clear();
        m_pCallbacks = NULL;
        return ASE_OK;
    }

    virtual ASIOError controlPanel()
    {
        checkThread();
        m_pSpec->controlPanelCount = m_pSpec->controlPanelCount + 1;

        if (!m_pSpec->hasControlPanel) {
            return ASE_NotPresent;
        }

        /* A modal dialog: the call does not return, but window messages keep being dispatched. */
        if (m_pSpec->isControlPanelModal) {
            while (InterlockedCompareExchange(&m_pSpec->closeControlPanel, 0, 1) == 0) {
                MSG msg;
                MsgWaitForMultipleObjects(0, NULL, FALSE, 5, QS_ALLINPUT);
                while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
        }

        return ASE_OK;
    }

    virtual ASIOError future(long selector, void* pOpt)
    {
        (void)selector;
        (void)pOpt;
        return ASE_InvalidParameter;
    }

    virtual ASIOError outputReady()
    {
        m_pSpec->outputReadyCount += 1;
        return m_pSpec->supportsOutputReady ? ASE_OK : ASE_NotPresent;
    }


    /* Test controls. */

    /* Performs buffer switches exactly as a real driver would from its audio thread. */
    void pump(int switchCount)
    {
        for (int iSwitch = 0; iSwitch < switchCount && m_isStarted; iSwitch += 1) {
            for (size_t iChannel = 0; iChannel < m_channels.size(); iChannel += 1) {
                Channel& channel = m_channels[iChannel];
                if (channel.isInput) {
                    size_t sampleSize = sample_type_size(channel.type);
                    for (long iFrame = 0; iFrame < m_bufferSize; iFrame += 1) {
                        encode_sample(channel.type, pattern_s16((ma_uint32)channel.channelNum, m_inputFrameCounter + (ma_uint64)iFrame), &channel.buffers[m_bufferIndex][(size_t)iFrame * sampleSize]);
                    }
                }
            }

            m_inputFrameCounter += (ma_uint64)m_bufferSize;

            m_pCallbacks->bufferSwitch(m_bufferIndex, ASIOTrue);

            for (size_t iChannel = 0; iChannel < m_channels.size(); iChannel += 1) {
                Channel& channel = m_channels[iChannel];
                if (!channel.isInput) {
                    size_t sampleSize = sample_type_size(channel.type);
                    for (long iFrame = 0; iFrame < m_bufferSize; iFrame += 1) {
                        channel.recorded.push_back(decode_sample(channel.type, &channel.buffers[m_bufferIndex][(size_t)iFrame * sampleSize]));
                    }
                }
            }

            m_bufferIndex = 1 - m_bufferIndex;
        }
    }

    /* Everything the host has written to the given output channel so far. */
    const std::vector<float>* getRecordedOutput(long channelNum) const
    {
        for (size_t iChannel = 0; iChannel < m_channels.size(); iChannel += 1) {
            if (!m_channels[iChannel].isInput && m_channels[iChannel].channelNum == channelNum) {
                return &m_channels[iChannel].recorded;
            }
        }

        return NULL;
    }

    long sendMessage(long selector, long value)
    {
        return m_pCallbacks->asioMessage(selector, value, NULL, NULL);
    }

    bool isOutputBufferSilent() const
    {
        for (size_t iChannel = 0; iChannel < m_channels.size(); iChannel += 1) {
            if (!m_channels[iChannel].isInput) {
                for (int iBuffer = 0; iBuffer < 2; iBuffer += 1) {
                    for (size_t iByte = 0; iByte < m_channels[iChannel].buffers[iBuffer].size(); iByte += 1) {
                        if (m_channels[iChannel].buffers[iBuffer][iByte] != 0) {
                            return false;
                        }
                    }
                }
            }
        }

        return true;
    }

    long getBufferSizeInUse() const { return m_bufferSize; }
    size_t getCreatedChannelCount() const { return m_channels.size(); }

private:
    void checkThread() const
    {
        if (GetCurrentThreadId() != m_pSpec->driverThreadID) {
            g_wrongThreadCallCount += 1;
        }
    }

    struct Channel
    {
        bool isInput;
        long channelNum;
        ASIOSampleType type;
        std::vector<unsigned char> buffers[2];
        std::vector<float> recorded;
    };

    ASIOSampleType getSampleType(bool isInput, long channelNum) const
    {
        if (isInput && m_pSpec->lastInputChannelSampleType >= 0 && channelNum == m_pSpec->inputChannels - 1) {
            return m_pSpec->lastInputChannelSampleType;
        }

        return m_pSpec->sampleType;
    }

    ULONG m_refCount;
    FakeDriverSpec* m_pSpec;
    ASIOCallbacks* m_pCallbacks;
    long m_bufferSize;
    bool m_isStarted;
    long m_bufferIndex;
    ma_uint64 m_inputFrameCounter;
    std::vector<Channel> m_channels;
};


/*****************************************************************************************************
Simulated Driver Loader
*****************************************************************************************************/
static std::vector<FakeDriverSpec*> g_specs;

static ma_uint32 fake_loader_get_driver_count(void* pUserData)
{
    (void)pUserData;
    return (ma_uint32)g_specs.size();
}

static ma_result fake_loader_get_driver_info(void* pUserData, ma_uint32 driverIndex, char* pName, size_t nameCap, char* pID, size_t idCap)
{
    (void)pUserData;

    if (driverIndex >= g_specs.size()) {
        return MA_NO_DEVICE;
    }

    ma_strncpy_s(pName, nameCap, g_specs[driverIndex]->name.c_str(), (size_t)-1);
    ma_strncpy_s(pID,   idCap,   g_specs[driverIndex]->id.c_str(),   (size_t)-1);
    return MA_SUCCESS;
}

static ma_result fake_loader_create_driver(void* pUserData, const char* pID, void** ppDriver)
{
    (void)pUserData;

    for (size_t i = 0; i < g_specs.size(); i += 1) {
        if (g_specs[i]->id == pID) {
            *ppDriver = static_cast<IASIO*>(new FakeDriver(g_specs[i]));
            return MA_SUCCESS;
        }
    }

    return MA_NO_DEVICE;
}

static void install_fake_loader()
{
    ma_asio_driver_loader loader;
    loader.onGetDriverCount = fake_loader_get_driver_count;
    loader.onGetDriverInfo  = fake_loader_get_driver_info;
    loader.onCreateDriver   = fake_loader_create_driver;
    loader.pUserData        = NULL;
    ma_asio_set_driver_loader(&loader);
}


/*****************************************************************************************************
Test Helpers
*****************************************************************************************************/
struct CallbackState
{
    ma_uint64 playbackFrameCounter;
    std::vector<float> captured;    /* Interleaved. */
    ma_uint32 callbackCount;

    CallbackState() : playbackFrameCounter(0), callbackCount(0) {}
};

/*
Writes the test pattern to the output and records the input. In duplex mode the input is routed to the output
instead: output N plays input (N modulo the number of inputs), so that every output carries a known input even
when there are more outputs than inputs.
*/
static void data_callback(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount)
{
    CallbackState* pState = (CallbackState*)pDevice->pUserData;

    pState->callbackCount += 1;

    if (pInput != NULL) {
        const float* pInputF32 = (const float*)pInput;
        pState->captured.insert(pState->captured.end(), pInputF32, pInputF32 + (size_t)frameCount * pDevice->capture.channels);
    }

    if (pOutput != NULL) {
        float* pOutputF32 = (float*)pOutput;

        if (pDevice->type == ma_device_type_duplex) {
            for (ma_uint32 iFrame = 0; iFrame < frameCount; iFrame += 1) {
                for (ma_uint32 iChannel = 0; iChannel < pDevice->playback.channels; iChannel += 1) {
                    pOutputF32[iFrame * pDevice->playback.channels + iChannel] = ((const float*)pInput)[iFrame * pDevice->capture.channels + (iChannel % pDevice->capture.channels)];
                }
            }
        } else {
            for (ma_uint32 iFrame = 0; iFrame < frameCount; iFrame += 1) {
                for (ma_uint32 iChannel = 0; iChannel < pDevice->playback.channels; iChannel += 1) {
                    pOutputF32[iFrame * pDevice->playback.channels + iChannel] = pattern_f32(iChannel, pState->playbackFrameCounter + iFrame);
                }
            }

            pState->playbackFrameCounter += frameCount;
        }
    }
}

static ma_result init_context(ma_context* pContext)
{
    ma_backend backends[] = { ma_backend_custom };
    ma_context_config config = ma_context_config_init();
    config.custom.onContextInit = ma_asio_context_init;

    return ma_context_init(backends, 1, &config, pContext);
}

static ma_device_id make_device_id(const char* pID)
{
    ma_device_id id;
    memset(&id, 0, sizeof(id));
    ma_strncpy_s(id.custom.s, sizeof(id.custom.s), pID, (size_t)-1);
    return id;
}

static ma_device_config make_device_config(ma_device_type type, ma_uint32 channels, CallbackState* pState)
{
    ma_device_config config = ma_device_config_init(type);
    config.playback.format   = ma_format_f32;
    config.playback.channels = channels;
    config.capture.format    = ma_format_f32;
    config.capture.channels  = channels;
    config.sampleRate        = 48000;
    config.dataCallback      = data_callback;
    config.pUserData         = pState;
    return config;
}

static void clear_specs()
{
    for (size_t i = 0; i < g_specs.size(); i += 1) {
        delete g_specs[i];
    }
    g_specs.clear();
}

static FakeDriverSpec* add_spec(const char* pID, const char* pName)
{
    g_specs.push_back(new FakeDriverSpec(pID, pName));
    return g_specs.back();
}

/* Checks that `pSamples[offset...]` continues the pattern of the given channel, starting from whichever frame the first sample is. */
static bool is_pattern_continuous(const float* pSamples, size_t sampleCount, size_t stride, ma_uint32 channel)
{
    if (sampleCount == 0) {
        return false;
    }

    /* Locate the frame index the first sample corresponds to. */
    ma_uint64 firstFrame = 0;
    bool found = false;
    for (ma_uint64 iFrame = 0; iFrame < 200; iFrame += 1) {
        if (fabsf(pSamples[0] - pattern_f32(channel, iFrame)) <= PATTERN_TOLERANCE) {
            firstFrame = iFrame;
            found = true;
            break;
        }
    }

    if (!found) {
        return false;
    }

    for (size_t i = 0; i < sampleCount; i += 1) {
        if (fabsf(pSamples[i * stride] - pattern_f32(channel, firstFrame + i)) > PATTERN_TOLERANCE) {
            return false;
        }
    }

    return true;
}

static const char* sample_type_name(ASIOSampleType type)
{
    switch (type)
    {
        case ASIOSTInt16LSB:   return "Int16LSB";
        case ASIOSTInt24LSB:   return "Int24LSB";
        case ASIOSTInt32LSB:   return "Int32LSB";
        case ASIOSTFloat32LSB: return "Float32LSB";
        case ASIOSTFloat64LSB: return "Float64LSB";
        case ASIOSTInt32LSB16: return "Int32LSB16";
        case ASIOSTInt32LSB18: return "Int32LSB18";
        case ASIOSTInt32LSB20: return "Int32LSB20";
        case ASIOSTInt32LSB24: return "Int32LSB24";
        default:               return "Unknown";
    }
}

static const ASIOSampleType g_supportedSampleTypes[] = {
    ASIOSTInt16LSB, ASIOSTInt24LSB, ASIOSTInt32LSB, ASIOSTFloat32LSB, ASIOSTFloat64LSB,
    ASIOSTInt32LSB16, ASIOSTInt32LSB18, ASIOSTInt32LSB20, ASIOSTInt32LSB24
};


/*****************************************************************************************************
Tests
*****************************************************************************************************/
static void test_no_driver_installed()
{
    ma_context context;

    printf("No driver installed\n");

    clear_specs();

    /* With no driver, the backend must step aside so miniaudio can try the next one. */
    CHECK_RESULT(init_context(&context), MA_NO_BACKEND);
}

static void test_enumeration()
{
    ma_context context;
    ma_device_info* pPlaybackInfos;
    ma_device_info* pCaptureInfos;
    ma_uint32 playbackCount;
    ma_uint32 captureCount;

    printf("Enumeration\n");

    clear_specs();
    add_spec("{A}", "Fake Interface A");
    add_spec("{B}", "Fake Interface B");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);
    CHECK_RESULT(ma_context_get_devices(&context, &pPlaybackInfos, &playbackCount, &pCaptureInfos, &captureCount), MA_SUCCESS);

    CHECK(playbackCount == 2);
    CHECK(captureCount  == 2);
    if (playbackCount == 2 && captureCount == 2) {
        CHECK(strcmp(pPlaybackInfos[0].name, "Fake Interface A") == 0);
        CHECK(strcmp(pPlaybackInfos[1].name, "Fake Interface B") == 0);
        CHECK(strcmp(pPlaybackInfos[0].id.custom.s, "{A}") == 0);
        CHECK(strcmp(pCaptureInfos[1].id.custom.s,  "{B}") == 0);
        CHECK(pPlaybackInfos[0].isDefault == MA_TRUE);
        CHECK(pPlaybackInfos[1].isDefault == MA_FALSE);
    }

    /* Enumeration must not load any driver. */
    CHECK(g_specs[0]->createCount == 0);
    CHECK(g_specs[1]->createCount == 0);

    ma_context_uninit(&context);
}

static void test_device_info()
{
    ma_context context;
    ma_device_info info;
    ma_device_id id = make_device_id("{B}");

    printf("Device information\n");

    clear_specs();
    add_spec("{A}", "Fake Interface A");
    FakeDriverSpec* pSpecB = add_spec("{B}", "Fake Interface B");
    pSpecB->inputChannels  = 18;
    pSpecB->outputChannels = 20;
    pSpecB->sampleType     = ASIOSTInt24LSB;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    CHECK_RESULT(ma_context_get_device_info(&context, ma_device_type_playback, &id, &info), MA_SUCCESS);
    CHECK(strcmp(info.name, "Fake Interface B") == 0);
    CHECK(info.nativeDataFormatCount == 3);     /* One per supported sample rate. */
    if (info.nativeDataFormatCount == 3) {
        CHECK(info.nativeDataFormats[0].format     == ma_format_s24);
        CHECK(info.nativeDataFormats[0].channels   == 20);
        CHECK(info.nativeDataFormats[0].sampleRate == 48000);
        CHECK(info.nativeDataFormats[1].sampleRate == 44100);
        CHECK(info.nativeDataFormats[2].sampleRate == 96000);
    }

    CHECK_RESULT(ma_context_get_device_info(&context, ma_device_type_capture, &id, &info), MA_SUCCESS);
    CHECK(info.nativeDataFormatCount > 0 && info.nativeDataFormats[0].channels == 18);

    /* The driver must have been released after each query. */
    CHECK(pSpecB->createCount == 2);
    CHECK(pSpecB->destroyCount == 2);

    /* A driver with no inputs is not a capture device. */
    pSpecB->inputChannels = 0;
    CHECK_RESULT(ma_context_get_device_info(&context, ma_device_type_capture, &id, &info), MA_DEVICE_TYPE_NOT_SUPPORTED);

    ma_context_uninit(&context);
}

static void test_playback(ASIOSampleType sampleType, ma_uint32 channels)
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");

    printf("Playback, %u channels, %s\n", channels, sample_type_name(sampleType));

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");
    pSpec->outputChannels = (long)channels;
    pSpec->sampleType     = sampleType;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    ma_device_config config = make_device_config(ma_device_type_playback, channels, &state);
    config.playback.pDeviceID = &id;

    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
    CHECK(ma_asio_is_asio_device(&device) == MA_TRUE);
    CHECK(device.playback.internalChannels == channels);

    /*
    ma_context_init() leaves this thread in the COM multithreaded apartment, from which a real ASIO driver cannot
    be created. The backend must therefore have created the driver from a thread of its own.
    */
    CHECK(pSpec->wasCreatedInSingleThreadedApartment);
    CHECK(pSpec->driverThreadID != GetCurrentThreadId());
    CHECK(device.playback.internalSampleRate == 48000);
    CHECK(device.playback.internalFormat == ma_asio_format_from_sample_type(sampleType));
    CHECK(strcmp(device.playback.name, "Fake Interface A") == 0);

    FakeDriver* pDriver = pSpec->pLiveInstance;
    CHECK(pDriver != NULL);
    if (pDriver != NULL) {
        CHECK(pDriver->getCreatedChannelCount() == channels);   /* Outputs only. No input buffer for a playback device. */

        CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
        CHECK(pSpec->startCount == 1);

        pDriver->pump(10);

        for (ma_uint32 iChannel = 0; iChannel < channels; iChannel += 1) {
            const std::vector<float>* pRecorded = pDriver->getRecordedOutput((long)iChannel);
            CHECK(pRecorded != NULL && pRecorded->size() == (size_t)pDriver->getBufferSizeInUse() * 10);
            if (pRecorded != NULL && !pRecorded->empty()) {
                CHECK(fabsf((*pRecorded)[0] - pattern_f32(iChannel, 0)) <= PATTERN_TOLERANCE);  /* Starts at the very first frame. Nothing dropped. */
                CHECK(is_pattern_continuous(&(*pRecorded)[0], pRecorded->size(), 1, iChannel));
            }
        }

        CHECK(pSpec->outputReadyCount >= 10);

        CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
        CHECK(pSpec->stopCount == 1);
    }

    ma_device_uninit(&device);
    CHECK(pSpec->destroyCount == pSpec->createCount);   /* Driver released. */
    CHECK(ma_asio_is_asio_device(&device) == MA_FALSE);

    ma_context_uninit(&context);
}

static void test_capture(ASIOSampleType sampleType, ma_uint32 channels, bool fixedSizedCallback)
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");

    printf("Capture, %u channels, %s%s\n", channels, sample_type_name(sampleType), fixedSizedCallback ? ", fixed sized callback" : "");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");
    pSpec->inputChannels = (long)channels;
    pSpec->sampleType    = sampleType;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /*
    By default miniaudio hands captured audio to the application in fixed sized blocks, and to do so it holds
    one block back: the application first receives a block of silence, and the newest block stays inside
    miniaudio. That is miniaudio's doing and is the same for every backend. With that feature turned off, the
    application receives exactly what the backend delivers, which is what allows an exact comparison.
    */
    ma_device_config config = make_device_config(ma_device_type_capture, channels, &state);
    config.capture.pDeviceID    = &id;
    config.noFixedSizedCallback = fixedSizedCallback ? MA_FALSE : MA_TRUE;

    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
    CHECK(device.capture.internalChannels == channels);
    CHECK(device.capture.internalFormat == ma_asio_format_from_sample_type(sampleType));

    FakeDriver* pDriver = pSpec->pLiveInstance;
    CHECK(pDriver != NULL);
    if (pDriver != NULL) {
        CHECK(pDriver->getCreatedChannelCount() == channels);   /* Inputs only. */

        CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
        pDriver->pump(10);
        CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);

        size_t frameCount = state.captured.size() / channels;
        size_t iFirstFrame = 0;

        if (fixedSizedCallback) {
            /* Skip the leading block of silence. Everything after it must be the audio, from its very first frame. */
            while (iFirstFrame < frameCount && state.captured[iFirstFrame * channels] == 0) {
                iFirstFrame += 1;
            }

            CHECK(iFirstFrame <= (size_t)pDriver->getBufferSizeInUse());
            CHECK(frameCount - iFirstFrame >= (size_t)pDriver->getBufferSizeInUse() * 9);
        } else {
            CHECK(frameCount == (size_t)pDriver->getBufferSizeInUse() * 10);    /* Nothing added, nothing lost. */
        }

        if (frameCount > iFirstFrame) {
            for (ma_uint32 iChannel = 0; iChannel < channels; iChannel += 1) {
                CHECK(fabsf(state.captured[iFirstFrame * channels + iChannel] - pattern_f32(iChannel, 0)) <= PATTERN_TOLERANCE);
                CHECK(is_pattern_continuous(&state.captured[iFirstFrame * channels + iChannel], frameCount - iFirstFrame, channels, iChannel));
            }
        }

        CHECK(pSpec->outputReadyCount == 0);    /* Only meaningful when there is an output. */
    }

    ma_device_uninit(&device);
    CHECK(pSpec->destroyCount == pSpec->createCount);

    ma_context_uninit(&context);
}

/*
Opens `inputChannels` inputs and `outputChannels` outputs at once on a driver which has `driverInputChannels`
and `driverOutputChannels` of them, and checks every output against the input routed to it.
*/
static void test_duplex(ASIOSampleType sampleType, ma_uint32 inputChannels, ma_uint32 outputChannels, ma_uint32 driverInputChannels, ma_uint32 driverOutputChannels)
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");

    printf("Duplex, %u in / %u out on a %u in / %u out driver, %s\n", inputChannels, outputChannels, driverInputChannels, driverOutputChannels, sample_type_name(sampleType));

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");
    pSpec->inputChannels  = (long)driverInputChannels;
    pSpec->outputChannels = (long)driverOutputChannels;
    pSpec->sampleType     = sampleType;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    ma_device_config config = make_device_config(ma_device_type_duplex, 0, &state);
    config.capture.pDeviceID  = &id;
    config.capture.channels   = inputChannels;
    config.playback.pDeviceID = &id;
    config.playback.channels  = outputChannels;

    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
    CHECK(pSpec->createCount == 1);     /* A single driver instance serves both directions. */

    /* The application sees exactly the channel counts it asked for, and so does the driver. */
    CHECK(device.capture.channels  == inputChannels);
    CHECK(device.playback.channels == outputChannels);
    CHECK(device.capture.internalChannels  == inputChannels);
    CHECK(device.playback.internalChannels == outputChannels);

    FakeDriver* pDriver = pSpec->pLiveInstance;
    CHECK(pDriver != NULL);
    if (pDriver != NULL) {
        CHECK(pDriver->getCreatedChannelCount() == inputChannels + outputChannels);

        CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
        pDriver->pump(20);
        CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);

        /* Every callback received all of the inputs. */
        CHECK(state.callbackCount > 0);
        CHECK(state.captured.size() % inputChannels == 0);

        /* What comes in on each input must come out of the output it is routed to, in order and without gaps, after an initial silence at most. */
        for (ma_uint32 iChannel = 0; iChannel < outputChannels; iChannel += 1) {
            const std::vector<float>* pRecorded = pDriver->getRecordedOutput((long)iChannel);
            CHECK(pRecorded != NULL);
            if (pRecorded != NULL) {
                size_t iFirst = 0;
                while (iFirst < pRecorded->size() && (*pRecorded)[iFirst] == 0) {
                    iFirst += 1;
                }

                size_t audibleCount = pRecorded->size() - iFirst;
                /* The round trip through miniaudio stays bounded: a few driver blocks, not an ever growing delay. */
                CHECK(iFirst <= (size_t)pDriver->getBufferSizeInUse() * 4);
                CHECK(audibleCount >= (size_t)pDriver->getBufferSizeInUse() * 10);
                if (audibleCount > 0) {
                    CHECK(is_pattern_continuous(&(*pRecorded)[iFirst], audibleCount, 1, iChannel % inputChannels));
                }
            }
        }
    }

    ma_device_uninit(&device);
    CHECK(pSpec->destroyCount == 1);

    ma_context_uninit(&context);
}

static void test_channel_counts()
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");

    printf("Channel counts\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");
    pSpec->inputChannels  = 18;
    pSpec->outputChannels = 20;
    pSpec->sampleType     = ASIOSTFloat32LSB;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /* Asking for 0 channels means "all of them". */
    {
        ma_device_config config = make_device_config(ma_device_type_duplex, 0, &state);
        config.capture.pDeviceID  = &id;
        config.playback.pDeviceID = &id;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(device.capture.channels  == 18);
        CHECK(device.playback.channels == 20);
        CHECK(device.capture.internalChannels  == 18);
        CHECK(device.playback.internalChannels == 20);
        ma_device_uninit(&device);
    }

    /* Asking for fewer channels than the driver has uses the first ones, and leaves the others untouched. */
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
        config.playback.pDeviceID = &id;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(device.playback.internalChannels == 2);
        CHECK(pSpec->pLiveInstance != NULL && pSpec->pLiveInstance->getCreatedChannelCount() == 2);
        ma_device_uninit(&device);
    }

    /* Asking for more channels than the driver has opens what exists. miniaudio does the channel conversion. */
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 32, &state);
        config.playback.pDeviceID = &id;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(device.playback.channels == 32);
        CHECK(device.playback.internalChannels == 20);
        ma_device_uninit(&device);
    }

    /* A driver with no input cannot be used for capture. */
    {
        pSpec->inputChannels = 0;

        ma_device_config config = make_device_config(ma_device_type_capture, 2, &state);
        config.capture.pDeviceID = &id;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_DEVICE_TYPE_NOT_SUPPORTED);
        CHECK(pSpec->destroyCount == pSpec->createCount);
    }

    ma_context_uninit(&context);
}

static void test_sample_rate()
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");

    printf("Sample rate\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /* A rate the driver supports is applied to the driver. */
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
        config.playback.pDeviceID = &id;
        config.sampleRate = 96000;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(pSpec->sampleRate == 96000);
        CHECK(device.playback.internalSampleRate == 96000);
        CHECK(device.sampleRate == 96000);
        ma_device_uninit(&device);
    }

    /* A rate the driver does not support leaves the driver alone. The application still gets what it asked for, resampled by miniaudio. */
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
        config.playback.pDeviceID = &id;
        config.sampleRate = 22050;

        int setCountBefore = pSpec->setSampleRateCount;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(pSpec->setSampleRateCount == setCountBefore);
        CHECK(device.playback.internalSampleRate == 96000);
        CHECK(device.sampleRate == 22050);
        ma_device_uninit(&device);
    }

    /* No rate requested: the driver's current rate is used. */
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
        config.playback.pDeviceID = &id;
        config.sampleRate = 0;

        pSpec->sampleRate = 44100;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(device.playback.internalSampleRate == 44100);
        CHECK(device.sampleRate == 44100);
        ma_device_uninit(&device);
    }

    /* A driver which does not know its rate yet gets one assigned. */
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
        config.playback.pDeviceID = &id;
        config.sampleRate = 0;

        pSpec->sampleRate = 0;

        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        CHECK(device.playback.internalSampleRate == 48000);
        ma_device_uninit(&device);
    }

    ma_context_uninit(&context);
}

static ma_uint32 init_and_get_buffer_size(ma_context* pContext, ma_uint32 periodSizeInFrames, ma_uint32 periodSizeInMilliseconds)
{
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");
    ma_uint32 bufferSize = 0;

    ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
    config.playback.pDeviceID       = &id;
    config.periodSizeInFrames       = periodSizeInFrames;
    config.periodSizeInMilliseconds = periodSizeInMilliseconds;

    if (ma_device_init(pContext, &config, &device) == MA_SUCCESS) {
        bufferSize = device.playback.internalPeriodSizeInFrames;
        ma_device_uninit(&device);
    }

    return bufferSize;
}

static void test_buffer_size()
{
    ma_context context;

    printf("Buffer size\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /* Fixed steps: 64 to 1024 in steps of 32, preferred 256. */
    CHECK(init_and_get_buffer_size(&context, 0,    0)  == 256);     /* Nothing requested: what the user chose in the driver's panel. */
    CHECK(init_and_get_buffer_size(&context, 100,  0)  == 96);      /* Closest step. */
    CHECK(init_and_get_buffer_size(&context, 112,  0)  == 128);
    CHECK(init_and_get_buffer_size(&context, 16,   0)  == 64);      /* Below the minimum. */
    CHECK(init_and_get_buffer_size(&context, 9999, 0)  == 1024);    /* Above the maximum. */
    CHECK(init_and_get_buffer_size(&context, 0,    10) == 480);     /* 10 ms at 48 kHz, which happens to be a valid step. */

    /* Powers of two. */
    pSpec->granularity = -1;
    CHECK(init_and_get_buffer_size(&context, 300, 0) == 256);
    CHECK(init_and_get_buffer_size(&context, 400, 0) == 512);
    CHECK(init_and_get_buffer_size(&context, 0,   0) == 256);

    /* A single size. */
    pSpec->minSize       = 512;
    pSpec->maxSize       = 512;
    pSpec->preferredSize = 512;
    pSpec->granularity   = 0;
    CHECK(init_and_get_buffer_size(&context, 128, 0) == 512);

    ma_context_uninit(&context);
}

static void test_driver_sharing()
{
    ma_context context;
    ma_device deviceA;
    ma_device deviceA2;
    ma_device deviceB;
    CallbackState stateA;
    CallbackState stateB;
    ma_device_id idA = make_device_id("{A}");
    ma_device_id idB = make_device_id("{B}");

    printf("Several devices\n");

    clear_specs();
    FakeDriverSpec* pSpecA = add_spec("{A}", "Fake Interface A");
    FakeDriverSpec* pSpecB = add_spec("{B}", "Fake Interface B");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    ma_device_config configA = make_device_config(ma_device_type_playback, 2, &stateA);
    configA.playback.pDeviceID = &idA;
    CHECK_RESULT(ma_device_init(&context, &configA, &deviceA), MA_SUCCESS);

    /* The same driver cannot be opened twice. */
    CHECK_RESULT(ma_device_init(&context, &configA, &deviceA2), MA_BUSY);
    CHECK(pSpecA->createCount == 1);

    /* Information about an open driver can still be queried, without loading it a second time. */
    {
        ma_device_info info;
        CHECK_RESULT(ma_context_get_device_info(&context, ma_device_type_playback, &idA, &info), MA_SUCCESS);
        CHECK(pSpecA->createCount == 1);
        CHECK(pSpecA->destroyCount == 0);
    }

    /* A different driver can run at the same time, and each device only hears about its own driver. */
    ma_device_config configB = make_device_config(ma_device_type_capture, 4, &stateB);
    configB.capture.pDeviceID = &idB;
    CHECK_RESULT(ma_device_init(&context, &configB, &deviceB), MA_SUCCESS);

    CHECK_RESULT(ma_device_start(&deviceA), MA_SUCCESS);
    CHECK_RESULT(ma_device_start(&deviceB), MA_SUCCESS);

    if (pSpecA->pLiveInstance != NULL && pSpecB->pLiveInstance != NULL) {
        pSpecA->pLiveInstance->pump(3);
        CHECK(stateA.callbackCount > 0);
        CHECK(stateB.callbackCount == 0);

        pSpecB->pLiveInstance->pump(3);
        CHECK(stateB.callbackCount > 0);
        CHECK(!stateB.captured.empty() && stateB.captured.size() % ((size_t)pSpecB->pLiveInstance->getBufferSizeInUse() * 4) == 0);    /* Whole blocks of 4 channels. */
    }

    /* A duplex device cannot span two drivers. */
    {
        ma_device deviceDuplex;
        CallbackState stateDuplex;
        ma_device_config configDuplex = make_device_config(ma_device_type_duplex, 2, &stateDuplex);
        configDuplex.capture.pDeviceID  = &idA;
        configDuplex.playback.pDeviceID = &idB;
        CHECK_RESULT(ma_device_init(&context, &configDuplex, &deviceDuplex), MA_INVALID_ARGS);
    }

    ma_device_uninit(&deviceA);
    ma_device_uninit(&deviceB);

    /* Once released, the driver can be opened again. */
    CHECK_RESULT(ma_device_init(&context, &configA, &deviceA), MA_SUCCESS);
    ma_device_uninit(&deviceA);

    CHECK(pSpecA->destroyCount == pSpecA->createCount);
    CHECK(pSpecB->destroyCount == pSpecB->createCount);

    ma_context_uninit(&context);
}

static void test_default_device()
{
    ma_context context;
    ma_device device;
    CallbackState state;

    printf("Default device\n");

    clear_specs();
    FakeDriverSpec* pSpecA = add_spec("{A}", "Unplugged Interface");
    FakeDriverSpec* pSpecB = add_spec("{B}", "Fake Interface B");
    pSpecA->initSucceeds = false;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /* With no device ID, the first driver which actually works is used. Drivers whose hardware is unplugged are skipped. */
    ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
    CHECK(pSpecB->pLiveInstance != NULL);
    CHECK(strcmp(device.playback.name, "Fake Interface B") == 0);
    ma_device_uninit(&device);

    /* Explicitly asking for the unplugged one fails cleanly. */
    ma_device_id idA = make_device_id("{A}");
    config.playback.pDeviceID = &idA;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_FAILED_TO_OPEN_BACKEND_DEVICE);

    /* So does asking for one which does not exist. */
    ma_device_id idZ = make_device_id("{Z}");
    config.playback.pDeviceID = &idZ;
    CHECK(ma_device_init(&context, &config, &device) != MA_SUCCESS);

    CHECK(pSpecA->destroyCount == pSpecA->createCount);
    CHECK(pSpecB->destroyCount == pSpecB->createCount);

    /* When nothing works at all there is no device. */
    pSpecB->initSucceeds = false;
    config.playback.pDeviceID = NULL;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_NO_DEVICE);

    ma_context_uninit(&context);
}

static void test_unsupported_sample_types()
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");

    printf("Unsupported sample types\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /* Big endian samples do not exist on Windows. Refuse rather than play noise. */
    pSpec->sampleType = ASIOSTInt32MSB;
    {
        ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
        config.playback.pDeviceID = &id;
        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_FORMAT_NOT_SUPPORTED);
    }

    /* Channels of one direction with different sample types. */
    pSpec->sampleType = ASIOSTInt32LSB;
    pSpec->lastInputChannelSampleType = ASIOSTInt16LSB;
    {
        ma_device_config config = make_device_config(ma_device_type_capture, 8, &state);
        config.capture.pDeviceID = &id;
        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_FORMAT_NOT_SUPPORTED);

        /* Leaving out the odd channel works. */
        config.capture.channels = 7;
        CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);
        ma_device_uninit(&device);
    }

    CHECK(pSpec->destroyCount == pSpec->createCount);

    ma_context_uninit(&context);
}

static void test_start_stop_and_driver_messages()
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");
    ma_uint32 inputLatency = 0;
    ma_uint32 outputLatency = 0;

    printf("Start, stop and driver messages\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");
    pSpec->supportsOutputReady = false;

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
    config.playback.pDeviceID = &id;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);

    FakeDriver* pDriver = pSpec->pLiveInstance;
    CHECK(pDriver != NULL);
    if (pDriver != NULL) {
        int outputReadyCountAfterInit = pSpec->outputReadyCount;

        /* Starting must not play whatever was left in the driver's buffers. */
        CHECK(!pDriver->isOutputBufferSilent());
        CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
        CHECK(pDriver->isOutputBufferSilent());

        pDriver->pump(4);
        ma_uint32 callbackCountWhileRunning = state.callbackCount;
        CHECK(callbackCountWhileRunning > 0);
        CHECK(pSpec->outputReadyCount == outputReadyCountAfterInit);    /* Not called on a driver which does not support it. */

        CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
        CHECK(pSpec->stopCount == 1);

        /* A stopped device can be started again. */
        CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
        pDriver->pump(4);
        CHECK(state.callbackCount > callbackCountWhileRunning);
        CHECK(pSpec->startCount == 2);

        /* Driver utilities. */
        CHECK_RESULT(ma_asio_device_get_latency(&device, &inputLatency, &outputLatency), MA_SUCCESS);
        CHECK(inputLatency == 111 && outputLatency == 222);


        /* The host side of the ASIO message protocol. */
        CHECK(pDriver->sendMessage(kAsioEngineVersion, 0) == 2);
        CHECK(pDriver->sendMessage(kAsioSelectorSupported, kAsioResetRequest) == 1);
        CHECK(pDriver->sendMessage(kAsioSelectorSupported, kAsioSupportsTimeInfo) == 0);
        CHECK(pDriver->sendMessage(kAsioBufferSizeChange, 512) == 0);

        /* The user changing settings in the driver's panel ends up as a reset request the application can see. */
        CHECK(ma_asio_device_is_reset_requested(&device) == MA_FALSE);
        CHECK(pDriver->sendMessage(kAsioResetRequest, 0) == 1);
        CHECK(ma_asio_device_is_reset_requested(&device) == MA_TRUE);
    }

    /* Uninitializing a running device stops the driver first. */
    ma_device_uninit(&device);
    CHECK(pSpec->stopCount == 2);
    CHECK(pSpec->destroyCount == pSpec->createCount);

    /* The helpers are safe on a device which is not an ASIO device. */
    CHECK_RESULT(ma_asio_device_show_control_panel(&device), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_asio_device_get_latency(&device, &inputLatency, &outputLatency), MA_INVALID_OPERATION);
    CHECK(ma_asio_device_is_reset_requested(&device) == MA_FALSE);

    ma_context_uninit(&context);
}

/* Waits for something which happens on another thread. */
static bool wait_for_count(const volatile int* pCount, int expected)
{
    for (int i = 0; i < 300; i += 1) {
        if (*pCount == expected) {
            return true;
        }
        Sleep(10);
    }

    return false;
}

static bool wait_for_control_panel(ma_device* pDevice, ma_bool32 isOpen)
{
    for (int i = 0; i < 300; i += 1) {
        if (ma_asio_device_is_control_panel_open(pDevice) == isOpen) {
            return true;
        }
        Sleep(10);
    }

    return false;
}

static void test_driver_settings()
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");
    ma_device_id idUnknown = make_device_id("{Z}");
    char name[MA_ASIO_NAME_CAP];
    ma_asio_buffer_size_range range;
    ma_asio_clock_source clockSources[4];
    ma_uint32 clockSourceCount;

    printf("Driver settings\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");
    pSpec->inputChannels  = 4;
    pSpec->outputChannels = 6;
    pSpec->clockSourceNames.push_back("Internal");
    pSpec->clockSourceNames.push_back("S/PDIF");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    /* Before any device is open, the driver is loaded for the duration of each query and released again. */
    CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_capture, 3, name, sizeof(name)), MA_SUCCESS);
    CHECK(strcmp(name, "In 4") == 0);
    CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_playback, 5, name, sizeof(name)), MA_SUCCESS);
    CHECK(strcmp(name, "Out 6") == 0);
    CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_playback, 6, name, sizeof(name)), MA_INVALID_ARGS);   /* No such channel. */
    CHECK(name[0] == '\0');
    CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_duplex, 0, name, sizeof(name)), MA_INVALID_ARGS);     /* Input or output, not both. */
    CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_capture, 0, NULL, 0), MA_INVALID_ARGS);
    CHECK(ma_asio_get_channel_name(&context, &idUnknown, ma_device_type_capture, 0, name, sizeof(name)) != MA_SUCCESS);

    /* A name which does not fit is truncated, not overrun. */
    {
        char shortName[3];
        CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_capture, 0, shortName, sizeof(shortName)), MA_SUCCESS);
        CHECK(strcmp(shortName, "In") == 0);
    }

    CHECK_RESULT(ma_asio_get_buffer_size_range(&context, &id, &range), MA_SUCCESS);
    CHECK(range.minSizeInFrames == 64 && range.maxSizeInFrames == 1024 && range.preferredSizeInFrames == 256 && range.granularity == 32);
    CHECK_RESULT(ma_asio_get_buffer_size_range(&context, &id, NULL), MA_INVALID_ARGS);

    clockSourceCount = 99;
    CHECK_RESULT(ma_asio_get_clock_sources(&context, &id, clockSources, 4, &clockSourceCount), MA_SUCCESS);
    CHECK(clockSourceCount == 2);
    CHECK(clockSources[0].index == 0 && strcmp(clockSources[0].name, "Internal") == 0 && clockSources[0].isCurrent == MA_TRUE);
    CHECK(clockSources[1].index == 1 && strcmp(clockSources[1].name, "S/PDIF")   == 0 && clockSources[1].isCurrent == MA_FALSE);

    /* Asking for the count only, and with room for fewer sources than there are. */
    clockSourceCount = 99;
    CHECK_RESULT(ma_asio_get_clock_sources(&context, &id, NULL, 0, &clockSourceCount), MA_SUCCESS);
    CHECK(clockSourceCount == 2);
    memset(clockSources, 0, sizeof(clockSources));
    CHECK_RESULT(ma_asio_get_clock_sources(&context, &id, clockSources, 1, &clockSourceCount), MA_SUCCESS);
    CHECK(clockSourceCount == 2 && clockSources[0].name[0] == 'I' && clockSources[1].name[0] == '\0');

    CHECK(pSpec->createCount > 0 && pSpec->destroyCount == pSpec->createCount);

    /* With the device open, the same questions are answered by the driver instance which is already there. */
    ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
    config.playback.pDeviceID = &id;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);

    int createCountOnceOpen = pSpec->createCount;

    CHECK_RESULT(ma_asio_device_get_channel_name(&device, ma_device_type_playback, 5, name, sizeof(name)), MA_SUCCESS);    /* Beyond the 2 channels the device opened. */
    CHECK(strcmp(name, "Out 6") == 0);
    CHECK_RESULT(ma_asio_device_get_channel_name(&device, ma_device_type_capture, 0, name, sizeof(name)), MA_SUCCESS);     /* An input, on a playback device. */
    CHECK(strcmp(name, "In 1") == 0);
    CHECK_RESULT(ma_asio_get_channel_name(&context, &id, ma_device_type_capture, 1, name, sizeof(name)), MA_SUCCESS);
    CHECK(strcmp(name, "In 2") == 0);

    CHECK_RESULT(ma_asio_device_get_buffer_size_range(&device, &range), MA_SUCCESS);
    CHECK(range.minSizeInFrames == 64 && range.maxSizeInFrames == 1024 && range.preferredSizeInFrames == 256 && range.granularity == 32);
    CHECK_RESULT(ma_asio_get_buffer_size_range(&context, &id, &range), MA_SUCCESS);

    /* Selecting a clock source is visible the next time they are listed. */
    CHECK_RESULT(ma_asio_device_set_clock_source(&device, 1), MA_SUCCESS);
    CHECK(pSpec->setClockSourceCount == 1 && pSpec->currentClockSource == 1);
    CHECK_RESULT(ma_asio_device_get_clock_sources(&device, clockSources, 4, &clockSourceCount), MA_SUCCESS);
    CHECK(clockSourceCount == 2 && clockSources[0].isCurrent == MA_FALSE && clockSources[1].isCurrent == MA_TRUE);
    CHECK_RESULT(ma_asio_device_set_clock_source(&device, 7), MA_INVALID_ARGS);
    CHECK(pSpec->currentClockSource == 1);

    CHECK(pSpec->createCount == createCountOnceOpen);   /* Never instantiated a second time. */

    ma_device_uninit(&device);

    /* A driver which reports no clock source at all. */
    pSpec->clockSourceNames.clear();
    clockSourceCount = 99;
    CHECK_RESULT(ma_asio_get_clock_sources(&context, &id, clockSources, 4, &clockSourceCount), MA_SUCCESS);
    CHECK(clockSourceCount == 0);

    /* The device flavours are safe on a device which is not an ASIO device. */
    CHECK_RESULT(ma_asio_device_get_channel_name(&device, ma_device_type_playback, 0, name, sizeof(name)), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_asio_device_get_buffer_size_range(&device, &range), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_asio_device_get_clock_sources(&device, clockSources, 4, &clockSourceCount), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_asio_device_set_clock_source(&device, 0), MA_INVALID_OPERATION);
    CHECK_RESULT(ma_asio_device_get_buffer_size_range(NULL, &range), MA_INVALID_ARGS);
    CHECK_RESULT(ma_asio_get_buffer_size_range(&context, NULL, &range), MA_INVALID_ARGS);

    ma_context_uninit(&context);
}

static DWORD WINAPI close_control_panel_after_a_while(LPVOID pParam)
{
    FakeDriverSpec* pSpec = (FakeDriverSpec*)pParam;

    Sleep(300);
    InterlockedExchange(&pSpec->closeControlPanel, 1);

    return 0;
}

static void test_control_panel()
{
    ma_context context;
    ma_device device;
    CallbackState state;
    ma_device_id id = make_device_id("{A}");
    ma_uint32 inputLatency;
    ma_uint32 outputLatency;

    printf("Control panel\n");

    clear_specs();
    FakeDriverSpec* pSpec = add_spec("{A}", "Fake Interface A");

    CHECK_RESULT(init_context(&context), MA_SUCCESS);

    ma_device_config config = make_device_config(ma_device_type_playback, 2, &state);
    config.playback.pDeviceID = &id;
    CHECK_RESULT(ma_device_init(&context, &config, &device), MA_SUCCESS);

    FakeDriver* pDriver = pSpec->pLiveInstance;
    CHECK(pDriver != NULL);

    /* A panel which is its own window or program: the driver returns straight away. */
    CHECK(ma_asio_device_is_control_panel_open(&device) == MA_FALSE);
    CHECK_RESULT(ma_asio_device_show_control_panel(&device), MA_SUCCESS);
    CHECK(wait_for_count(&pSpec->controlPanelCount, 1));
    CHECK(wait_for_control_panel(&device, MA_FALSE));

    /* A driver without a panel is asked, and nothing else happens. */
    pSpec->hasControlPanel = false;
    CHECK_RESULT(ma_asio_device_show_control_panel(&device), MA_SUCCESS);
    CHECK(wait_for_count(&pSpec->controlPanelCount, 2));
    CHECK(wait_for_control_panel(&device, MA_FALSE));
    pSpec->hasControlPanel = true;

    /* A modal panel: the driver does not return until the user closes it. The application must not be held up. */
    pSpec->isControlPanelModal = true;
    {
        DWORD timeBefore = GetTickCount();
        CHECK_RESULT(ma_asio_device_show_control_panel(&device), MA_SUCCESS);
        CHECK(GetTickCount() - timeBefore < 200);
    }
    CHECK(wait_for_control_panel(&device, MA_TRUE));
    CHECK(pSpec->controlPanelCount == 3);

    /* Asking again while it is open does not open a second one. */
    CHECK_RESULT(ma_asio_device_show_control_panel(&device), MA_SUCCESS);
    CHECK_RESULT(ma_asio_device_get_latency(&device, &inputLatency, &outputLatency), MA_SUCCESS);   /* Also proves the request above was processed. */
    Sleep(50);
    CHECK(pSpec->controlPanelCount == 3);

    /* Everything else keeps working with the panel open. */
    CHECK(inputLatency == 111 && outputLatency == 222);
    CHECK_RESULT(ma_device_start(&device), MA_SUCCESS);
    if (pDriver != NULL) {
        pDriver->pump(4);
    }
    CHECK(state.callbackCount > 0);
    CHECK_RESULT(ma_device_stop(&device), MA_SUCCESS);
    {
        char name[MA_ASIO_NAME_CAP];
        CHECK_RESULT(ma_asio_device_get_channel_name(&device, ma_device_type_playback, 0, name, sizeof(name)), MA_SUCCESS);
    }
    CHECK(ma_asio_device_is_control_panel_open(&device) == MA_TRUE);

    /* Closing the device with the panel still open waits for the user to close the panel, then releases the driver cleanly. */
    {
        HANDLE hThread = CreateThread(NULL, 0, close_control_panel_after_a_while, pSpec, 0, NULL);
        DWORD timeBefore = GetTickCount();

        ma_device_uninit(&device);

        CHECK(GetTickCount() - timeBefore >= 200);
        CHECK(pSpec->destroyCount == pSpec->createCount);

        if (hThread != NULL) {
            WaitForSingleObject(hThread, INFINITE);
            CloseHandle(hThread);
        }
    }

    CHECK(ma_asio_device_is_control_panel_open(&device) == MA_FALSE);
    CHECK_RESULT(ma_asio_device_show_control_panel(&device), MA_INVALID_OPERATION);

    ma_context_uninit(&context);
}

static void test_fallback_to_another_backend()
{
    ma_context context;
    ma_backend backends[] = { ma_backend_custom, ma_backend_null };
    ma_context_config config = ma_context_config_init();
    config.custom.onContextInit = ma_asio_context_init;

    printf("Fallback to another backend\n");

    clear_specs();

    /* The intended real world setup: ASIO first, something else behind it. With no ASIO driver, the other backend is used. */
    CHECK_RESULT(ma_context_init(backends, 2, &config, &context), MA_SUCCESS);
    CHECK(context.backend == ma_backend_null);
    ma_context_uninit(&context);

    /* And with one, ASIO wins. */
    add_spec("{A}", "Fake Interface A");
    CHECK_RESULT(ma_context_init(backends, 2, &config, &context), MA_SUCCESS);
    CHECK(context.backend == ma_backend_custom);
    ma_context_uninit(&context);
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    CHECK(ma_asio_is_enabled() == MA_TRUE);

    install_fake_loader();

    test_no_driver_installed();
    test_enumeration();
    test_device_info();

    for (size_t i = 0; i < sizeof(g_supportedSampleTypes) / sizeof(g_supportedSampleTypes[0]); i += 1) {
        test_playback(g_supportedSampleTypes[i], 8);
        test_capture(g_supportedSampleTypes[i], 6, false);
        test_duplex(g_supportedSampleTypes[i], 8, 8, 8, 8);
        test_duplex(g_supportedSampleTypes[i], 4, 6, 4, 6);     /* More outputs than inputs. */
    }

    test_duplex(ASIOSTInt32LSB, 6, 4, 6, 4);        /* More inputs than outputs. */
    test_duplex(ASIOSTInt32LSB, 4, 6, 18, 20);      /* A subset of a larger interface. */
    test_duplex(ASIOSTInt24LSB, 16, 24, 16, 24);

    test_playback(ASIOSTInt32LSB, 1);
    test_playback(ASIOSTInt24LSB, 30);
    test_capture(ASIOSTFloat32LSB, 30, false);
    test_capture(ASIOSTInt32LSB, 6, true);

    test_channel_counts();
    test_sample_rate();
    test_buffer_size();
    test_driver_sharing();
    test_default_device();
    test_unsupported_sample_types();
    test_start_stop_and_driver_messages();
    test_driver_settings();
    test_control_panel();
    test_fallback_to_another_backend();

    clear_specs();
    ma_asio_set_driver_loader(NULL);

    /* Across all of the above, no driver was ever touched from a thread other than its own. */
    CHECK(g_wrongThreadCallCount == 0);

    printf("\n%d checks, %d failed.\n", g_checkCount, g_failureCount);

    return (g_failureCount == 0) ? 0 : 1;
}
#else
int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    /* The backend still has to behave when it is compiled out. */
    if (ma_asio_is_enabled() != MA_FALSE || ma_asio_context_init(NULL, NULL, NULL) != MA_NO_BACKEND) {
        printf("The disabled ASIO backend does not report itself as disabled.\n");
        return 1;
    }

    {
        ma_asio_buffer_size_range range;
        char name[MA_ASIO_NAME_CAP];
        ma_uint32 clockSourceCount = 99;

        if (ma_asio_get_buffer_size_range(NULL, NULL, &range) != MA_INVALID_OPERATION ||
            ma_asio_get_channel_name(NULL, NULL, ma_device_type_playback, 0, name, sizeof(name)) != MA_INVALID_OPERATION ||
            ma_asio_get_clock_sources(NULL, NULL, NULL, 0, &clockSourceCount) != MA_INVALID_OPERATION || clockSourceCount != 0) {
            printf("The disabled ASIO backend does not report its driver settings as unavailable.\n");
            return 1;
        }
    }

    printf("ASIO is not enabled in this build. Nothing else to test.\n");
    return 0;
}
#endif
