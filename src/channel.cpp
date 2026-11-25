// BAOL (BASS Audio Open Library) - channel: decoding, buffering, OpenAL feeding, attributes, 3D, syncs.
#include <AL/alext.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "internal.hpp"

namespace baol::impl
{

namespace
{

void BassToAl3(const Vec3& v, float out[3])
{
    ToAl(v, out);
}
}  // namespace

Channel::Channel() : mutex(), ringMutex() {}

Channel::~Channel()
{
    Close();
}

// ---------------------------------------------------------------------------
// Teardown
// ---------------------------------------------------------------------------
void Channel::Close(bool deviceFree)
{
    std::unique_lock gate(gateMutex);
    if (phase == ClosePhase::Done) return;
    const auto self = std::this_thread::get_id();
    if (deviceFree && exclusiveOwner == self)
    {
        // Device destruction invalidates all of its handles, including locks
        // held by the thread destroying it.
        exclusive = false;
        exclusiveOwner = {};
        lockDepth = 0;
    }
    bool worker;
    {
        std::lock_guard lock(ioMutex);
        worker = io && io->OnWorker();
        if (phase == ClosePhase::Open)
        {
            closing = true;
            phase = ClosePhase::Requested;
            pumpStop = true;
            if (io) io->Abort();
            ringCv.notify_all();
            pumpCv.notify_all();
            gateCv.notify_all();
            FinishNetworkLength();
        }
    }
    if (ChannelOp::Holds(this) || exclusiveOwner == self || closer == self) return;
    if (worker && (phase == ClosePhase::Running || exclusive || activeOps)) return;
    gate.unlock();
    FinishIfDrained();
    if (!worker)
    {
        gate.lock();
        gateCv.wait(gate, [this] { return phase == ClosePhase::Done; });
    }
}

void Channel::FinishIfDrained()
{
    {
        std::lock_guard gate(gateMutex);
        if (phase != ClosePhase::Requested || exclusive || activeOps) return;
        phase = ClosePhase::Running;
        closer = std::this_thread::get_id();
    }
    FinishClose();
}

void Channel::FinishClose()
{
    std::shared_ptr<IoSource> source;
    {
        std::lock_guard lock(ioMutex);
        source = io;
    }
    if (source) source->Shutdown();

    if (isRecord)
    {
        // Only now that no other operation can hold a reference to the record
        // state: RecordStop resets the shared_ptr that RecordChannelPlay copies.
        RecordStop(this);
    }

    const bool selfPump = pumpThread.joinable() &&
                          pumpThread.get_id() == std::this_thread::get_id();
    if (selfPump)
    {
        pumpThread.detach();
    }
    else if (pumpThread.joinable())
    {
        pumpThread.join();
    }
    if (metadataThread.joinable())
    {
        metadataThread.join();
    }
    {
        auto& device = DeviceImpl::Instance();
        std::lock_guard<decltype(mutex)> lock(mutex);
        if (device.Initialized())
        {
            DestroyAlObjects();
        }
        else
        {
            alSource = 0;
            ownedBuffers = freeCount = queueHead = 0;
            queuedBuffers = pendingUpload = 0;
        }
        for (const auto& sync : syncs)
        {
            Registry::Instance().RemoveSync(sync.handle);
        }
        for (const auto& sync : pendingSyncs)
        {
            Registry::Instance().RemoveSync(sync.handle);
        }
        for (const auto& fx : fxChain) Registry::Instance().RemoveFx(fx->handle);
        fxChain.clear();
        syncs.clear();
        pendingSyncs.clear();

        decoder.reset();
        {
            std::lock_guard<std::mutex> lock(ioMutex);
            io.reset();
        }
        push.reset();
    }
    source.reset(); // FILECLOSEPROC must finish before completion is published.

    // The handle disappears only when the teardown is complete, which is what lets
    // a lock owner keep resolving the channel until it unlocks.
    if (handle != 0)
    {
        Registry::Instance().Remove(handle);
    }
    {
        std::lock_guard gate(gateMutex);
        phase = ClosePhase::Done;
    }
    gateCv.notify_all();
}

bool Channel::CreateAlSource()
{
    auto& device = DeviceImpl::Instance();
    if (!device.Initialized())
    {
        return Fail(BASS_ERROR_INIT);
    }

    ConfigureLatency();

    {
        AlLock alLock(device);
        alLock.GetError();
        alLock.GenSources(1, &alSource);
        if (alSource == 0 || alLock.GetError() != AL_NO_ERROR)
        {
            alSource = 0;
            return Fail(BASS_ERROR_MEM);
        }

        alBuffers.fill(0);
        alLock.GenBuffers(static_cast<ALsizei>(alBuffers.size()), alBuffers.data());
        if (alLock.GetError() != AL_NO_ERROR)
        {
            alLock.DeleteSources(1, &alSource);
            alSource = 0;
            return Fail(BASS_ERROR_MEM);
        }
        ownedBuffers = alBuffers.size();

        alLock.Sourcei(alSource, AL_SOURCE_RELATIVE, AL_TRUE);
        alLock.Sourcef(alSource, AL_ROLLOFF_FACTOR, 0.0f);
        alLock.GetError();
        freeBuffers = alBuffers;
        freeCount = ownedBuffers;
        queueHead = 0;
        queuedBuffers = pendingUpload = 0;
    }

    for (ALuint buffer : alBuffers)
    {
        if (buffer == 0)
        {
            DestroyAlObjects();
            return Fail(BASS_ERROR_MEM);
        }
    }

    ApplyAlState();
    return true;
}

void Channel::DestroyAlObjects()
{
    auto& device = DeviceImpl::Instance();
    if (!device.Initialized())
    {
        alSource = 0;
        ownedBuffers = freeCount = queueHead = 0;
        queuedBuffers = pendingUpload = 0;
        return;
    }
    AlLock alLock(device);
    if (alSource != 0)
    {
        // Only deleting the source is safe here: alSourceUnqueueBuffers may only
        // be called for buffers the mixer has already processed, and after
        // alSourceStop there can still be unprocessed ones - OpenAL-Soft's mixer
        // would read the queue entry while this thread frees it. Deleting the
        // source drops its whole queue atomically from the mixer's point of view.
        alLock.SourceStop(alSource);
        alLock.DeleteSources(1, &alSource);
        alSource = 0;
    }
    if (ownedBuffers)
    {
        alLock.DeleteBuffers(static_cast<ALsizei>(ownedBuffers), alBuffers.data());
        ownedBuffers = 0;
    }
    alLock.GetError();
    freeCount = queueHead = 0;
    queuedBuffers = pendingUpload = 0;
}

// ---------------------------------------------------------------------------
// Latency configuration
// ---------------------------------------------------------------------------
void Channel::ConfigureLatency()
{
    const uint32_t rate = std::max(freq, 1000u);
    // The mixer consumes a whole device period before the feeder can refill.
    // Two 5 ms buffers for a low-latency push stream starve a 20 ms mixer
    // period even when the FIFO is full, inserting periodic holes into voice.
    // Keep two full chunks behind the partially consumed head: a 1024-frame
    // mix at 48 kHz can span more than one 20 ms chunk.
    const bool lowLatencyPush = noBuffer && push;
    const size_t normalChunk = std::max<size_t>(256, rate / 50); // ~20 ms
    const size_t chunk = noBuffer && !lowLatencyPush ? std::max<size_t>(64, rate / 200) : normalChunk;
    double scale = std::clamp(static_cast<double>(bufferScale), 0.1, 4.0);
    size_t buffers = lowLatencyPush ? 3 : (noBuffer ? 2 : 4);
    buffers = static_cast<size_t>(std::lround(static_cast<double>(buffers) * scale));
    buffers = std::clamp<size_t>(buffers, lowLatencyPush ? 3 : 2, kMaxAlBuffers);

    const size_t ringFrames = chunk * (buffers + 2);
    if (chunkFrames.load() == chunk && targetBuffers == buffers && ringCapacity == ringFrames &&
        !scratchFloat.empty())
    {
        return;  // nothing changed: keep the buffered audio
    }

    chunkFrames.store(chunk);
    targetBuffers = buffers;
    {
        std::lock_guard lock(ringMutex);
        if (ringCapacity != ringFrames)
        {
            ringCapacity = ringFrames;
            ring.assign(ringFrames * chans, 0.0f);
            ringHead = 0;
            ringCount = 0;
        }
        pumpCv.notify_all();
    }
    scratchFloat.resize(chunk * chans);
    // Never resized afterwards: the pump thread reads into it without holding
    // the channel lock, so it has to be sized for the largest possible chunk.
    if (pumpFloat.empty())
    {
        pumpFloat.assign(normalChunk * chans, 0.0f);
    }
}

// ---------------------------------------------------------------------------
// Ring buffer
// ---------------------------------------------------------------------------
size_t Channel::RingFree()
{
    std::lock_guard lock(ringMutex);
    return ringCapacity - ringCount;
}

size_t Channel::RingAvailable()
{
#ifdef BAOL_TEST_PROBES
    ++ringQueries;
#endif
    std::lock_guard lock(ringMutex);
    return ringCount;
}

size_t Channel::RingTake(float* dst, size_t frames)
{
    std::lock_guard lock(ringMutex);
    const size_t n = std::min(frames, ringCount);
    if (n == 0)
    {
        return 0;
    }
    const size_t firstChunk = std::min(n, ringCapacity - ringHead);
    std::memcpy(dst, ring.data() + ringHead * chans, firstChunk * chans * sizeof(float));
    if (n > firstChunk)
    {
        std::memcpy(dst + firstChunk * chans, ring.data(), (n - firstChunk) * chans * sizeof(float));
    }
    ringHead = (ringHead + n) % ringCapacity;
    ringCount -= n;
    if (usesPump && ringCapacity - ringCount >= chunkFrames.load()) pumpCv.notify_one();
    return n;
}

void Channel::RingPush(const float* src, size_t frames)
{
    if (frames == 0)
    {
        return;
    }
    {
        std::lock_guard lock(ringMutex);
        const size_t toWrite = std::min(frames, ringCapacity - ringCount);
        const size_t tail = (ringHead + ringCount) % ringCapacity;
        const size_t firstChunk = std::min(toWrite, ringCapacity - tail);
        std::memcpy(ring.data() + tail * chans, src, firstChunk * chans * sizeof(float));
        if (toWrite > firstChunk)
        {
            std::memcpy(ring.data(), src + firstChunk * chans, (toWrite - firstChunk) * chans * sizeof(float));
        }
        ringCount += toWrite;
        const bool nowFull = (ringCapacity - ringCount) < chunkFrames;
        if (!nowFull)
        {
            pumpCv.notify_one();
        }
    }
}

void Channel::RingClear()
{
    std::lock_guard lock(ringMutex);
    ringHead = 0;
    ringCount = 0;
    pumpCv.notify_all();
}

// ---------------------------------------------------------------------------
// Source pumping
// ---------------------------------------------------------------------------
namespace
{
class ReadGeneration
{
public:
    ReadGeneration(IoSource* source, const std::atomic<uint64_t>& generation, uint64_t expected) : _source(source)
    {
        if (_source)
            _source->SetReadGeneration(&generation, expected);
    }

    ~ReadGeneration()
    {
        if (_source)
            _source->SetReadGeneration(nullptr);
    }

private:
    IoSource* _source;
};
}

void Channel::PumpSource(bool fromPumpThread)
{
    ChannelOp op(*this);
    if (!op) return;
    (void)fromPumpThread;
    if (isDecode || isRecord)
    {
        return;
    }

    for (int iteration = 0; iteration < 4; ++iteration)
    {
        const size_t chunk = chunkFrames.load();
        if (RingFree() < chunk)
        {
            return;
        }

        // The pump thread never shares a scratch buffer with the feeder.
        const size_t pumpChunk = std::min(chunk, pumpFloat.size() / std::max<size_t>(chans, 1));
        if (pumpChunk == 0)
        {
            return;
        }

        // Shared copies: a user callback inside Decoder::Read may free the
        // channel, and the local copies keep the objects alive until this call
        // is done with them.
        std::shared_ptr<Decoder> localDecoder;
        std::shared_ptr<PushFifo> localPush;
        uint64_t generation;
        {
            std::lock_guard<decltype(mutex)> lock(mutex);
            if (networkSeek)
            {
                return;
            }
            localDecoder = decoder;
            localPush = push;
            generation = seekGeneration.load();
        }

        size_t got = 0;
        if (localPush)
        {
            got = localPush->TakeFloat(pumpFloat.data(), pumpChunk, chans, isFloat);
            if (got == 0)
            {
                return;
            }
        }
        else if (localDecoder)
        {
            {
                std::lock_guard lock(decoderMutex);
                const ReadGeneration reader(network ? io.get() : nullptr, seekGeneration, generation);
                got = localDecoder->Read(pumpFloat.data(), pumpChunk);
                if (got == 0 && localDecoder->Ended() && seekGeneration.load() == generation)
                {
                    const uint64_t loopStart = loopStartFrame.load();
                    const uint64_t target = loopStart == UINT64_MAX ? 0 : loopStart;
                    if ((flags.load() & BASS_SAMPLE_LOOP) != 0 && localDecoder->SeekFrame(target))
                    {
                        got = localDecoder->Read(pumpFloat.data(), pumpChunk);
                    }
                }
            }
        }
        else
        {
            return;
        }

        // Publish PCM/EOF atomically with respect to network seek admission.
        // For local sources, the feeder already holds the channel mutex.
        std::unique_lock<decltype(mutex)> publish(mutex, std::defer_lock);
        if (usesPump)
        {
            publish.lock();
        }
        if (seekGeneration.load() != generation)
        {
            return;
        }
        if (got == 0)
        {
            if (!sourceEnded.exchange(true))
            {
                std::lock_guard lock(ringMutex);
                ringCv.notify_all();
            }
            return;
        }

        RingPush(pumpFloat.data(), got);
        if (got < pumpChunk)
        {
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Attributes and slides
// ---------------------------------------------------------------------------
void Channel::ApplySlides(uint64_t nowUs)
{
    std::vector<DWORD> finished;
    for (auto& [attrib, slide] : slides)
    {
        if (!slide.active)
        {
            continue;
        }
        float t = 1.0f;
        if (slide.durationUs > 0)
        {
            const uint64_t elapsed = nowUs > slide.startUs ? nowUs - slide.startUs : 0;
            t = static_cast<float>(std::min<double>(1.0, static_cast<double>(elapsed) /
                                                            static_cast<double>(slide.durationUs)));
        }
        float value = slide.from + (slide.to - slide.from) * t;
        if (slide.logCurve && slide.from > 0.0f && slide.to > 0.0f)
        {
            value = slide.from * std::pow(slide.to / slide.from, t);
        }
        if (attrib == BASS_ATTRIB_VOL)
        {
            volume = value;
        }
        else if (attrib == BASS_ATTRIB_PAN)
        {
            pan = value;
        }
        if (t >= 1.0f)
        {
            finished.push_back(attrib);
        }
    }

    if (!finished.empty())
    {
        ApplyAlState();
        for (DWORD attrib : finished)
        {
            slides.erase(attrib);
            FireSync(BASS_SYNC_SLIDE, attrib);
        }
    }
    else if (!slides.empty())
    {
        ApplyAlState();
    }
}

void Channel::ApplyAlState()
{
    auto& device = DeviceImpl::Instance();
    if (!device.Initialized())
    {
        return;
    }

    const float gain = std::max(0.0f, volume) * device.StreamGain() * device.MasterVolume();
    {
        AlLock alLock(device);
        if (alSource == 0)
        {
            return;
        }
        alLock.Sourcef(alSource, AL_GAIN, gain);
        if (playbackRate > 0.0f && freq > 0)
        {
            // BASS_ATTRIB_FREQ: resampling playback rate (pitch) adjustment.
            alLock.Sourcef(alSource, AL_PITCH, std::clamp(playbackRate / static_cast<float>(freq), 0.1f, 8.0f));
        }
        else
        {
            alLock.Sourcef(alSource, AL_PITCH, 1.0f);
        }

        if (is3D && mode3D != BASS_3DMODE_OFF)
        {
            float pos[3];
            float dir[3];
            float vel[3];
            BassToAl3(pos3D, pos);
            BassToAl3(orient3D, dir);
            BassToAl3(vel3D, vel);

            alLock.Sourcei(alSource, AL_SOURCE_RELATIVE, mode3D == BASS_3DMODE_RELATIVE ? AL_TRUE : AL_FALSE);
            alLock.Source3f(alSource, AL_POSITION, pos[0], pos[1], pos[2]);
            if (has3DOrient)
            {
                alLock.Source3f(alSource, AL_DIRECTION, dir[0], dir[1], dir[2]);
            }
            if (has3DVel)
            {
                alLock.Source3f(alSource, AL_VELOCITY, vel[0], vel[1], vel[2]);
            }

            const auto& listener = device.Listener();
            if (maxDist > 0.0f)
            {
                alLock.Sourcef(alSource, AL_MAX_DISTANCE, maxDist * listener.distFactor);
            }
            if (minDist > 0.0f)
            {
                alLock.Sourcef(alSource, AL_REFERENCE_DISTANCE, minDist * listener.distFactor);
            }
            alLock.Sourcef(alSource, AL_ROLLOFF_FACTOR, std::max(0.0f, listener.rolloffFactor));
            // BASS: iangle/oangle == 0 means "no projection cone" (the source is
            // heard equally from every direction, outvol is not applied). OpenAL
            // would instead treat a 0/0 cone as "outside the cone everywhere",
            // so both angles are widened to 360 in that case.
            const bool hasCone = iAngle > 0 || oAngle > 0;
            alLock.Sourcef(alSource, AL_CONE_INNER_ANGLE, hasCone ? static_cast<float>(std::clamp(iAngle, 0, 360)) : 360.0f);
            alLock.Sourcef(alSource, AL_CONE_OUTER_ANGLE, hasCone ? static_cast<float>(std::clamp(oAngle, 0, 360)) : 360.0f);
            alLock.Sourcef(alSource, AL_CONE_OUTER_GAIN, hasCone ? std::clamp(outVol, 0.0f, 1.0f) : 1.0f);
        }
        else
        {
            // 2D channel: pan through a source-relative position, with no
            // distance attenuation. pan = -1 is hard left, +1 hard right.
            alLock.Sourcei(alSource, AL_SOURCE_RELATIVE, AL_TRUE);
            alLock.Source3f(alSource, AL_POSITION, std::clamp(pan, -1.0f, 1.0f) * 2.0f, 0.0f, -1.0f);
            alLock.Source3f(alSource, AL_VELOCITY, 0.0f, 0.0f, 0.0f);
            alLock.Sourcef(alSource, AL_ROLLOFF_FACTOR, 0.0f);
        }
        alLock.GetError();
    }
}

void Channel::ApplyFx(float* frames, size_t frameCount)
{
    if (frameCount == 0)
    {
        return;
    }
    // The chain is sorted by priority (lowest first), like BASS.
    for (auto& fx : fxChain)
    {
        fx->Process(frames, frameCount, chans, freq);
    }
}

// ---------------------------------------------------------------------------
// Playback control
// ---------------------------------------------------------------------------
bool Channel::Play(bool restart)
{
    // Admission before the channel mutex: ServiceAudio is gated, and taking the
    // mutex first could invert the gate/mutex order against a channel lock owner.
    ChannelOp op(*this);
    if (!op) return Fail(BASS_ERROR_HANDLE);
    auto& device = DeviceImpl::Instance();
    if (!device.Initialized())
    {
        return Fail(BASS_ERROR_INIT);
    }
    if (isRecord)
    {
        return RecordChannelPlay(this);
    }
    if (isDecode)
    {
        return Fail(BASS_ERROR_NOTAVAIL);
    }

    std::lock_guard<decltype(mutex)> lock(mutex);

    if (closing)
    {
        return Fail(BASS_ERROR_HANDLE);
    }

    if (restart)
    {
        if (!SetPositionBytes(0, true))
        {
            return false;
        }
    }

    // The OpenAL source/buffer pool is allocated exactly once per channel: a
    // repeated Play must not drop queued audio or leak AL objects.
    if (alSource == 0 && !CreateAlSource())
    {
        return false;
    }

    if (state == BASS_ACTIVE_PLAYING)
    {
        return true;
    }
    if (state == BASS_ACTIVE_PAUSED || state == BASS_ACTIVE_STALLED)
    {
        state = networkSeek ? BASS_ACTIVE_STALLED : BASS_ACTIVE_PLAYING;
        if (!networkSeek && !device.DevicePaused() && !device.DeviceStopped())
        {
            AlLock alLock(device);
            alLock.SourcePlay(alSource);
        }
        return true;
    }

    // A pumped decoder can read all the way to EOF before the channel plays
    // its first sample. Only rewind once playback itself has ended.
    if (!networkSeek && (usesPump ? pumpNeedsRewind : (sourceEnded && !(flags & BASS_SAMPLE_LOOP))))
    {
        if (!SetPositionBytes(0, true))
        {
            return false;
        }
    }

    state = BASS_ACTIVE_PLAYING;
    started = true;
    ServiceAudio();
    return true;
}

bool Channel::Pause()
{
    ChannelOp op(*this);
    if (!op) return Fail(BASS_ERROR_HANDLE);
    if (isRecord)
    {
        return RecordChannelPause(this);
    }
    auto& device = DeviceImpl::Instance();
    if (!device.Initialized())
    {
        return Fail(BASS_ERROR_INIT);
    }
    std::lock_guard<decltype(mutex)> lock(mutex);
    if (state == BASS_ACTIVE_STOPPED)
    {
        return Fail(BASS_ERROR_NOPLAY);
    }
    if (alSource != 0)
    {
        AlLock alLock(device);
        alLock.SourcePause(alSource);
    }
    state = BASS_ACTIVE_PAUSED;
    return true;
}

void Channel::FlushPlaybackQueue()
{
    if (alSource != 0)
    {
        AlLock alLock(DeviceImpl::Instance());
        alLock.SourceStop(alSource);
        ALint queued = 0;
        alLock.GetSourcei(alSource, AL_BUFFERS_QUEUED, &queued);
        while (queued-- > 0)
        {
            ALuint buffer = 0;
            alLock.SourceUnqueueBuffers(alSource, 1, &buffer);
        }
    }
    freeBuffers = alBuffers;
    freeCount = ownedBuffers;
    queueHead = 0;
    queuedBuffers = pendingUpload = 0;
    RingClear();
}

bool Channel::Stop()
{
    ChannelOp op(*this);
    if (!op) return Fail(BASS_ERROR_HANDLE);
    if (isRecord)
    {
        return RecordChannelStop(this);
    }
    if (!DeviceImpl::Instance().Initialized())
    {
        return Fail(BASS_ERROR_INIT);
    }
    std::lock_guard<decltype(mutex)> lock(mutex);
    FlushPlaybackQueue();
    state = BASS_ACTIVE_STOPPED;
    framesPlayed = 0;
    if (usesPump)
    {
        QueueNetworkSeek(0, false);
        return true;
    }
    seekGeneration.fetch_add(1);
    if (decoder)
    {
        auto localDecoder = decoder;
        std::lock_guard lock(decoderMutex);
        localDecoder->SeekFrame(0);
        sourceEnded = false;
    }
    else if (push)
    {
        push->Clear();
        sourceEnded = false;
    }
    return true;
}

bool Channel::Start()
{
    return Play(false);
}

int Channel::IsActive()
{
    if (isRecord)
    {
        return RecordChannelActive(this);
    }
    std::lock_guard<decltype(mutex)> lock(mutex);
    if (state == BASS_ACTIVE_STOPPED)
    {
        return BASS_ACTIVE_STOPPED;
    }
    auto& device = DeviceImpl::Instance();
    if (device.DeviceStopped() || device.DevicePaused())
    {
        return BASS_ACTIVE_PAUSED_DEVICE;
    }
    return state;
}

// ---------------------------------------------------------------------------
// Feeder side
// ---------------------------------------------------------------------------
void Channel::ServiceAudio(bool background)
{
    if (isDecode || isRecord)
    {
        return;
    }
    ChannelOp op(*this, background ? ChannelOp::Admission::Try : ChannelOp::Admission::Wait);
    if (!op) return;
    auto& device = DeviceImpl::Instance();
    if (!device.Initialized())
    {
        return;
    }

    std::lock_guard<decltype(mutex)> lock(mutex);

    if (alSource == 0)
    {
        return;
    }

    if (state != BASS_ACTIVE_PLAYING && state != BASS_ACTIVE_STALLED)
    {
        return;
    }

    // A channel can be played from any thread while the device is suspended
    // (a client may initialise audio while the app is in the background): keep
    // the logical state, but do not touch the OpenAL source until BASS_Start.
    if (device.DevicePaused() || device.DeviceStopped())
    {
        return;
    }

    ApplySlides(NowMicros());

    if (networkSeek)
    {
        state = BASS_ACTIVE_STALLED;
        return;
    }

    // 1. Reclaim processed buffers.
    {
        AlLock alLock(device);
        ALint processed = 0;
        alLock.GetSourcei(alSource, AL_BUFFERS_PROCESSED, &processed);
        while (processed-- > 0)
        {
            ALuint buffer = 0;
            alLock.SourceUnqueueBuffers(alSource, 1, &buffer);
            if (buffer == 0) break;
            if (freeCount < ownedBuffers)
            {
                freeBuffers[freeCount++] = buffer;
            }
            if (queuedBuffers > 0)
            {
                framesPlayed += queuedFrames[queueHead];
                queueHead = (queueHead + 1) % kMaxAlBuffers;
                --queuedBuffers;
            }
        }
    }

    // 2. Top up the software ring from local sources (including push streams);
    //    URL and asynchronous file channels do their I/O on a separate pump.
    if (!usesPump)
    {
        PumpSource(false);
    }

    // 3. Queue new buffers.
    bool queued = false;
    const size_t chunk = chunkFrames.load();
    while (queuedBuffers < targetBuffers && freeCount)
    {
        // A centred mono source loses 4.5 dB to OpenAL's pan law, while BASS
        // plays a mono stream at full level in both channels. Non-3D channels are
        // therefore duplicated to stereo (3D ones must stay mono for OpenAL to
        // spatialise them).
        const bool duplicateMono = chans == 1 && !is3D;
        const ALenum format = duplicateMono || !AlFormatFor(chans) ? AL_FORMAT_STEREO16 : AlFormatFor(chans);
        if (!pendingUpload)
        {
            pendingUpload = RingTake(scratchFloat.data(), chunk);
            if (!pendingUpload) break;
            ApplyFx(scratchFloat.data(), pendingUpload);
            if (duplicateMono) ConvertMonoToStereoAl(scratchFloat.data(), pendingUpload, scratchInt16);
            else ConvertToAl(scratchFloat.data(), pendingUpload, chans, scratchInt16);
        }

        const ALuint buffer = freeBuffers[freeCount - 1];
        bool ok = false;
        {
            AlLock alLock(device);
            alLock.GetError(); // isolate upload/queue from prior host calls
            alLock.BufferData(buffer, format, scratchInt16.data(),
                         static_cast<ALsizei>(scratchInt16.size() * sizeof(int16_t)),
                         static_cast<ALsizei>(freq));
            if (alLock.GetError() == AL_NO_ERROR)
            {
                alLock.SourceQueueBuffers(alSource, 1, &buffer);
                ok = alLock.GetError() == AL_NO_ERROR;
            }
        }
        if (!ok)
        {
            break;
        }
        --freeCount;
        queuedFrames[(queueHead + queuedBuffers) % kMaxAlBuffers] = pendingUpload;
        framesFed += pendingUpload;
        pendingUpload = 0;
        ++queuedBuffers;
        queued = true;
    }

    // 4. Start / stall / end transitions.
    if (state == BASS_ACTIVE_STALLED && (queued || queuedBuffers > 0))
    {
        state = BASS_ACTIVE_PLAYING;
    }
    else if (state == BASS_ACTIVE_PLAYING && queuedBuffers == 0 && RingAvailable() == 0 && !sourceEnded)
    {
        state = BASS_ACTIVE_STALLED;
    }

    if (state == BASS_ACTIVE_PLAYING && queuedBuffers > 0)
    {
        // Any transition into PLAYING (fresh Play, resume, data after a stall)
        // must make sure the OpenAL source is actually running.
        AlLock alLock(device);
        ALint alState = AL_STOPPED;
        alLock.GetSourcei(alSource, AL_SOURCE_STATE, &alState);
        if (alState != AL_PLAYING)
        {
            alLock.SourcePlay(alSource);
        }
    }

    if (sourceEnded && RingAvailable() == 0 && queuedBuffers == 0 && !pendingUpload)
    {
        {
            AlLock alLock(device);
            alLock.SourceStop(alSource);
        }
        state = BASS_ACTIVE_STOPPED;
        pumpNeedsRewind = usesPump;
        if (lengthKnown)
        {
            framesPlayed = lengthFrames;
        }
        FireSync(BASS_SYNC_END, 0, false, (flags & BASS_STREAM_AUTOFREE) != 0);
    }
    else if (state == BASS_ACTIVE_PLAYING && hasPosSyncs)
    {
        CheckPosSyncs();
    }
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------
size_t Channel::BufferedFrames()
{
    // The channel lock is held while the ring is sampled: otherwise the feeder
    // could move frames from the ring into the AL queue between both reads and
    // a caller bounding its latency would see neither of them.
    std::lock_guard<decltype(mutex)> lock(mutex);
    size_t total = pendingUpload;
    for (size_t i = 0; i < queuedBuffers; ++i)
    {
        total += queuedFrames[(queueHead + i) % kMaxAlBuffers];
    }
    std::lock_guard ringLock(ringMutex);
    return total + ringCount;
}

bool Channel::TryResolveLength()
{
    std::lock_guard<decltype(mutex)> channelLock(mutex);
    if (lengthKnown)
    {
        return true;
    }
    auto localDecoder = decoder;
    if (!localDecoder)
    {
        return false;
    }
    std::lock_guard lock(decoderMutex);
    if (localDecoder->LengthFrames() < 0)
    {
        localDecoder->ProbeLength();
    }
    const int64_t frames = localDecoder->LengthFrames();
    if (frames <= 0)
    {
        return false;
    }
    lengthFrames = static_cast<uint64_t>(frames);
    lengthKnown = true;
    return true;
}

void Channel::FinishNetworkLength()
{
    {
        std::lock_guard lock(networkLengthMutex);
        networkLengthDone = true;
    }
    networkLengthCv.notify_all();
}

void Channel::ResolveNetworkLength()
{
    // Close aborts the source and joins this worker before changing io.
    // Wait without a ChannelOp: close must be able to reach the join.
    try
    {
        while (!closing && !io->WaitForEnd(1000))
        {
        }
        if (!closing)
        {
            // Use a second decoder over completed data: a long scan must not
            // stop the live pump or move its cursor.
            auto view = io->CompletedView(closing);
            int error;
            if (auto probe = CreateDecoder(std::move(view), &error, chans, freq, true))
            {
                auto frames = probe->LengthFrames();
                if (frames <= 0 && probe->ProbeLength())
                {
                    frames = probe->LengthFrames();
                }
                if (frames > 0)
                {
                    std::lock_guard<decltype(mutex)> lock(mutex);
                    lengthFrames = static_cast<uint64_t>(frames);
                    lengthKnown = true;
                }
            }
        }
    }
    catch (...)
    {
        // Metadata is optional; leave the duration unknown on failure.
    }
    FinishNetworkLength();
}

uint64_t Channel::LengthBytes()
{
    ChannelOp op(*this);
    if (!op) return static_cast<QWORD>(-1);
    if (isRecord)
    {
        return static_cast<uint64_t>(-1);
    }
    if (usesPump)
    {
        const DWORD wait = Config().Get(BASS_CONFIG_BAOL_LENGTH_WAIT);
        if (network && wait != 0)
        {
            std::unique_lock lock(networkLengthMutex);
            networkLengthCv.wait_for(lock, std::chrono::milliseconds(wait),
                                     [this] { return networkLengthDone; });
        }
        std::lock_guard<decltype(mutex)> lock(mutex);
        return lengthKnown ? lengthFrames * BytesPerFrame() : UINT64_MAX;
    }
    {
        std::lock_guard<decltype(mutex)> lock(mutex);
        if (push)
        {
            return static_cast<uint64_t>(-1);
        }
    }

    // Cheap path first: the decoder may already know the length from the header,
    // so a completed download is not required to answer.
    if (TryResolveLength())
    {
        std::lock_guard<decltype(mutex)> lock(mutex);
        return lengthFrames * BytesPerFrame();
    }

    // Containers whose length needs the end of the file (Ogg granule position,
    // VBR MP3 without a Xing header): wait for the transfer, bounded. The wait
    // happens without the channel lock so playback keeps being fed, and the
    // shared source keeps the object alive if the channel is freed meanwhile.
    if (isNetwork())
    {
        std::shared_ptr<IoSource> source;
        {
            std::lock_guard<decltype(mutex)> lock(mutex);
            source = io;
        }
        const DWORD wait = Config().Get(BASS_CONFIG_BAOL_LENGTH_WAIT);
        if (source && wait > 0)
        {
            source->WaitForEnd(static_cast<int>(std::min<DWORD>(wait, INT32_MAX)));
        }
    }

    if (TryResolveLength())
    {
        std::lock_guard<decltype(mutex)> lock(mutex);
        return lengthFrames * BytesPerFrame();
    }
    return static_cast<uint64_t>(-1);
}

uint64_t Channel::PositionBytes()
{
    if (isDecode)
    {
        return framesConsumed * BytesPerFrame();
    }
    std::lock_guard<decltype(mutex)> lock(mutex);
    uint64_t frames = framesPlayed;
    if (alSource != 0 && state == BASS_ACTIVE_PLAYING)
    {
        auto& device = DeviceImpl::Instance();
        if (device.Initialized())
        {
            AlLock alLock(device);
            ALfloat seconds = 0.0f;
            alLock.GetError();
            alLock.GetSourcef(alSource, AL_SEC_OFFSET, &seconds);
            if (alLock.GetError() == AL_NO_ERROR && seconds > 0.0f)
            {
                const auto offset = static_cast<uint64_t>(seconds * static_cast<float>(freq));
                frames += std::min<uint64_t>(offset, static_cast<uint64_t>(chunkFrames.load()));
            }
        }
    }
    if ((flags & BASS_SAMPLE_LOOP) != 0 && lengthKnown && lengthFrames > 0)
    {
        // BASS reports a looping channel's position inside the file.
        frames %= lengthFrames;
    }
    return frames * BytesPerFrame();
}

void Channel::QueueNetworkSeek(uint64_t frame, bool notify)
{
    if (state == BASS_ACTIVE_PLAYING)
    {
        // Stop the old OpenAL queue immediately, even if the feeder is busy.
        // There is no decoder or network work under either playback lock.
        if (alSource != 0)
        {
            AlLock alLock(DeviceImpl::Instance());
            alLock.SourcePause(alSource);
        }
        state = BASS_ACTIVE_STALLED;
    }
    networkSeek = NetworkSeek{frame, ++seekGeneration, notify};
    if (network)
        io->WakeReader();
    // The pump waits with ringMutex; publish and wake under the same lock.
    std::lock_guard lock(ringMutex);
    networkSeekPending = true;
    pumpCv.notify_all();
}

void Channel::ServiceNetworkSeek()
{
    if (!networkSeekPending.load())
    {
        return;
    }
    ChannelOp op(*this);
    if (!op)
    {
        return;
    }
    NetworkSeek request;
    bool valid;
    {
        std::lock_guard<decltype(mutex)> lock(mutex);
        request = *networkSeek;
        valid = !lengthKnown || request.frame <= lengthFrames;
    }
    // Seeking compressed audio can decode/scan data and wait for HTTP.
    // No playback/AL locks are held while it runs.
#ifdef BAOL_TEST_PROBES
    networkSeekInFlight = true;
#endif
    bool success;
    {
        const ReadGeneration reader(network ? io.get() : nullptr, seekGeneration, request.generation);
        success = valid && decoder->SeekFrame(request.frame);
    }
#ifdef BAOL_TEST_PROBES
    networkSeekInFlight = false;
#endif
    std::lock_guard<decltype(mutex)> lock(mutex);
    if (closing || networkSeek->generation != request.generation)
    {
        return;
    }
    FlushPlaybackQueue();
    networkSeek.reset();
    networkSeekPending = false;
    sourceEnded = !success;
    pumpNeedsRewind = !success;
    if (success)
    {
        framesPlayed = framesConsumed = request.frame;
    }
    else
    {
        // A failed decoder seek may have moved its cursor. Do not resume
        // from an indeterminate position; a subsequent play can rewind.
        state = BASS_ACTIVE_STOPPED;
    }
    if (request.notify)
    {
        if (success)
            FireSync(BASS_SYNC_SETPOS);
        FireSync(BASS_SYNC_BAOL_SEEK, success ? BASS_OK : BASS_ERROR_POSITION);
    }
}

bool Channel::SetPositionBytes(uint64_t bytes, bool flush)
{
    if (isRecord)
    {
        return Fail(BASS_ERROR_NOTAVAIL);
    }
    // Admission before the channel mutex (see Play): the seek path may service
    // the channel, which is gated.
    ChannelOp op(*this);
    if (!op) return Fail(BASS_ERROR_HANDLE);
    // Serialises the queue/ring transitions against the feeder: without this a
    // seek racing a feeder tick could unqueue buffers while they are counted.
    std::lock_guard<decltype(mutex)> lock(mutex);
    const uint64_t frame = bytes / std::max<size_t>(1, BytesPerFrame());

    auto& device = DeviceImpl::Instance();
    if (!isDecode && !device.Initialized())
    {
        return Fail(BASS_ERROR_INIT);
    }

    if (lengthKnown && frame > lengthFrames)
    {
        return Fail(BASS_ERROR_POSITION);
    }
    if (usesPump)
    {
        QueueNetworkSeek(frame, true);
        return true;
    }
    FlushPlaybackQueue();

    seekGeneration.fetch_add(1);
    std::shared_ptr<PushFifo> localPush = push;
    std::shared_ptr<Decoder> localDecoder = decoder;
    if (localPush)
    {
        if (flush)
        {
            localPush->Clear();
        }
        framesPlayed = frame;
        framesConsumed = frame;
        sourceEnded = false;
    }
    else if (localDecoder)
    {
        std::lock_guard lock(decoderMutex);
        if (!localDecoder->SeekFrame(frame))
        {
            return Fail(BASS_ERROR_POSITION);
        }
        framesPlayed = frame;
        framesConsumed = frame;
        sourceEnded = false;
    }
    else
    {
        return Fail(BASS_ERROR_NOTFILE);
    }

    if (state == BASS_ACTIVE_PLAYING || state == BASS_ACTIVE_STALLED)
    {
        ServiceAudio();
    }
    return true;
}

DWORD Channel::GetData(void* buffer, DWORD length)
{
    if (isRecord)
    {
        return static_cast<DWORD>(-1);
    }
    if (length == BASS_DATA_AVAILABLE)
    {
        const size_t frames = BufferedFrames();
        return static_cast<DWORD>(frames * BytesPerFrame());
    }
    if (!isDecode)
    {
        // BASS only exposes the playback buffer (BASS_DATA_AVAILABLE) of a
        // playing channel; sample data requires a decode channel.
        SetError(BASS_ERROR_NOTAVAIL);
        return static_cast<DWORD>(-1);
    }
    if (buffer == nullptr)
    {
        return static_cast<DWORD>(-1);
    }

    const bool wantFloat = isFloat || (length & BASS_DATA_FLOAT) != 0;
    const size_t bytesPerOut = wantFloat ? 4 : 2;
    // `length` may carry BASS_DATA_* flags in the high bits; only the byte count
    // is meaningful for sizing the request.
    const DWORD byteCount = length & 0x0FFFFFFF;
    const size_t maxFrames = byteCount / (bytesPerOut * chans);
    if (maxFrames == 0)
    {
        return 0;
    }

    // A decode read counts as processing: BASS_ChannelLock must wait for it and
    // block new reads until it is released.
    ChannelOp op(*this);
    if (!op) return 0;
    std::lock_guard<decltype(mutex)> lock(mutex);
    if (closing || decoding)
    {
        // `decoding` is set while a STREAMPROC runs: a nested read would resize
        // decodeFloat underneath the outer one, so it is rejected before any
        // buffer is touched.
        return 0;
    }
    scratchFloat.clear();
    decodeFloat.resize(maxFrames * chans);
    size_t got = 0;
    if (push)
    {
        // Decoding push stream: the application pushes PCM and reads it back.
        got = push->TakeFloat(decodeFloat.data(), maxFrames, chans, isFloat);
        if (got == 0 && push->Level() == 0)
        {
            return 0;
        }
    }
    else
    {
        // A STREAMPROC runs inside Decoder::Read and may call back into BASS:
        // it can free this stream (Close resets `decoder`) or call GetData again
        // (which would resize decodeFloat). Keep a local strong reference for the
        // duration, reject nested decodes, and re-check the channel afterwards.
        std::shared_ptr<Decoder> localDecoder;
        {
            std::lock_guard lock(decoderMutex);
            localDecoder = decoder;
        }
        if (!localDecoder)
        {
            return 0;
        }
        decoding = true;
        // Scope guard: the flag must be cleared even if the decoder throws or the
        // callback unwinds through this frame.
        struct DecodeGuard
        {
            bool& flag;
            ~DecodeGuard() { flag = false; }
        } guard{decoding};
        got = localDecoder->Read(decodeFloat.data(), maxFrames);
        const bool ended = localDecoder->Ended();
        if (closing)
        {
            // The callback freed the stream while it was being read.
            return 0;
        }
        if (got == 0 && ended)
        {
            sourceEnded = true;
        }
    }
    if (got == 0)
    {
        return 0;
    }

    ApplyFx(decodeFloat.data(), got);

    if (wantFloat)
    {
        std::memcpy(buffer, decodeFloat.data(), got * chans * sizeof(float));
    }
    else
    {
        auto* out = static_cast<int16_t*>(buffer);
        const size_t samples = got * chans;
        for (size_t i = 0; i < samples; ++i)
        {
            out[i] = ToPcm16(decodeFloat[i]);
        }
    }
    framesConsumed += got;
    return static_cast<DWORD>(got * chans * bytesPerOut);
}

QWORD Channel::FilePosition(DWORD mode)
{
    std::lock_guard<decltype(mutex)> lock(mutex);
    if (!io)
    {
        return static_cast<QWORD>(-1);
    }
    switch (mode & 0xFF)
    {
        case BASS_FILEPOS_CURRENT:
            return static_cast<QWORD>(io->Tell());
        case BASS_FILEPOS_START:
            return 0;
        case BASS_FILEPOS_DOWNLOAD:
            return static_cast<QWORD>(io->Downloaded());
        case BASS_FILEPOS_END:
            return static_cast<QWORD>(io->Length());
        case BASS_FILEPOS_CONNECTED:
            return io->Connected() ? 1 : 0;
        case BASS_FILEPOS_BUFFER: {
            const int64_t downloaded = io->Downloaded();
            const int64_t tell = io->Tell();
            return (downloaded >= 0 && tell >= 0) ? static_cast<QWORD>(downloaded - tell)
                                                  : static_cast<QWORD>(-1);
        }
        default:
            return static_cast<QWORD>(-1);
    }
}

// ---------------------------------------------------------------------------
// Syncs
// ---------------------------------------------------------------------------
static void DispatchSync(SyncEntry entry, DWORD handle, DWORD data, bool immediate)
{
    auto channel = Registry::Instance().Find(handle);
    if (!channel || !Registry::Instance().FindSync(entry.handle)) return;
    ChannelOp op(*channel, immediate ? ChannelOp::Admission::Wait : ChannelOp::Admission::Try);
    if (!op)
    {
        if (!channel->closing && !immediate)
            PostCallback([=] { DispatchSync(entry, handle, data, false); });
        return;
    }
    if (!Registry::Instance().FindSync(entry.handle)) return;
    if (entry.proc) entry.proc(entry.handle, handle, data, entry.user);
    if (entry.OneTime())
    {
        Registry::Instance().RemoveSync(entry.handle);
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        channel->pendingSyncs.erase(
            std::remove_if(channel->pendingSyncs.begin(), channel->pendingSyncs.end(),
                           [&](const SyncEntry& pending) { return pending.handle == entry.handle; }),
            channel->pendingSyncs.end());
    }
}

static void DispatchEndAndClose(DWORD handle, std::vector<SyncEntry> entries)
{
    auto channel = Registry::Instance().Find(handle);
    if (!channel) return;
    ChannelOp op(*channel, ChannelOp::Admission::Try);
    if (!op) {
        if (!channel->closing)
            PostCallback([handle, entries = std::move(entries)]() mutable {
                DispatchEndAndClose(handle, std::move(entries));
            });
        return;
    }
    for (const auto& entry : entries) DispatchSync(entry, handle, 0, true);
    channel->Close();
}

void Channel::FireSync(DWORD baseType, DWORD data, bool immediate, bool autoClose)
{
    std::vector<SyncEntry> matching;
    {
        std::lock_guard<decltype(mutex)> lock(mutex);
        for (auto it = syncs.begin(); it != syncs.end();)
        {
            if (it->BaseType() == baseType)
            {
                matching.push_back(*it);
                if (it->OneTime())
                {
                    // Removed from the channel so it cannot fire twice, but kept
                    // in the registry until the deferred call actually happens.
                    pendingSyncs.push_back(*it);
                    it = syncs.erase(it);
                    hasPosSyncs = std::any_of(syncs.begin(), syncs.end(), [](const SyncEntry& entry) {
                        return entry.BaseType() == BASS_SYNC_POS;
                    });
                    continue;
                }
            }
            ++it;
        }
    }

    if (autoClose)
    {
        PostCallback([h = handle, entries = std::move(matching)]() mutable {
            DispatchEndAndClose(h, std::move(entries));
        });
        return;
    }
    for (const auto& sync : matching)
    {
        SyncEntry entry = sync;
        const DWORD channelHandle = handle;
        auto invoke = [entry, channelHandle, data, immediate] {
            DispatchSync(entry, channelHandle, data, immediate);
        };
        if (immediate)
            invoke();
        else
            PostCallback(std::move(invoke));
    }
}

void Channel::CheckPosSyncs()
{
    const uint64_t position = PositionBytes();
    std::vector<SyncEntry> matching;
    {
        std::lock_guard<decltype(mutex)> lock(mutex);
        for (auto it = syncs.begin(); it != syncs.end();)
        {
            if (it->BaseType() == BASS_SYNC_POS && position >= it->param)
            {
                matching.push_back(*it);
                if (it->OneTime())
                {
                    pendingSyncs.push_back(*it);
                    it = syncs.erase(it);
                    hasPosSyncs = std::any_of(syncs.begin(), syncs.end(), [](const SyncEntry& entry) {
                        return entry.BaseType() == BASS_SYNC_POS;
                    });
                    continue;
                }
            }
            ++it;
        }
    }
    for (const auto& sync : matching)
    {
        SyncEntry entry = sync;
        const DWORD channelHandle = handle;
        PostCallback([entry, channelHandle] {
            DispatchSync(entry, channelHandle, static_cast<DWORD>(entry.param), false);
        });
    }
}

}  // namespace baol::impl
