// BAOL (BASS Audio Open Library) - device lifecycle, listener, configuration and plugin stubs.
#define AL_ALEXT_PROTOTYPES 1
#include <AL/alext.h>

#include <algorithm>
#include <cstring>
#include <system_error>

#include "internal.hpp"
#if defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sys/resource.h>
#endif

#ifndef ALC_ALL_DEVICES_SPECIFIER
#define ALC_ALL_DEVICES_SPECIFIER 0x1013
#endif
#ifndef ALC_DEVICE_SPECIFIER
#define ALC_DEVICE_SPECIFIER 0x1005
#endif
#ifndef ALC_DEFAULT_DEVICE_SPECIFIER
#define ALC_DEFAULT_DEVICE_SPECIFIER 0x1004
#endif

namespace baol::impl
{

namespace
{
// BASS_GetDeviceInfo hands out `const char*`; the storage must stay alive for
// as long as a client keeps the pointer, so strings are interned for good.
std::mutex g_deviceStringsMutex;
std::deque<std::string> g_deviceStrings;
// OpenAL returns borrowed playback enumeration storage, invalidated by the
// next enumeration. Serialize the call AND the copy with other BAOL readers.
std::mutex g_enumerationMutex;
#ifdef BAOL_TEST_PROBES
std::optional<std::string> g_testDefault;
std::atomic<unsigned> g_watchStarts{}, g_watchReopens{};
std::atomic<bool> g_testDisconnectOnce{false};
#endif

// Keep building against system headers predating ALC_SOFT_reopen_device.
using ReopenOutput = ALCboolean (ALC_APIENTRY *)(ALCdevice*, const ALCchar*, const ALCint*);
ReopenOutput ReopenProc(ALCdevice* device)
{
    if (!alcIsExtensionPresent(device, "ALC_SOFT_reopen_device")) return nullptr;
    return reinterpret_cast<ReopenOutput>(alcGetProcAddress(device, "alcReopenDeviceSOFT"));
}

const char* InternString(const std::string& value)
{
    std::lock_guard lock(g_deviceStringsMutex);
    for (const auto& entry : g_deviceStrings)
    {
        if (entry == value)
        {
            return entry.c_str();
        }
    }
    g_deviceStrings.push_back(value);
    return g_deviceStrings.back().c_str();
}

const ALCchar* EnumerateDevices()
{
    const ALCchar* devices = nullptr;
    if (alcIsExtensionPresent(nullptr, "ALC_ENUMERATE_ALL_EXT"))
    {
        devices = alcGetString(nullptr, ALC_ALL_DEVICES_SPECIFIER);
    }
    if (devices == nullptr)
    {
        devices = alcGetString(nullptr, ALC_DEVICE_SPECIFIER);
    }
    return devices;
}

std::vector<std::string> ListAlcDevices()
{
    std::lock_guard lock(g_enumerationMutex);
    std::vector<std::string> result;
    const ALCchar* devices = EnumerateDevices();
    if (devices == nullptr)
    {
        return result;
    }
    for (const ALCchar* device = devices; *device != '\0'; device += std::strlen(device) + 1)
    {
        result.emplace_back(device);
    }
    return result;
}

std::string DefaultAlcDeviceName()
{
    std::lock_guard lock(g_enumerationMutex);
    // In OpenAL Soft DEFAULT_DEVICE_SPECIFIER is a constant library alias.
    // Querying ALL_DEVICES refreshes the list, with the default output first.
    if (alcIsExtensionPresent(nullptr, "ALC_ENUMERATE_ALL_EXT"))
    {
#ifdef BAOL_TEST_PROBES
        if (g_testDefault) return *g_testDefault;
#endif
        const ALCchar* first = alcGetString(nullptr, ALC_ALL_DEVICES_SPECIFIER);
        return first ? first : "";
    }
    const ALCchar* name = alcGetString(nullptr, ALC_DEFAULT_DEVICE_SPECIFIER);
    return name != nullptr ? std::string(name) : std::string();
}

std::string NullDeviceName()
{
    return Config().GetString(BASS_CONFIG_BAOL_NULL_DEVICE).value_or("No Output");
}
}  // namespace

DeviceImpl& DeviceImpl::Instance()
{
    static DeviceImpl device;
    return device;
}

void DeviceImpl::MakeCurrent()
{
    if (_context != nullptr)
    {
        if (alcGetCurrentContext() != _context)
        {
            alcMakeContextCurrent(_context);
        }
    }
}

// ---------------------------------------------------------------------------
// Init / Free
// ---------------------------------------------------------------------------
bool DeviceImpl::Init(int device, DWORD freq, DWORD flags, const void* dsguid)
{
    (void)dsguid;
    if (_initialized)
    {
        return Fail(BASS_ERROR_ALREADY);
    }

    std::string wanted;
    if (device > 0)
    {
        const auto devices = ListAlcDevices();
        const size_t index = static_cast<size_t>(device - 1);
        if (index >= devices.size())
        {
            return Fail(BASS_ERROR_DEVICE);
        }
        wanted = devices[index];
    }
    else if (device == 0)
    {
        wanted = NullDeviceName();
    }
    else if (auto name = Config().GetString(BASS_CONFIG_BAOL_DEVICE))
    {
        wanted = *name;
    }

    // Offline rendering: OpenAL-Soft's loopback device mixes on demand and never
    // touches a speaker. Only the extension-capable implementation has it.
    if (Config().Get(BASS_CONFIG_BAOL_LOOPBACK) != 0 && alcIsExtensionPresent(nullptr, "ALC_SOFT_loopback"))
    {
        _device = alcLoopbackOpenDeviceSOFT(nullptr);
        _loopback = _device != nullptr;
    }

    const bool watchDefault = device == -1 && wanted.empty() && !_loopback &&
        Config().Get(BASS_CONFIG_BAOL_FOLLOW_DEFAULT) != 0 &&
        alcIsExtensionPresent(nullptr, "ALC_ENUMERATE_ALL_EXT");
    // Sample before opening: a change during initialization is picked up on
    // the first poll rather than mistakenly becoming the new baseline.
    auto initialDefault = watchDefault ? DefaultAlcDeviceName() : std::string{};
    if (_device == nullptr)
    {
        _device = alcOpenDevice(wanted.empty() ? nullptr : wanted.c_str());
    }
    if (_device == nullptr && (device == 0 || !wanted.empty()))
    {
        // The requested device (or the "No Sound" backend) is unavailable:
        // fall back to the default output device, as long as one exists.
        _device = alcOpenDevice(nullptr);
    }
    if (_device == nullptr)
    {
        return Fail(BASS_ERROR_DRIVER);
    }

    const bool rateRequested = (flags & BASS_DEVICE_FREQ) != 0 || freq != 0;
    ALCint attributes[8] = {0};
    int attributeCount = 0;
    if (_loopback)
    {
        // A loopback context must state its output format up front.
        attributes[attributeCount++] = ALC_FORMAT_CHANNELS_SOFT;
        attributes[attributeCount++] = ALC_STEREO_SOFT;
        attributes[attributeCount++] = ALC_FORMAT_TYPE_SOFT;
        attributes[attributeCount++] = ALC_SHORT_SOFT;
    }
    if (rateRequested && freq != 0)
    {
        attributes[attributeCount++] = ALC_FREQUENCY;
        attributes[attributeCount++] = static_cast<ALCint>(freq);
    }
    // BASS_DEVICE_MONO only asks for a mono mix; OpenAL picks the device layout
    // and downmixes per source, so no context attribute is needed here.
    (void)(flags & BASS_DEVICE_MONO);

    _context = alcCreateContext(_device, attributeCount > 0 ? attributes : nullptr);
    if (_context == nullptr)
    {
        alcCloseDevice(_device);
        _device = nullptr;
        return Fail(BASS_ERROR_DRIVER);
    }

    {
        std::lock_guard lock(_alMutex);
        alcMakeContextCurrent(_context);
        alDistanceModel(AL_LINEAR_DISTANCE);
        alDopplerFactor(_listener.dopplerFactor);
        alListenerf(AL_GAIN, 1.0f);
        alGetError();
    }

    ConfigureOpenedOutput(device, freq, flags);
    if (!_loopback)
    {
        _requestedRate = freq;
        StartFeeder();
        if (watchDefault) StartOutputWatch(std::move(initialDefault));
    }
    Registry::Instance().OpenPlayback();
    return true;
}

void DeviceImpl::ConfigureOpenedOutput(int index, DWORD fallbackRate, DWORD flags)
{
    ALCint rate = 0;
    alcGetIntegerv(_device, ALC_FREQUENCY, 1, &rate);
    _freq = rate > 0 ? static_cast<DWORD>(rate) : (fallbackRate ? fallbackRate : 48000);
    _deviceIndex = index;
    _initFlags = flags;
    _initialized = true;
    _devicePaused = false;
    _deviceStopped = false;
    _listener.dirty = !_borrowed;
    _reopenPending = false;
    _reopenRetry = false;
}

bool DeviceImpl::InitWithContext(ALCcontext* context, DWORD flags)
{
    if (_initialized) return Fail(BASS_ERROR_ALREADY);
    if (!context) return Fail(BASS_ERROR_ILLPARAM);
    auto* device = alcGetContextsDevice(context);
    if (!device) return Fail(BASS_ERROR_ILLPARAM);
    if (!alcIsExtensionPresent(device, "ALC_EXT_direct_context") || !_direct.Load(device))
        return Fail(BASS_ERROR_NOTAVAIL);

    _context = context;
    _device = device;
    _borrowed = true;
    _loopback = false;
    ConfigureOpenedOutput(-1, 0, flags);
    try
    {
        StartFeeder(); // never start the output watcher for a host-owned device
        Registry::Instance().OpenPlayback();
        return true;
    }
    catch (const std::system_error&) { SetError(BASS_ERROR_CREATE); }
    catch (const std::bad_alloc&) { SetError(BASS_ERROR_MEM); }
    _initialized = false;
    _device = nullptr;
    _context = nullptr;
    _borrowed = false;
    return false;
}

DWORD DeviceImpl::RenderMix(void* buffer, DWORD frames)
{
    if (!_initialized || !_loopback || _device == nullptr || buffer == nullptr || frames == 0)
    {
        SetError(BASS_ERROR_NOTAVAIL);
        return static_cast<DWORD>(-1);
    }

    // Fill the queues, let OpenAL mix, then reclaim what was consumed so the
    // next render has fresh audio. This mirrors what the feeder thread does for
    // a real device.
    for (const auto& channel : Registry::Instance().Snapshot())
    {
        if (channel)
        {
            channel->ServiceAudio();
        }
    }
    alcRenderSamplesSOFT(_device, buffer, static_cast<ALCsizei>(frames));
    for (const auto& channel : Registry::Instance().Snapshot())
    {
        if (channel)
        {
            channel->ServiceAudio();
        }
    }
    DrainCallbacks();
    return frames * 2u * sizeof(int16_t);
}

void DeviceImpl::Free()
{
    if (!_initialized)
    {
        return;
    }

    _feederStop = true;
    StopOutputWatch();

    // Close every channel before dropping the context.
    auto channels = Registry::Instance().ClosePlayback();
    for (const auto& channel : channels)
    {
        if (channel)
        {
            // Close before removing: a thread holding BASS_ChannelLock on this
            // channel must still be able to resolve and unlock it.
            channel->Close(true);
        }
    }

    StopFeeder();
    if (_borrowed)
    {
        std::lock_guard lock(_alMutex);
        _context = nullptr;
        _device = nullptr;
        _borrowed = false;
    }
    else if (_context != nullptr)
    {
        std::lock_guard lock(_alMutex);
        alcMakeContextCurrent(nullptr);
        alcDestroyContext(_context);
        _context = nullptr;
    }
    if (_device != nullptr)
    {
        alcCloseDevice(_device);
        _device = nullptr;
    }

    _initialized = false;
    _loopback = false;
    _deviceIndex = -1;
}

// ---------------------------------------------------------------------------
// Listener
// ---------------------------------------------------------------------------
void DeviceImpl::ApplyListener()
{
    std::lock_guard lock(_alMutex);
    ApplyListenerLocked();
}

void DeviceImpl::ApplyListenerLocked()
{
    if (!_initialized || _context == nullptr)
    {
        return;
    }
    if (_borrowed)
    {
        _listener.dirty = false; // the host owns all context-wide listener state
        return;
    }
    MakeCurrent();

    float pos[3], vel[3], front[3], top[3];
    ToAl(_listener.position, pos);
    ToAl(_listener.velocity, vel);
    ToAl(_listener.front, front);
    ToAl(_listener.top, top);
    const float orientation[6] = {front[0], front[1], front[2], top[0], top[1], top[2]};
    alListenerfv(AL_POSITION, pos);
    alListenerfv(AL_VELOCITY, vel);
    alListenerfv(AL_ORIENTATION, orientation);
    alListenerf(AL_GAIN, 1.0f);
    alDopplerFactor(std::max(0.0f, _listener.dopplerFactor));
    alDistanceModel(AL_LINEAR_DISTANCE);
    alGetError();
    _listener.dirty = false;
}

void DeviceImpl::ApplyListenerIfDirty()
{
    std::lock_guard lock(_alMutex);
    if (!_listener.dirty)
    {
        return;
    }
    ApplyListenerLocked();
}

void DeviceImpl::SetDevicePaused(bool paused)
{
    if (_devicePaused.exchange(paused) == paused)
    {
        return;
    }
    _deviceStopped = false;

    for (const auto& channel : Registry::Instance().Snapshot())
    {
        if (!channel)
        {
            continue;
        }
        // Channel lock first, then the AL lock: the same order the feeder uses.
        std::lock_guard<decltype(channel->mutex)> channelLock(channel->mutex);
        if (channel->alSource == 0)
        {
            continue;
        }
        AlLock lock(*this);
        if (paused)
        {
            lock.SourcePause(channel->alSource);
        }
        else if (channel->state == BASS_ACTIVE_PLAYING && !channel->networkSeek)
        {
            lock.SourcePlay(channel->alSource);
        }
        lock.GetError();
    }
}

void DeviceImpl::SetDeviceStopped(bool stopped)
{
    if (_deviceStopped.exchange(stopped) == stopped)
    {
        return;
    }
    _devicePaused = false;

    for (const auto& channel : Registry::Instance().Snapshot())
    {
        if (!channel)
        {
            continue;
        }
        std::lock_guard<decltype(channel->mutex)> channelLock(channel->mutex);
        if (channel->alSource == 0)
        {
            continue;
        }
        AlLock lock(*this);
        if (stopped)
        {
            lock.SourceStop(channel->alSource);
        }
        else if (channel->state == BASS_ACTIVE_PLAYING && !channel->networkSeek)
        {
            lock.SourcePlay(channel->alSource);
        }
        lock.GetError();
    }
}

AlLock::AlLock(DeviceImpl& device) : _device(device), _lock(device.AlMutex())
{
    if (!_device._borrowed) _device.MakeCurrent();
}

AlLock::~AlLock() = default;

float DeviceImpl::StreamGain()
{
    const float gvol = static_cast<float>(Config().Get(BASS_CONFIG_GVOL_STREAM)) / 10000.0f;
    return std::clamp(_streamGain.load() * gvol, 0.0f, 64.0f);
}

// ---------------------------------------------------------------------------
// Feeder thread
// ---------------------------------------------------------------------------
void DeviceImpl::StartFeeder()
{
    _feederStop = false;
    _feeder = std::thread([this] { FeederLoop(); });
}

void DeviceImpl::StopFeeder()
{
    _feederStop = true;
    if (_feeder.joinable())
    {
        _feeder.join();
    }
}

void LowerMonitorThreadPriority()
{
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, 0, std::max(10, getpriority(PRIO_PROCESS, 0)));
#endif
}

void DeviceImpl::StartOutputWatch(std::string initialDefault)
{
    if (!ReopenProc(_device)) return;

    _watchStop = false;
    try
    {
        _watch = std::thread([this, last = std::move(initialDefault)]() mutable {
            LowerMonitorThreadPriority();
            std::unique_lock lock(_watchMutex);
            while (!_watchCv.wait_for(lock, std::chrono::seconds(2), [this] { return _watchStop; }))
            {
                lock.unlock();
                try
                {
                    auto current = DefaultAlcDeviceName();
                    if (!current.empty())
                    {
                        const bool retry = _reopenRetry.exchange(false);
                        if (retry || current != last) _reopenPending = true;
                        last = std::move(current);
                    }
                }
                catch (const std::bad_alloc&) { /* Retry on the next poll. */ }
                lock.lock();
            }
        });
#ifdef BAOL_TEST_PROBES
        ++g_watchStarts;
#endif
    }
    catch (const std::system_error&) { /* Optional worker: playback remains usable. */ }
}

void DeviceImpl::ReopenDefaultOutput()
{
    // Run on the feeder, not the low-priority polling thread: a backend may
    // start a mixer thread here that inherits the caller's scheduling priority.
    std::lock_guard al(_alMutex);
    auto reopen = ReopenProc(_device);
    const ALCint attrs[] = {ALC_FREQUENCY, static_cast<ALCint>(_requestedRate), 0};
    bool ok = reopen && reopen(_device, nullptr, _requestedRate ? attrs : nullptr);
    if (ok && alcIsExtensionPresent(_device, "ALC_EXT_disconnect"))
    {
        constexpr ALCenum connectedProperty = 0x313; // ALC_CONNECTED
        ALCint connected = 0;
        alcGetIntegerv(_device, connectedProperty, 1, &connected);
        ok = connected != 0;
    }
#ifdef BAOL_TEST_PROBES
    if (g_testDisconnectOnce.exchange(false)) ok = false;
#endif
    if (!ok)
    {
        _reopenRetry = true; // rate-limit retries to the next poll
        return;
    }
    ALCint rate = 0;
    alcGetIntegerv(_device, ALC_FREQUENCY, 1, &rate);
    if (rate > 0) _freq = static_cast<DWORD>(rate);
#ifdef BAOL_TEST_PROBES
    ++g_watchReopens;
#endif
}

void DeviceImpl::StopOutputWatch()
{
    if (!_watch.joinable()) return;
    {
        std::lock_guard lock(_watchMutex);
        _watchStop = true;
    }
    _watchCv.notify_one();
    _watch.join();
}

void DeviceImpl::FeederLoop()
{
    std::vector<ChannelPtr> channels;
    while (!_feederStop.load())
    {
        std::this_thread::sleep_for(std::chrono::microseconds(kFeederTickUs));
        if (_feederStop.load())
        {
            break;
        }

        if (_reopenPending.load(std::memory_order_relaxed) && _reopenPending.exchange(false))
            ReopenDefaultOutput();
        if (_gainDirty.exchange(false))
        {
            Registry::Instance().SnapshotInto(channels);
            for (const auto& channel : channels)
            {
                if (!channel)
                {
                    continue;
                }
                std::lock_guard<decltype(channel->mutex)> channelLock(channel->mutex);
                if (channel->alSource != 0)
                {
                    channel->ApplyAlState();
                }
            }
            channels.clear();
        }

        ApplyListenerIfDirty();

        if (_devicePaused.load() || _deviceStopped.load())
        {
            DrainCallbacks();
            continue;
        }

        Registry::Instance().SnapshotInto(channels);
        for (const auto& channel : channels)
        {
            if (!channel)
            {
                continue;
            }
            channel->ServiceAudio(true);
        }
        channels.clear();

        DrainCallbacks();
    }
}

void DeviceImpl::SetStreamGain(float value)
{
    _streamGain.store(value);
    _gainDirty = true;
}

void DeviceImpl::NotifyGainChanged()
{
    _gainDirty = true;
}

}  // namespace baol::impl

// ===========================================================================
// BASS device level C API
// ===========================================================================
using namespace baol::impl;

namespace
{
bool RequireInit()
{
    return DeviceImpl::Instance().Initialized() ? true : Fail(BASS_ERROR_INIT);
}

BASS_3DVECTOR ToBass(const Vec3& v)
{
    BASS_3DVECTOR out;
    out.x = v.x;
    out.y = v.y;
    out.z = v.z;
    return out;
}
}  // namespace

extern "C"
{
    BOOL BASSDEF(BASS_BAOL_InitWithContext)(void* context, DWORD flags)
    {
        return DeviceImpl::Instance().InitWithContext(static_cast<ALCcontext*>(context), flags);
    }
#ifdef BAOL_TEST_PROBES
    void BASSDEF(BAOL_TestDefaultOutput)(const char* observed)
    {
        std::lock_guard lock(g_enumerationMutex);
        if (observed) g_testDefault = observed;
        else g_testDefault.reset();
    }
    DWORD BASSDEF(BAOL_TestOutputWatchCount)(BOOL reopens)
    {
        return reopens ? g_watchReopens.load() : g_watchStarts.load();
    }
    void BASSDEF(BAOL_TestDisconnectOnce)() { g_testDisconnectOnce = true; }
    BOOL BASSDEF(BAOL_TestCanWatchOutput)()
    {
        return alcIsExtensionPresent(nullptr, "ALC_ENUMERATE_ALL_EXT") &&
               ReopenProc(DeviceImpl::Instance().AlDevice());
    }
#endif

    DWORD BASSDEF(BASS_GetVersion)(void)
    {
        return (BASSVERSION << 16) | 1;
    }

    int BASSDEF(BASS_ErrorGetCode)(void)
    {
        const int code = ErrorSlot();
        ErrorSlot() = BASS_OK;
        return code;
    }

    BOOL BASSDEF(BASS_SetConfig)(DWORD option, DWORD value)
    {
        SetError(BASS_OK);
        const bool ok = Config().Set(option, value);
        if (option == BASS_CONFIG_GVOL_STREAM)
        {
            DeviceImpl::Instance().NotifyGainChanged();
        }
        return ok ? TRUE : FALSE;
    }

    DWORD BASSDEF(BASS_GetConfig)(DWORD option)
    {
        SetError(BASS_OK);
        return Config().Get(option);
    }

    BOOL BASSDEF(BASS_SetConfigPtr)(DWORD option, const void* value)
    {
        SetError(BASS_OK);
        return Config().SetString(option, value) ? TRUE : FALSE;
    }

    const void* BASSDEF(BASS_GetConfigPtr)(DWORD option)
    {
        SetError(BASS_OK);
        static thread_local std::optional<std::string> storage;
        storage = Config().GetString(option);
        return storage ? storage->c_str() : nullptr;
    }

    BOOL BASSDEF(BASS_GetDeviceInfo)(DWORD device, BASS_DEVICEINFO* info)
    {
        if (info == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }

        const auto alcDevices = ListAlcDevices();
        const std::string defaultDevice = !alcDevices.empty() &&
            alcIsExtensionPresent(nullptr, "ALC_ENUMERATE_ALL_EXT") ? alcDevices.front() :
            DefaultAlcDeviceName();

        if (device == 0)
        {
            // BASS index 0 is the "no sound" device: driver is NULL.
            info->name = InternString("No sound");
            info->driver = nullptr;
            info->flags = BASS_DEVICE_ENABLED;
            return TRUE;
        }

        const size_t index = static_cast<size_t>(device - 1);
        if (index >= alcDevices.size())
        {
            return Fail(BASS_ERROR_DEVICE);
        }

        info->name = InternString(alcDevices[index]);
        info->driver = InternString(alcDevices[index]);
        info->flags = BASS_DEVICE_ENABLED;
        if (!defaultDevice.empty() && alcDevices[index] == defaultDevice)
        {
            info->flags |= BASS_DEVICE_DEFAULT;
        }
        if (DeviceImpl::Instance().Initialized() &&
            DeviceImpl::Instance().DeviceIndex() == static_cast<int>(device))
        {
            info->flags |= BASS_DEVICE_INIT;
        }
        return TRUE;
    }

    BOOL BASSDEF(BASS_Init)(int device, DWORD freq, DWORD flags, void* win, const void* dsguid)
    {
        (void)win;
        return DeviceImpl::Instance().Init(device, freq, flags, dsguid) ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_Free)(void)
    {
        // Teardown joins the feeder and drains channel operations, including
        // the one that is currently dispatching a callback on this thread.
        if (ChannelOp::Active() || CurrentDownloadCallback()) return Fail(BASS_ERROR_BUSY);
        if (!DeviceImpl::Instance().Initialized())
        {
            return Fail(BASS_ERROR_INIT);
        }
        DeviceImpl::Instance().Free();
        return TRUE;
    }

    BOOL BASSDEF(BASS_SetDevice)(DWORD device)
    {
        (void)device;
        return Fail(BASS_ERROR_NOTAVAIL);
    }

    DWORD BASSDEF(BASS_GetDevice)(void)
    {
        const int index = DeviceImpl::Instance().DeviceIndex();
        return index < 0 ? static_cast<DWORD>(-1) : static_cast<DWORD>(index);
    }

    BOOL BASSDEF(BASS_GetInfo)(BASS_INFO* info)
    {
        if (info == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        if (!RequireInit())
        {
            return FALSE;
        }
        std::memset(info, 0, sizeof(*info));
        info->flags = DSCAPS_HARDWARE;
        info->minbuf = Config().Get(BASS_CONFIG_BUFFER);
        info->latency = 30;
        info->initflags = DeviceImpl::Instance().InitFlags();
        info->speakers = 2;
        info->freq = DeviceImpl::Instance()._freq;
        return TRUE;
    }

    BOOL BASSDEF(BASS_Start)(void)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        // BASS_Start resumes after BASS_Pause as well as after BASS_Stop.
        DeviceImpl::Instance().SetDeviceStopped(false);
        DeviceImpl::Instance().SetDevicePaused(false);
        return TRUE;
    }

    BOOL BASSDEF(BASS_Stop)(void)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        DeviceImpl::Instance().SetDeviceStopped(true);
        return TRUE;
    }

    BOOL BASSDEF(BASS_Pause)(void)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        if (DeviceImpl::Instance().DevicePaused())
        {
            return Fail(BASS_ERROR_ALREADY);
        }
        DeviceImpl::Instance().SetDevicePaused(true);
        return TRUE;
    }

    DWORD BASSDEF(BASS_IsStarted)(void)
    {
        if (!DeviceImpl::Instance().Initialized())
        {
            return 0;
        }
        return (DeviceImpl::Instance().DevicePaused() || DeviceImpl::Instance().DeviceStopped()) ? 0 : 1;
    }

    BOOL BASSDEF(BASS_Update)(DWORD length)
    {
        (void)length;
        if (!RequireInit())
        {
            return FALSE;
        }
        DrainCallbacks();
        return TRUE;
    }

    float BASSDEF(BASS_GetCPU)(void)
    {
        return 0.0f;
    }

    BOOL BASSDEF(BASS_SetVolume)(float volume)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        DeviceImpl::Instance().SetMasterVolume(std::clamp(volume, 0.0f, 1.0f));
        DeviceImpl::Instance().NotifyGainChanged();
        return TRUE;
    }

    float BASSDEF(BASS_GetVolume)(void)
    {
        return DeviceImpl::Instance().MasterVolume();
    }

    BOOL BASSDEF(BASS_Set3DFactors)(float distf, float rollf, float doppf)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        auto& listener = DeviceImpl::Instance().Listener();
        {
            std::lock_guard lock(DeviceImpl::Instance().AlMutex());
            if (distf >= 0.0f)
            {
                listener.distFactor = distf;
            }
            if (rollf >= 0.0f)
            {
                listener.rolloffFactor = rollf;
            }
            if (doppf >= 0.0f)
            {
                listener.dopplerFactor = doppf;
            }
            listener.dirty = true;
        }
        DeviceImpl::Instance().NotifyGainChanged();
        return TRUE;
    }

    BOOL BASSDEF(BASS_Get3DFactors)(float* distf, float* rollf, float* doppf)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        std::lock_guard lock(DeviceImpl::Instance().AlMutex());
        const auto& listener = DeviceImpl::Instance().Listener();
        if (distf != nullptr)
        {
            *distf = listener.distFactor;
        }
        if (rollf != nullptr)
        {
            *rollf = listener.rolloffFactor;
        }
        if (doppf != nullptr)
        {
            *doppf = listener.dopplerFactor;
        }
        return TRUE;
    }

    BOOL BASSDEF(BASS_Set3DPosition)(const BASS_3DVECTOR* pos,
                                     const BASS_3DVECTOR* vel,
                                     const BASS_3DVECTOR* front,
                                     const BASS_3DVECTOR* top)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        auto& listener = DeviceImpl::Instance().Listener();
        std::lock_guard lock(DeviceImpl::Instance().AlMutex());
        if (pos != nullptr)
        {
            listener.position = FromBass(*pos);
        }
        if (vel != nullptr)
        {
            listener.velocity = FromBass(*vel);
        }
        if (front != nullptr)
        {
            listener.front = FromBass(*front);
        }
        if (top != nullptr)
        {
            listener.top = FromBass(*top);
        }
        listener.dirty = true;
        return TRUE;
    }

    BOOL BASSDEF(BASS_Get3DPosition)(BASS_3DVECTOR* pos,
                                     BASS_3DVECTOR* vel,
                                     BASS_3DVECTOR* front,
                                     BASS_3DVECTOR* top)
    {
        if (!RequireInit())
        {
            return FALSE;
        }
        std::lock_guard lock(DeviceImpl::Instance().AlMutex());
        const auto& listener = DeviceImpl::Instance().Listener();
        if (pos != nullptr)
        {
            *pos = ToBass(listener.position);
        }
        if (vel != nullptr)
        {
            *vel = ToBass(listener.velocity);
        }
        if (front != nullptr)
        {
            *front = ToBass(listener.front);
        }
        if (top != nullptr)
        {
            *top = ToBass(listener.top);
        }
        return TRUE;
    }

    DWORD BASSDEF(BASS_BAOL_RenderMix)(void* buffer, DWORD frames)
    {
        return DeviceImpl::Instance().RenderMix(buffer, frames);
    }

    void BASSDEF(BASS_Apply3D)(void)
    {
        if (!DeviceImpl::Instance().Initialized())
        {
            SetError(BASS_ERROR_INIT);
            return;
        }
        DeviceImpl::Instance().ApplyListener();
    }

    HPLUGIN BASSDEF(BASS_PluginLoad)(const char* file, DWORD flags)
    {
        (void)file;
        (void)flags;
        SetError(BASS_ERROR_NOTAVAIL);
        return 0;
    }

    BOOL BASSDEF(BASS_PluginFree)(HPLUGIN handle)
    {
        (void)handle;
        return Fail(BASS_ERROR_HANDLE);
    }

}  // extern "C"