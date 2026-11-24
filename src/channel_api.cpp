// BAOL (BASS Audio Open Library) - BASS_Channel* and BASS_FX* entry points.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "internal.hpp"

namespace baol::impl
{

namespace
{
ChannelPtr FindChannel(DWORD handle)
{
    auto channel = Registry::Instance().Find(handle);
    if (!channel)
    {
        SetError(BASS_ERROR_HANDLE);
    }
    return channel;
}

float GetAttributeValue(Channel& channel, DWORD attrib)
{
    switch (attrib)
    {
        case BASS_ATTRIB_VOL:
            return channel.volume;
        case BASS_ATTRIB_PAN:
            return channel.pan;
        case BASS_ATTRIB_FREQ:
            return static_cast<float>(channel.freq);
        case BASS_ATTRIB_NOBUFFER:
            return channel.noBuffer ? 1.0f : 0.0f;
        case BASS_ATTRIB_BUFFER:
            return channel.bufferScale;
        case BASS_ATTRIB_PUSH_LIMIT:
            return channel.push ? static_cast<float>(channel.push->Limit()) : 0.0f;
        default:
            return 0.0f;
    }
}

bool SetAttributeValue(Channel& channel, DWORD attrib, float value)
{
    switch (attrib)
    {
        case BASS_ATTRIB_VOL:
            channel.volume = std::max(0.0f, value);
            channel.ApplyAlState();
            return true;
        case BASS_ATTRIB_PAN:
            channel.pan = std::clamp(value, -1.0f, 1.0f);
            channel.ApplyAlState();
            return true;
        case BASS_ATTRIB_FREQ:
            if (value <= 0.0f)
            {
                return Fail(BASS_ERROR_ILLPARAM);
            }
            channel.playbackRate = value;
            channel.ApplyAlState();
            return true;
        case BASS_ATTRIB_NOBUFFER:
            channel.noBuffer = value != 0.0f;
            channel.ConfigureLatency();
            return true;
        case BASS_ATTRIB_BUFFER:
            channel.bufferScale = std::clamp(value, 0.1f, 4.0f);
            channel.ConfigureLatency();
            return true;
        case BASS_ATTRIB_PUSH_LIMIT:
            if (!channel.push)
            {
                return Fail(BASS_ERROR_NOTAVAIL);
            }
            channel.push->SetLimit(static_cast<size_t>(std::max(value, 0.0f)));
            return true;
        case BASS_ATTRIB_GRANULE:
        case BASS_ATTRIB_USER:
        case BASS_ATTRIB_BITRATE:
            return true;  // accepted, without effect
        default:
            return Fail(BASS_ERROR_ILLPARAM);
    }
}
}  // namespace

}  // namespace baol::impl

extern "C"
{
#ifdef BAOL_TEST_PROBES
    DWORD BASSDEF(BAOL_TestAlObject)(DWORD handle, BOOL nextBuffer)
    {
        auto c = baol::impl::FindChannel(handle);
        if (!c) return 0;
        std::lock_guard lock(c->mutex);
        return nextBuffer ? (c->freeCount ? c->freeBuffers[c->freeCount - 1] : 0) : c->alSource;
    }
    BOOL BASSDEF(BAOL_TestNetworkSeekInFlight)(DWORD handle)
    {
        auto channel = baol::impl::FindChannel(handle);
        return channel && channel->networkSeekInFlight;
    }
    BOOL BASSDEF(BAOL_TestSourceEnded)(DWORD handle)
    {
        auto channel = baol::impl::FindChannel(handle);
        return channel && channel->sourceEnded;
    }
    DWORD BASSDEF(BAOL_TestCost)(DWORD metric)
    {
        using namespace baol::impl;
        return metric == 0 ? snapshotGrowths.load() :
               metric == 1 ? ringQueries.load() : fifoBytesRelocated.load();
    }
    BOOL BASSDEF(BAOL_TestInlineQueue)(DWORD handle)
    {
        auto c = baol::impl::FindChannel(handle);
        if (!c) return FALSE;
        std::lock_guard lock(c->mutex);
        const auto base = reinterpret_cast<uintptr_t>(c.get());
        auto inside = [&](auto* p) {
            return reinterpret_cast<uintptr_t>(p) - base < sizeof(*c);
        };
        return c->queuedBuffers != 0 && inside(&c->queuedFrames.front()) &&
               inside(c->alBuffers.data()) && inside(c->freeBuffers.data());
    }
    // Test-only snapshot; not part of either public header.
    int BASSDEF(BAOL_TestActiveOps)(DWORD handle)
    {
        auto channel = baol::impl::FindChannel(handle);
        if (!channel) return -1;
        std::lock_guard gate(channel->gateMutex);
        return channel->activeOps;
    }
#endif

    using namespace baol::impl;

    // -----------------------------------------------------------------------
    // Time / position helpers
    // -----------------------------------------------------------------------
    double BASSDEF(BASS_ChannelBytes2Seconds)(DWORD handle, QWORD pos)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return 0.0;
        }
        const double bytesPerSecond = static_cast<double>(channel->freq) * static_cast<double>(channel->BytesPerFrame());
        if (bytesPerSecond <= 0.0)
        {
            return 0.0;
        }
        return static_cast<double>(pos) / bytesPerSecond;
    }

    QWORD BASSDEF(BASS_ChannelSeconds2Bytes)(DWORD handle, double pos)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return 0;
        }
        if (pos < 0.0)
        {
            return 0;
        }
        const double bytesPerSecond = static_cast<double>(channel->freq) * static_cast<double>(channel->BytesPerFrame());
        return static_cast<QWORD>(pos * bytesPerSecond);
    }

    DWORD BASSDEF(BASS_ChannelGetDevice)(DWORD handle)
    {
        if (!FindChannel(handle))
        {
            return static_cast<DWORD>(-1);
        }
        const int index = DeviceImpl::Instance().DeviceIndex();
        return index < 0 ? static_cast<DWORD>(-1) : static_cast<DWORD>(index);
    }

    BOOL BASSDEF(BASS_ChannelSetDevice)(DWORD handle, DWORD device)
    {
        (void)handle;
        (void)device;
        return Fail(BASS_ERROR_NOTAVAIL);
    }

    // -----------------------------------------------------------------------
    // State
    // -----------------------------------------------------------------------
    DWORD BASSDEF(BASS_ChannelIsActive)(DWORD handle)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return BASS_ACTIVE_STOPPED;
        }
        return static_cast<DWORD>(channel->IsActive());
    }

    BOOL BASSDEF(BASS_ChannelGetInfo)(DWORD handle, BASS_CHANNELINFO* info)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        if (info == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        info->freq = channel->freq;
        info->chans = channel->chans;
        info->flags = channel->flags;
        info->ctype = channel->type;
        info->origres = channel->isFloat ? BASS_ORIGRES_FLOAT : (16 | 0x10000);
        info->plugin = 0;
        info->sample = 0;
        info->filename = channel->filename.empty() ? nullptr : channel->filename.c_str();
        return TRUE;
    }

    DWORD BASSDEF(BASS_ChannelFlags)(DWORD handle, DWORD flags, DWORD mask)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return static_cast<DWORD>(-1);
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        channel->flags = (channel->flags & ~mask) | (flags & mask);
        return channel->flags;
    }

    BOOL BASSDEF(BASS_ChannelLock)(DWORD handle, BOOL lock)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        const auto self = std::this_thread::get_id();
        if (lock)
        {
            std::unique_lock<std::mutex> gate(channel->gateMutex);
            if (channel->closing &&
                channel->exclusiveOwner != self)
            {
                // The handle is going away; do not admit a new section.
                return Fail(BASS_ERROR_HANDLE);
            }
            // A lock taken from inside an operation of this thread (a callback
            // calling back into BASS) must not wait for that operation.
            if (ChannelOp::Holds(channel.get()) && channel->exclusiveOwner != self)
            {
                // Taking the exclusive lock from inside an operation of this thread
                // would have to wait for that very operation (or, worse, for the
                // channel mutex the caller holds), so it is refused explicitly
                // instead of deadlocking.
                return Fail(BASS_ERROR_NOTAVAIL);
            }
            channel->gateCv.wait(gate, [&] {
                if (channel->closing)
                {
                    return true;  // wake up; the caller rejects a foreign free
                }
                const bool owned = channel->exclusive && channel->exclusiveOwner == self;
                return owned || (!channel->exclusive && channel->activeOps == 0);
            });
            if (channel->closing && channel->exclusiveOwner != self)
            {
                return Fail(BASS_ERROR_HANDLE);
            }
            channel->exclusive = true;
            channel->exclusiveOwner = self;
            ++channel->lockDepth;
            return TRUE;
        }
        std::unique_lock<std::mutex> gate(channel->gateMutex);
        if (channel->lockDepth == 0 || channel->exclusiveOwner != self)
        {
            return Fail(BASS_ERROR_ALREADY);
        }
        if (--channel->lockDepth > 0)
        {
            return TRUE;
        }
        channel->exclusive = false;
        channel->exclusiveOwner = std::thread::id{};
        const bool pendingFree = channel->closing;
        gate.unlock();
        channel->gateCv.notify_all();
        if (pendingFree)
        {
            // Retry after releasing exclusion. An enclosing callback may still
            // hold a token, in which case its return completes the drain.
            channel->FinishIfDrained();
        }
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelFree)(DWORD handle)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        // Two callbacks must never wait for each other's operation tokens.
        if (ChannelOp::Active() && !ChannelOp::Holds(channel.get()))
            return Fail(BASS_ERROR_BUSY);
        if (const auto* source = CurrentDownloadCallback())
        {
            std::lock_guard lock(channel->ioMutex);
            if (channel->io.get() != source) return Fail(BASS_ERROR_BUSY);
        }
        channel->Close();
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelPlay)(DWORD handle, BOOL restart)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        return channel->Play(restart != 0) ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_ChannelStart)(DWORD handle)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        return channel->Start() ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_ChannelStop)(DWORD handle)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        return channel->Stop() ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_ChannelPause)(DWORD handle)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        return channel->Pause() ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_ChannelUpdate)(DWORD handle, DWORD length)
    {
        (void)length;
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        channel->ServiceAudio();
        return TRUE;
    }

    DWORD BASSDEF(BASS_ChannelGetData)(DWORD handle, void* buffer, DWORD length)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return static_cast<DWORD>(-1);
        }
        return channel->GetData(buffer, length);
    }

    // -----------------------------------------------------------------------
    // Attributes
    // -----------------------------------------------------------------------
    BOOL BASSDEF(BASS_ChannelSetAttribute)(DWORD handle, DWORD attrib, float value)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (channel->closing)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        return SetAttributeValue(*channel, attrib, value) ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_ChannelGetAttribute)(DWORD handle, DWORD attrib, float* value)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        if (value == nullptr)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        *value = GetAttributeValue(*channel, attrib);
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelSlideAttribute)(DWORD handle, DWORD attrib, float value, DWORD time)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (time == 0)
        {
            channel->slides.erase(attrib);
            if (!SetAttributeValue(*channel, attrib, value))
            {
                return FALSE;
            }
            channel->FireSync(BASS_SYNC_SLIDE, attrib);
            return TRUE;
        }
        Channel::Slide slide;
        slide.active = true;
        slide.from = GetAttributeValue(*channel, attrib);
        slide.to = value;
        slide.startUs = NowMicros();
        slide.durationUs = static_cast<uint64_t>(time) * 1000ull;
        slide.logCurve = (time & BASS_SLIDE_LOG) != 0;
        channel->slides[attrib & 0xFFFF] = slide;
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelIsSliding)(DWORD handle, DWORD attrib)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        return channel->slides.count(attrib & 0xFFFF) != 0 ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_ChannelSetAttributeEx)(DWORD handle, DWORD attrib, void* value, DWORD size)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        if (attrib != BASS_ATTRIB_DOWNLOADPROC)
        {
            return Fail(BASS_ERROR_ILLTYPE);
        }
        // BASS accepts one pointer (replace the callback, keep the user) or two
        // (replace both), so both sizes are valid.
        const DWORD onePtr = sizeof(DOWNLOADPROC*);
        if (value == nullptr || (size != onePtr && size != 2 * onePtr))
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        if (!channel->isNetwork())
        {
            return Fail(BASS_ERROR_ILLTYPE);
        }
        DOWNLOADPROC* proc = nullptr;
        std::memcpy(&proc, value, sizeof(proc));
        void* user = nullptr;
        {
            std::lock_guard<std::mutex> lock(channel->downloadMutex);
            user = channel->downloadUser;
        }
        if (size == 2 * onePtr)
        {
            std::memcpy(&user, static_cast<const std::byte*>(value) + onePtr, sizeof(user));
        }
        // No `mutex` here: the download thread may call this from inside
        // DOWNLOADPROC while GetData holds `mutex` across a blocking read.
        std::shared_ptr<IoSource> source;
        {
            std::lock_guard<std::mutex> lock(channel->ioMutex);
            source = channel->io;
        }
        if (!source)
        {
            return Fail(BASS_ERROR_ILLTYPE);
        }
        // Publish to the live source and to the cached pair under one lock, so a
        // getter can never report a pair that differs from the one in use.
        std::lock_guard<std::mutex> lock(channel->downloadMutex);
        if (!SetUrlDownloadProc(source.get(), proc, user))
        {
            return Fail(BASS_ERROR_ILLTYPE);
        }
        channel->downloadProc = proc;
        channel->downloadUser = user;
        return TRUE;
    }

    DWORD BASSDEF(BASS_ChannelGetAttributeEx)(DWORD handle, DWORD attrib, void* value, DWORD size)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            Fail(BASS_ERROR_HANDLE);
            return 0;
        }
        if (attrib != BASS_ATTRIB_DOWNLOADPROC || !channel->isNetwork())
        {
            Fail(BASS_ERROR_ILLTYPE);
            return 0;
        }
        // The attribute is a [proc, user] pair: size 0 asks for its size, a
        // larger buffer receives the pair (bounded by the caller's capacity).
        const DWORD pairSize = static_cast<DWORD>(2 * sizeof(void*));
        if (size == 0)
        {
            return pairSize;
        }
        if (value == nullptr)
        {
            Fail(BASS_ERROR_ILLPARAM);
            return 0;
        }
        DOWNLOADPROC* proc = nullptr;
        void* user = nullptr;
        {
            std::lock_guard<std::mutex> lock(channel->downloadMutex);
            proc = channel->downloadProc;
            user = channel->downloadUser;
        }
        const DWORD written = std::min(size, pairSize);
        const DWORD firstPart = std::min(written, static_cast<DWORD>(sizeof(proc)));
        std::memcpy(value, &proc, firstPart);
        if (written > sizeof(proc))
        {
            // Copy only what fits: the caller's capacity may end in the middle of
            // the second pointer.
            const DWORD secondPart = std::min(written - static_cast<DWORD>(sizeof(proc)),
                                              static_cast<DWORD>(sizeof(user)));
            std::memcpy(static_cast<std::byte*>(value) + sizeof(proc), &user, secondPart);
        }
        return written;
    }

    // -----------------------------------------------------------------------
    // 3D
    // -----------------------------------------------------------------------
    BOOL BASSDEF(BASS_ChannelSet3DAttributes)(DWORD handle,
                                              int mode,
                                              float min,
                                              float max,
                                              int iangle,
                                              int oangle,
                                              float outvol)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        if (!channel->is3D)
        {
            return Fail(BASS_ERROR_NO3D);
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (mode >= 0)
        {
            if (mode != BASS_3DMODE_NORMAL && mode != BASS_3DMODE_RELATIVE && mode != BASS_3DMODE_OFF)
            {
                return Fail(BASS_ERROR_ILLPARAM);
            }
            channel->mode3D = mode;
        }
        if (min >= 0.0f)
        {
            channel->minDist = min;
        }
        if (max >= 0.0f)
        {
            channel->maxDist = max;
        }
        if (iangle >= 0)
        {
            channel->iAngle = iangle;
        }
        if (oangle >= 0)
        {
            channel->oAngle = oangle;
        }
        if (outvol >= 0.0f)
        {
            channel->outVol = outvol;
        }
        channel->ApplyAlState();
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelGet3DAttributes)(DWORD handle,
                                              DWORD* mode,
                                              float* min,
                                              float* max,
                                              DWORD* iangle,
                                              DWORD* oangle,
                                              float* outvol)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (mode != nullptr)
        {
            *mode = static_cast<DWORD>(channel->mode3D);
        }
        if (min != nullptr)
        {
            *min = channel->minDist;
        }
        if (max != nullptr)
        {
            *max = channel->maxDist;
        }
        if (iangle != nullptr)
        {
            *iangle = static_cast<DWORD>(channel->iAngle);
        }
        if (oangle != nullptr)
        {
            *oangle = static_cast<DWORD>(channel->oAngle);
        }
        if (outvol != nullptr)
        {
            *outvol = channel->outVol;
        }
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelSet3DPosition)(DWORD handle,
                                            const BASS_3DVECTOR* pos,
                                            const BASS_3DVECTOR* orient,
                                            const BASS_3DVECTOR* vel)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        if (!channel->is3D)
        {
            return Fail(BASS_ERROR_NO3D);
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (pos != nullptr)
        {
            channel->pos3D = FromBass(*pos);
            channel->has3DPos = true;
        }
        if (orient != nullptr)
        {
            channel->orient3D = FromBass(*orient);
            channel->has3DOrient = true;
        }
        if (vel != nullptr)
        {
            channel->vel3D = FromBass(*vel);
            channel->has3DVel = true;
        }
        channel->ApplyAlState();
        return TRUE;
    }

    BOOL BASSDEF(BASS_ChannelGet3DPosition)(DWORD handle,
                                            BASS_3DVECTOR* pos,
                                            BASS_3DVECTOR* orient,
                                            BASS_3DVECTOR* vel)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (pos != nullptr)
        {
            pos->x = channel->pos3D.x;
            pos->y = channel->pos3D.y;
            pos->z = channel->pos3D.z;
        }
        if (orient != nullptr)
        {
            orient->x = channel->orient3D.x;
            orient->y = channel->orient3D.y;
            orient->z = channel->orient3D.z;
        }
        if (vel != nullptr)
        {
            vel->x = channel->vel3D.x;
            vel->y = channel->vel3D.y;
            vel->z = channel->vel3D.z;
        }
        return TRUE;
    }

    // -----------------------------------------------------------------------
    // Length / position / data
    // -----------------------------------------------------------------------
    QWORD BASSDEF(BASS_ChannelGetLength)(DWORD handle, DWORD mode)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return static_cast<QWORD>(-1);
        }
        if ((mode & 0xFF) != BASS_POS_BYTE)
        {
            return static_cast<QWORD>(-1);
        }
        return channel->LengthBytes();
    }

    BOOL BASSDEF(BASS_ChannelSetPosition)(DWORD handle, QWORD pos, DWORD mode)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        if ((mode & 0xFF) != BASS_POS_BYTE)
        {
            return Fail(BASS_ERROR_NOTAVAIL);
        }
        if ((mode & BASS_POS_LOOP) != 0)
        {
            std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
            channel->loopStartFrame = pos / std::max<size_t>(1, channel->BytesPerFrame());
            return TRUE;
        }
        if (!channel->SetPositionBytes(pos, (mode & BASS_POS_FLUSH) != 0))
        {
            return FALSE;
        }
        if (!channel->usesPump)
        {
            channel->FireSync(BASS_SYNC_SETPOS, 0, true);
        }
        return TRUE;
    }

    QWORD BASSDEF(BASS_ChannelGetPosition)(DWORD handle, DWORD mode)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return static_cast<QWORD>(-1);
        }
        if ((mode & 0xFF) != BASS_POS_BYTE)
        {
            return static_cast<QWORD>(-1);
        }
        return channel->PositionBytes();
    }

    // -----------------------------------------------------------------------
    // Syncs
    // -----------------------------------------------------------------------
    HSYNC BASSDEF(BASS_ChannelSetSync)(DWORD handle, DWORD type, QWORD param, SYNCPROC* proc, void* user)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return 0;
        }
        if (proc == nullptr)
        {
            SetError(BASS_ERROR_ILLPARAM);
            return 0;
        }
        const DWORD baseType = type & 0xFF;
        if (baseType != BASS_SYNC_POS && baseType != BASS_SYNC_END && baseType != BASS_SYNC_SLIDE &&
            baseType != BASS_SYNC_FREE && baseType != BASS_SYNC_STALL && baseType != BASS_SYNC_DOWNLOAD &&
            baseType != BASS_SYNC_SETPOS && !(baseType == BASS_SYNC_BAOL_SEEK && channel->usesPump))
        {
            SetError(BASS_ERROR_ILLTYPE);
            return 0;
        }

        auto entry = std::make_shared<SyncEntry>();
        entry->type = type;
        entry->param = param;
        entry->proc = proc;
        entry->user = user;

        {
            std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
            if (channel->closing)
            {
                SetError(BASS_ERROR_HANDLE);
                return 0;
            }
            const DWORD syncHandle = Registry::Instance().AddSync(entry);
            channel->syncs.push_back(*entry);
            if (baseType == BASS_SYNC_POS)
            {
                channel->hasPosSyncs = true;
            }
            return syncHandle;
        }
    }

    BOOL BASSDEF(BASS_ChannelRemoveSync)(DWORD handle, HSYNC sync)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        const bool existed = Registry::Instance().RemoveSync(sync) != nullptr;
        for (auto it = channel->syncs.begin(); it != channel->syncs.end(); ++it)
        {
            if (it->handle == sync)
            {
                channel->syncs.erase(it);
                break;
            }
        }
        channel->pendingSyncs.erase(
            std::remove_if(channel->pendingSyncs.begin(), channel->pendingSyncs.end(),
                           [sync](const SyncEntry& entry) { return entry.handle == sync; }),
            channel->pendingSyncs.end());
        channel->hasPosSyncs = std::any_of(channel->syncs.begin(), channel->syncs.end(),
                                           [](const SyncEntry& entry) {
                                               return entry.BaseType() == BASS_SYNC_POS;
                                           });
        return existed ? TRUE : Fail(BASS_ERROR_HANDLE);
    }

    // -----------------------------------------------------------------------
    // Effects
    // -----------------------------------------------------------------------
    HFX BASSDEF(BASS_ChannelSetFX)(DWORD handle, DWORD type, int priority)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return 0;
        }
        int error = BASS_OK;
        std::shared_ptr<Fx> fx = CreateFx(type, priority, &error);
        if (!fx)
        {
            SetError(error);
            return 0;
        }
        {
            std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
            // A closing channel must not be resurrected: its members are (or are
            // about to be) released.
            if (channel->closing)
            {
                return Fail(BASS_ERROR_HANDLE) ? 0 : 0;
            }
            fx->channelHandle = handle;
            fx->Attach(channel->freq, channel->chans);
            const HFX fxHandle = Registry::Instance().AddFx(fx);
            channel->fxChain.push_back(fx);
            std::stable_sort(channel->fxChain.begin(), channel->fxChain.end(),
                             [](const std::shared_ptr<Fx>& a, const std::shared_ptr<Fx>& b) {
                                 return a->priority < b->priority;
                             });
            return fxHandle;
        }
        return 0;
    }

    BOOL BASSDEF(BASS_ChannelRemoveFX)(DWORD handle, HFX fx)
    {
        auto channel = FindChannel(handle);
        if (!channel)
        {
            return FALSE;
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        auto removed = Registry::Instance().RemoveFx(fx);
        if (!removed)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        channel->fxChain.erase(std::remove(channel->fxChain.begin(), channel->fxChain.end(), removed),
                               channel->fxChain.end());
        return TRUE;
    }

    BOOL BASSDEF(BASS_FXSetParameters)(HFX handle, const void* params)
    {
        auto fx = Registry::Instance().FindFx(handle);
        if (!fx)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        return fx->SetParams(params) ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_FXGetParameters)(HFX handle, void* params)
    {
        auto fx = Registry::Instance().FindFx(handle);
        if (!fx)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        return fx->GetParams(params) ? TRUE : FALSE;
    }

    BOOL BASSDEF(BASS_FXSetPriority)(HFX handle, int priority)
    {
        auto fx = Registry::Instance().FindFx(handle);
        if (!fx)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        auto channel = Registry::Instance().Find(fx->channelHandle);
        if (!channel)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        fx->priority = priority;
        std::stable_sort(channel->fxChain.begin(), channel->fxChain.end(),
                         [](const std::shared_ptr<Fx>& a, const std::shared_ptr<Fx>& b) {
                             return a->priority < b->priority;
                         });
        return TRUE;
    }

    BOOL BASSDEF(BASS_FXReset)(DWORD handle)
    {
        auto channel = Registry::Instance().Find(handle);
        if (!channel)
        {
            return Fail(BASS_ERROR_HANDLE);
        }
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        for (auto& fx : channel->fxChain)
        {
            fx->Reset();
        }
        return TRUE;
    }

    DWORD BASSDEF(BASS_FX_GetVersion)(void)
    {
        return (static_cast<DWORD>(BASS_FX_VERSION_MAJOR) << 16) | static_cast<DWORD>(BASS_FX_VERSION_MINOR);
    }

}  // extern "C"
