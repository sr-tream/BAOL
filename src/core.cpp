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
    for (auto& slot : _values) std::atomic_init(&slot, DWORD{0});
    _values[BASS_CONFIG_BUFFER] = kDefaultBufferMs;
    _values[BASS_CONFIG_UPDATEPERIOD] = kDefaultUpdatePeriodMs;
    _values[BASS_CONFIG_GVOL_STREAM] = 10000;
    _values[BASS_CONFIG_NET_TIMEOUT] = kDefaultNetTimeoutMs;
    _values[BASS_CONFIG_NET_READTIMEOUT] = kDefaultNetReadTimeoutMs;
    _values[BASS_CONFIG_NET_PREBUF] = kDefaultNetPrebuf;
    _values[BASS_CONFIG_3DALGORITHM] = BASS_3DALG_DEFAULT;
    _values[BASS_CONFIG_FLOAT] = 0;
    Set(BASS_CONFIG_BAOL_FOLLOW_DEFAULT, 1);
    Set(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT, 1);
    _values[BASS_CONFIG_REC_BUFFER] = kDefaultBufferMs;
}

ConfigStore& Config()
{
    static ConfigStore store;
    return store;
}

namespace
{
int NumericSlot(DWORD option)
{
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
            return static_cast<int>(option);
        case BASS_CONFIG_BAOL_LENGTH_WAIT: return BASS_CONFIG_AM_DISABLE + 1;
        case BASS_CONFIG_BAOL_LOOPBACK: return BASS_CONFIG_AM_DISABLE + 2;
        case BASS_CONFIG_BAOL_FOLLOW_DEFAULT: return BASS_CONFIG_AM_DISABLE + 3;
        case BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT: return BASS_CONFIG_AM_DISABLE + 4;
        case BASS_CONFIG_BAOL_TLS_ALLOW_UNTRUSTED: return BASS_CONFIG_AM_DISABLE + 5;
        default: return -1;
    }
}

int StringSlot(DWORD option)
{
    switch (option)
    {
        case BASS_CONFIG_NET_AGENT: return 0;
        case BASS_CONFIG_NET_PROXY: return 1;
        case BASS_CONFIG_BAOL_DEVICE: return 2;
        case BASS_CONFIG_BAOL_NULL_DEVICE: return 3;
        default: return -1;
    }
}
} // namespace

DWORD ConfigStore::Get(DWORD option) const
{
    if (option == BASS_CONFIG_HANDLES) return Registry::Instance().Handles();
    const int slot = NumericSlot(option);
    if (slot < 0)
    {
        SetError(BASS_ERROR_ILLPARAM);
        return static_cast<DWORD>(-1);
    }
    return _values[slot].load(std::memory_order_relaxed);
}

bool ConfigStore::Set(DWORD option, DWORD value)
{
    const int slot = NumericSlot(option);
    if (slot < 0) return Fail(BASS_ERROR_ILLPARAM);
    _values[slot].store(value, std::memory_order_relaxed);
    return true;
}

bool ConfigStore::SetString(DWORD option, const void* value)
{
    const int slot = StringSlot(option);
    if (slot < 0) return Fail(BASS_ERROR_ILLPARAM);
    std::lock_guard lock(_stringMutex);
    if (!value)
    {
        _strings[slot].reset();
        // The reference clears these pointers but reports ILLPARAM for null.
        if (option == BASS_CONFIG_NET_AGENT || option == BASS_CONFIG_NET_PROXY)
            return Fail(BASS_ERROR_ILLPARAM);
    }
    else _strings[slot] = static_cast<const char*>(value);
    return true;
}

std::optional<std::string> ConfigStore::GetString(DWORD option) const
{
    const int slot = StringSlot(option);
    if (slot < 0)
    {
        SetError(BASS_ERROR_ILLPARAM);
        return std::nullopt;
    }
    std::lock_guard lock(_stringMutex);
    return _strings[slot];
}

// ---------------------------------------------------------------------------
// Deferred user callbacks
// ---------------------------------------------------------------------------
namespace
{
std::mutex g_callbackMutex;
std::vector<std::function<void()>> g_callbacks;
}

void PostCallback(std::function<void()> fn)
{
    std::lock_guard lock(g_callbackMutex);
    g_callbacks.push_back(std::move(fn));
}

void DrainCallbacks()
{
    // A callback contending with an exclusive channel lock may be reposted.
    // Process one batch only, so a retry cannot spin on this feeder tick.
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard lock(g_callbackMutex);
        batch.swap(g_callbacks);
    }
    for (auto& fn : batch) fn();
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
    if (!channel->isDecode && !channel->isRecord && !_playbackOpen)
    {
        return Fail(BASS_ERROR_INIT);
    }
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
    std::vector<ChannelPtr> out;
    SnapshotInto(out);
    return out;
}

void Registry::OpenPlayback()
{
    std::lock_guard lock(_mutex);
    _playbackOpen = true;
}

std::vector<ChannelPtr> Registry::ClosePlayback()
{
    std::lock_guard lock(_mutex);
    _playbackOpen = false;
    std::vector<ChannelPtr> channels;
    channels.reserve(_channels.size());
    for (const auto& [handle, channel] : _channels)
    {
        channels.push_back(channel);
    }
    return channels;
}

void Registry::SnapshotInto(std::vector<ChannelPtr>& out) const
{
    out.clear(); // release previous strong references outside the registry lock
    std::lock_guard lock(_mutex);
#ifdef BAOL_TEST_PROBES
    if (out.capacity() < _channels.size()) ++snapshotGrowths;
#endif
    out.reserve(_channels.size());
    for (const auto& [handle, channel] : _channels)
    {
        out.push_back(channel);
    }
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
    return static_cast<DWORD>(_channels.size());
}

// ---------------------------------------------------------------------------
// Push stream FIFO
// ---------------------------------------------------------------------------
size_t PushFifo::Level()
{
    std::lock_guard lock(_mutex);
    return _used;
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
    if (_used > _limit || bytes > _limit - _used)
    {
        return static_cast<size_t>(-1);
    }
    const size_t needed = _used + bytes;
    if (needed > _data.size())
    {
        const size_t grown = _data.size() > _limit / 2 ? _limit : 2 * _data.size();
        size_t cap = std::max(needed, grown);
        // Keep the S16 read cursor aligned even after wrapping. The logical
        // byte limit still applies to writes (and may itself be odd).
        if (cap > _data.max_size() - 1) return static_cast<size_t>(-1);
        cap += cap & 1;
        std::vector<uint8_t> replacement(cap);
        if (_used)
        {
            const size_t n = std::min(_used, _data.size() - _readPos);
            std::memcpy(replacement.data(), _data.data() + _readPos, n);
            std::memcpy(replacement.data() + n, _data.data(), _used - n);
        }
#ifdef BAOL_TEST_PROBES
        fifoBytesRelocated += static_cast<unsigned>(_used);
#endif
        _data.swap(replacement);
        _readPos = 0;
    }
    const auto* src = static_cast<const uint8_t*>(data);
    const size_t tail = (_readPos + _used) % _data.size();
    const size_t n = std::min(bytes, _data.size() - tail);
    std::memcpy(_data.data() + tail, src, n);
    std::memcpy(_data.data(), src + n, bytes - n);
    return _used = needed;
}

size_t PushFifo::TakeFloat(float* dst, size_t frames, uint32_t chans, bool isFloat)
{
    std::lock_guard lock(_mutex);
    const size_t bytesPerFrame = (isFloat ? 4u : 2u) * chans;
    const size_t want = std::min(frames, _used / bytesPerFrame) * bytesPerFrame;
    if (want == 0)
    {
        return 0;
    }
    const size_t frameCount = want / bytesPerFrame;
    const size_t first = std::min(want, _data.size() - _readPos);
    if (isFloat)
    {
        std::memcpy(dst, _data.data() + _readPos, first);
        std::memcpy(reinterpret_cast<uint8_t*>(dst) + first, _data.data(), want - first);
    }
    else
    {
        auto convert = [&dst](const uint8_t* src, size_t n) {
            for (size_t i = 0; i < n; i += sizeof(int16_t))
            {
                int16_t sample;
                std::memcpy(&sample, src + i, sizeof(sample));
                *dst++ = sample * (1.0f / 32768.0f);
            }
        };
        convert(_data.data() + _readPos, first);
        convert(_data.data(), want - first);
    }
    _used -= want;
    _readPos = _used ? (_readPos + want) % _data.size() : 0;
    return frameCount;
}

void PushFifo::Clear()
{
    std::lock_guard lock(_mutex);
    _used = 0;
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
