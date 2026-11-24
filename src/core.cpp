#include <AL/alext.h>

#include <chrono>
#include <cstring>

#include "internal.hpp"

namespace baol::impl
{

// ---------------------------------------------------------------------------
// Error slot
// ---------------------------------------------------------------------------
namespace
{
thread_local int g_errorCode = BASS_OK;
}

int& ErrorSlot()
{
    return g_errorCode;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
ConfigStore::ConfigStore()
{
    _values[BASS_CONFIG_BUFFER] = kDefaultBufferMs;
    _values[BASS_CONFIG_UPDATEPERIOD] = kDefaultUpdatePeriodMs;
    _values[BASS_CONFIG_GVOL_STREAM] = 10000;
    _values[BASS_CONFIG_NET_TIMEOUT] = kDefaultNetTimeoutMs;
    _values[BASS_CONFIG_NET_READTIMEOUT] = kDefaultNetReadTimeoutMs;
    _values[BASS_CONFIG_NET_PREBUF] = kDefaultNetPrebuf;
    _values[BASS_CONFIG_3DALGORITHM] = BASS_3DALG_DEFAULT;
    _values[BASS_CONFIG_FLOAT] = 0;
    _values[BASS_CONFIG_BAOL_LENGTH_WAIT] = kDefaultLengthWaitMs;
    _values[BASS_CONFIG_REC_BUFFER] = kDefaultBufferMs;
}

ConfigStore& Config()
{
    static ConfigStore store;
    return store;
}

DWORD ConfigStore::Get(DWORD option) const
{
    std::lock_guard lock(_mutex);
    if (auto it = _values.find(option); it != _values.end())
    {
        return it->second;
    }
    return 0;
}

bool ConfigStore::Set(DWORD option, DWORD value)
{
    std::lock_guard lock(_mutex);
    if (option >= 0x1000 && option <= 0x1FFF)
    {
        // BAOL-only numeric options (reserved range).
        _values[option] = value;
        return true;
    }
    switch (option)
    {
        case BASS_CONFIG_BUFFER:
        case BASS_CONFIG_UPDATEPERIOD:
        case BASS_CONFIG_GVOL_SAMPLE:
        case BASS_CONFIG_GVOL_STREAM:
        case BASS_CONFIG_GVOL_MUSIC:
        case BASS_CONFIG_CURVE_VOL:
        case BASS_CONFIG_3DALGORITHM:
        case BASS_CONFIG_NET_TIMEOUT:
        case BASS_CONFIG_NET_BUFFER:
        case BASS_CONFIG_NET_PREBUF:
        case BASS_CONFIG_REC_BUFFER:
        case BASS_CONFIG_DEV_BUFFER:
        case BASS_CONFIG_NET_READTIMEOUT:
        case BASS_CONFIG_FLOAT:
        case BASS_CONFIG_NET_SEEK:
        case BASS_CONFIG_AM_DISABLE:
        case BASS_CONFIG_DEV_PERIOD:
            _values[option] = value;
            return true;
        default:
            // Accepted but unused, so that portable client code does not fail.
            _values[option] = value;
            return true;
    }
}

bool ConfigStore::SetString(DWORD option, const void* value)
{
    std::lock_guard lock(_mutex);
    if (value == nullptr)
    {
        _strings.erase(option);
        return true;
    }
    _strings[option] = static_cast<const char*>(value);
    return true;
}

std::string ConfigStore::GetString(DWORD option) const
{
    std::lock_guard lock(_mutex);
    if (auto it = _strings.find(option); it != _strings.end())
    {
        return it->second;
    }
    return {};
}

bool ConfigStore::HasString(DWORD option) const
{
    std::lock_guard lock(_mutex);
    return _strings.find(option) != _strings.end();
}

// ---------------------------------------------------------------------------
// Deferred user callbacks
// ---------------------------------------------------------------------------
namespace
{
std::mutex g_callbackMutex;
std::deque<std::function<void()>> g_callbacks;
}

void PostCallback(std::function<void()> fn)
{
    std::lock_guard lock(g_callbackMutex);
    g_callbacks.push_back(std::move(fn));
}

void DrainCallbacks()
{
    for (;;)
    {
        std::function<void()> fn;
        {
            std::lock_guard lock(g_callbackMutex);
            if (g_callbacks.empty())
            {
                return;
            }
            fn = std::move(g_callbacks.front());
            g_callbacks.pop_front();
        }
        fn();
    }
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------
Registry& Registry::Instance()
{
    static Registry registry;
    return registry;
}

DWORD Registry::ReserveChannelHandle()
{
    std::lock_guard lock(_mutex);
    return _nextChannel++;
}

DWORD Registry::Add(ChannelPtr channel)
{
    const DWORD handle = ReserveChannelHandle();
    if (!Attach(handle, std::move(channel)))
    {
        return 0;
    }
    return handle;
}

bool Registry::Attach(DWORD handle, ChannelPtr channel)
{
    if (!channel)
    {
        return false;
    }
    std::lock_guard lock(_mutex);
    channel->handle = handle;
    _channels[handle] = std::move(channel);
    return true;
}

ChannelPtr Registry::Find(DWORD handle) const
{
    std::lock_guard lock(_mutex);
    if (auto it = _channels.find(handle); it != _channels.end())
    {
        return it->second;
    }
    return nullptr;
}

ChannelPtr Registry::Remove(DWORD handle)
{
    std::lock_guard lock(_mutex);
    auto it = _channels.find(handle);
    if (it == _channels.end())
    {
        return nullptr;
    }
    ChannelPtr channel = std::move(it->second);
    _channels.erase(it);
    return channel;
}

std::vector<ChannelPtr> Registry::Snapshot() const
{
    std::lock_guard lock(_mutex);
    std::vector<ChannelPtr> out;
    out.reserve(_channels.size());
    for (const auto& [handle, channel] : _channels)
    {
        out.push_back(channel);
    }
    return out;
}

DWORD Registry::AddFx(std::shared_ptr<Fx> fx)
{
    std::lock_guard lock(_mutex);
    const DWORD handle = _nextFx++;
    fx->handle = handle;
    _fx[handle] = std::move(fx);
    return handle;
}

std::shared_ptr<Fx> Registry::FindFx(DWORD handle) const
{
    std::lock_guard lock(_mutex);
    if (auto it = _fx.find(handle); it != _fx.end())
    {
        return it->second;
    }
    return nullptr;
}

std::shared_ptr<Fx> Registry::RemoveFx(DWORD handle)
{
    std::lock_guard lock(_mutex);
    auto it = _fx.find(handle);
    if (it == _fx.end())
    {
        return nullptr;
    }
    auto fx = it->second;
    _fx.erase(it);
    return fx;
}

DWORD Registry::AddSync(std::shared_ptr<SyncEntry> sync)
{
    std::lock_guard lock(_mutex);
    const DWORD handle = _nextSync++;
    sync->handle = handle;
    _syncs[handle] = std::move(sync);
    return handle;
}

std::shared_ptr<SyncEntry> Registry::FindSync(DWORD handle) const
{
    std::lock_guard lock(_mutex);
    if (auto it = _syncs.find(handle); it != _syncs.end())
    {
        return it->second;
    }
    return nullptr;
}

std::shared_ptr<SyncEntry> Registry::RemoveSync(DWORD handle)
{
    std::lock_guard lock(_mutex);
    auto it = _syncs.find(handle);
    if (it == _syncs.end())
    {
        return nullptr;
    }
    auto sync = it->second;
    _syncs.erase(it);
    return sync;
}

DWORD Registry::Handles()
{
    std::lock_guard lock(_mutex);
    return static_cast<DWORD>(_channels.size() + _fx.size() + _syncs.size());
}

// ---------------------------------------------------------------------------
// Push stream FIFO
// ---------------------------------------------------------------------------
size_t PushFifo::Level()
{
    std::lock_guard lock(_mutex);
    return _data.size() - _readPos;
}

size_t PushFifo::Limit()
{
    std::lock_guard lock(_mutex);
    return _limit;
}

void PushFifo::SetLimit(size_t limit)
{
    std::lock_guard lock(_mutex);
    _limit = std::max<size_t>(limit, 1024);
}

size_t PushFifo::Put(const void* data, size_t bytes)
{
    if (data == nullptr || bytes == 0)
    {
        return Level();
    }
    std::lock_guard lock(_mutex);
    const size_t level = _data.size() - _readPos;
    if (level + bytes > _limit)
    {
        return static_cast<size_t>(-1);
    }
    // Compact once the consumed prefix dominates, so the buffer cannot grow
    // without bound while the stream is being drained.
    if (_readPos > 0 && (_readPos >= 64 * 1024 || _readPos * 2 >= _data.size()))
    {
        _data.erase(_data.begin(), _data.begin() + static_cast<std::ptrdiff_t>(_readPos));
        _readPos = 0;
    }
    const auto* src = static_cast<const uint8_t*>(data);
    _data.insert(_data.end(), src, src + bytes);
    return _data.size() - _readPos;
}

size_t PushFifo::TakeFloat(float* dst, size_t frames, uint32_t chans, bool isFloat)
{
    std::lock_guard lock(_mutex);
    const size_t bytesPerFrame = (isFloat ? 4u : 2u) * chans;
    const size_t level = _data.size() - _readPos;
    size_t want = std::min(frames * bytesPerFrame, level);
    want -= want % bytesPerFrame;
    if (want == 0)
    {
        return 0;
    }
    const size_t frameCount = want / bytesPerFrame;
    const uint8_t* src = _data.data() + _readPos;
    if (isFloat)
    {
        std::memcpy(dst, src, want);
    }
    else
    {
        const auto* in = reinterpret_cast<const int16_t*>(src);
        const size_t samples = frameCount * chans;
        for (size_t i = 0; i < samples; ++i)
        {
            dst[i] = static_cast<float>(in[i]) * (1.0f / 32768.0f);
        }
    }
    _readPos += want;
    if (_readPos >= _data.size())
    {
        _data.clear();
        _readPos = 0;
    }
    return frameCount;
}

void PushFifo::Clear()
{
    std::lock_guard lock(_mutex);
    _data.clear();
    _readPos = 0;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
uint64_t NowMicros()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

uint32_t AlFormatFor(uint32_t chans)
{
    switch (chans)
    {
        case 1:
            return AL_FORMAT_MONO16;
        case 2:
            return AL_FORMAT_STEREO16;
        case 4:
            return AL_FORMAT_QUAD16;
        case 6:
            return AL_FORMAT_51CHN16;
        case 7:
            return AL_FORMAT_61CHN16;
        case 8:
            return AL_FORMAT_71CHN16;
        default:
            return 0;
    }
}

size_t ConvertMonoToStereoAl(const float* src, size_t frames, std::vector<int16_t>& out)
{
    out.resize(frames * 2);
    for (size_t f = 0; f < frames; ++f)
    {
        const int16_t sample = ToPcm16(src[f]);
        out[f * 2 + 0] = sample;
        out[f * 2 + 1] = sample;
    }
    return frames;
}

size_t ConvertToAl(const float* src, size_t frames, uint32_t chans, std::vector<int16_t>& out)
{
    const uint32_t alChans = (AlFormatFor(chans) != 0) ? chans : 2;
    out.resize(frames * alChans);

    if (alChans == chans)
    {
        const size_t samples = frames * chans;
        for (size_t i = 0; i < samples; ++i)
        {
            out[i] = ToPcm16(src[i]);
        }
        return frames;
    }

    // Downmix unsupported layouts (3, 5, >8 channels) to stereo.
    const float kCenter = 0.7071067f;
    for (size_t f = 0; f < frames; ++f)
    {
        const float* in = src + f * chans;
        float left = in[0];
        float right = (chans > 1) ? in[1] : in[0];
        for (uint32_t c = 2; c < chans; ++c)
        {
            left += in[c] * kCenter;
            right += in[c] * kCenter;
        }
        out[f * 2 + 0] = ToPcm16(left);
        out[f * 2 + 1] = ToPcm16(right);
    }
    return frames;
}

}  // namespace baol::impl
