// BAOL - BASS Audio Open Library: C++ facade.
//
// RAII wrappers over the BASS-compatible C API.
//
// The C API in <bass.h> is the drop-in replacement layer; this header is the
// ergonomic entry point for new code: exceptions instead of error codes, value
// types, no manual BASS_StreamFree, move-only handles.
//
//     baol::Device device;                      // default output device
//     baol::Channel music = baol::Channel::OpenFile("music.mp3");
//     music.SetVolume(0.8f).SetLoop(true).Play();
//
// Every wrapper maps 1:1 onto BASS_* semantics, including the documented
// deviations listed in README.md.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "bass.h"
#include "bass_fx.h"

namespace baol
{

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------
class Error : public std::runtime_error
{
public:
    Error(int code, const std::string& what) : std::runtime_error(what), _code(code) {}

    [[nodiscard]] int code() const noexcept { return _code; }

private:
    int _code;
};

namespace detail
{
[[noreturn]] inline void Throw(const char* operation)
{
    const int code = BASS_ErrorGetCode();
    throw Error(code, std::string(operation) + " failed (BASS error " + std::to_string(code) + ")");
}

inline void Check(BOOL result, const char* operation)
{
    if (result == FALSE)
    {
        Throw(operation);
    }
}

inline void CheckHandle(HSTREAM handle, const char* operation)
{
    if (handle == 0)
    {
        Throw(operation);
    }
}
}  // namespace detail

struct Vec3
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    BASS_3DVECTOR ToBass() const { return BASS_3DVECTOR{x, y, z}; }
    static Vec3 FromBass(const BASS_3DVECTOR& v) { return Vec3{v.x, v.y, v.z}; }
};

// ---------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------
struct DeviceInfo
{
    uint32_t index = 0;
    std::string name;
    std::string driver;
    uint32_t flags = 0;
    bool isNullDevice = false;  // the "no sound" device at index 0

    [[nodiscard]] bool enabled() const { return (flags & BASS_DEVICE_ENABLED) != 0; }
    [[nodiscard]] bool isDefault() const { return (flags & BASS_DEVICE_DEFAULT) != 0; }
    [[nodiscard]] bool initialized() const { return (flags & BASS_DEVICE_INIT) != 0; }
};

struct DeviceOptions
{
    // -1 = default output device, 0 = "no sound" (OpenAL-Soft's null backend),
    // 1..n = a device index from Device::Enumerate().
    int index = -1;
    uint32_t frequency = 48000;
    uint32_t flags = 0;
    void* alContext = nullptr; // borrowed ALCcontext*; overrides index and frequency
};

class Device
{
public:
    explicit Device(const DeviceOptions& options = {})
    {
        if ((options.alContext ? BASS_BAOL_InitWithContext(options.alContext, options.flags)
                               : BASS_Init(options.index, options.frequency, options.flags, nullptr, nullptr)) == FALSE)
        {
            detail::Throw("BASS_Init");
        }
    }

    ~Device()
    {
        if (BASS_Free() == FALSE)
        {
            BASS_ErrorGetCode();
        }
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    static std::vector<DeviceInfo> Enumerate()
    {
        std::vector<DeviceInfo> devices;
        for (uint32_t index = 0;; ++index)
        {
            BASS_DEVICEINFO info{};
            if (BASS_GetDeviceInfo(index, &info) == FALSE)
            {
                BASS_ErrorGetCode();
                break;
            }
            DeviceInfo device;
            device.index = index;
            device.name = info.name != nullptr ? info.name : "";
            device.driver = info.driver != nullptr ? info.driver : "";
            device.flags = info.flags;
            device.isNullDevice = info.driver == nullptr;
            devices.push_back(std::move(device));
            if (index > 256)
            {
                break;
            }
        }
        return devices;
    }

    static bool Initialized() { return BASS_IsStarted() != 0; }

    void Pause() { detail::Check(BASS_Pause(), "BASS_Pause"); }
    void Resume() { detail::Check(BASS_Start(), "BASS_Start"); }
    void Stop() { detail::Check(BASS_Stop(), "BASS_Stop"); }

    Device& SetVolume(float volume)
    {
        detail::Check(BASS_SetVolume(volume), "BASS_SetVolume");
        return *this;
    }

    [[nodiscard]] float Volume() const { return BASS_GetVolume(); }

    // Global gain for all streams (BASS_CONFIG_GVOL_STREAM, 0..10000).
    Device& SetStreamGain(float gain)
    {
        const auto scaled = static_cast<DWORD>(gain <= 0.0f ? 0 : static_cast<int>(gain * 10000.0f));
        detail::Check(BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, scaled), "BASS_SetConfig(GVOL_STREAM)");
        return *this;
    }

    Device& SetListener(const Vec3& position,
                        const Vec3& velocity,
                        const Vec3& front,
                        const Vec3& top)
    {
        const BASS_3DVECTOR p = position.ToBass();
        const BASS_3DVECTOR v = velocity.ToBass();
        const BASS_3DVECTOR f = front.ToBass();
        const BASS_3DVECTOR t = top.ToBass();
        detail::Check(BASS_Set3DPosition(&p, &v, &f, &t), "BASS_Set3DPosition");
        return *this;
    }

    Device& Set3DFactors(float distance, float rolloff, float doppler)
    {
        detail::Check(BASS_Set3DFactors(distance, rolloff, doppler), "BASS_Set3DFactors");
        return *this;
    }

    void Apply3D() { BASS_Apply3D(); }

    struct Info
    {
        uint32_t frequency = 0;
        uint32_t speakers = 0;
        uint32_t latency = 0;
        uint32_t initFlags = 0;
    };

    [[nodiscard]] Info GetInfo() const
    {
        BASS_INFO info{};
        detail::Check(BASS_GetInfo(&info), "BASS_GetInfo");
        return Info{info.freq, info.speakers, info.latency, info.initflags};
    }
};

// ---------------------------------------------------------------------------
// Effects
// ---------------------------------------------------------------------------
class Channel;

class Fx
{
public:
    Fx() = default;
    Fx(HFX handle, DWORD type) : _handle(handle), _type(type) {}
    ~Fx() = default;

    Fx(const Fx&) = delete;
    Fx& operator=(const Fx&) = delete;
    Fx(Fx&& other) noexcept : _handle(other._handle), _type(other._type) { other._handle = 0; }
    Fx& operator=(Fx&& other) noexcept
    {
        std::swap(_handle, other._handle);
        std::swap(_type, other._type);
        return *this;
    }

    [[nodiscard]] HFX handle() const { return _handle; }
    [[nodiscard]] DWORD type() const { return _type; }
    [[nodiscard]] bool valid() const { return _handle != 0; }

    template <typename T>
    Fx& SetParameters(const T& parameters)
    {
        detail::Check(BASS_FXSetParameters(_handle, &parameters), "BASS_FXSetParameters");
        return *this;
    }

    template <typename T>
    [[nodiscard]] T GetParameters() const
    {
        T parameters{};
        detail::Check(BASS_FXGetParameters(_handle, &parameters), "BASS_FXGetParameters");
        return parameters;
    }

    Fx& SetPriority(int priority)
    {
        detail::Check(BASS_FXSetPriority(_handle, priority), "BASS_FXSetPriority");
        return *this;
    }

private:
    HFX _handle = 0;
    DWORD _type = 0;
};

// ---------------------------------------------------------------------------
// Channel
// ---------------------------------------------------------------------------
enum class Active : DWORD
{
    Stopped = BASS_ACTIVE_STOPPED,
    Playing = BASS_ACTIVE_PLAYING,
    Stalled = BASS_ACTIVE_STALLED,
    Paused = BASS_ACTIVE_PAUSED,
    PausedDevice = BASS_ACTIVE_PAUSED_DEVICE,
};

class Channel
{
public:
    Channel() = default;
    explicit Channel(HSTREAM handle) : _handle(handle) {}

    ~Channel() { Reset(); }

    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    Channel(Channel&& other) noexcept : _handle(other._handle) { other._handle = 0; }

    Channel& operator=(Channel&& other) noexcept
    {
        if (this != &other)
        {
            Reset();
            _handle = other._handle;
            other._handle = 0;
        }
        return *this;
    }

    void Reset()
    {
        if (_handle != 0)
        {
            BASS_StreamFree(_handle);
            BASS_ErrorGetCode();
            _handle = 0;
        }
    }

    // Releases ownership without freeing (handy when handing the handle to BASS
    // code that frees it itself, e.g. inside a sync callback).
    [[nodiscard]] HSTREAM Release()
    {
        const HSTREAM handle = _handle;
        _handle = 0;
        return handle;
    }

    [[nodiscard]] HSTREAM handle() const { return _handle; }
    [[nodiscard]] bool valid() const { return _handle != 0; }
    explicit operator bool() const { return valid(); }

    // ---- factories
    static Channel OpenFile(const std::string& path, DWORD flags = 0)
    {
        const HSTREAM handle = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, flags);
        detail::CheckHandle(handle, "BASS_StreamCreateFile");
        return Channel(handle);
    }

    static Channel OpenMemory(const void* data, size_t size, DWORD flags = 0)
    {
        const HSTREAM handle = BASS_StreamCreateFile(TRUE, data, 0, size, flags);
        detail::CheckHandle(handle, "BASS_StreamCreateFile(mem)");
        return Channel(handle);
    }

    static Channel OpenUrl(const std::string& url,
                           DWORD flags = 0,
                           DOWNLOADPROC* proc = nullptr,
                           void* user = nullptr)
    {
        const HSTREAM handle = BASS_StreamCreateURL(url.c_str(), 0, flags, proc, user);
        detail::CheckHandle(handle, "BASS_StreamCreateURL");
        return Channel(handle);
    }

    static Channel Decode(const std::string& path, DWORD flags = 0)
    {
        return OpenFile(path, flags | BASS_STREAM_DECODE);
    }

    static Channel Push(uint32_t frequency, uint32_t channels, DWORD flags = 0)
    {
        const HSTREAM handle = BASS_StreamCreate(frequency, channels, flags, STREAMPROC_PUSH, nullptr);
        detail::CheckHandle(handle, "BASS_StreamCreate(STREAMPROC_PUSH)");
        return Channel(handle);
    }

    // ---- playback
    Channel& Play(bool restart = false)
    {
        detail::Check(BASS_ChannelPlay(_handle, restart ? TRUE : FALSE), "BASS_ChannelPlay");
        return *this;
    }

    Channel& Pause()
    {
        detail::Check(BASS_ChannelPause(_handle), "BASS_ChannelPause");
        return *this;
    }

    Channel& Stop()
    {
        detail::Check(BASS_ChannelStop(_handle), "BASS_ChannelStop");
        return *this;
    }

    [[nodiscard]] Active State() const
    {
        return static_cast<Active>(BASS_ChannelIsActive(_handle));
    }

    [[nodiscard]] bool IsPlaying() const
    {
        const Active state = State();
        return state == Active::Playing || state == Active::Stalled;
    }

    // ---- attributes
    Channel& SetVolume(float volume)
    {
        detail::Check(BASS_ChannelSetAttribute(_handle, BASS_ATTRIB_VOL, volume), "SetAttribute(VOL)");
        return *this;
    }

    [[nodiscard]] float Volume() const
    {
        float volume = 0.0f;
        detail::Check(BASS_ChannelGetAttribute(_handle, BASS_ATTRIB_VOL, &volume), "GetAttribute(VOL)");
        return volume;
    }

    Channel& SetLowLatency(bool enabled = true)
    {
        detail::Check(BASS_ChannelSetAttribute(_handle, BASS_ATTRIB_NOBUFFER, enabled ? 1.0f : 0.0f),
                      "SetAttribute(NOBUFFER)");
        return *this;
    }

    Channel& FadeTo(float volume, std::chrono::milliseconds duration)
    {
        detail::Check(BASS_ChannelSlideAttribute(_handle, BASS_ATTRIB_VOL, volume,
                                                 static_cast<DWORD>(duration.count())),
                      "BASS_ChannelSlideAttribute");
        return *this;
    }

    [[nodiscard]] bool IsSliding() const
    {
        return BASS_ChannelIsSliding(_handle, BASS_ATTRIB_VOL) != FALSE;
    }

    Channel& SetLoop(bool loop)
    {
        BASS_ChannelFlags(_handle, loop ? BASS_SAMPLE_LOOP : 0, BASS_SAMPLE_LOOP);
        return *this;
    }

    [[nodiscard]] bool Loop() const
    {
        BASS_CHANNELINFO info{};
        if (BASS_ChannelGetInfo(_handle, &info) == FALSE)
        {
            return false;
        }
        return (info.flags & BASS_SAMPLE_LOOP) != 0;
    }

    // ---- 3D
    Channel& SetPosition3D(const Vec3& position, std::optional<Vec3> orientation = std::nullopt,
                           std::optional<Vec3> velocity = std::nullopt)
    {
        const BASS_3DVECTOR p = position.ToBass();
        const BASS_3DVECTOR o = orientation.value_or(Vec3{}).ToBass();
        const BASS_3DVECTOR v = velocity.value_or(Vec3{}).ToBass();
        detail::Check(BASS_ChannelSet3DPosition(_handle, &p, orientation ? &o : nullptr,
                                               velocity ? &v : nullptr),
                      "BASS_ChannelSet3DPosition");
        return *this;
    }

    Channel& Set3DAttributes(float minDistance, float maxDistance, int innerAngle = -1,
                             int outerAngle = -1, float outsideVolume = -1.0f,
                             int mode = BASS_3DMODE_NORMAL)
    {
        detail::Check(BASS_ChannelSet3DAttributes(_handle, mode, minDistance, maxDistance, innerAngle,
                                                  outerAngle, outsideVolume),
                      "BASS_ChannelSet3DAttributes");
        return *this;
    }

    // ---- positions
    [[nodiscard]] uint64_t Length() const { return BASS_ChannelGetLength(_handle, BASS_POS_BYTE); }
    [[nodiscard]] uint64_t Position() const { return BASS_ChannelGetPosition(_handle, BASS_POS_BYTE); }
    [[nodiscard]] double DurationSeconds() const
    {
        const uint64_t length = Length();
        return length == static_cast<uint64_t>(-1) ? 0.0 : BASS_ChannelBytes2Seconds(_handle, length);
    }
    [[nodiscard]] double PositionSeconds() const
    {
        return BASS_ChannelBytes2Seconds(_handle, Position());
    }

    Channel& SeekSeconds(double seconds)
    {
        detail::Check(BASS_ChannelSetPosition(_handle, BASS_ChannelSeconds2Bytes(_handle, seconds),
                                              BASS_POS_BYTE | BASS_POS_FLUSH),
                      "BASS_ChannelSetPosition");
        return *this;
    }

    // ---- data
    [[nodiscard]] size_t Buffered() const
    {
        return BASS_ChannelGetData(_handle, nullptr, BASS_DATA_AVAILABLE);
    }

    [[nodiscard]] size_t Push(const void* data, size_t bytes)
    {
        const DWORD level = BASS_StreamPutData(_handle, data, static_cast<DWORD>(bytes));
        if (level == static_cast<DWORD>(-1))
        {
            detail::Throw("BASS_StreamPutData");
        }
        return level;
    }

    [[nodiscard]] size_t PendingPushData() const
    {
        const DWORD level = BASS_StreamPutData(_handle, nullptr, 0);
        return level == static_cast<DWORD>(-1) ? 0 : level;
    }

    // ---- effects
    Fx AddEffect(DWORD type, int priority = 0)
    {
        const HFX handle = BASS_ChannelSetFX(_handle, type, priority);
        if (handle == 0)
        {
            detail::Throw("BASS_ChannelSetFX");
        }
        return Fx(handle, type);
    }

    void RemoveEffect(const Fx& fx)
    {
        detail::Check(BASS_ChannelRemoveFX(_handle, fx.handle()), "BASS_ChannelRemoveFX");
    }

    void ResetEffects() { detail::Check(BASS_FXReset(_handle), "BASS_FXReset"); }

    // ---- syncs
    // The callback is owned by the Channel: BASS_ChannelFree removes the sync
    // before these holders are released, so the trampoline can never dangle.
    HSYNC OnEnd(std::function<void()> callback, bool oneTime = true)
    {
        const DWORD type = BASS_SYNC_END | (oneTime ? BASS_SYNC_ONETIME : 0);
        return AddSync(type, 0, std::move(callback));
    }

    HSYNC OnPosition(uint64_t bytePosition, std::function<void()> callback, bool oneTime = true)
    {
        const DWORD type = BASS_SYNC_POS | (oneTime ? BASS_SYNC_ONETIME : 0);
        return AddSync(type, bytePosition, std::move(callback));
    }

    // Fires once when the last BASS_ChannelSlideAttribute of this channel ends.
    HSYNC OnSlideEnd(std::function<void()> callback)
    {
        return AddSync(BASS_SYNC_SLIDE | BASS_SYNC_ONETIME, 0, std::move(callback));
    }

private:
    static void CALLBACK SyncTrampoline(HSYNC, DWORD, DWORD, void* user)
    {
        auto* function = static_cast<std::function<void()>*>(user);
        if (function != nullptr && *function)
        {
            (*function)();
        }
    }

    HSYNC AddSync(DWORD type, QWORD param, std::function<void()> callback)
    {
        auto holder = std::make_unique<std::function<void()>>(std::move(callback));
        void* user = holder.get();
        _callbacks.push_back(std::move(holder));

        const HSYNC sync = BASS_ChannelSetSync(_handle, type, param, &Channel::SyncTrampoline, user);
        if (sync == 0)
        {
            _callbacks.pop_back();
            detail::Throw("BASS_ChannelSetSync");
        }
        return sync;
    }

    HSTREAM _handle = 0;
    std::vector<std::unique_ptr<std::function<void()>>> _callbacks;
};

// ---------------------------------------------------------------------------
// Recorder
// ---------------------------------------------------------------------------
class Recorder
{
public:
    // `onSamples` receives interleaved 16-bit PCM; returning false stops recording.
    using SampleCallback = std::function<bool(const int16_t* samples, size_t frameCount)>;

    Recorder(uint32_t frequency,
             uint32_t channels,
             std::chrono::milliseconds period,
             SampleCallback callback,
             bool startPaused = false)
    {
        _sink = std::make_unique<Sink>();
        _sink->callback = std::move(callback);
        _sink->channels = channels;

        DWORD flags = static_cast<DWORD>(period.count() & 0xFFFF) << 16;
        if (startPaused)
        {
            flags |= BASS_RECORD_PAUSE;
        }

        _handle = BASS_RecordStart(frequency, channels, flags, &Recorder::Trampoline, _sink.get());
        if (_handle == 0)
        {
            _sink.reset();
            detail::Throw("BASS_RecordStart");
        }
    }

    ~Recorder()
    {
        if (_handle != 0)
        {
            // Frees the handle and guarantees no further callbacks.
            BASS_ChannelFree(_handle);
            BASS_ErrorGetCode();
            _handle = 0;
        }
        _sink.reset();
    }

    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;
    Recorder(Recorder&&) = delete;
    Recorder& operator=(Recorder&&) = delete;

    [[nodiscard]] HRECORD handle() const { return _handle; }

    static std::vector<DeviceInfo> EnumerateDevices()
    {
        std::vector<DeviceInfo> devices;
        for (uint32_t index = 0;; ++index)
        {
            BASS_DEVICEINFO info{};
            if (BASS_RecordGetDeviceInfo(index, &info) == FALSE)
            {
                BASS_ErrorGetCode();
                break;
            }
            DeviceInfo device;
            device.index = index;
            device.name = info.name != nullptr ? info.name : "";
            device.driver = info.driver != nullptr ? info.driver : "";
            device.flags = info.flags;
            devices.push_back(std::move(device));
            if (index > 64)
            {
                break;
            }
        }
        return devices;
    }

    void Play() { detail::Check(BASS_ChannelPlay(_handle, FALSE), "BASS_ChannelPlay(record)"); }
    void Pause() { detail::Check(BASS_ChannelPause(_handle), "BASS_ChannelPause(record)"); }
    void Stop() { detail::Check(BASS_ChannelStop(_handle), "BASS_ChannelStop(record)"); }

    [[nodiscard]] Active State() const
    {
        return static_cast<Active>(BASS_ChannelIsActive(_handle));
    }

private:
    struct Sink
    {
        SampleCallback callback;
        uint32_t channels = 1;
    };

    static BOOL CALLBACK Trampoline(HRECORD, const void* buffer, DWORD length, void* user)
    {
        auto* sink = static_cast<Sink*>(user);
        if (sink == nullptr || !sink->callback || buffer == nullptr)
        {
            return FALSE;
        }
        const auto* samples = static_cast<const int16_t*>(buffer);
        const size_t frames = length / (sizeof(int16_t) * std::max<uint32_t>(sink->channels, 1u));
        return sink->callback(samples, frames) ? TRUE : FALSE;
    }

    HRECORD _handle = 0;
    std::unique_ptr<Sink> _sink;
};

}  // namespace baol
