// File decoding and playback: BASS_StreamCreateFile, decode channels, seeking,
// looping, positions, file positions and BASS_StreamCreateFileUser.
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

namespace
{
std::string MakeWavFile(const char* name, double seconds = 0.5, uint16_t chans = 1)
{
    const auto wav = fixtures::MakeWav(44100, chans, seconds);
    return bass_test::WriteTempFile(name, wav);
}
}  // namespace

extern "C" int BASSDEF(BAOL_TestActiveOps)(DWORD);

TEST_CASE("length probe pins a user file across concurrent free", "[file][lifetime]")
{
    struct Reader
    {
        std::vector<char> bytes;
        size_t pos{};
        HSTREAM h{};
        std::atomic<bool> entered{false};
        bool admitted{}, closing{}, freed{};
    } r;
    std::ifstream file(bass_test::TestDataPath("tone_mono_44100.ogg"), std::ios::binary);
    r.bytes.assign(std::istreambuf_iterator<char>(file), {});
    REQUIRE_FALSE(r.bytes.empty());
    BASS_FILEPROCS procs{};
    procs.length = +[](void* u) -> QWORD { return static_cast<Reader*>(u)->bytes.size(); };
    procs.seek = +[](QWORD p, void* u) -> BOOL {
        auto& r = *static_cast<Reader*>(u);
        if (p > r.bytes.size()) return FALSE;
        r.pos = static_cast<size_t>(p);
        if (r.h && !r.entered.exchange(true))
        {
            r.admitted = BAOL_TestActiveOps(r.h) == 1;
            if (r.admitted)
            {
                r.closing = fixtures::WaitFor([&] {
                    return !BASS_ChannelLock(r.h, TRUE) && BASS_ErrorGetCode() == BASS_ERROR_HANDLE;
                }, 5000);
                r.freed = BASS_StreamFree(r.h);
            }
        }
        return TRUE;
    };
    procs.read = +[](void* b, DWORD len, void* u) -> DWORD {
        auto& r = *static_cast<Reader*>(u);
        const auto n = std::min<size_t>(len, r.bytes.size() - r.pos);
        std::memcpy(b, r.bytes.data() + r.pos, n);
        r.pos += n;
        return static_cast<DWORD>(n);
    };
    r.h = BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER, BASS_STREAM_DECODE, &procs, &r);
    REQUIRE(r.h);
    std::thread probe([&] { BASS_ChannelGetLength(r.h, BASS_POS_BYTE); });
    const bool entered = fixtures::WaitFor([&] { return r.entered.load(); }, 5000);
    const bool freed = BASS_StreamFree(r.h);
    probe.join();
    REQUIRE(entered);
    REQUIRE(freed);
    REQUIRE(r.admitted);
    REQUIRE(r.closing);
    REQUIRE(r.freed);
}

TEST_CASE("decode channel from a WAV file reports BASS positions", "[file]")
{
    bass_test::Device device(0);
    const std::string path = MakeWavFile("decode.wav");

    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);

    BASS_CHANNELINFO info{};
    REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
    REQUIRE(info.freq == 44100);
    REQUIRE(info.chans == 1);
    REQUIRE((info.flags & BASS_STREAM_DECODE) != 0);

    // 0.5 s of mono 16-bit audio.
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length == 44100u * 2u / 2u);
    REQUIRE(BASS_ChannelBytes2Seconds(stream, length) == Approx(0.5).margin(0.01));
    REQUIRE(BASS_ChannelSeconds2Bytes(stream, 0.5) == length);

    // File position queries describe the file on disk.
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END) == 44u + length);
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD) == 44u + length);

    std::vector<uint8_t> buffer(4096);
    const DWORD got = BASS_ChannelGetData(stream, buffer.data(), static_cast<DWORD>(buffer.size()));
    REQUIRE(got == buffer.size());
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == got);

    // Decode channels cannot be played.
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_NOTAVAIL);

    // Seeking a decode channel resets the read position.
    REQUIRE(BASS_ChannelSetPosition(stream, 44100u / 2u * 2u, BASS_POS_BYTE) == TRUE);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == 44100u / 2u * 2u);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("decode channel can read float data and the tail of the file", "[file]")
{
    bass_test::Device device(0);
    const std::string path = MakeWavFile("decode_float.wav", 0.25);

    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0,
                                                 BASS_STREAM_DECODE | BASS_SAMPLE_FLOAT);
    REQUIRE(stream != 0);

    REQUIRE(BASS_ChannelSeconds2Bytes(stream, 1.0) == 44100u * 4u);

    std::vector<float> samples(1024);
    const DWORD got = BASS_ChannelGetData(stream, samples.data(), static_cast<DWORD>(samples.size() * sizeof(float)));
    REQUIRE(got == samples.size() * sizeof(float));
    REQUIRE(samples[0] == Approx(0.0f).margin(0.01f));

    // Drain everything: the tail is shorter than a full request.
    size_t total = got;
    for (;;)
    {
        const DWORD chunk = BASS_ChannelGetData(stream, samples.data(),
                                               static_cast<DWORD>(samples.size() * sizeof(float)));
        if (chunk == 0 || chunk == static_cast<DWORD>(-1))
        {
            break;
        }
        total += chunk;
    }
    REQUIRE(total == BASS_ChannelGetLength(stream, BASS_POS_BYTE));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("compressed formats decode through miniaudio", "[file][codec]")
{
    bass_test::Device device(0);

    struct Codec
    {
        std::string file;
        uint32_t chans;
    };
    const Codec codecs[] = {
        {bass_test::TestDataPath("tone_mono_44100.mp3"), 1},
        {bass_test::TestDataPath("tone_mono_44100.ogg"), 1},
        {bass_test::TestDataPath("tone_stereo_44100.flac"), 2},
    };

    for (const auto& codec : codecs)
    {
        INFO(codec.file);
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, codec.file.c_str(), 0, 0, BASS_STREAM_DECODE);
        INFO("BASS error " << BASS_ErrorGetCode());
        REQUIRE(stream != 0);

        BASS_CHANNELINFO info{};
        REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
        REQUIRE(info.freq == 44100);
        REQUIRE(info.chans == codec.chans);

        const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
        REQUIRE(length != static_cast<QWORD>(-1));
        REQUIRE(BASS_ChannelBytes2Seconds(stream, length) == Approx(0.5).margin(0.1));

        const auto samples = bass_test::DrainChannel(stream);
        REQUIRE(samples.size() > 10000);
        REQUIRE(bass_test::Rms(samples.data(), samples.size()) > 0.01);

        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }
}

TEST_CASE("16-bit decoding is bit-exact with the source samples", "[file]")
{
    // BASS returns the file's own samples for 16-bit PCM. This also pins the
    // float -> int16 conversion, which was verified against the reference BASS
    // implementation (any other rounding shows up as 1 LSB differences).
    bass_test::Device device(0);
    const auto wav = fixtures::MakeWav(44100, 2, 0.25, 500.0);
    const std::string path = bass_test::WriteTempFile("bitexact.wav", wav);

    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);

    const auto decoded = bass_test::DrainChannel(stream);
    REQUIRE(decoded.size() == (wav.size() - 44) / sizeof(int16_t));

    const auto* source = reinterpret_cast<const int16_t*>(wav.data() + 44);
    size_t mismatches = 0;
    for (size_t i = 0; i < decoded.size(); ++i)
    {
        if (decoded[i] != source[i])
        {
            ++mismatches;
        }
    }
    INFO("mismatching samples: " << mismatches << " of " << decoded.size());
    REQUIRE(mismatches == 0);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("MP3 gapless trimming matches BASS", "[file][codec]")
{
    // BASS trims the encoder delay and end padding of MP3 by default
    // (BASS_MP3_IGNOREDELAY disables it). The fixture is 21 Xing frames of
    // 1152 samples with LAME delay=576 / padding=1566, so the reference BASS
    // reports exactly 0.5 s = 22050 samples; the raw MPEG stream has 22 frames.
    bass_test::Device device(0);
    const std::string path = bass_test::TestDataPath("tone_mono_44100.mp3");

    SECTION("trimmed by default")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
        REQUIRE(stream != 0);
        REQUIRE(BASS_ChannelGetLength(stream, BASS_POS_BYTE) == 22050u * 2u);
        REQUIRE(BASS_ChannelBytes2Seconds(stream, BASS_ChannelGetLength(stream, BASS_POS_BYTE)) ==
                Approx(0.5).margin(0.001));
        const auto samples = bass_test::DrainChannel(stream);
        REQUIRE(samples.size() == 22050);
        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }

    SECTION("BASS_MP3_IGNOREDELAY keeps the untrimmed stream")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0,
                                                    BASS_STREAM_DECODE | BASS_MP3_IGNOREDELAY);
        REQUIRE(stream != 0);
        const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
        REQUIRE(length != static_cast<QWORD>(-1));
        REQUIRE(length > 22050u * 2u);  // includes delay + padding
        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }
}

TEST_CASE("MP3 decodes completely regardless of the read size", "[file][codec]")
{
    // Regression: the byte source hitting EOF must not be mistaken for the PCM
    // stream ending. With small reads the whole tail used to be dropped (a
    // 64-byte drain returned 64 bytes instead of the full 44 100).
    bass_test::Device device(0);
    const std::string path = bass_test::TestDataPath("tone_mono_44100.mp3");

    auto drain = [&path](DWORD chunkBytes) {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
        REQUIRE(stream != 0);
        std::vector<char> buffer(chunkBytes);
        std::vector<int16_t> pcm;
        for (;;)
        {
            const DWORD got = BASS_ChannelGetData(stream, buffer.data(), chunkBytes);
            if (got == static_cast<DWORD>(-1) || got == 0)
            {
                break;
            }
            const auto* samples = reinterpret_cast<const int16_t*>(buffer.data());
            pcm.insert(pcm.end(), samples, samples + got / sizeof(int16_t));
        }
        REQUIRE(BASS_StreamFree(stream) == TRUE);
        return pcm;
    };

    const auto reference = drain(64 * 1024);
    REQUIRE(reference.size() == 22050u);
    for (const DWORD chunk : {DWORD(64), DWORD(1024), DWORD(4096)})
    {
        const auto small = drain(chunk);
        INFO("chunk=" << chunk << " samples=" << small.size());
        REQUIRE(small.size() == reference.size());
        REQUIRE(small == reference);
    }
}

TEST_CASE("Seeking in a local MP3 does not decode it from the start", "[file][codec]")
{
    bass_test::Device device(0);
    struct Reader
    {
        std::vector<uint8_t> data;
        size_t cursor = 0;
        size_t bytesRead = 0;
    } reader;
    {
        // Repeat the audio frames after the ID3 and Info frames (offset 253).
        std::ifstream mp3(bass_test::TestDataPath("tone_mono_44100.mp3"), std::ios::binary);
        REQUIRE(mp3);
        mp3.seekg(253);
        const std::vector<uint8_t> frames{std::istreambuf_iterator<char>{mp3}, {}};
        REQUIRE(frames.size() > 1024);
        for (int i = 0; i < 200; ++i)
        {
            reader.data.insert(reader.data.end(), frames.begin(), frames.end());
        }
    }

    BASS_FILEPROCS procs{};
    procs.length = [](void* user) -> QWORD { return static_cast<Reader*>(user)->data.size(); };
    procs.read = [](void* buffer, DWORD length, void* user) -> DWORD {
        auto* r = static_cast<Reader*>(user);
        const size_t amount = std::min<size_t>(r->data.size() - r->cursor, length);
        std::memcpy(buffer, r->data.data() + r->cursor, amount);
        r->cursor += amount;
        r->bytesRead += amount;
        return static_cast<DWORD>(amount);
    };
    procs.seek = [](QWORD offset, void* user) -> BOOL {
        auto* r = static_cast<Reader*>(user);
        if (offset > r->data.size())
        {
            return FALSE;
        }
        r->cursor = static_cast<size_t>(offset);
        return TRUE;
    };

    const HSTREAM stream = BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER, BASS_STREAM_DECODE, &procs, &reader);
    REQUIRE(stream != 0);
    const auto reference = bass_test::DrainChannel(stream, 64u << 20);
    const size_t target = reference.size() * 9 / 10;

    // The first seek builds the table.
    REQUIRE(BASS_ChannelSetPosition(stream, target / 2 * sizeof(int16_t), BASS_POS_BYTE));
    reader.bytesRead = 0;
    REQUIRE(BASS_ChannelSetPosition(stream, target * sizeof(int16_t), BASS_POS_BYTE));
    INFO("read " << reader.bytesRead << " of " << reader.data.size() << " bytes");
    CHECK(reader.bytesRead < reader.data.size() / 10);

    // The table must lead to the same samples as linear decoding.
    for (const size_t from : {target, reference.size() / 3, reference.size() - 100, size_t(1000)})
    {
        INFO("from sample " << from);
        REQUIRE(BASS_ChannelSetPosition(stream, from * sizeof(int16_t), BASS_POS_BYTE));
        const auto rest = bass_test::DrainChannel(stream, 64u << 20);
        REQUIRE(rest.size() == reference.size() - from);
        CHECK(std::equal(rest.begin(), rest.end(), reference.begin() + static_cast<std::ptrdiff_t>(from)));
    }
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("decode from memory and from user file callbacks", "[file]")
{
    bass_test::Device device(0);
    auto wav = fixtures::MakeWav(44100, 1, 0.25);

    SECTION("memory")
    {
        const HSTREAM stream = BASS_StreamCreateFile(TRUE, wav.data(), 0, wav.size(), BASS_STREAM_DECODE);
        REQUIRE(stream != 0);
        REQUIRE(BASS_ChannelGetLength(stream, BASS_POS_BYTE) == 44100u * 2u / 4u);
        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }

    SECTION("BASS_FILEPROCS")
    {
        struct Reader
        {
            std::vector<uint8_t> data;
            size_t cursor = 0;
            bool closed = false;
        } reader;
        reader.data = wav;

        BASS_FILEPROCS procs{};
        procs.close = [](void* user) { static_cast<Reader*>(user)->closed = true; };
        procs.length = [](void* user) -> QWORD { return static_cast<Reader*>(user)->data.size(); };
        procs.read = [](void* buffer, DWORD length, void* user) -> DWORD {
            auto* r = static_cast<Reader*>(user);
            const size_t available = r->data.size() - r->cursor;
            const size_t amount = std::min<size_t>(available, length);
            std::memcpy(buffer, r->data.data() + r->cursor, amount);
            r->cursor += amount;
            return static_cast<DWORD>(amount);
        };
        procs.seek = [](QWORD offset, void* user) -> BOOL {
            auto* r = static_cast<Reader*>(user);
            if (offset > r->data.size())
            {
                return FALSE;
            }
            r->cursor = static_cast<size_t>(offset);
            return TRUE;
        };

        const HSTREAM stream = BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER, BASS_STREAM_DECODE, &procs, &reader);
        REQUIRE(stream != 0);
        REQUIRE(BASS_ChannelSeconds2Bytes(stream, 0.25) == 44100u * 2u / 4u);

        const auto samples = bass_test::DrainChannel(stream);
        REQUIRE(samples.size() > 1000);

        REQUIRE(BASS_StreamFree(stream) == TRUE);
        REQUIRE(reader.closed);
    }

    SECTION("a failed creation does not call the close proc")
    {
        // BASS does not close the file when stream creation fails; clients
        // (the ambient sound system) free their entry themselves in that case,
        // so closing here would double free it.
        struct Garbage
        {
            std::vector<uint8_t> data{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
            size_t cursor = 0;
            bool closed = false;
        } garbage;

        BASS_FILEPROCS procs{};
        procs.close = [](void* user) { static_cast<Garbage*>(user)->closed = true; };
        procs.length = [](void* user) -> QWORD { return static_cast<Garbage*>(user)->data.size(); };
        procs.read = [](void* buffer, DWORD length, void* user) -> DWORD {
            auto* g = static_cast<Garbage*>(user);
            const size_t amount = std::min<size_t>(g->data.size() - g->cursor, length);
            std::memcpy(buffer, g->data.data() + g->cursor, amount);
            g->cursor += amount;
            return static_cast<DWORD>(amount);
        };
        procs.seek = [](QWORD offset, void* user) -> BOOL {
            auto* g = static_cast<Garbage*>(user);
            if (offset > g->data.size())
            {
                return FALSE;
            }
            g->cursor = static_cast<size_t>(offset);
            return TRUE;
        };

        const HSTREAM stream = BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER, BASS_STREAM_DECODE,
                                                        &procs, &garbage);
        REQUIRE(stream == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_FILEFORM);
        REQUIRE(garbage.closed == false);
    }

    SECTION("BUFFER mode is rejected, as it needs BASS_StreamPutFileData")
    {
        BASS_FILEPROCS procs{};
        REQUIRE(BASS_StreamCreateFileUser(STREAMFILE_BUFFER, BASS_STREAM_DECODE, &procs, nullptr) == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }
}

TEST_CASE("playback of a file advances, ends and stops", "[file][playback]")
{
    bass_test::Device device(0);
    const std::string path = MakeWavFile("play.wav", 0.3);

    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, 0);
    REQUIRE(stream != 0);

    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length > 0);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == 0);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING);

    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));

    REQUIRE(BASS_ChannelPause(stream) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PAUSED);
    const QWORD pausedPosition = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == pausedPosition);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    // The stream must end on its own and report the end position.
    bass_test::WaitForState(stream, BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == length);

    // Playing again restarts from the beginning.
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor(
        [stream, length] {
            const QWORD position = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
            return position > 0 && position < length;
        }));

    REQUIRE(BASS_ChannelStop(stream) == TRUE);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == 0);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("looping and seeking during playback", "[file][playback]")
{
    bass_test::Device device(0);
    const std::string path = MakeWavFile("loop.wav", 0.2);

    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_SAMPLE_LOOP);
    REQUIRE(stream != 0);

    BASS_CHANNELINFO info{};
    REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
    REQUIRE((info.flags & BASS_SAMPLE_LOOP) != 0);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    // The stream loops instead of stopping: after a full duration the state is
    // still playing and the position stays inside the file.
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(fixtures::WaitFor([stream, length] {
        const QWORD position = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
        return position > 0 && position <= length;
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) <= length);

    // Turning the loop flag off lets the stream finish.
    REQUIRE(BASS_ChannelFlags(stream, 0, BASS_SAMPLE_LOOP) == 0);
    bass_test::WaitForState(stream, BASS_ACTIVE_STOPPED, 5000);

    REQUIRE(BASS_ChannelSetPosition(stream, length / 2, BASS_POS_BYTE | BASS_POS_FLUSH) == TRUE);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == length / 2);

    // Out-of-range seeks are rejected by the decoder.
    REQUIRE(BASS_ChannelSetPosition(stream, length * 4, BASS_POS_BYTE) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_POSITION);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("BASS_SYNC_END and BASS_STREAM_AUTOFREE", "[file][playback][sync]")
{
    bass_test::Device device(0);
    const std::string path = MakeWavFile("autofree.wav", 0.2);

    SECTION("end sync fires once")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, 0);
        REQUIRE(stream != 0);

        static std::atomic<int> hits{0};
        hits = 0;
        const HSYNC sync = BASS_ChannelSetSync(stream, BASS_SYNC_END | BASS_SYNC_ONETIME, 0,
                                              [](HSYNC, DWORD, DWORD, void*) { ++hits; }, nullptr);
        REQUIRE(sync != 0);

        REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
        REQUIRE(fixtures::WaitFor([] { return hits.load() > 0; }, 5000));
        REQUIRE(hits.load() == 1);
        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }

    SECTION("autofree frees the stream when it ends")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_AUTOFREE);
        REQUIRE(stream != 0);
        REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
        REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED; },
                                  5000));
        // The handle is gone after the end.
        REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED &&
                                                    BASS_ErrorGetCode() == BASS_ERROR_HANDLE; },
                                  3000));
    }

    bass_test::RemoveFile(path);
}

TEST_CASE("a file callback may free its stream without invalidating the source", "[file][lifetime]")
{
    // The decoder owns the byte source, so a BASS_FILEPROCS callback that frees
    // the stream cannot pull the source out from under the read in flight.
    bass_test::Device device(0);
    auto wav = fixtures::MakeWav(44100, 1, 0.1);

    struct State
    {
        std::vector<uint8_t> data;
        size_t cursor = 0;
        HSTREAM handle = 0;
        std::atomic<bool> freed{false};
        std::atomic<bool> readAfterFree{false};
    } state;
    state.data = wav;

    BASS_FILEPROCS procs{};
    procs.close = +[](void*) {};
    procs.length = +[](void* user) -> QWORD {
        return static_cast<QWORD>(static_cast<State*>(user)->data.size());
    };
    procs.seek = +[](QWORD offset, void* user) -> BOOL {
        auto* s = static_cast<State*>(user);
        if (offset > s->data.size())
        {
            return FALSE;
        }
        s->cursor = static_cast<size_t>(offset);
        return TRUE;
    };
    procs.read = +[](void* buffer, DWORD length, void* user) -> DWORD {
        auto* s = static_cast<State*>(user);
        // The decoder probes the file during creation, before the handle exists:
        // free only on a read that happens through the live stream.
        if (s->handle != 0 && !s->freed.exchange(true))
        {
            BASS_StreamFree(s->handle);
        }
        const size_t available = s->data.size() - s->cursor;
        const size_t amount = std::min<size_t>(length, available);
        std::memcpy(buffer, s->data.data() + s->cursor, amount);
        s->cursor += amount;
        return static_cast<DWORD>(amount);
    };

    const HSTREAM stream = BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER, BASS_STREAM_DECODE, &procs, &state);
    REQUIRE(stream != 0);
    state.handle = stream;

    std::vector<int16_t> pcm(1024);
    // Nothing may crash; the read either returns nothing (stream freed) or data.
    const DWORD got = BASS_ChannelGetData(stream, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(int16_t)));
    // The callback freed the stream while the decoder was reading it: the read
    // must report no data (not garbage) and the handle must be invalid.
    REQUIRE(got == 0);
    REQUIRE(state.freed.load());
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
    REQUIRE(BASS_StreamFree(stream) == FALSE);  // already gone
}
