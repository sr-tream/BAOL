// BAOL (BASS Audio Open Library) - BASS_Stream* entry points.
#include <algorithm>
#include <cstring>

#include "internal.hpp"

namespace baol::impl
{

#ifdef BAOL_TEST_PROBES
namespace
{
std::mutex g_pumpStartupMutex;
std::condition_variable g_pumpStartupCv;
bool g_holdPumpStartup = false;
std::atomic<bool> g_pumpStartupWaiting{false};
}

extern "C" void BASSDEF(BAOL_TestHoldPumpStartup)(BOOL hold)
{
    std::lock_guard lock(g_pumpStartupMutex);
    g_holdPumpStartup = hold != FALSE;
    g_pumpStartupCv.notify_all();
}

extern "C" BOOL BASSDEF(BAOL_TestPumpStartupWaiting)()
{
    return g_pumpStartupWaiting;
}
#endif

void Channel::StartPump()
{
    std::lock_guard<decltype(mutex)> lock(mutex);
    ConfigureLatency();
    pumpThread = std::thread([self = shared_from_this()] { self->PumpLoop(); });
}

void Channel::PumpLoop()
{
    while (!pumpStop.load())
    {
        ServiceNetworkSeek();
        if (networkSeekPending.load())
        {
            continue;
        }
        size_t freeFrames = 0;
        {
            std::lock_guard lock(ringMutex);
            freeFrames = ringCapacity - ringCount;
        }
        if (freeFrames < chunkFrames)
        {
            std::unique_lock lock(ringMutex);
            pumpCv.wait_for(lock, std::chrono::milliseconds(20), [this] {
                return pumpStop.load() || networkSeekPending.load() || (ringCapacity - ringCount) >= chunkFrames;
            });
            continue;
        }

        if (!sourceEnded.load())
        {
            PumpSource(true);
        }

        if (sourceEnded.load() && !pumpStop.load())
        {
            // Nothing more will arrive until the application seeks or frees the
            // stream; do not spin while waiting for that.
            std::unique_lock lock(ringMutex);
            pumpCv.wait_for(lock, std::chrono::milliseconds(50),
                            [this] { return pumpStop.load() || networkSeekPending.load() || !sourceEnded.load(); });
        }
    }
}

namespace
{
ChannelPtr NewChannel(DWORD flags, DWORD ctype)
{
    auto channel = std::make_shared<Channel>();
    channel->type = ctype;
    channel->flags = flags;
    channel->isFloat = (flags & BASS_SAMPLE_FLOAT) != 0;
    channel->isDecode = (flags & BASS_STREAM_DECODE) != 0;
    channel->is3D = (flags & BASS_SAMPLE_3D) != 0;
    // BASS keeps 3D channels in BASS_3DMODE_NORMAL unless the client changes it.
    channel->mode3D = channel->is3D ? BASS_3DMODE_NORMAL : BASS_3DMODE_OFF;
    channel->volume = 1.0f;
    channel->state = BASS_ACTIVE_STOPPED;
    return channel;
}

bool CheckPlayable(bool isDecode)
{
    if (!isDecode && !DeviceImpl::Instance().Initialized())
    {
        return Fail(BASS_ERROR_INIT);
    }
    return true;
}

DWORD RegisterChannel(const ChannelPtr& channel)
{
    // A published channel can be discovered by Device::Free immediately.
    // Keep it alive and prevent teardown until both thread objects are installed.
    ChannelOp startup(*channel);
    const auto handle = Registry::Instance().Add(channel);
    if (handle && channel->usesPump)
    {
        try
        {
#ifdef BAOL_TEST_PROBES
            {
                std::unique_lock lock(g_pumpStartupMutex);
                if (g_holdPumpStartup)
                {
                    g_pumpStartupWaiting = true;
                    g_pumpStartupCv.wait(lock, [] { return !g_holdPumpStartup; });
                    g_pumpStartupWaiting = false;
                }
            }
#endif
            channel->StartPump();
            if (channel->network && !channel->lengthKnown)
            {
                channel->metadataThread = std::thread([channel] { channel->ResolveNetworkLength(); });
            }
        }
        catch (...)
        {
            channel->Close();
            SetError(BASS_ERROR_CREATE);
            return 0;
        }
    }
    return handle;
}
}  // namespace

}  // namespace baol::impl

extern "C"
{

    using namespace baol::impl;

    HSTREAM BASSDEF(BASS_StreamCreate)(DWORD freq, DWORD chans, DWORD flags, STREAMPROC* proc, void* user)
    {
        if (proc == nullptr || freq == 0 || chans == 0 || chans > 8)
        {
            SetError(BASS_ERROR_ILLPARAM);
            return 0;
        }
        if ((flags & BASS_SAMPLE_3D) != 0 && chans != 1)
        {
            SetError(BASS_ERROR_FORMAT);
            return 0;
        }
        if (!CheckPlayable((flags & BASS_STREAM_DECODE) != 0))
        {
            return 0;
        }

        auto channel = NewChannel(flags, BASS_CTYPE_STREAM);
        channel->freq = freq;
        channel->chans = chans;

        // Reserve the handle first: a user STREAMPROC receives it as its first
        // argument, so it must be known before the decoder is created.
        const DWORD handle = Registry::Instance().ReserveChannelHandle();

        if (proc == STREAMPROC_PUSH || proc == STREAMPROC_DUMMY)
        {
            // BASS grows the push buffer on demand and lets the application
            // bound it (BASS_ATTRIB_PUSH_LIMIT); BAOL keeps a generous cap so a
            // misbehaving producer cannot exhaust memory.
            const size_t bytesPerSample = channel->isFloat ? 4u : 2u;
            const size_t bufferBytes = static_cast<size_t>(Config().Get(BASS_CONFIG_BUFFER)) * freq * chans *
                                       bytesPerSample / 1000u;
            channel->push = std::make_unique<PushFifo>(std::max<size_t>(bufferBytes * 2u, 4u * 1024u * 1024u));
        }
        else
        {
            channel->decoder = CreateStreamProcDecoder(handle, proc, user, freq, chans, channel->isFloat);
            if (!channel->decoder)
            {
                return 0;
            }
        }

        return Registry::Instance().Attach(handle, channel) ? handle : 0;
    }

    HSTREAM BASSDEF(BASS_StreamCreateFile)(BOOL mem, const void* file, QWORD offset, QWORD length, DWORD flags)
    {
        if (!CheckPlayable((flags & BASS_STREAM_DECODE) != 0))
        {
            return 0;
        }

        std::shared_ptr<IoSource> io = OpenFileSource(file, mem != 0, offset, length);
        if (!io)
        {
            return 0;
        }

        const uint32_t forceChannels = (flags & BASS_SAMPLE_MONO) != 0 ? 1 : 0;
        int error = BASS_OK;
        auto decoder = CreateDecoder(io, &error, forceChannels, 0,
                                     (flags & BASS_MP3_IGNOREDELAY) != 0);
        if (!decoder)
        {
            SetError(error);
            return 0;
        }
        if ((flags & BASS_SAMPLE_3D) != 0 && decoder->Channels() != 1)
        {
            SetError(BASS_ERROR_FORMAT);
            return 0;
        }

        auto channel = NewChannel(flags, BASS_CTYPE_STREAM);
        channel->freq = decoder->Rate();
        channel->chans = decoder->Channels();
        channel->usesPump = !mem && !channel->isDecode && (flags & BASS_ASYNCFILE) != 0;
        if (channel->usesPump)
        {
            auto frames = decoder->LengthFrames();
            if (frames <= 0 && decoder->ProbeLength())
            {
                frames = decoder->LengthFrames();
            }
            if (frames > 0)
            {
                channel->lengthFrames = static_cast<uint64_t>(frames);
                channel->lengthKnown = true;
            }
        }
        channel->decoder = std::move(decoder);
        if (mem == 0 && file != nullptr)
        {
            channel->filename = static_cast<const char*>(file);
        }
        {
            std::lock_guard<std::mutex> lock(channel->ioMutex);
            channel->io = std::move(io);
        }
        return RegisterChannel(channel);
    }

    HSTREAM BASSDEF(BASS_StreamCreateFileUser)(DWORD system, DWORD flags, const BASS_FILEPROCS* proc, void* user)
    {
        if (system != STREAMFILE_NOBUFFER)
        {
            SetError(BASS_ERROR_ILLPARAM);
            return 0;
        }
        if (!CheckPlayable((flags & BASS_STREAM_DECODE) != 0))
        {
            return 0;
        }

        std::shared_ptr<IoSource> io = OpenUserProcSource(proc, user);
        if (!io)
        {
            return 0;
        }

        const uint32_t forceChannels = (flags & BASS_SAMPLE_MONO) != 0 ? 1 : 0;
        int error = BASS_OK;
        auto decoder = CreateDecoder(io, &error, forceChannels, 0,
                                     (flags & BASS_MP3_IGNOREDELAY) != 0);
        if (!decoder)
        {
            SetError(error);
            return 0;
        }

        auto channel = NewChannel(flags, BASS_CTYPE_STREAM);
        channel->freq = decoder->Rate();
        channel->chans = decoder->Channels();
        channel->decoder = std::move(decoder);
        // Success: from now on BASS_StreamFree must call the user's close proc.
        io->ArmClose();
        {
            std::lock_guard<std::mutex> lock(channel->ioMutex);
            channel->io = std::move(io);
        }
        return RegisterChannel(channel);
    }

    HSTREAM BASSDEF(BASS_StreamCreateURL)(const char* url, DWORD offset, DWORD flags, DOWNLOADPROC* proc, void* user)
    {
        if (url == nullptr || url[0] == '\0')
        {
            SetError(BASS_ERROR_ILLPARAM);
            return 0;
        }
        if (!CheckPlayable((flags & BASS_STREAM_DECODE) != 0))
        {
            return 0;
        }

        int error = BASS_OK;
        std::shared_ptr<IoSource> io = OpenUrlSource(url, flags, proc, user, &error,
                                Config().Get(BASS_CONFIG_NET_TIMEOUT),
                                Config().Get(BASS_CONFIG_NET_READTIMEOUT));
        if (!io)
        {
            SetError(error);
            return 0;
        }

        if (offset != 0 && !io->Seek(static_cast<int64_t>(offset)))
        {
            io->Shutdown();
            SetError(BASS_ERROR_POSITION);
            return 0;
        }

        const uint32_t forceChannels = (flags & BASS_SAMPLE_MONO) != 0 ? 1 : 0;
        auto decoder = CreateDecoder(io, &error, forceChannels, 0,
                                     (flags & BASS_MP3_IGNOREDELAY) != 0);
        if (!decoder)
        {
            io->Shutdown();
            SetError(error);
            return 0;
        }
        if ((flags & BASS_SAMPLE_3D) != 0 && decoder->Channels() != 1)
        {
            io->Shutdown();
            SetError(BASS_ERROR_FORMAT);
            return 0;
        }

        auto channel = NewChannel(flags, BASS_CTYPE_STREAM);
        channel->freq = decoder->Rate();
        channel->chans = decoder->Channels();
        const auto length = decoder->HeaderLengthFrames();
        if (length > 0)
        {
            channel->lengthFrames = static_cast<uint64_t>(length);
            channel->lengthKnown = true;
            channel->networkLengthDone = true;
        }
        channel->decoder = std::move(decoder);
        channel->filename = url;
        channel->network = true;
        channel->usesPump = !channel->isDecode;
        // Remember the download callback/user pair the stream was created with so
        // BASS_ATTRIB_DOWNLOADPROC can replace or detach it later.
        channel->downloadProc = proc;
        channel->downloadUser = user;
        {
            std::lock_guard<std::mutex> lock(channel->ioMutex);
            channel->io = std::move(io);
        }
        return RegisterChannel(channel);
    }

    BOOL BASSDEF(BASS_StreamFree)(HSTREAM handle)
    {
        return BASS_ChannelFree(handle);
    }

    QWORD BASSDEF(BASS_StreamGetFilePosition)(HSTREAM handle, DWORD mode)
    {
        auto channel = Registry::Instance().Find(handle);
        if (!channel)
        {
            SetError(BASS_ERROR_HANDLE);
            return static_cast<QWORD>(-1);
        }
        return channel->FilePosition(mode);
    }

    DWORD BASSDEF(BASS_StreamPutData)(HSTREAM handle, const void* buffer, DWORD length)
    {
        auto channel = Registry::Instance().Find(handle);
        if (!channel)
        {
            SetError(BASS_ERROR_HANDLE);
            return static_cast<DWORD>(-1);
        }
        // The channel lock guarantees the push fifo is not destroyed by a
        // concurrent BASS_StreamFree while this call is in flight.
        std::lock_guard<decltype(channel->mutex)> lock(channel->mutex);
        if (!channel->push)
        {
            SetError(BASS_ERROR_NOTAVAIL);
            return static_cast<DWORD>(-1);
        }
        if (buffer == nullptr && length == 0)
        {
            return static_cast<DWORD>(channel->push->Level());
        }
        if (buffer == nullptr)
        {
            SetError(BASS_ERROR_ILLPARAM);
            return static_cast<DWORD>(-1);
        }
        const size_t level = channel->push->Put(buffer, length);
        if (level == static_cast<size_t>(-1))
        {
            SetError(BASS_ERROR_MEM);
            return static_cast<DWORD>(-1);
        }
        return static_cast<DWORD>(level);
    }

    DWORD BASSDEF(BASS_StreamPutFileData)(HSTREAM handle, const void* buffer, DWORD length)
    {
        (void)handle;
        (void)buffer;
        (void)length;
        SetError(BASS_ERROR_NOTAVAIL);
        return static_cast<DWORD>(-1);
    }

}  // extern "C"
