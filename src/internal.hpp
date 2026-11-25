// BAOL - internal declarations.
//
// Architecture
// ------------
// Device owns the ALC device/context, the listener state and the "feeder"
// thread. The feeder is the only thread that consumes audio into OpenAL: it
// tops up AL buffer queues from per-channel rings, advances attribute slides,
// and drains deferred sync callbacks (so user callbacks never run under a lock).
//
// A Channel owns:
//   * an IoSource -> miniaudio decoder (file / memory / user procs / HTTP),
//     or a PushFifo (BASS "push" streams), or an ALC capture stream (record);
//   * a float PCM ring (the "playback buffer" seen by the application);
//   * an AL source plus a small pool of AL buffers;
//   * an ordered software FX chain and a list of syncs.
// Network channels own a pump thread because their reads block; local sources
// are pumped from the feeder itself (short, non-blocking reads).
#pragma once

#include <AL/al.h>
#include <AL/alc.h>

#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "bass.h"
#include "bass_fx.h"

namespace baol::impl
{

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
constexpr DWORD kInvalidHandle = 0xFFFFFFFFu;

constexpr uint32_t kFirstChannelHandle = 0x00010000;  // ids never reused
constexpr uint32_t kFirstFxHandle = 0x40000000;
constexpr uint32_t kFirstSyncHandle = 0x60000000;

// Feeder tick. BASS updates in configurable periods; BAOL keeps latency low.
constexpr int kFeederTickUs = 2000;

// Default BASS-like configuration values.
constexpr DWORD kDefaultBufferMs = 500;        // BASS_CONFIG_BUFFER
constexpr DWORD kDefaultUpdatePeriodMs = 100;  // BASS_CONFIG_UPDATEPERIOD
constexpr DWORD kDefaultNetTimeoutMs = 5000;   // BASS_CONFIG_NET_TIMEOUT
constexpr DWORD kDefaultNetReadTimeoutMs = 10000;
constexpr DWORD kDefaultNetPrebuf = 500;

// ---------------------------------------------------------------------------
// Errors (thread-local, like BASS)
// ---------------------------------------------------------------------------
int& ErrorSlot();
inline void SetError(int code) { ErrorSlot() = code; }

// Sets the error code and returns false, for `return Fail(BASS_ERROR_X);`.
inline bool Fail(int code)
{
    SetError(code);
    return false;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
class ConfigStore
{
    // Direct slots for standard numeric IDs, followed by the numeric extensions.
    std::array<std::atomic<DWORD>, BASS_CONFIG_AM_DISABLE + 6> _values;
    mutable std::mutex _stringMutex;
    std::array<std::optional<std::string>, 4> _strings;

public:
    ConfigStore();

    DWORD Get(DWORD option) const;
    bool Set(DWORD option, DWORD value);
    bool SetString(DWORD option, const void* value);
    std::optional<std::string> GetString(DWORD option) const;
};

#ifdef BAOL_TEST_PROBES
// Counters for bounded steady-state workloads (never part of release builds
// with BAOL_BUILD_TESTS=OFF).
inline std::atomic<unsigned> snapshotGrowths{}, ringQueries{}, fifoBytesRelocated{};
#endif

ConfigStore& Config();
void LowerMonitorThreadPriority();

// ---------------------------------------------------------------------------
// Vectors / listener
// ---------------------------------------------------------------------------
struct Vec3
{
    float x = 0, y = 0, z = 0;
};

inline Vec3 FromBass(const BASS_3DVECTOR& v)
{
    return Vec3{v.x, v.y, v.z};
}

// BASS uses a left-handed system (x right, y up, z forward); OpenAL is
// right-handed with z pointing at the listener, so z is negated.
inline void ToAl(const Vec3& v, float out[3])
{
    out[0] = v.x;
    out[1] = v.y;
    out[2] = -v.z;
}

struct ListenerState
{
    Vec3 position{};
    Vec3 velocity{};
    Vec3 front{0.0f, 0.0f, 1.0f};
    Vec3 top{0.0f, 1.0f, 0.0f};
    float distFactor = 1.0f;
    float rolloffFactor = 1.0f;
    float dopplerFactor = 1.0f;
    bool dirty = true;
};

// ---------------------------------------------------------------------------
// Audio sources (byte streams feeding the decoders)
// ---------------------------------------------------------------------------
class IoSource
{
public:
    virtual ~IoSource() = default;

    // Reads up to `bytes` at the current cursor. Returns the number of bytes
    // read, 0 at end of data. May block for network sources.
    virtual size_t Read(void* dst, size_t bytes) = 0;
    virtual bool Seek(int64_t offset) = 0;
    virtual int64_t Tell() const = 0;

    // Total size in bytes, or -1 when not (yet) known.
    virtual int64_t Length() const { return -1; }
    // Bytes downloaded so far (network sources only).
    virtual int64_t Downloaded() const { return Length(); }
    // 1 while the transfer is still open, 0 otherwise.
    virtual bool Connected() const { return false; }
    virtual std::unique_ptr<IoSource> CompletedView(const std::atomic<bool>&) { return {}; }
    // Single decoder reader; a new seek may interrupt its I/O, not the download.
    virtual void SetReadGeneration(const std::atomic<uint64_t>*, uint64_t = 0) {}
    virtual void WakeReader() {}
    // Wakes up a blocked Read() and makes it return 0.
    virtual void Abort() {}
    // Aborts a transfer and guarantees its terminal callback has run.
    virtual void Shutdown() {}
    virtual bool OnWorker() const { return false; }
    // Arms the close callback of a BASS_FILEPROCS source. Called only once the
    // owning stream was created successfully, because BASS does not call the
    // close proc when stream creation fails (clients free their state instead).
    virtual void ArmClose() {}
    // Blocks until the transfer finished (network sources only).
    virtual bool WaitForEnd(int) { return true; }
};

std::unique_ptr<IoSource> OpenFileSource(const void* file, bool memory, uint64_t offset, uint64_t length);
std::unique_ptr<IoSource> OpenUserProcSource(const BASS_FILEPROCS* procs, void* user);
// HTTP(S) source with progressive buffering; `lengthWaitMs` bounds how long
// construction waits for the format header.
std::shared_ptr<IoSource> OpenUrlSource(const std::string& url,
                                        DWORD flags,
                                        DOWNLOADPROC* proc,
                                        void* user,
                                        int* errorOut,
                                        DWORD connectTimeoutMs,
                                        DWORD readTimeoutMs);
// Replaces the download callback of a network source (BASS_ATTRIB_DOWNLOADPROC).
bool SetUrlDownloadProc(IoSource* source, DOWNLOADPROC* proc, void* user);
bool IsUrlSource(const IoSource* source);
const IoSource* CurrentDownloadCallback();

// ---------------------------------------------------------------------------
// Decoders (miniaudio wrappers)
// ---------------------------------------------------------------------------
class Decoder
{
public:
    virtual ~Decoder() = default;

    // Reads interleaved float frames; returns frames read, 0 at end of data.
    virtual size_t Read(float* dst, size_t frames) = 0;
    virtual bool SeekFrame(uint64_t frame) = 0;
    // -1 when unknown.
    virtual int64_t LengthFrames() const = 0;
    // Metadata captured during opening, without scanning the audio data.
    virtual int64_t HeaderLengthFrames() const { return -1; }
    // Optional: derives the length from the container when the backend cannot
    // report it (stb_vorbis in push mode). Returns true on success.
    virtual bool ProbeLength() { return false; }
    virtual uint32_t Channels() const = 0;
    virtual uint32_t Rate() const = 0;
    virtual bool Ended() const = 0;
    virtual int64_t SourcePosition() const { return 0; }
};

// Creates a decoder over `source`. The decoder keeps the source alive for its own
// lifetime, so a user callback that frees the channel cannot invalidate a read in
// flight. `forceChannels`/`forceRate` of 0 keep the stream values. Returns
// nullptr and sets `error` on failure.
std::unique_ptr<Decoder> CreateDecoder(std::shared_ptr<IoSource> source,
                                       int* error,
                                       uint32_t forceChannels = 0,
                                       uint32_t forceRate = 0,
                                       bool ignoreMp3Delay = false);

// Decoder that pulls from a BASS STREAMPROC (BASS_StreamCreate with a custom
// callback). The external sample format matches the channel's flags.
std::unique_ptr<Decoder> CreateStreamProcDecoder(DWORD handle,
                                                 STREAMPROC* proc,
                                                 void* user,
                                                 uint32_t freq,
                                                 uint32_t chans,
                                                 bool isFloat);

// ---------------------------------------------------------------------------
// Push stream FIFO (BASS_StreamPutData)
// ---------------------------------------------------------------------------
class PushFifo
{
    mutable std::mutex _mutex;
    std::vector<uint8_t> _data;  // allocated byte ring, grown on demand
    size_t _readPos = 0;
    size_t _used = 0;
    size_t _limit;

public:
    explicit PushFifo(size_t limit) : _limit(limit) {}

    size_t Level();
    size_t Limit();
    void SetLimit(size_t limit);
    // Appends; returns the new level, or -1 when the push limit is exceeded.
    size_t Put(const void* data, size_t bytes);
    // Pops whole frames, converted to interleaved float. Returns frames.
    size_t TakeFloat(float* dst, size_t frames, uint32_t chans, bool isFloat);
    void Clear();
};

// ---------------------------------------------------------------------------
// Software effects (BASS_FX)
// ---------------------------------------------------------------------------
class Fx
{
public:
    Fx(DWORD type, int priority) : type(type), priority(priority) {}
    virtual ~Fx() = default;

    const DWORD type;
    int priority;
    DWORD handle = 0;         // HFX assigned by the registry
    DWORD channelHandle = 0;  // owning channel, used by BASS_FXSetPriority

    // Called when the effect is attached to a channel, so parameter validation
    // can use the channel's sample rate (BASS_FX rejects out-of-range centres).
    virtual void Attach(uint32_t rate, uint32_t chans)
    {
        (void)rate;
        (void)chans;
    }

    // Both take the pointer to the BASS_BFX_* structure for `type`.
    virtual bool SetParams(const void* params) = 0;
    virtual bool GetParams(void* params) const = 0;
    virtual void Reset() = 0;
    virtual void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) = 0;

    mutable std::mutex mutex;
};

std::shared_ptr<Fx> CreateFx(DWORD type, int priority, int* error);

// ---------------------------------------------------------------------------
// Synchronizers
// ---------------------------------------------------------------------------
struct SyncEntry
{
    DWORD handle = 0;
    DWORD type = 0;  // low bits: BASS_SYNC_xxx, high bits: flags
    QWORD param = 0;
    SYNCPROC* proc = nullptr;
    void* user = nullptr;

    DWORD BaseType() const { return type & 0xFF; }
    bool OneTime() const { return (type & BASS_SYNC_ONETIME) != 0; }
};

// Runs user callbacks outside of every BAOL lock, on the feeder thread.
void PostCallback(std::function<void()> fn);
void DrainCallbacks();

// ---------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------
// ALC_EXT_direct_context entry points have the ordinary AL signature with
// one leading ALCcontext*. Derive types from the installed AL headers, even
// if those headers predate the extension.
template<class R, class... A>
auto DirectSignature(R (AL_APIENTRY *)(A...)) -> R (AL_APIENTRY *)(ALCcontext*, A...);
#define BAOL_SOURCE_OPS(X) X(GetError) X(GenSources) X(DeleteSources) X(GenBuffers) \
    X(DeleteBuffers) X(Sourcei) X(Sourcef) X(Source3f) X(SourcePlay) X(SourcePause) \
    X(SourceStop) X(GetSourcei) X(GetSourcef) X(BufferData) X(SourceQueueBuffers) X(SourceUnqueueBuffers)
struct DirectAl
{
#define BAOL_DECLARE(name) decltype(DirectSignature(&al##name)) name{};
    BAOL_SOURCE_OPS(BAOL_DECLARE)
#undef BAOL_DECLARE
    bool Load(ALCdevice* device)
    {
        using Lookup = ALCvoid* (ALC_APIENTRY *)(ALCdevice*, const ALCchar*);
        auto lookup = reinterpret_cast<Lookup>(alcGetProcAddress(device, "alcGetProcAddress2"));
        if (!lookup) return false;
#define BAOL_LOAD(name) name = reinterpret_cast<decltype(name)>(lookup(device, "al" #name "Direct")); if (!name) return false;
        BAOL_SOURCE_OPS(BAOL_LOAD)
#undef BAOL_LOAD
        return true;
    }
};

class DeviceImpl
{
public:
    static DeviceImpl& Instance();

    bool Init(int device, DWORD freq, DWORD flags, const void* dsguid);
    bool InitWithContext(ALCcontext* context, DWORD flags);
    void Free();

    bool Initialized() const { return _initialized; }
    bool Loopback() const { return _loopback; }
    // Renders `frames` stereo frames of the current mix (loopback device only).
    DWORD RenderMix(void* buffer, DWORD frames);
    bool GetDeviceInfo(DWORD device, BASS_DEVICEINFO* info, std::string* nameStorage, std::string* driverStorage);

    ALCcontext* Context() const { return _context; }
    ALCdevice* AlDevice() const { return _device; }
    std::mutex& AlMutex() { return _alMutex; }
    void MakeCurrent();

    // Global gain applied to every playback channel (BASS_CONFIG_GVOL_STREAM,
    // BASS_SetVolume).
    float StreamGain();
    float MasterGain();

    void ApplyListener();
    void ApplyListenerIfDirty();
    void ApplyListenerLocked();

    ListenerState& Listener() { return _listener; }

    std::atomic<DWORD> _freq{48000};

private:
    friend class AlLock;
    DirectAl _direct{};
    bool _borrowed = false;
    void ConfigureOpenedOutput(int index, DWORD fallbackRate, DWORD flags);
    void FeederLoop();
    void StartFeeder();
    void StopFeeder();
    void StartOutputWatch(std::string initialDefault);
    void StopOutputWatch();
    void ReopenDefaultOutput();
    void ReleaseAlObjects();

    std::atomic<bool> _initialized{false};
    bool _loopback = false;
    ALCdevice* _device = nullptr;
    ALCcontext* _context = nullptr;
    std::mutex _alMutex;

    int _deviceIndex = -1;
    DWORD _initFlags = 0;
    ListenerState _listener;

    std::thread _feeder;
    std::mutex _watchMutex;
    std::condition_variable _watchCv;
    bool _watchStop = false;
    std::thread _watch;
    std::atomic<bool> _reopenPending{false}, _reopenRetry{false};
    DWORD _requestedRate = 0;
    std::atomic<bool> _feederStop{false};
    std::atomic<bool> _devicePaused{false};
    std::atomic<bool> _deviceStopped{false};

    float _masterGain = 1.0f;  // BASS_SetVolume
    std::atomic<float> _streamGain{1.0f};
    std::atomic<bool> _gainDirty{false};

public:
    bool DevicePaused() const { return _devicePaused.load(); }
    bool DeviceStopped() const { return _deviceStopped.load(); }
    void SetDevicePaused(bool paused);
    void SetDeviceStopped(bool stopped);
    float MasterVolume() const { return _masterGain; }
    void SetMasterVolume(float v) { _masterGain = v; }
    void SetStreamGain(float value);
    void NotifyGainChanged();
    DWORD InitFlags() const { return _initFlags; }
    int DeviceIndex() const { return _deviceIndex; }
};

// Makes the device context current on the calling thread and serialises all
// OpenAL calls. Never acquire it while an AL call is in progress.
class AlLock
{
public:
    explicit AlLock(DeviceImpl& device);
    ~AlLock();
#define BAOL_CALL(name) template<class... A> auto name(A... args) const { \
    if (_device._borrowed) return _device._direct.name(_device._context, args...); \
    return al##name(args...); }
    BAOL_SOURCE_OPS(BAOL_CALL)
#undef BAOL_CALL
#undef BAOL_SOURCE_OPS

    AlLock(const AlLock&) = delete;
    AlLock& operator=(const AlLock&) = delete;

private:
    DeviceImpl& _device;
    std::unique_lock<std::mutex> _lock;
};

// ---------------------------------------------------------------------------
// Channel
// ---------------------------------------------------------------------------
class Channel : public std::enable_shared_from_this<Channel>
{
public:
    Channel();
    ~Channel();

    // ---- identity
    DWORD handle = 0;
    DWORD type = BASS_CTYPE_STREAM;
    // Read by the pump thread without the channel lock: published atomically.
    std::atomic<DWORD> flags{0};
    uint32_t freq = 44100;
    uint32_t chans = 2;
    bool isFloat = false;   // external sample format is 32-bit float
    bool isDecode = false;  // BASS_STREAM_DECODE: no OpenAL source
    bool is3D = false;      // BASS_SAMPLE_3D
    bool isRecord = false;
    std::string filename;

    // ---- data path
    std::shared_ptr<Decoder> decoder;
    std::shared_ptr<PushFifo> push;
    // Shared: BASS_ChannelGetLength may wait on the source without holding the
    // channel lock, so the source must be able to outlive its channel member.
    std::shared_ptr<IoSource> io;
    std::mutex decoderMutex;
    bool network = false;  // source is an HTTP(S) stream
    bool usesPump = false; // URL or BASS_ASYNCFILE playback

    // ---- state
    std::recursive_mutex mutex;
    std::condition_variable pumpCv;
    int state = BASS_ACTIVE_STOPPED;
    bool hasPosSyncs = false;

    // ---- attributes / 3D
    float volume = 1.0f;
    float pan = 0.0f;
    float playbackRate = 0.0f;  // 0 = native
    bool noBuffer = false;
    float bufferScale = 1.0f;
    size_t pushLimit = 0;
    DOWNLOADPROC* downloadProc = nullptr;
    void* downloadUser = nullptr;
    // The download pair is read/written without taking `mutex`: a DOWNLOADPROC
    // callback runs on the download thread while GetData may hold `mutex` across
    // a blocking read, so taking `mutex` here would stall the transfer.
    std::mutex downloadMutex;
    std::mutex ioMutex;

    // BASS defaults for a 3D channel: normal 3D processing, attenuation from
    // 1 m to "far away", omnidirectional (0/0 is BASS's "no cone").
    int mode3D = BASS_3DMODE_NORMAL;
    float minDist = 1.0f;
    float maxDist = 1.0e9f;
    int iAngle = 0;
    int oAngle = 0;
    float outVol = 1.0f;
    Vec3 pos3D{}, orient3D{}, vel3D{};
    bool has3DPos = false, has3DOrient = false, has3DVel = false;

    // ---- FX / syncs (guarded by mutex)
    std::vector<std::shared_ptr<Fx>> fxChain;
    std::vector<SyncEntry> syncs;
    // One-shot syncs that already fired and are waiting for dispatch: their
    // registry entries must still be removed if the channel is freed first.
    std::vector<SyncEntry> pendingSyncs;
    int nextFxPriority = 0;

    // ---- slides
    struct Slide
    {
        bool active = false;
        float from = 0.0f;
        float to = 0.0f;
        uint64_t startUs = 0;
        uint64_t durationUs = 0;
        bool logCurve = false;
    };
    std::map<DWORD, Slide> slides;  // attribute id -> slide

    // ---- playback bookkeeping
    ALuint alSource = 0;
    static constexpr size_t kMaxAlBuffers = 8;
    std::array<ALuint, kMaxAlBuffers> alBuffers{}, freeBuffers{};
    size_t ownedBuffers = 0, freeCount = 0;
    std::array<size_t, kMaxAlBuffers> queuedFrames{};
    size_t queueHead = 0;
    size_t queuedBuffers = 0;
    size_t pendingUpload = 0; // processed frames in scratchInt16 awaiting a successful queue
    std::atomic<size_t> chunkFrames{1024};
    size_t targetBuffers = 4;
    uint64_t framesPlayed = 0;
    uint64_t framesFed = 0;
    uint64_t framesConsumed = 0;  // decode channels: frames handed to the caller
    std::atomic<uint64_t> loopStartFrame{UINT64_MAX};
    uint64_t lengthFrames = 0;
    bool lengthKnown = false;
    std::atomic<bool> sourceEnded{false};
    std::atomic<uint64_t> seekGeneration{0};
    bool started = false;
    bool pumpNeedsRewind = false; // drained playback or a failed seek, not decoder read-ahead EOF
    // One buffer per consumer: the feeder, the network pump thread and
    // BASS_ChannelGetData never share a scratch buffer.
    std::vector<float> scratchFloat;
    std::vector<int16_t> scratchInt16;
    std::vector<float> pumpFloat;
    std::vector<float> decodeFloat;
    // Set while a decoder callback is running: a STREAMPROC may call back into
    // BASS, and a nested decode would resize decodeFloat underneath its caller.
    bool decoding = false;
    std::atomic<bool> closing{false};

    // BASS_ChannelLock: an exclusive gate over the channel's processing. Every
    // operation that touches the stream (feeder pass, network pump iteration,
    // decode read) holds a ChannelOp for its duration; a lock section waits for
    // the running ones to finish and blocks new ones until it is released.
    std::mutex gateMutex;
    std::condition_variable gateCv;
    int activeOps = 0;
    bool exclusive = false;
    std::thread::id exclusiveOwner{};
    int lockDepth = 0;
    enum class ClosePhase { Open, Requested, Running, Done };
    ClosePhase phase = ClosePhase::Open; // protected by gateMutex
    std::thread::id closer{};

    // ---- ring buffer (float interleaved)
    std::vector<float> ring;
    size_t ringHead = 0;  // frame index of the first valid frame
    size_t ringCount = 0;  // valid frames
    size_t ringCapacity = 0;  // frames
    std::mutex ringMutex;
    std::condition_variable ringCv;

    // ---- network pump
    std::thread pumpThread;
    std::thread metadataThread;
    std::atomic<bool> pumpStop{false};
    struct NetworkSeek
    {
        uint64_t frame;
        uint64_t generation;
        bool notify;
    };
    // One-slot command mailbox: newer seeks replace older requests. Only the
    // pump touches the decoder for a network playback channel after opening.
    std::optional<NetworkSeek> networkSeek; // guarded by mutex
    std::atomic<bool> networkSeekPending{false}; // pump wait predicate
#ifdef BAOL_TEST_PROBES
    std::atomic<bool> networkSeekInFlight{false};
#endif
    std::mutex networkLengthMutex;
    std::condition_variable networkLengthCv;
    bool networkLengthDone = false; // guarded by networkLengthMutex

    // ---- recording (shared: the capture thread keeps it alive until it exits)
    std::shared_ptr<void> recordState;

    bool isNetwork() const { return network; }

    // -----------------------------------------------------------------
    // Lifecycle
    void ConfigureLatency();
    bool CreateAlSource();
    void DestroyAlObjects();
    void Close(bool deviceFree = false);
    void FinishIfDrained();
private:
    void FinishClose();
    void FlushPlaybackQueue();
    void QueueNetworkSeek(uint64_t frame, bool notify);
    void ServiceNetworkSeek();
    void FinishNetworkLength();
public:

    // -----------------------------------------------------------------
    // Data path (called by the feeder, or by the pump thread)
    size_t RingFree();
    size_t RingAvailable();
    // Copies up to `frames` frames out of the ring; returns frames copied.
    size_t RingTake(float* dst, size_t frames);
    void RingPush(const float* src, size_t frames);
    void RingClear();
    // Pulls data from the decoder/push fifo into the ring. Safe to call from
    // the pump thread and from the feeder.
    void PumpSource(bool fromPumpThread);

    // Starts the dedicated pump thread used by network channels.
    void StartPump();
    void PumpLoop();
    void ResolveNetworkLength();

    // -----------------------------------------------------------------
    // Playback control
    bool Play(bool restart);
    bool Pause();
    bool Stop();
    bool Start();
    int IsActive();
    void ServiceAudio(bool background = false);
    void ApplySlides(uint64_t nowUs);
    void ApplyFx(float* frames, size_t frameCount);
    void ApplyAlState();

    // -----------------------------------------------------------------
    // Queries
    uint64_t LengthBytes();
    // Resolves the length from the decoder metadata under the channel lock.
    bool TryResolveLength();
    uint64_t PositionBytes();
    bool SetPositionBytes(uint64_t bytes, bool flush);
    uint64_t TotalFramesDecoded() const { return framesConsumed; }
    size_t BytesPerFrame() const { return (isFloat ? 4u : 2u) * chans; }
    size_t BytesPerSample() const { return isFloat ? 4u : 2u; }
    size_t BufferedFrames();
    DWORD GetData(void* buffer, DWORD length);
    QWORD FilePosition(DWORD mode);

    void FireSync(DWORD baseType, DWORD data = 0, bool immediate = false, bool autoClose = false);
    void CheckPosSyncs();
};

// Marks one operation in flight on a channel. BASS_ChannelFree waits for these to
// finish; a free requested from inside one is deferred to the outermost frame.
class ChannelOp
{
public:
    static bool Holds(Channel* ch)
    {
        for (auto p = top; p; p = p->previous)
            if (&p->_channel == ch) return true;
        return false;
    }
    static bool Active() { return top != nullptr; }
    enum class Admission { Wait, Try };
    explicit ChannelOp(Channel& ch, Admission admission = Admission::Wait) : _channel(ch)
    {
        std::unique_lock lock(ch.gateMutex);
        auto ready = [&] { return ch.closing || !ch.exclusive ||
                    ch.exclusiveOwner == std::this_thread::get_id(); };
        if (admission == Admission::Try && !ready()) return;
        ch.gateCv.wait(lock, ready);
        if (ch.closing) return;
        ++ch.activeOps;
        previous = top;
        top = this;
        admitted = true;
    }
    explicit operator bool() const { return admitted; }
    ~ChannelOp()
    {
        if (!admitted) return;
        top = previous;
        bool finish;
        {
            std::lock_guard lock(_channel.gateMutex);
            finish = --_channel.activeOps == 0 && _channel.closing;
        }
        _channel.gateCv.notify_all();
        if (finish) _channel.FinishIfDrained();
    }
    ChannelOp(const ChannelOp&) = delete;
    ChannelOp& operator=(const ChannelOp&) = delete;

private:
    Channel& _channel;
    inline static thread_local ChannelOp* top = nullptr;
    ChannelOp* previous = nullptr;
    bool admitted = false;
};

using ChannelPtr = std::shared_ptr<Channel>;


// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------
class Registry
{
    mutable std::mutex _mutex;
    std::unordered_map<DWORD, ChannelPtr> _channels;
    std::unordered_map<DWORD, std::shared_ptr<Fx>> _fx;
    std::unordered_map<DWORD, std::shared_ptr<SyncEntry>> _syncs;
    bool _playbackOpen = false;
    uint32_t _nextChannel = kFirstChannelHandle;
    uint32_t _nextFx = kFirstFxHandle;
    uint32_t _nextSync = kFirstSyncHandle;

public:
    static Registry& Instance();

    DWORD ReserveChannelHandle();
    DWORD Add(ChannelPtr channel);
    bool Attach(DWORD handle, ChannelPtr channel);
    ChannelPtr Find(DWORD handle) const;
    ChannelPtr Remove(DWORD handle);
    std::vector<ChannelPtr> Snapshot() const;
    void OpenPlayback();
    std::vector<ChannelPtr> ClosePlayback();
    void SnapshotInto(std::vector<ChannelPtr>& out) const;

    DWORD AddFx(std::shared_ptr<Fx> fx);
    std::shared_ptr<Fx> FindFx(DWORD handle) const;
    std::shared_ptr<Fx> RemoveFx(DWORD handle);

    DWORD AddSync(std::shared_ptr<SyncEntry> sync);
    std::shared_ptr<SyncEntry> FindSync(DWORD handle) const;
    std::shared_ptr<SyncEntry> RemoveSync(DWORD handle);

    // Value of BASS_CONFIG_HANDLES.
    DWORD Handles();
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
uint32_t AlFormatFor(uint32_t chans);
// Converts float frames into the AL buffer format, downmixing when OpenAL has
// no matching layout for `chans`.
size_t ConvertToAl(const float* src, size_t frames, uint32_t chans, std::vector<int16_t>& out);
// Mono -> stereo duplication. OpenAL's pan law makes a centred *mono* source
// 4.5 dB quieter than a hard-panned one, while BASS plays a mono stream at full
// level in both channels; non-3D channels therefore feed stereo buffers.
size_t ConvertMonoToStereoAl(const float* src, size_t frames, std::vector<int16_t>& out);

uint64_t NowMicros();

// float -> 16-bit PCM, exactly as BASS does it (round to nearest with the
// 32768 scale). Verified against the reference implementation: a decoded WAV is
// bit-identical after this conversion.
inline int16_t ToPcm16(float sample)
{
    const float scaled = sample * 32768.0f;
    if (scaled >= 32767.0f)
    {
        return 32767;
    }
    if (scaled <= -32768.0f)
    {
        return -32768;
    }
    return static_cast<int16_t>(lrintf(scaled));
}
std::unique_ptr<Channel> MakePlaybackChannel(const char* errorContext);

// Recording
bool RecordInit(int device);
bool RecordChannelPlay(Channel* channel);
bool RecordChannelPause(Channel* channel);
bool RecordChannelStop(Channel* channel);
int RecordChannelActive(Channel* channel);
void RecordFree();
bool RecordGetDeviceInfo(DWORD device, BASS_DEVICEINFO* info, std::string* nameStorage);
bool RecordStart(Channel* channel, DWORD freq, DWORD chans, DWORD flags, RECORDPROC* proc, void* user);
void RecordStop(Channel* channel);
bool RecordDeviceSelected(DWORD* device);

}  // namespace baol::impl
