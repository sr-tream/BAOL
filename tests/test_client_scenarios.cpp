// End-to-end scenarios: the call patterns a real streaming/voice-chat client uses
// (push streams, network soundtracks, software effects, slides and syncs). Each
// test drives the public BASS API only, exactly as an application would.
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

namespace
{
constexpr DWORD kVoiceRate = 48000;
constexpr size_t kMaxVoiceFrameSamples = 48000u * 1200u / 10000u;  // 20 ms at 48 kHz

std::vector<int16_t> MakeVoiceFrame(size_t frames)
{
    std::vector<int16_t> samples(frames);
    for (size_t i = 0; i < frames; ++i)
    {
        samples[i] = static_cast<int16_t>(9000 * std::sin(2.0 * M_PI * 220.0 * static_cast<double>(i) / kVoiceRate));
    }
    return samples;
}

// The push guard a voice-chat client uses: never queue more than the stream's
// buffer budget, accounting for both the push buffer and the playback buffer.
bool PushVoiceSafely(HSTREAM stream, const int16_t* pcm, size_t bytes, size_t maxBufferedBytes)
{
    const DWORD pending = BASS_StreamPutData(stream, nullptr, 0);
    if (pending == static_cast<DWORD>(-1))
    {
        return false;
    }
    const DWORD playback = BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE);
    if (playback == static_cast<DWORD>(-1))
    {
        return false;
    }
    if (pending > maxBufferedBytes || playback > maxBufferedBytes - pending ||
        bytes > maxBufferedBytes - pending - playback)
    {
        return true;  // dropped, not an error
    }
    return BASS_StreamPutData(stream, pcm, static_cast<DWORD>(bytes)) != static_cast<DWORD>(-1);
}
}  // namespace

TEST_CASE("voice stream: create, NOBUFFER, push and play", "[client]")
{
    bass_test::Device device(0, kVoiceRate);

    // Voice stream setup
    const HSTREAM stream = BASS_StreamCreate(kVoiceRate, 1, BASS_SAMPLE_3D, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_NOBUFFER, 1) == TRUE);

    const size_t maxBufferedBytes = static_cast<size_t>(kVoiceRate) * sizeof(int16_t) / 2;
    const auto frame = MakeVoiceFrame(kMaxVoiceFrameSamples / 4);
    const size_t bytes = frame.size() * sizeof(int16_t);

    REQUIRE(PushVoiceSafely(stream, frame.data(), bytes, maxBufferedBytes));
    REQUIRE(PushVoiceSafely(stream, frame.data(), bytes, maxBufferedBytes));

    // Play, then the channel is either PLAYING or STALLED.
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    const DWORD active = BASS_ChannelIsActive(stream);
    REQUIRE((active == BASS_ACTIVE_PLAYING || active == BASS_ACTIVE_STALLED));

    REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));

    // Pause/resume from the caller's channel bookkeeping.
    REQUIRE(BASS_ChannelPause(stream) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PAUSED);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("player initialisation, volume and mute", "[client]")
{
    bass_test::Device device(0, kVoiceRate);

    // Player initialisation
    REQUIRE(BASS_SetConfig(BASS_CONFIG_3DALGORITHM, BASS_3DALG_FULL) == TRUE);
    REQUIRE(BASS_SetConfig(BASS_CONFIG_NET_READTIMEOUT, 10000) == TRUE);
    REQUIRE(BASS_SetConfigPtr(BASS_CONFIG_NET_AGENT, "baol-client/1.0") == TRUE);
    REQUIRE(BASS_Set3DFactors(1.0f, 0.6f, 1.0f) == TRUE);
    const BASS_3DVECTOR front{0.0f, -1.0f, 0.0f};
    const BASS_3DVECTOR top{0.0f, 0.0f, 1.0f};
    REQUIRE(BASS_Set3DPosition(nullptr, nullptr, &front, &top) == TRUE);
    BASS_Apply3D();

    // Clients check that BASS and BASS_FX report the same major version.
    REQUIRE(HIWORD(BASS_FX_GetVersion()) == BASSVERSION);

    // Muting toggles the global stream volume.
    REQUIRE(BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, 0) == TRUE);
    REQUIRE(BASS_GetConfig(BASS_CONFIG_GVOL_STREAM) == 0);
    REQUIRE(BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, 10000) == TRUE);
    REQUIRE(BASS_GetConfig(BASS_CONFIG_GVOL_STREAM) == 10000);
}

TEST_CASE("a device can be selected by its driver name", "[client]")
{
    // Iterate BASS_GetDeviceInfo and skip devices with a NULL driver (the
    // "no sound" device), then initialise the first real one.
    DWORD selected = static_cast<DWORD>(-1);
    for (DWORD index = 0;; ++index)
    {
        BASS_DEVICEINFO info{};
        if (BASS_GetDeviceInfo(index, &info) == 0)
        {
            break;
        }
        if (info.driver == nullptr)
        {
            continue;
        }
        if (selected == static_cast<DWORD>(-1))
        {
            selected = index;
        }
    }
    REQUIRE(selected != static_cast<DWORD>(-1));

    // That device index must be usable for BASS_Init.
    INFO("initialising device index " << selected);
    REQUIRE(BASS_Init(static_cast<int>(selected), 44100, BASS_DEVICE_3D, nullptr, nullptr) == TRUE);
    REQUIRE(BASS_Free() == TRUE);
}

TEST_CASE("vehicle interior muffle effect on a 3D stream", "[client][fx]")
{
    bass_test::Device device(0, kVoiceRate, BASS_DEVICE_3D);

    const HSTREAM stream = BASS_StreamCreate(kVoiceRate, 1, BASS_SAMPLE_3D | BASS_SAMPLE_MONO,
                                             STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_NORMAL, 3.0f, 75.0f, -1, -1, -1.0f) == TRUE);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    // Attach the muffle filter
    const HFX fx = BASS_ChannelSetFX(stream, BASS_FX_BFX_BQF, 0);
    REQUIRE(fx != 0);

    BASS_BFX_BQF effect{};
    effect.lChannel = BASS_BFX_CHANALL;
    effect.lFilter = BASS_BFX_BQF_LOWPASS;
    effect.fCenter = 700.0f;
    effect.fBandwidth = 0.0f;
    effect.fGain = 0.0f;
    effect.fQ = 0.8f;
    effect.fS = 0.0f;
    REQUIRE(BASS_FXSetParameters(fx, &effect) == TRUE);

    // The muffle ramp: animate fCenter from 700 Hz to 22050 Hz.
    for (int step = 0; step <= 10; ++step)
    {
        const float t = static_cast<float>(step) / 10.0f;
        effect.fCenter = 22050.0f + (700.0f - 22050.0f) * std::sin(t * 1.5707964f);
        REQUIRE(BASS_FXSetParameters(fx, &effect) == TRUE);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    BASS_BFX_BQF readBack{};
    REQUIRE(BASS_FXGetParameters(fx, &readBack) == TRUE);
    REQUIRE(readBack.lChannel == BASS_BFX_CHANALL);

    // Remove the filter again
    effect.fCenter = 22050.0f;
    effect.fQ = 0.707f;
    REQUIRE(BASS_FXSetParameters(fx, &effect) == TRUE);
    REQUIRE(BASS_ChannelRemoveFX(stream, fx) == TRUE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("fade-out with a one-time slide sync", "[client][sync]")
{
    bass_test::Device device(0, 44100);
    const auto wav = fixtures::MakeWav(44100, 1, 1.0);
    const std::string path = bass_test::WriteTempFile("ambient.wav", wav);

    struct Reader
    {
        std::vector<uint8_t> data;
        size_t cursor = 0;
    } reader;
    reader.data = wav;

    BASS_FILEPROCS procs{};
    procs.close = [](void*) {};
    procs.length = [](void* user) -> QWORD { return static_cast<Reader*>(user)->data.size(); };
    procs.read = [](void* buffer, DWORD length, void* user) -> DWORD {
        auto* r = static_cast<Reader*>(user);
        const size_t amount = std::min<size_t>(r->data.size() - r->cursor, length);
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

    const HSTREAM stream = BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER, BASS_SAMPLE_LOOP, &procs, &reader);
    REQUIRE(stream != 0);

    // Fade in with a volume slide.
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, 0.0f) == TRUE);
    REQUIRE(BASS_ChannelSlideAttribute(stream, BASS_ATTRIB_VOL, 0.8f, 100) == TRUE);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelIsSliding(stream, BASS_ATTRIB_VOL) == FALSE; }));

    float volume = 0.0f;
    REQUIRE(BASS_ChannelGetAttribute(stream, BASS_ATTRIB_VOL, &volume) == TRUE);
    REQUIRE(volume == Approx(0.8f).margin(0.02f));

    // Stopping with a fade: a one-time slide sync frees the stream when the
    // fade ends.
    static std::atomic<int> freeCalls{0};
    freeCalls = 0;
    const HSYNC sync = BASS_ChannelSetSync(stream, BASS_SYNC_ONETIME | BASS_SYNC_SLIDE, 0,
                                          [](HSYNC, DWORD channel, DWORD, void*) {
                                              ++freeCalls;
                                              BASS_StreamFree(channel);
                                          },
                                          nullptr);
    REQUIRE(sync != 0);
    REQUIRE(BASS_ChannelSlideAttribute(stream, BASS_ATTRIB_VOL, 0.0f, 100) == TRUE);

    REQUIRE(fixtures::WaitFor([] { return freeCalls.load() > 0; }, 3000));
    REQUIRE(freeCalls.load() == 1);
    REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED &&
                                                BASS_ErrorGetCode() == BASS_ERROR_HANDLE; }));

    bass_test::RemoveFile(path);
}

TEST_CASE("browser audio path: float 3D push stream", "[client]")
{
    bass_test::Device device(0, 48000, BASS_DEVICE_3D);

    // Browser audio stream started
    const HSTREAM stream = BASS_StreamCreate(48000, 1, BASS_SAMPLE_3D | BASS_SAMPLE_FLOAT,
                                             STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, 0.0f) == TRUE);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    // Per packet: volume, 3D position and attributes
    const BASS_3DVECTOR position{1.0f, 2.0f, 3.0f};
    const BASS_3DVECTOR orientation{0.0f, 1.0f, 0.0f};
    const BASS_3DVECTOR velocity{0.1f, 0.0f, 0.0f};
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, 0.5f) == TRUE);
    REQUIRE(BASS_ChannelSet3DPosition(stream, &position, &orientation, &velocity) == TRUE);
    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_NORMAL, 3.0f, 75.0f, -1, -1, -1.0f) == TRUE);
    BASS_Apply3D();

    std::vector<float> frames(480 * 2, 0.1f);  // a stereo packet pushed as mono
    for (int packet = 0; packet < 20; ++packet)
    {
        REQUIRE(BASS_StreamPutData(stream, frames.data(),
                                   static_cast<DWORD>(frames.size() / 2 * sizeof(float))) !=
                static_cast<DWORD>(-1));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));

    // Non-3D processing switch.
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, 1.0f) == TRUE);
    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_OFF, -1.0f, -1.0f, -1, -1, -1.0f) == TRUE);
    BASS_Apply3D();

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("URL soundtrack lifecycle", "[client][net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.6);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(5));
    REQUIRE(server.Start());

    // Create the stream and observe its connection state.
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream != 0);

    // The caller reads the duration as soon as the stream exists.
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length != static_cast<QWORD>(-1));
    const double duration = BASS_ChannelBytes2Seconds(stream, length);
    REQUIRE(duration == Approx(0.6).margin(0.05));

    // Play with a playback offset (the caller joined the stream late).
    const QWORD offsetBytes = BASS_ChannelSeconds2Bytes(stream, duration / 2.0);
    REQUIRE(BASS_ChannelSetPosition(stream, offsetBytes, BASS_POS_BYTE) == TRUE);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor(
        [stream, offsetBytes] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) >= offsetBytes; }));

    // Download completion is observable through the file positions.
    REQUIRE(fixtures::WaitFor([stream] {
        const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
        const QWORD end = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END);
        return downloaded != static_cast<QWORD>(-1) && end != static_cast<QWORD>(-1) && downloaded >= end;
    }, 8000));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("concurrent channel churn does not deadlock", "[client][threading]")
{
    bass_test::Device device(0, 48000);

    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (int workerIndex = 0; workerIndex < 4; ++workerIndex)
    {
        workers.emplace_back([&failed] {
            const std::vector<int16_t> frame(960, 1000);
            for (int i = 0; i < 40; ++i)
            {
                const HSTREAM stream = BASS_StreamCreate(48000, 1, 0, STREAMPROC_PUSH, nullptr);
                if (stream == 0)
                {
                    failed = true;
                    continue;
                }
                BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, 0.5f);
                BASS_StreamPutData(stream, frame.data(), static_cast<DWORD>(frame.size() * sizeof(int16_t)));
                BASS_ChannelPlay(stream, FALSE);
                BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
                BASS_ChannelIsActive(stream);
                BASS_StreamFree(stream);
            }
        });
    }
    for (auto& worker : workers)
    {
        worker.join();
    }
    REQUIRE_FALSE(failed.load());
}
