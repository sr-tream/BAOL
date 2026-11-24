// BAOL (BASS Audio Open Library) - recording through ALC capture, delivered through BASS RECORDPROC.
#include <AL/alext.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>

#include "internal.hpp"

#ifndef ALC_CAPTURE_DEVICE_SPECIFIER
#define ALC_CAPTURE_DEVICE_SPECIFIER 0x310
#endif
#ifndef ALC_CAPTURE_SAMPLES
#define ALC_CAPTURE_SAMPLES 0x312
#endif

namespace baol::impl
{

namespace
{
struct RecordContext
{
    std::mutex mutex;
    bool initialized = false;
    int deviceIndex = -1;
    std::string deviceName;
    ALCdevice* capture = nullptr;
    uint32_t sampleRate = 44100;
};

RecordContext& RecordCtx()
{
    static RecordContext context;
    return context;
}

#ifdef BAOL_TEST_PROBES
std::atomic<int> openCaptures{0};
#endif

void CloseCapture(ALCdevice*& capture)
{
    if (!capture) return;
    const auto closed = alcCaptureCloseDevice(capture);
    capture = nullptr;
#ifdef BAOL_TEST_PROBES
    if (closed) --openCaptures;
#else
    (void)closed;
#endif
}

struct RecordState
{
    Channel* channel = nullptr;
    ALCdevice* capture = nullptr;
    std::string deviceName;
    ALenum format = AL_FORMAT_MONO16;
    RECORDPROC* proc = nullptr;
    void* user = nullptr;
    uint32_t freq = 44100;
    uint32_t chans = 1;
    size_t periodFrames = 4410;
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};
    // Set when the channel is freed from inside its own RECORDPROC: the capture
    // thread then owns the state and deletes it on the way out.
    std::atomic<bool> selfDestruct{false};
    std::atomic<bool> closeDeviceOnExit{false};
    std::thread thread;
    std::vector<int16_t> pending;   // interleaved frames waiting for a full period
    std::vector<float> blockFloat;  // interleaved float conversion buffer
    std::vector<int16_t> blockInt;  // interleaved 16-bit output buffer
};

std::vector<std::string> ListCaptureDevices()
{
    std::vector<std::string> result;
    if (!alcIsExtensionPresent(nullptr, "ALC_EXT_CAPTURE"))
    {
        return result;
    }
    const ALCchar* devices = alcGetString(nullptr, ALC_CAPTURE_DEVICE_SPECIFIER);
    if (devices == nullptr)
    {
        return result;
    }
    for (const ALCchar* name = devices; *name != '\0'; name += std::strlen(name) + 1)
    {
        result.emplace_back(name);
    }
    return result;
}

std::string DefaultCaptureDeviceName()
{
    const ALCchar* name = alcGetString(nullptr, ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER);
    return name != nullptr ? std::string(name) : std::string();
}

// Delivers one period of captured audio, after the channel's FX chain and
// volume have been applied. Returns false when the callback asked to stop.
bool DeliverBlock(RecordState& state, size_t frames)
{
    Channel& channel = *state.channel;
    ChannelOp op(channel, false);
    if (!op) return !channel.closing;
    const size_t samples = frames * state.chans;

    // The capture buffer already holds 16-bit samples; the FX chain works in
    // float, so convert, process, convert back.
    state.blockFloat.resize(samples);
    const int16_t* in = state.blockInt.data();
    for (size_t i = 0; i < samples; ++i)
    {
        state.blockFloat[i] = static_cast<float>(in[i]) * (1.0f / 32768.0f);
    }

    float volume = 1.0f;
    {
        std::lock_guard<decltype(channel.mutex)> lock(channel.mutex);
        channel.ApplyFx(state.blockFloat.data(), frames);
        volume = channel.volume;
    }
    if (volume != 1.0f)
    {
        for (size_t i = 0; i < samples; ++i)
        {
            state.blockFloat[i] *= volume;
        }
    }

    for (size_t i = 0; i < samples; ++i)
    {
        state.blockInt[i] = ToPcm16(state.blockFloat[i]);
    }

    return state.proc(state.channel->handle, state.blockInt.data(),
                      static_cast<DWORD>(samples * sizeof(int16_t)), state.user) != 0;
}

std::shared_ptr<RecordState> StateOf(Channel* channel)
{
    return std::static_pointer_cast<RecordState>(channel->recordState);
}

void CaptureLoop(std::shared_ptr<RecordState> stateRef)
{
    // The thread keeps the state alive: a client may free the channel (and thus
    // drop the last external reference) from inside its own RECORDPROC.
    const std::shared_ptr<RecordState>& state = stateRef;
    const size_t bytesPerFrame = sizeof(int16_t) * state->chans;
    const size_t batchFrames = std::max<size_t>(state->freq / 100, 64);  // ~10 ms per ALC read
    std::vector<int16_t> batch(batchFrames * state->chans);

    while (!state->stop.load())
    {
        ALCint available = 0;
        alcGetIntegerv(state->capture, ALC_CAPTURE_SAMPLES, 1, &available);
        if (available <= 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        const size_t frames = std::min<size_t>(batchFrames, static_cast<size_t>(available));
        alcCaptureSamples(state->capture, batch.data(), static_cast<ALCsizei>(frames));
        if (alcGetError(state->capture) != ALC_NO_ERROR)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        state->pending.insert(state->pending.end(), batch.begin(),
                              batch.begin() + static_cast<std::ptrdiff_t>(frames * state->chans));

        while (!state->stop.load() &&
               state->pending.size() >= state->periodFrames * state->chans)
        {
            const size_t blockSamples = state->periodFrames * state->chans;
            state->blockInt.assign(state->pending.begin(),
                                   state->pending.begin() + static_cast<std::ptrdiff_t>(blockSamples));
            state->pending.erase(state->pending.begin(),
                                 state->pending.begin() + static_cast<std::ptrdiff_t>(blockSamples));

            if (!DeliverBlock(*state, state->periodFrames))
            {
                state->stop = true;
                if (!state->selfDestruct.load())
                {
                    std::lock_guard<decltype(state->channel->mutex)> lock(state->channel->mutex);
                    state->channel->state = BASS_ACTIVE_STOPPED;
                }
                break;
            }
        }
        if (state->selfDestruct.load())
        {
            break;
        }
    }
    if (state->capture != nullptr)
    {
        alcCaptureStop(state->capture);
        if (state->selfDestruct.load() || state->closeDeviceOnExit.load())
        {
            CloseCapture(state->capture);
        }
    }
    (void)bytesPerFrame;
    state->running = false;
}

void StopRecording(RecordState* state, bool closeDevice)
{
    if (state == nullptr)
    {
        return;
    }
    state->stop = true;
    if (state->thread.joinable())
    {
        if (state->thread.get_id() == std::this_thread::get_id())
        {
            if (closeDevice) state->closeDeviceOnExit = true;
            return;
        }
        state->thread.join();
    }
    if (closeDevice && state->capture != nullptr)
    {
        CloseCapture(state->capture);
    }
    state->running = false;
}
ALCdevice* OpenCaptureDevice(const std::string& deviceName, uint32_t freq, uint32_t chans, ALenum format)
{
    const ALCsizei bufferSamples = static_cast<ALCsizei>(std::max<DWORD>(freq / 2, 512));
    auto capture = alcCaptureOpenDevice(deviceName.empty() ? nullptr : deviceName.c_str(),
                                static_cast<ALCuint>(freq), format, bufferSamples);
#ifdef BAOL_TEST_PROBES
    if (capture) ++openCaptures;
#endif
    return capture;
}

}  // namespace

// ---------------------------------------------------------------------------
// Channel integration (called by Channel::Play/Pause/Stop/Close)
// ---------------------------------------------------------------------------
bool RecordChannelPlay(Channel* channel)
{
    std::shared_ptr<RecordState> stateRef = StateOf(channel);
    if (!stateRef)
    {
        return Fail(BASS_ERROR_HANDLE);
    }
    RecordState* state = stateRef.get();
    if (state->running.load())
    {
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        channel->state = BASS_ACTIVE_PLAYING;
        return true;
    }
    if (state->thread.joinable()) state->thread.join();
    if (state->capture == nullptr)
    {
        // A previous BASS_ChannelStop closed the capture device so that the
        // microphone is not held while the channel is idle.
        state->capture = OpenCaptureDevice(state->deviceName, state->freq, state->chans, state->format);
        if (state->capture == nullptr)
        {
            return Fail(BASS_ERROR_DRIVER);
        }
    }
    state->stop = false;
    state->closeDeviceOnExit = false;
    alcCaptureStart(state->capture);
    state->running = true;
    {
        // DeliverBlock takes this mutex before invoking the first RECORDPROC.
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        state->thread = std::thread([stateRef, owner = channel->shared_from_this()] { CaptureLoop(stateRef); });
        channel->state = BASS_ACTIVE_PLAYING;
    }
    return true;
}

bool RecordChannelPause(Channel* channel)
{
    std::shared_ptr<RecordState> stateRef = StateOf(channel);
    if (!stateRef)
    {
        return Fail(BASS_ERROR_HANDLE);
    }
    RecordState* state = stateRef.get();
    StopRecording(state, false);
    std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
    channel->state = BASS_ACTIVE_PAUSED;
    return true;
}

bool RecordChannelStop(Channel* channel)
{
    std::shared_ptr<RecordState> stateRef = StateOf(channel);
    if (!stateRef)
    {
        return Fail(BASS_ERROR_HANDLE);
    }
    RecordState* state = stateRef.get();
    // Stop is terminal for the capture device: BASS clients free recording
    // handles with BASS_ChannelStop, and holding the microphone would block the
    // next recording session on exclusive devices.
    if (state->thread.joinable() && state->thread.get_id() == std::this_thread::get_id())
    {
        state->stop = true;
        state->closeDeviceOnExit = true;
    }
    else
    {
        StopRecording(state, true);
    }
    state->pending.clear();
    std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
    channel->state = BASS_ACTIVE_STOPPED;
    return true;
}

int RecordChannelActive(Channel* channel)
{
    std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
    return channel->state;
}

void RecordStop(Channel* channel)
{
    std::shared_ptr<RecordState> stateRef = StateOf(channel);
    if (!stateRef)
    {
        return;
    }
    channel->recordState.reset();
    RecordState* state = stateRef.get();

    if (state->thread.joinable() && state->thread.get_id() == std::this_thread::get_id())
    {
        // This is the capture thread, between ALC reads. Release the device
        // now, before FinishClose wakes foreign free callers. The epilogue
        // sees null; only the thread object needs detaching.
        state->stop = true;
        state->selfDestruct = true;
        if (state->capture) alcCaptureStop(state->capture);
        CloseCapture(state->capture);
        state->thread.detach();
        return;
    }

    StopRecording(state, true);
    // stateRef keeps the object alive until the capture thread (if any) exits.
}

// ---------------------------------------------------------------------------
// Device selection
// ---------------------------------------------------------------------------
bool RecordInit(int device)
{
    auto& context = RecordCtx();
    std::lock_guard lock(context.mutex);
    if (context.initialized)
    {
        return Fail(BASS_ERROR_ALREADY);
    }
    if (!alcIsExtensionPresent(nullptr, "ALC_EXT_CAPTURE"))
    {
        return Fail(BASS_ERROR_DRIVER);
    }

    const auto devices = ListCaptureDevices();
    if (device >= 0)
    {
        const size_t index = static_cast<size_t>(device);
        if (index >= devices.size())
        {
            return Fail(BASS_ERROR_DEVICE);
        }
        context.deviceName = devices[index];
    }
    else
    {
        context.deviceName = DefaultCaptureDeviceName();
    }
    context.deviceIndex = device;
    context.initialized = true;
    return true;
}

void RecordFree()
{
    auto& context = RecordCtx();
    std::vector<ChannelPtr> channels;
    {
        std::lock_guard lock(context.mutex);
        channels = Registry::Instance().Snapshot();
        context.initialized = false;
        context.deviceName.clear();
        context.deviceIndex = -1;
    }
    // A callback may query the recording device while Close waits for it.
    for (const auto& channel : channels)
    {
        if (channel && channel->isRecord)
        {
            channel->Close();
        }
    }
}

bool RecordGetDeviceInfo(DWORD device, BASS_DEVICEINFO* info, std::string* nameStorage)
{
    if (info == nullptr)
    {
        return Fail(BASS_ERROR_ILLPARAM);
    }
    const auto devices = ListCaptureDevices();
    if (device >= devices.size())
    {
        return Fail(BASS_ERROR_DEVICE);
    }
    const std::string defaultName = DefaultCaptureDeviceName();
    if (nameStorage != nullptr)
    {
        *nameStorage = devices[device];
    }
    info->name = nameStorage != nullptr ? nameStorage->c_str() : nullptr;
    info->driver = info->name;
    info->flags = BASS_DEVICE_ENABLED | BASS_DEVICE_TYPE_MICROPHONE;
    if (!defaultName.empty() && devices[device] == defaultName)
    {
        info->flags |= BASS_DEVICE_DEFAULT;
    }
    auto& context = RecordCtx();
    if (context.initialized && context.deviceIndex == static_cast<int>(device))
    {
        info->flags |= BASS_DEVICE_INIT;
    }
    return true;
}

bool RecordDeviceSelected(DWORD* device)
{
    auto& context = RecordCtx();
    std::lock_guard lock(context.mutex);
    if (!context.initialized)
    {
        return false;
    }
    if (device != nullptr && context.deviceIndex >= 0)
    {
        *device = static_cast<DWORD>(context.deviceIndex);
    }
    return true;
}

bool RecordStart(Channel* channel, DWORD freq, DWORD chans, DWORD flags, RECORDPROC* proc, void* user)
{
    if (channel == nullptr || proc == nullptr)
    {
        return Fail(BASS_ERROR_ILLPARAM);
    }
    if (freq == 0 || chans == 0 || chans > 2)
    {
        return Fail(BASS_ERROR_FREQ);
    }

    auto& context = RecordCtx();
    std::string deviceName;
    {
        std::lock_guard lock(context.mutex);
        if (!context.initialized)
        {
            return Fail(BASS_ERROR_INIT);
        }
        deviceName = context.deviceName;
    }

    const ALenum format = chans == 1 ? AL_FORMAT_MONO16 : AL_FORMAT_STEREO16;
    ALCdevice* capture = OpenCaptureDevice(deviceName, freq, chans, format);
    if (capture == nullptr)
    {
        return Fail(BASS_ERROR_DRIVER);
    }

    auto stateRef = std::make_shared<RecordState>();
    RecordState* state = stateRef.get();
    state->channel = channel;
    state->capture = capture;
    state->deviceName = deviceName;
    state->format = format;
    state->proc = proc;
    state->user = user;
    state->freq = freq;
    state->chans = chans;

    const DWORD periodMs = HIWORD(flags) != 0 ? HIWORD(flags) : 100;
    state->periodFrames = std::max<size_t>(1, static_cast<size_t>(freq) * periodMs / 1000);
    state->pending.reserve(state->periodFrames * chans * 2);

    channel->recordState = stateRef;
    channel->isRecord = true;
    channel->type = BASS_CTYPE_RECORD;
    channel->freq = freq;
    channel->chans = chans;
    channel->state = (flags & BASS_RECORD_PAUSE) != 0 ? BASS_ACTIVE_PAUSED : BASS_ACTIVE_STOPPED;
    return true;
}

}  // namespace baol::impl

extern "C"
{

    using namespace baol::impl;
#ifdef BAOL_TEST_PROBES
    int BASSDEF(BAOL_TestOpenCaptures)() { return openCaptures.load(); }
#endif

    BOOL BASSDEF(BASS_RecordGetDeviceInfo)(DWORD device, BASS_DEVICEINFO* info)
    {
        static thread_local std::string storage;
        if (!RecordGetDeviceInfo(device, info, &storage))
        {
            return FALSE;
        }
        return TRUE;
    }

    BOOL BASSDEF(BASS_RecordInit)(int device)
    {
        return RecordInit(device) ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_RecordFree)(void)
    {
        RecordFree();
        return TRUE;
    }

    BOOL BASSDEF(BASS_RecordSetDevice)(DWORD device)
    {
        // Recording devices are selected by BASS_RecordInit in BAOL.
        (void)device;
        return Fail(BASS_ERROR_NOTAVAIL);
    }

    DWORD BASSDEF(BASS_RecordGetDevice)(void)
    {
        DWORD device = static_cast<DWORD>(-1);
        RecordDeviceSelected(&device);
        return device;
    }

    BOOL BASSDEF(BASS_RecordGetInfo)(BASS_RECORDINFO* info)
    {
        if (info == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        auto& context = RecordCtx();
        std::lock_guard lock(context.mutex);
        if (!context.initialized)
        {
            return Fail(BASS_ERROR_INIT);
        }
        info->flags = 0;
        info->formats = WAVE_FORMAT_4M16 | WAVE_FORMAT_4S16 | WAVE_FORMAT_2M16 | WAVE_FORMAT_2S16 |
                        WAVE_FORMAT_1M16 | WAVE_FORMAT_1S16;
        info->inputs = 1;
        info->singlein = TRUE;
        info->freq = context.sampleRate;
        return TRUE;
    }

    const char* BASSDEF(BASS_RecordGetInputName)(int input)
    {
        if (input != 0)
        {
            SetError(BASS_ERROR_ILLPARAM);
            return nullptr;
        }
        return "Capture";
    }

    BOOL BASSDEF(BASS_RecordSetInput)(int input, DWORD flags, float volume)
    {
        (void)volume;
        if (input != 0)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        (void)flags;
        return TRUE;
    }

    DWORD BASSDEF(BASS_RecordGetInput)(int input, float* volume)
    {
        (void)volume;
        if (input != 0)
        {
            SetError(BASS_ERROR_ILLPARAM);
            return static_cast<DWORD>(-1);
        }
        return BASS_INPUT_TYPE_MIC | BASS_INPUT_ON;
    }

    HRECORD BASSDEF(BASS_RecordStart)(DWORD freq, DWORD chans, DWORD flags, RECORDPROC* proc, void* user)
    {
        auto channel = std::make_shared<Channel>();
        channel->type = BASS_CTYPE_RECORD;
        channel->flags = flags & 0xFFFF;
        channel->isRecord = true;
        channel->isDecode = false;
        channel->is3D = false;
        channel->isFloat = false;
        channel->volume = 1.0f;

        if (!RecordStart(channel.get(), freq, chans, flags, proc, user))
        {
            return 0;
        }

        const DWORD handle = Registry::Instance().Add(channel);
        if (handle == 0)
        {
            return 0;
        }

        // BASS starts recording immediately unless BASS_RECORD_PAUSE is set.
        if ((flags & BASS_RECORD_PAUSE) == 0)
        {
            ChannelOp op(*channel);
            if (!op || !RecordChannelPlay(channel.get()))
            {
                channel->Close();
                return 0;
            }
        }
        return handle;
    }

}  // extern "C"
