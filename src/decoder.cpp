// BAOL (BASS Audio Open Library) - decoding through miniaudio (WAV / FLAC / MP3 / Vorbis).
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "miniaudio.h"

#include "internal.hpp"

// third_party/miniaudio_impl.c
extern "C" void baol_build_mp3_seek_table(ma_decoder* decoder, ma_uint32 pointCount);

namespace baol::impl
{

namespace
{
// Decoder *creation* failures follow BASS: anything the decoders cannot parse is
// BASS_ERROR_FILEFORM (never BASS_ERROR_CODEC, which BASS reserves for missing
// codecs of a recognised container).
int MaErrorToBass(ma_result result)
{
    switch (result)
    {
        case MA_SUCCESS:
            return BASS_OK;
        case MA_OUT_OF_MEMORY:
        case MA_TOO_BIG:
            return BASS_ERROR_MEM;
        case MA_ACCESS_DENIED:
            return BASS_ERROR_DENIED;
        case MA_INVALID_ARGS:
            return BASS_ERROR_ILLPARAM;
        case MA_AT_END:
        case MA_NO_DATA_AVAILABLE:
            return BASS_ERROR_EMPTY;
        case MA_NOT_IMPLEMENTED:
            return BASS_ERROR_NOTAVAIL;
        case MA_IO_ERROR:
            return BASS_ERROR_FILEOPEN;
        default:
            return BASS_ERROR_FILEFORM;
    }
}

// ---------------------------------------------------------------------------
// MP3 gapless metadata (Xing/Info + LAME tag).
//
// BASS trims the encoder delay and the end padding of MP3 streams by default
// (BASS_MP3_IGNOREDELAY disables it), which makes BASS's duration and positions
// match the original audio. BAOL reproduces that: the numbers below were
// validated against the reference implementation on the same file (BASS reports
// 22050 samples for a 0.5 s 44.1 kHz fixture where the raw MPEG stream decodes
// to 22 frames = 25344 samples).
// ---------------------------------------------------------------------------
// Latency of the MP3 synthesis filterbank (MPEG-1/2 Layer III).
constexpr uint32_t kMp3DecoderDelay = 529;

struct Mp3Gapless
{
    bool valid = false;
    uint32_t samplesPerFrame = 1152;
    uint64_t xingFrames = 0;   // audio frames according to the Xing/Info header
    uint32_t delay = 0;        // encoder delay in samples
    uint32_t padding = 0;      // end padding in samples
};

uint32_t Be32(const uint8_t* data)
{
    return (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
}

Mp3Gapless ParseMp3Gapless(IoSource* source)
{
    Mp3Gapless result;
    if (source == nullptr)
    {
        return result;
    }

    const int64_t savedCursor = source->Tell();
    std::vector<uint8_t> head(16 * 1024);
    if (!source->Seek(0))
    {
        return result;
    }
    const size_t got = source->Read(head.data(), head.size());
    source->Seek(savedCursor);
    if (got < 512)
    {
        return result;
    }
    head.resize(got);

    size_t offset = 0;
    if (head.size() > 10 && std::memcmp(head.data(), "ID3", 3) == 0)
    {
        // ID3v2 header: 10-byte header + syncsafe size.
        const size_t tagSize = (static_cast<size_t>(head[6] & 0x7F) << 21) |
                               (static_cast<size_t>(head[7] & 0x7F) << 14) |
                               (static_cast<size_t>(head[8] & 0x7F) << 7) |
                               static_cast<size_t>(head[9] & 0x7F);
        offset = 10 + tagSize;
    }

    // First MPEG audio frame sync.
    while (offset + 4 < head.size() && !(head[offset] == 0xFF && (head[offset + 1] & 0xE0) == 0xE0))
    {
        ++offset;
    }
    if (offset + 4 >= head.size())
    {
        return result;
    }

    const uint8_t version = (head[offset + 1] >> 3) & 0x03;  // 0=2.5, 2=2, 3=1
    result.samplesPerFrame = (version == 3) ? 1152 : 576;

    // The Xing/Info tag lives at a version/layer dependent offset inside the
    // first frame; searching the frame is simpler and robust.
    const size_t frameEnd = std::min(head.size(), offset + 2048);
    size_t tag = std::string::npos;
    for (size_t i = offset + 4; i + 8 <= frameEnd; ++i)
    {
        if (std::memcmp(head.data() + i, "Xing", 4) == 0 || std::memcmp(head.data() + i, "Info", 4) == 0)
        {
            tag = i;
            break;
        }
    }
    if (tag == std::string::npos)
    {
        return result;
    }

    const uint32_t flags = Be32(head.data() + tag + 4);
    size_t pos = tag + 8;
    if ((flags & 1) != 0 && pos + 4 <= head.size())
    {
        result.xingFrames = Be32(head.data() + pos);
        pos += 4;
    }
    if ((flags & 2) != 0)
    {
        pos += 4;
    }
    if ((flags & 4) != 0 && pos + 100 <= head.size())
    {
        pos += 100;
    }
    if ((flags & 8) != 0)
    {
        pos += 4;
    }

    // LAME extension: "LAME"/"Lavc"/"Lavf"/"GOGO" followed by the delay/padding
    // field at offset 21 (3 bytes: 12 bits delay, 12 bits padding).
    if (pos + 24 <= head.size())
    {
        const uint8_t* encoder = head.data() + pos;
        if ((std::memcmp(encoder, "LAME", 4) == 0) || (std::memcmp(encoder, "Lavc", 4) == 0) ||
            (std::memcmp(encoder, "Lavf", 4) == 0) || (std::memcmp(encoder, "GOGO", 4) == 0))
        {
            const uint8_t* gapless = encoder + 21;
            result.delay = static_cast<uint32_t>((gapless[0] << 4) | (gapless[1] >> 4));
            result.padding = static_cast<uint32_t>(((gapless[1] & 0x0F) << 8) | gapless[2]);
        }
    }

    result.valid = result.xingFrames > 0 || result.delay > 0 || result.padding > 0;
    return result;
}

class MaDecoder final : public Decoder
{
public:
    ~MaDecoder() override
    {
        ma_decoder_uninit(&_decoder);
        // _source is destroyed after the decoder, as required.
    }

    bool Open(std::shared_ptr<IoSource> source,
              int* error,
              uint32_t forceChannels,
              uint32_t forceRate,
              bool ignoreMp3Delay)
    {
        _source = std::move(source);

        // Native channel count and sample rate are kept; OpenAL resamples per
        // source, so BAOL never has to. Only the sample format is converted.
        ma_decoder_config config = ma_decoder_config_init(ma_format_f32, forceChannels, forceRate);
        config.ditherMode = ma_dither_mode_none;
        config.channelMixMode = ma_channel_mix_mode_simple;

        bool hasFrameCount = false;
        if (IsUrlSource(_source.get()))
        {
            char magic[4]{};
            const auto is = [&magic](const char* tag) { return std::memcmp(magic, tag, sizeof(magic)) == 0; };
            _fullReads = true;
            ReadSource(magic, sizeof(magic));
            _source->Seek(0);
            hasFrameCount = is("RIFF") || is("RF64") || is("riff") || is("fLaC");
            // miniaudio takes a short read for the end of the data, but a URL
            // returns what has arrived so far: a WAV would lose a part of a
            // frame, and a header would be rejected. MP3 copes with short reads
            // and asks for 64 KiB at once, too much to wait for on a live stream.
            _fullReads = hasFrameCount || is("RIFX") || is("FORM") || is("OggS");
        }

        const ma_result result = ma_decoder_init(&MaDecoder::OnRead, &MaDecoder::OnSeek, this, &config, &_decoder);
        if (result != MA_SUCCESS)
        {
            if (error != nullptr)
            {
                *error = MaErrorToBass(result);
            }
            return false;
        }

        _channels = _decoder.outputChannels;
        _rate = _decoder.outputSampleRate;
        if (_channels == 0)
        {
            _channels = 1;
        }
        if (_rate == 0)
        {
            _rate = 44100;
        }

        if (!ignoreMp3Delay)
        {
            ApplyMp3Gapless();
        }
        if (hasFrameCount)
        {
            // WAV and FLAC expose a frame count from their header. Do not ask
            // miniaudio for an MP3 length here: without Xing it scans the file.
            _headerFrames = LengthFrames();
        }
        return true;
    }

    // Skips the Xing frame + encoder delay and reports the padded-off length, so
    // that durations and positions match BASS.
    void ApplyMp3Gapless()
    {
        const Mp3Gapless gapless = ParseMp3Gapless(_source.get());
        if (!gapless.valid)
        {
            return;
        }

        const int64_t audioFrames =
            gapless.xingFrames > 0 ? static_cast<int64_t>(gapless.xingFrames * gapless.samplesPerFrame) : -1;

        // Some decoders emit the Xing frame as audio as well; drop those extra
        // frames in addition to the encoder delay.
        uint64_t extra = 0;
        if (IsUrlSource(_source.get()))
        {
            // The bundled dr_mp3 emits the leading Xing/Info frame as PCM.
            // Counting decoder frames here would scan to EOF on an HTTP stream.
            extra = gapless.samplesPerFrame;
        }
        else if (audioFrames > 0)
        {
            ma_uint64 decoded = 0;
            if (ma_decoder_get_length_in_pcm_frames(&_decoder, &decoded) == MA_SUCCESS &&
                decoded > static_cast<uint64_t>(audioFrames))
            {
                extra = decoded - static_cast<uint64_t>(audioFrames);
            }
        }

        // The MPEG-1 Layer III synthesis filterbank has an intrinsic 529 sample
        // latency that dr_mp3/minimp3 does not compensate for, while the reference
        // BASS decoder does. Verified on the same file: with this compensation the
        // decoded output matches BASS to <0.03 LSB RMS (-101 dB re signal).
        _skipFrames = extra + gapless.delay + kMp3DecoderDelay;
        _skipRemaining = _skipFrames;

        if (audioFrames > 0)
        {
            const int64_t trimmed = audioFrames - static_cast<int64_t>(gapless.delay) -
                                    static_cast<int64_t>(gapless.padding);
            if (trimmed > 0)
            {
                _gaplessFrames = static_cast<uint64_t>(trimmed);
            }
        }
    }

    size_t Read(float* dst, size_t frames) override
    {
        if (frames == 0 || _atEnd)
        {
            return 0;
        }

        if (_skipRemaining > 0)
        {
            SkipLeadingFrames();
        }

        if (_gaplessFrames > 0)
        {
            const uint64_t delivered = _framesDelivered;
            if (delivered >= _gaplessFrames)
            {
                _atEnd = true;
                return 0;
            }
            frames = static_cast<size_t>(std::min<uint64_t>(frames, _gaplessFrames - delivered));
        }

        ma_uint64 read = 0;
        const ma_result result = ma_decoder_read_pcm_frames(&_decoder, dst, frames, &read);
        if (result != MA_SUCCESS && result != MA_AT_END)
        {
            _atEnd = true;
            return 0;
        }
        if (read == 0)
        {
            // Some backends know their length and report the end without reading
            // past the last frame; treat that exactly like a source level EOF.
            _atEnd = true;
            return 0;
        }
        _framesDelivered += read;
        return static_cast<size_t>(read);
    }

    bool SeekFrame(uint64_t frame) override
    {
        if (frame > UINT64_MAX - _skipFrames)
        {
            return false;
        }
        const uint64_t target = frame + _skipFrames;
        // Without a seek table miniaudio decodes an MP3 from the start on every
        // seek. Building one reads the whole source, so do it only when a seek
        // needs it, and never for a URL: it would wait for the download.
        if (frame > 0 && !_seekTableTried && !IsUrlSource(_source.get()))
        {
            _seekTableTried = true;
            baol_build_mp3_seek_table(&_decoder, 256);
        }
        if (ma_decoder_seek_to_pcm_frame(&_decoder, target) != MA_SUCCESS)
        {
            return false;
        }
        _atEnd = false;
        _framesDelivered = frame;
        _skipRemaining = 0;  // the seek already positioned past the skip area
        return true;
    }

    int64_t LengthFrames() const override
    {
        if (_gaplessFrames > 0)
        {
            return static_cast<int64_t>(_gaplessFrames);
        }
        ma_uint64 length = 0;
        if (ma_decoder_get_length_in_pcm_frames(const_cast<ma_decoder*>(&_decoder), &length) == MA_SUCCESS &&
            length > 0)
        {
            return static_cast<int64_t>(length);
        }
        // stb_vorbis (push mode) cannot report a length at all, and some other
        // backends report 0 for streams they cannot measure.
        return _probedFrames > 0 ? _probedFrames : -1;
    }

    int64_t HeaderLengthFrames() const override
    {
        return _gaplessFrames > 0 ? static_cast<int64_t>(_gaplessFrames) : _headerFrames;
    }

    bool ProbeLength() override
    {
        if (_probedFrames > 0)
        {
            return true;
        }
        if (_source == nullptr)
        {
            return false;
        }
        const int64_t size = _source->Length();
        if (size <= 0)
        {
            return false;
        }
        // Only probe complete data: a network source would block on the tail.
        if (_source->Downloaded() < size)
        {
            return false;
        }

        const int64_t savedCursor = _source->Tell();
        bool found = false;
        uint64_t granule = 0;

        uint8_t head[4] = {0, 0, 0, 0};
        if (_source->Seek(0) && _source->Read(head, sizeof(head)) == sizeof(head) &&
            std::memcmp(head, "OggS", 4) == 0)
        {
            // The last Ogg page carries the total sample count in its granule
            // position, so only the tail of the file has to be scanned.
            constexpr int64_t kTail = 128 * 1024;
            const int64_t start = size > kTail ? size - kTail : 0;
            std::vector<uint8_t> tail(static_cast<size_t>(size - start));
            if (_source->Seek(start) && _source->Read(tail.data(), tail.size()) == tail.size())
            {
                for (size_t offset = 0; offset + 27 <= tail.size(); ++offset)
                {
                    if (std::memcmp(tail.data() + offset, "OggS", 4) != 0)
                    {
                        continue;
                    }
                    int64_t pageGranule = 0;
                    for (int i = 0; i < 8; ++i)
                    {
                        pageGranule |= static_cast<int64_t>(tail[offset + 6 + static_cast<size_t>(i)])
                                       << (8 * i);
                    }
                    if (pageGranule > 0 && static_cast<uint64_t>(pageGranule) > granule)
                    {
                        granule = static_cast<uint64_t>(pageGranule);
                        found = true;
                    }
                }
            }
        }

        _source->Seek(savedCursor);
        if (!found)
        {
            return false;
        }
        _probedFrames = static_cast<int64_t>(granule);
        return true;
    }

    uint32_t Channels() const override { return _channels; }
    uint32_t Rate() const override { return _rate; }
    bool Ended() const override { return _atEnd; }

    int64_t SourcePosition() const override
    {
        return _source != nullptr ? _source->Tell() : 0;
    }

private:
    size_t ReadSource(void* buffer, size_t bytes)
    {
        size_t got = _source->Read(buffer, bytes);
        while (_fullReads && got > 0 && got < bytes)
        {
            const size_t more = _source->Read(static_cast<uint8_t*>(buffer) + got, bytes - got);
            if (more == 0)
            {
                break;
            }
            got += more;
        }
        return got;
    }

    void SkipLeadingFrames()
    {
        const size_t chunkFrames = 4096;
        std::vector<float> scratch(chunkFrames * std::max<uint32_t>(_channels, 1u));
        while (_skipRemaining > 0)
        {
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>(_skipRemaining, static_cast<uint64_t>(chunkFrames)));
            ma_uint64 read = 0;
            if (ma_decoder_read_pcm_frames(&_decoder, scratch.data(), want, &read) != MA_SUCCESS || read == 0)
            {
                _atEnd = true;
                _skipRemaining = 0;
                return;
            }
            _skipRemaining -= read;
        }
    }

    static ma_result OnRead(ma_decoder* decoder, void* buffer, size_t bytesToRead, size_t* bytesRead)
    {
        auto* self = static_cast<MaDecoder*>(decoder->pUserData);
        if (bytesRead != nullptr)
        {
            *bytesRead = 0;
        }
        if (self == nullptr || self->_source == nullptr)
        {
            return MA_AT_END;
        }
        const size_t got = self->ReadSource(buffer, bytesToRead);
        if (bytesRead != nullptr)
        {
            *bytesRead = got;
        }
        if (got == 0)
        {
            // The *byte* source is exhausted, which is not the same as the PCM
            // stream being exhausted: the decoder may still hold frames it
            // buffered while parsing. Read() learns about the real end from the
            // result of ma_decoder_read_pcm_frames, so _atEnd must not be set
            // here - doing so silently truncated the tail of a file whose source
            // hit EOF during a small read.
            return MA_AT_END;
        }
        return MA_SUCCESS;
    }

    static ma_result OnSeek(ma_decoder* decoder, ma_int64 offset, ma_seek_origin origin)
    {
        auto* self = static_cast<MaDecoder*>(decoder->pUserData);
        if (self == nullptr || self->_source == nullptr)
        {
            return MA_BAD_SEEK;
        }
        int64_t target = 0;
        switch (origin)
        {
            case ma_seek_origin_start:
                target = offset;
                break;
            case ma_seek_origin_current:
                target = self->_source->Tell() + offset;
                break;
            case ma_seek_origin_end: {
                const int64_t length = self->_source->Length();
                if (length < 0)
                {
                    return MA_BAD_SEEK;
                }
                target = length + offset;
                break;
            }
            default:
                return MA_BAD_SEEK;
        }
        if (!self->_source->Seek(target))
        {
            return MA_BAD_SEEK;
        }
        self->_atEnd = false;
        return MA_SUCCESS;
    }

    ma_decoder _decoder{};
    // Owned, not borrowed: a decoder may outlive the channel's own reference
    // (a STREAMPROC/FILEPROCS callback can free the stream while a read is in
    // flight), and miniaudio calls back into the source after the callback
    // returns.
    std::shared_ptr<IoSource> _source;
    uint32_t _channels = 1;
    uint32_t _rate = 44100;
    bool _atEnd = false;
    bool _seekTableTried = false;
    bool _fullReads = false;
    int64_t _probedFrames = 0;
    int64_t _headerFrames = -1;
    uint64_t _skipFrames = 0;
    uint64_t _skipRemaining = 0;
    uint64_t _gaplessFrames = 0;
    uint64_t _framesDelivered = 0;
};

}  // namespace

std::unique_ptr<Decoder> CreateDecoder(std::shared_ptr<IoSource> source,
                                       int* error,
                                       uint32_t forceChannels,
                                       uint32_t forceRate,
                                       bool ignoreMp3Delay)
{
    if (source == nullptr)
    {
        if (error != nullptr)
        {
            *error = BASS_ERROR_ILLPARAM;
        }
        return nullptr;
    }
    auto decoder = std::make_unique<MaDecoder>();
    if (!decoder->Open(source, error, forceChannels, forceRate, ignoreMp3Delay))
    {
        return nullptr;
    }
    return decoder;
}

// ---------------------------------------------------------------------------
// STREAMPROC-backed decoder
// ---------------------------------------------------------------------------
namespace
{
class StreamProcDecoder final : public Decoder
{
public:
    StreamProcDecoder(DWORD handle, STREAMPROC* proc, void* user, uint32_t freq, uint32_t chans, bool isFloat)
        : _handle(handle), _proc(proc), _user(user), _freq(freq), _chans(chans), _isFloat(isFloat)
    {
        _bytes.resize(static_cast<size_t>(freq) * chans * (isFloat ? 4u : 2u) / 10u + 64u);
    }

    size_t Read(float* dst, size_t frames) override
    {
        if (_ended || _proc == nullptr)
        {
            return 0;
        }
        const size_t bytesPerFrame = (_isFloat ? 4u : 2u) * _chans;
        const size_t wanted = frames * bytesPerFrame;
        if (_bytes.size() < wanted)
        {
            _bytes.resize(wanted);
        }

        DWORD got = _proc(_handle, _bytes.data(), static_cast<DWORD>(wanted), _user);
        if (got == static_cast<DWORD>(-1))
        {
            _ended = true;
            SetError(BASS_ERROR_UNKNOWN);
            return 0;
        }
        if ((got & BASS_STREAMPROC_END) != 0)
        {
            _ended = true;
            got &= ~BASS_STREAMPROC_END;
        }
        const size_t framesRead = std::min<size_t>(frames, got / bytesPerFrame);
        if (_isFloat)
        {
            std::memcpy(dst, _bytes.data(), framesRead * _chans * sizeof(float));
        }
        else
        {
            const auto* in = reinterpret_cast<const int16_t*>(_bytes.data());
            for (size_t i = 0; i < framesRead * _chans; ++i)
            {
                dst[i] = static_cast<float>(in[i]) / 32768.0f;
            }
        }
        if (framesRead < frames && _ended)
        {
            // Report the tail first; subsequent reads return 0.
        }
        return framesRead;
    }

    bool SeekFrame(uint64_t) override { return false; }
    int64_t LengthFrames() const override { return -1; }
    uint32_t Channels() const override { return _chans; }
    uint32_t Rate() const override { return _freq; }
    bool Ended() const override { return _ended; }
    void Reset() { _ended = false; }

private:
    DWORD _handle;
    STREAMPROC* _proc;
    void* _user;
    uint32_t _freq;
    uint32_t _chans;
    bool _isFloat;
    bool _ended = false;
    std::vector<uint8_t> _bytes;
};
}  // namespace

std::unique_ptr<Decoder> CreateStreamProcDecoder(DWORD handle,
                                                 STREAMPROC* proc,
                                                 void* user,
                                                 uint32_t freq,
                                                 uint32_t chans,
                                                 bool isFloat)
{
    return std::make_unique<StreamProcDecoder>(handle, proc, user, freq, chans, isFloat);
}

}  // namespace baol::impl
