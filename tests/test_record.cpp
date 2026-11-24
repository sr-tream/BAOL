// Recording: ALC capture through the BASS recording API (microphone path).
#include <atomic>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

namespace
{
struct RecordSink
{
    std::atomic<int> calls{0};
    std::atomic<size_t> bytes{0};
    std::atomic<bool> stopAfterOne{false};
    // Catch2 assertions are not thread-safe, so the capture thread only records
    // the observation and the test thread asserts on it.
    std::atomic<bool> sawNullBuffer{false};

    static BOOL CALLBACK Proc(HRECORD, const void* buffer, DWORD length, void* user)
    {
        auto* sink = static_cast<RecordSink*>(user);
        if (buffer == nullptr)
        {
            sink->sawNullBuffer = true;
        }
        sink->calls++;
        sink->bytes += length;
        return sink->stopAfterOne.load() ? FALSE : TRUE;
    }
};

bool CaptureAvailable()
{
    BASS_DEVICEINFO info{};
    return BASS_RecordGetDeviceInfo(0, &info) != 0;
}
}  // namespace

TEST_CASE("recording devices enumerate with BASS recording flags", "[record]")
{
    BASS_DEVICEINFO info{};
    if (BASS_RecordGetDeviceInfo(0, &info) == 0)
    {
        SUCCEED("no ALC capture device on this host");
        return;
    }

    REQUIRE(info.name != nullptr);
    REQUIRE((info.flags & BASS_DEVICE_ENABLED) != 0);
    REQUIRE((info.flags & BASS_DEVICE_TYPE_MASK) == BASS_DEVICE_TYPE_MICROPHONE);

    // The usual client-side filter: enabled microphone-like inputs.
    int count = 0;
    for (DWORD index = 0;; ++index)
    {
        BASS_DEVICEINFO device{};
        if (BASS_RecordGetDeviceInfo(index, &device) == 0)
        {
            break;
        }
        if ((device.flags & BASS_DEVICE_ENABLED) != 0 && device.driver != nullptr)
        {
            ++count;
        }
        REQUIRE(index < 64);
    }
    REQUIRE(count >= 1);
}

TEST_CASE("record start, callback delivery, volume FX and stop", "[record]")
{
    if (!CaptureAvailable())
    {
        SUCCEED("no ALC capture device on this host");
        return;
    }

    bass_test::Device device(0);
    REQUIRE(BASS_RecordInit(-1) == TRUE);
    REQUIRE(BASS_RecordInit(-1) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ALREADY);

    BASS_RECORDINFO recordInfo{};
    REQUIRE(BASS_RecordGetInfo(&recordInfo) == TRUE);
    REQUIRE(recordInfo.inputs >= 1);

    // MAKELONG(BASS_RECORD_PAUSE, 20): start paused with a 20 ms period, the
    // layout a recorder client uses.
    RecordSink sink;
    const HRECORD handle = BASS_RecordStart(48000, 1, MAKELONG(BASS_RECORD_PAUSE, 20),
                                            &RecordSink::Proc, &sink);
    REQUIRE(handle != 0);
    REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_PAUSED);

    // The recorder sets the microphone gain through BASS_FX_VOLUME.
    const HFX volumeFx = BASS_ChannelSetFX(handle, BASS_FX_VOLUME, 0);
    REQUIRE(volumeFx != 0);
    BASS_FX_VOLUME_PARAM volume{};
    volume.fTarget = 1.5f;
    volume.fCurrent = -1.0f;
    volume.fTime = 0.0f;
    volume.lCurve = 0;
    REQUIRE(BASS_FXSetParameters(volumeFx, &volume) == TRUE);

    REQUIRE(BASS_ChannelPlay(handle, FALSE) == TRUE);
    REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_PLAYING);

    const bool delivered = fixtures::WaitFor([&sink] { return sink.calls.load() > 0; }, 2000);
    if (!delivered)
    {
        // A capture device that produces no samples (headless CI) must not fail
        // the suite, but the API state must still be sane.
        WARN("capture device produced no samples");
    }
    else
    {
        REQUIRE(sink.bytes.load() > 0);
        // 20 ms period at 48 kHz mono 16-bit = 1920 bytes per callback.
        REQUIRE(sink.bytes.load() % 1920 == 0);
        REQUIRE(sink.sawNullBuffer.load() == false);
    }

    REQUIRE(BASS_ChannelPause(handle) == TRUE);
    REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_PAUSED);
    REQUIRE(BASS_ChannelStop(handle) == TRUE);
    REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_STOPPED);

    REQUIRE(BASS_ChannelFree(handle) == TRUE);
    REQUIRE(BASS_RecordFree() == TRUE);
}

TEST_CASE("record callback returning FALSE stops recording", "[record]")
{
    if (!CaptureAvailable())
    {
        SUCCEED("no ALC capture device on this host");
        return;
    }

    bass_test::Device device(0);
    REQUIRE(BASS_RecordInit(-1) == TRUE);

    RecordSink sink;
    sink.stopAfterOne = true;
    const HRECORD handle = BASS_RecordStart(44100, 2, MAKELONG(0, 20), &RecordSink::Proc, &sink);
    REQUIRE(handle != 0);
    REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_PLAYING);

    if (fixtures::WaitFor([&sink] { return sink.calls.load() > 0; }, 2000))
    {
        REQUIRE(fixtures::WaitFor([handle] { return BASS_ChannelIsActive(handle) == BASS_ACTIVE_STOPPED; },
                                  2000));
    }

    REQUIRE(BASS_ChannelFree(handle) == TRUE);
    REQUIRE(BASS_RecordFree() == TRUE);
}

extern "C" int BASSDEF(BAOL_TestOpenCaptures)();
extern "C" void BASSDEF(BAOL_TestDefaultInput)(const char*);
extern "C" void BASSDEF(BAOL_TestSilentInputOnce)();
extern "C" void BASSDEF(BAOL_TestFailCaptureLaunch)();
extern "C" DWORD BASSDEF(BAOL_TestInputWatchCount)(DWORD);

TEST_CASE("default input monitor is independent and keeps the recording handle", "[record][input-watch]")
{
    bass_test::Device device(0);
    RecordSink sink;
    struct Cleanup {
        ~Cleanup() {
            BASS_RecordFree();
            BAOL_TestDefaultInput(nullptr);
            BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT, 1);
            BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT, 1);
        }
    } cleanup;
    const auto starts = BAOL_TestInputWatchCount(0);
    SECTION("disabled")
    {
        REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT, 0));
        REQUIRE(BASS_RecordInit(-1));
        REQUIRE(BAOL_TestInputWatchCount(0) == starts);
    }
    SECTION("explicit microphone")
    {
        if (!CaptureAvailable()) SKIP("no capture device");
        REQUIRE(BASS_RecordInit(0));
        REQUIRE(BAOL_TestInputWatchCount(0) == starts);
    }
    SECTION("failed replacement retains input; successful replacement keeps callback")
    {
        REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT, 0));
        BAOL_TestDefaultInput(""); // open the actual backend default
        REQUIRE(BASS_RecordInit(-1));
        REQUIRE(BAOL_TestInputWatchCount(0) == starts + 1);
        BASS_DEVICEINFO info{};
        if (!BASS_RecordGetDeviceInfo(0, &info)) SKIP("no capture device");
        const std::string available = info.name;
        const auto before = BAOL_TestOpenCaptures();
        auto h = BASS_RecordStart(48000, 1, MAKELONG(0, 20), &RecordSink::Proc, &sink);
        REQUIRE(h);
        if (!fixtures::WaitFor([&] { return sink.calls.load() > 0; }, 2000))
            SKIP("capture device produced no samples");
        const auto failures = BAOL_TestInputWatchCount(2);
        BAOL_TestDefaultInput("BAOL nonexistent capture endpoint");
        REQUIRE(fixtures::WaitFor([&] { return BAOL_TestInputWatchCount(2) > failures; }, 6000));
        const auto n = sink.calls.load();
        REQUIRE(fixtures::WaitFor([&] { return sink.calls.load() > n; }));
        const auto switches = BAOL_TestInputWatchCount(1);
        const auto beforeTimeout = BAOL_TestInputWatchCount(2);
        BAOL_TestSilentInputOnce(); // first replacement opens but returns no samples
        BAOL_TestDefaultInput(available.c_str());
        REQUIRE(fixtures::WaitFor([&] { return BAOL_TestOpenCaptures() == before + 2; }, 6000));
        const auto duringWarmup = sink.calls.load();
        REQUIRE(fixtures::WaitFor([&] {
            return sink.calls.load() > duringWarmup && BAOL_TestOpenCaptures() == before + 2;
        }, 1500));
        REQUIRE(fixtures::WaitFor([&] { return BAOL_TestInputWatchCount(2) > beforeTimeout; }, 7000));
        REQUIRE(BAOL_TestInputWatchCount(1) == switches);
        REQUIRE(sink.calls.load() > n + 1);
        // No further change notification: retry the same default.
        REQUIRE(fixtures::WaitFor([&] { return BAOL_TestInputWatchCount(1) > switches; }, 7000));
        REQUIRE(BASS_ChannelIsActive(h) == BASS_ACTIVE_PLAYING);
        const auto m = sink.calls.load();
        REQUIRE(fixtures::WaitFor([&] { return sink.calls.load() > m; }));
        REQUIRE(BAOL_TestOpenCaptures() == before + 1);
        REQUIRE(BASS_ChannelPause(h));
        BAOL_TestFailCaptureLaunch();
        REQUIRE_FALSE(BASS_ChannelPlay(h, FALSE));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_CREATE);
        REQUIRE(BASS_ChannelIsActive(h) == BASS_ACTIVE_PAUSED);
        REQUIRE(BASS_ChannelPlay(h, FALSE));
        const auto afterRetry = sink.calls.load();
        REQUIRE(fixtures::WaitFor([&] { return sink.calls.load() > afterRetry; }));
        REQUIRE(BASS_ChannelStop(h));
        REQUIRE(BAOL_TestOpenCaptures() == before);
        BAOL_TestFailCaptureLaunch();
        REQUIRE_FALSE(BASS_ChannelPlay(h, FALSE));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_CREATE);
        CHECK(BAOL_TestOpenCaptures() == before);
        REQUIRE(BASS_ChannelIsActive(h) == BASS_ACTIVE_STOPPED);
        REQUIRE(BASS_ChannelPlay(h, FALSE));
        const auto afterStopRetry = sink.calls.load();
        REQUIRE(fixtures::WaitFor([&] { return sink.calls.load() > afterStopRetry; }));
        REQUIRE(BASS_ChannelFree(h));
        REQUIRE(BAOL_TestOpenCaptures() == before);
    }
}
TEST_CASE("foreign free after a recording callback stops itself", "[record][lifetime]")
{
    if (!CaptureAvailable()) SKIP("no capture device");
    bass_test::Device device(0);
    REQUIRE(BASS_RecordInit(-1));
    const int baseline = BAOL_TestOpenCaptures();
    struct Sink {
        std::atomic<bool> entered{false}, stopped{false}, sawClose{false};
        static BOOL CALLBACK Proc(HRECORD h, const void*, DWORD, void* u)
        {
            auto* s = static_cast<Sink*>(u);
            s->stopped = BASS_ChannelStop(h);
            s->entered = true;
            s->sawClose = fixtures::WaitFor([h] {
                return !BASS_ChannelLock(h, TRUE) && BASS_ErrorGetCode() == BASS_ERROR_HANDLE;
            }, 5000);
            return FALSE;
        }
    } sink;
    auto h = BASS_RecordStart(48000, 1, MAKELONG(0, 20), &Sink::Proc, &sink);
    REQUIRE(h);
    const bool entered = fixtures::WaitFor([&] { return sink.entered.load(); }, 2000);
    REQUIRE(BASS_ChannelFree(h));
    REQUIRE(BAOL_TestOpenCaptures() == baseline);
    REQUIRE(BASS_RecordFree());
    if (!entered) SKIP("capture produced no callback");
    REQUIRE(sink.stopped.load());
    REQUIRE(sink.sawClose.load());
}

TEST_CASE("record start/stop cycles release the capture device", "[record]")
{
    if (!CaptureAvailable())
    {
        SUCCEED("no ALC capture device on this host");
        return;
    }

    bass_test::Device device(0);
    REQUIRE(BASS_RecordInit(-1) == TRUE);

    RecordSink sink;
    for (int cycle = 0; cycle < 3; ++cycle)
    {
        const HRECORD handle = BASS_RecordStart(48000, 1, MAKELONG(0, 20), &RecordSink::Proc, &sink);
        REQUIRE(handle != 0);
        REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_PLAYING);
        fixtures::WaitFor([&sink] { return sink.calls.load() > 0; }, 1000);

        // BASS clients free recording handles with BASS_ChannelStop: the capture
        // device must be released so the next cycle can reopen it.
        REQUIRE(BASS_ChannelStop(handle) == TRUE);
        REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_STOPPED);

        // And it must be possible to resume the same handle.
        REQUIRE(BASS_ChannelPlay(handle, FALSE) == TRUE);
        REQUIRE(BASS_ChannelIsActive(handle) == BASS_ACTIVE_PLAYING);
        REQUIRE(BASS_ChannelStop(handle) == TRUE);
        REQUIRE(BASS_ChannelFree(handle) == TRUE);
    }

    REQUIRE(BASS_RecordFree() == TRUE);
}

TEST_CASE("recording without BASS_RecordInit fails", "[record]")
{
    bass_test::Device device(0);
    RecordSink sink;
    // No BASS_RecordInit in this test: the call must fail cleanly.
    const HRECORD handle = BASS_RecordStart(44100, 1, 0, &RecordSink::Proc, &sink);
    if (CaptureAvailable())
    {
        REQUIRE(handle == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_INIT);
    }
    else
    {
        REQUIRE(handle == 0);
    }
}
