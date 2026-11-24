// BAOL (BASS Audio Open Library) - recording through ALC capture, delivered through BASS RECORDPROC.
#include <AL/alext.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <system_error>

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
class CaptureWatch;
struct RecordContext
{
    std::mutex mutex;
    bool initialized = false;
    int deviceIndex = -1;
    std::string deviceName;
    std::shared_ptr<CaptureWatch> watch;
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
std::atomic<unsigned> inputWatches{}, inputSwitches{}, failedSwitches{};
std::optional<std::string> testDefaultInput;
std::atomic<bool> silenceNextCandidate{false};
std::atomic<bool> failNextCaptureLaunch{false};
#endif
std::mutex captureEnumeration;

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
    std::shared_ptr<CaptureWatch> watch;
    uint64_t seenPoll = 0;
    ALCdevice* candidate = nullptr;
    std::string candidateName;
    std::chrono::steady_clock::time_point candidateDeadline;
#ifdef BAOL_TEST_PROBES
    bool candidateSilent = false;
#endif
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
    std::lock_guard lock(captureEnumeration);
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
    std::lock_guard lock(captureEnumeration);
#ifdef BAOL_TEST_PROBES
    if (testDefaultInput) return *testDefaultInput;
#endif
    // DEFAULT alone can be cached. Refresh the capture list before reading
    // the default, and copy the borrowed name before another enumeration.
    if (!alcGetString(nullptr, ALC_CAPTURE_DEVICE_SPECIFIER)) return {};
    const ALCchar* name = alcGetString(nullptr, ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER);
    return name != nullptr ? std::string(name) : std::string();
}

// One observer per default recording session, shared by its HRECORDs.
// It never touches a channel, a capture device or a client's callback.
class CaptureWatch
{
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
    std::string current;
    std::atomic<uint64_t> poll{1};
    std::thread thread;

public:
    explicit CaptureWatch(std::string name) : current(std::move(name)), thread([this] {
        LowerMonitorThreadPriority();
        std::unique_lock lock(mutex);
        while (!cv.wait_for(lock, std::chrono::seconds(2), [this] { return stop; }))
        {
            lock.unlock();
            try
            {
                auto observed = DefaultCaptureDeviceName();
                lock.lock();
                current = std::move(observed);
                ++poll; // retry failed opens on a later poll, even for the same name
            }
            catch (const std::bad_alloc&) { lock.lock(); }
        }
    })
    {
#ifdef BAOL_TEST_PROBES
        ++inputWatches;
#endif
    }
    ~CaptureWatch()
    {
        { std::lock_guard lock(mutex); stop = true; }
        cv.notify_one();
        thread.join();
    }
    bool Read(uint64_t& seen, std::string& result)
    {
        if (seen == poll.load()) return false;
        std::lock_guard lock(mutex);
        result = current;
        seen = poll.load();
        return true;
    }
};

ALCdevice* OpenCaptureDevice(const std::string&, uint32_t, uint32_t, ALenum);

void DropCandidate(RecordState& state)
{
    if (state.candidate) alcCaptureStop(state.candidate);
    CloseCapture(state.candidate);
}

// Some backends start asynchronously. Keep reading the old device while the
// new one warms up; do not commit based solely on alcCaptureStart succeeding.
bool FollowInput(RecordState& state)
{
    if (!state.watch) return false;
    std::string target;
    if (state.watch->Read(state.seenPoll, target) &&
        (!state.candidate || target != state.candidateName))
    {
        DropCandidate(state);
        if (!target.empty() && target != state.deviceName)
        {
            state.candidateName = std::move(target);
            state.candidate = OpenCaptureDevice(state.candidateName, state.freq, state.chans, state.format);
            if (state.candidate)
            {
                alcCaptureStart(state.candidate);
                if (alcGetError(state.candidate) != ALC_NO_ERROR) DropCandidate(state);
                state.candidateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
#ifdef BAOL_TEST_PROBES
                state.candidateSilent = silenceNextCandidate.exchange(false);
#endif
            }
#ifdef BAOL_TEST_PROBES
            if (!state.candidate) ++failedSwitches;
#endif
        }
    }
    if (!state.candidate) return false;
    ALCint ready = 0;
    alcGetIntegerv(state.candidate, ALC_CAPTURE_SAMPLES, 1, &ready);
#ifdef BAOL_TEST_PROBES
    if (state.candidateSilent) ready = 0;
#endif
    int16_t first[2]; // RecordStart accepts mono or stereo S16
    if (ready > 0) alcCaptureSamples(state.candidate, first, 1);
    if (alcGetError(state.candidate) != ALC_NO_ERROR ||
        (ready <= 0 && std::chrono::steady_clock::now() >= state.candidateDeadline))
    {
        DropCandidate(state);
#ifdef BAOL_TEST_PROBES
        ++failedSwitches;
#endif
        return false;
    }
    if (ready <= 0) return false;
    if (state.capture) alcCaptureStop(state.capture);
    CloseCapture(state.capture);
    state.capture = state.candidate;
    state.candidate = nullptr;
    state.deviceName = std::move(state.candidateName);
    state.pending.assign(first, first + state.chans);
#ifdef BAOL_TEST_PROBES
    ++inputSwitches;
#endif
    return true;
}

// Delivers one period of captured audio, after the channel's FX chain and
// volume have been applied. Returns false when the callback asked to stop.
bool DeliverBlock(RecordState& state, size_t frames)
{
    Channel& channel = *state.channel;
    ChannelOp op(channel, ChannelOp::Admission::Try);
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
        try { FollowInput(*state); }
        catch (const std::bad_alloc&) { /* keep capturing from the old route */ }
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
    DropCandidate(*state);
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
    DropCandidate(*state);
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
    const bool openedForPlay = state->capture == nullptr;
    if (openedForPlay)
    {
        // A previous BASS_ChannelStop closed the capture device so that the
        // microphone is not held while the channel is idle.
        std::string latest;
        if (state->watch && state->watch->Read(state->seenPoll, latest) && !latest.empty())
            state->deviceName = std::move(latest);
        state->capture = OpenCaptureDevice(state->deviceName, state->freq, state->chans, state->format);
        if (state->capture == nullptr)
        {
            return Fail(BASS_ERROR_DRIVER);
        }
    }
    state->stop = false;
    state->closeDeviceOnExit = false;
    alcGetError(state->capture);
    alcCaptureStart(state->capture);
    if (alcGetError(state->capture) != ALC_NO_ERROR)
    {
        // A paused device may have disappeared. If another default is
        // available, let the worker verify its first sample before committing.
        state->seenPoll = 0;
        if (!FollowInput(*state) && !state->candidate)
        {
            state->stop = true;
            if (openedForPlay) CloseCapture(state->capture);
            return Fail(BASS_ERROR_DRIVER);
        }
    }
    int launchError = BASS_OK;
    {
        // DeliverBlock takes this mutex before invoking the first RECORDPROC.
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        state->running = true;
        try
        {
#ifdef BAOL_TEST_PROBES
            if (failNextCaptureLaunch.exchange(false))
                throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
#endif
            state->thread = std::thread([stateRef, owner = channel->shared_from_this()] { CaptureLoop(stateRef); });
            channel->state = BASS_ACTIVE_PLAYING;
        }
        catch (const std::system_error&) { launchError = BASS_ERROR_CREATE; }
        catch (const std::bad_alloc&) { launchError = BASS_ERROR_MEM; }
        if (launchError != BASS_OK)
        {
            state->stop = true;
            DropCandidate(*state);
            alcCaptureStop(state->capture);
            if (openedForPlay) CloseCapture(state->capture);
            state->running = false;
            return Fail(launchError);
        }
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
        DropCandidate(*state);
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

    if (device >= 0)
    {
        const auto devices = ListCaptureDevices();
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
        if (device == -1 && Config().Get(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT))
        {
            try { context.watch = std::make_shared<CaptureWatch>(context.deviceName); }
            catch (const std::system_error&) { /* optional worker */ }
        }
    }
    context.deviceIndex = device;
    context.initialized = true;
    return true;
}

void RecordFree()
{
    auto& context = RecordCtx();
    std::vector<ChannelPtr> channels;
    std::shared_ptr<CaptureWatch> watch;
    {
        std::lock_guard lock(context.mutex);
        channels = Registry::Instance().Snapshot();
        context.initialized = false;
        watch = std::move(context.watch);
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
    std::lock_guard lock(context.mutex);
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
    std::shared_ptr<CaptureWatch> watch;
    uint64_t seen = 0;
    {
        std::lock_guard lock(context.mutex);
        if (!context.initialized)
        {
            return Fail(BASS_ERROR_INIT);
        }
        deviceName = context.deviceName;
        watch = context.watch;
    }
    if (watch) watch->Read(seen, deviceName);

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
    state->watch = std::move(watch);
    state->seenPoll = seen;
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
    void BASSDEF(BAOL_TestSilentInputOnce)() { silenceNextCandidate = true; }
    void BASSDEF(BAOL_TestFailCaptureLaunch)() { failNextCaptureLaunch = true; }
    void BASSDEF(BAOL_TestDefaultInput)(const char* observed)
    {
        std::lock_guard lock(captureEnumeration);
        if (observed) testDefaultInput = observed;
        else testDefaultInput.reset();
    }
    DWORD BASSDEF(BAOL_TestInputWatchCount)(DWORD which)
    {
        return which == 0 ? inputWatches.load() :
               which == 1 ? inputSwitches.load() : failedSwitches.load();
    }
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
