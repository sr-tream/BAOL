// HTTP(S) streaming: BASS_StreamCreateURL, DOWNLOADPROC, file positions and the
// progressive-download lifecycle a streaming client relies on.
#include <atomic>
#include <cstring>
#include <fstream>
#include <future>
#include <mutex>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <AL/al.h>

#include "bass_test.hpp"

extern "C" DWORD BASSDEF(BAOL_TestAlObject)(DWORD, BOOL);
extern "C" BOOL BASSDEF(BAOL_TestNetworkSeekInFlight)(DWORD);
extern "C" BOOL BASSDEF(BAOL_TestSourceEnded)(DWORD);
extern "C" void BASSDEF(BAOL_TestHoldPumpStartup)(BOOL);
extern "C" BOOL BASSDEF(BAOL_TestPumpStartupWaiting)();

namespace
{
using namespace std::chrono_literals;

struct SeekResult
{
    std::atomic<unsigned> calls{0};
    std::atomic<DWORD> error{static_cast<DWORD>(BASS_ERROR_UNKNOWN)};
    static void CALLBACK Proc(HSYNC, DWORD, DWORD data, void* user)
    {
        auto& result = *static_cast<SeekResult*>(user);
        result.error = data;
        ++result.calls;
    }
};

template <class Call>
auto CompleteBeforeBody(fixtures::HttpServer& server, Call call, std::chrono::milliseconds budget = 500ms)
{
    auto future = std::async(std::launch::async, call);
    const auto ready = future.wait_for(budget);
    if (ready != std::future_status::ready)
        server.ReleaseBody(); // Unblock a regressed call before failing the assertion.
    REQUIRE(ready == std::future_status::ready);
    return future.get();
}

struct DownloadRecord
{
    std::mutex mutex;
    std::vector<uint8_t> body;
    std::string status;
    std::vector<std::string> headers;
    int statusCalls = 0;
    int endCalls = 0;
    bool bodyArrivedAfterStatus = true;

    static void CALLBACK Proc(const void* buffer, DWORD length, void* user)
    {
        auto* record = static_cast<DownloadRecord*>(user);
        std::lock_guard lock(record->mutex);
        if (buffer == nullptr)
        {
            ++record->endCalls;
            return;
        }
        if (length == 0)
        {
            // BASS hands over a double-NUL terminated status + header block.
            const auto* text = static_cast<const char*>(buffer);
            record->status = text;
            record->statusCalls++;
            for (const char* line = text + record->status.size() + 1; *line != '\0'; line += std::strlen(line) + 1)
            {
                record->headers.emplace_back(line);
            }
            return;
        }
        if (record->statusCalls == 0)
        {
            record->bodyArrivedAfterStatus = false;
        }
        const auto* bytes = static_cast<const uint8_t*>(buffer);
        record->body.insert(record->body.end(), bytes, bytes + length);
    }

    std::string Header(const std::string& name) const
    {
        for (const auto& line : headers)
        {
            const auto colon = line.find(':');
            if (colon == std::string::npos)
            {
                continue;
            }
            std::string key = line.substr(0, colon);
            for (auto& c : key)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (key != name)
            {
                continue;
            }
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            {
                value.erase(value.begin());
            }
            return value;
        }
        return {};
    }
};

}  // namespace

TEST_CASE("MP3 duration is queried without waiting for an incomplete download", "[net][nonblocking]")
{
    // Reuse the fixture's audio frames, dropping the ID3 and first Info
    // frame (offset 253), to exercise MP3 with no header duration.
    std::ifstream mp3(bass_test::TestDataPath("tone_mono_44100.mp3"), std::ios::binary);
    REQUIRE(mp3);
    mp3.seekg(253);
    const std::vector<uint8_t> frames{std::istreambuf_iterator<char>{mp3}, {}};
    REQUIRE(frames.size() > 1024);
    std::vector<uint8_t> body;
    for (int i = 0; i < 48; ++i)
        body.insert(body.end(), frames.begin(), frames.end());

    SeekResult result;
    bass_test::Device device(0);
    const auto local = BASS_StreamCreateFile(TRUE, body.data(), 0, body.size(), BASS_STREAM_DECODE);
    REQUIRE(local);
    const auto expected = BASS_ChannelGetLength(local, BASS_POS_BYTE);
    REQUIRE(expected != UINT64_MAX);
    REQUIRE(BASS_StreamFree(local));

    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetContentType("audio/mpeg");
    server.PauseAfter(32 * 1024);
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url("/audio.mp3").c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);
    CHECK(CompleteBeforeBody(server, [=] { return BASS_ChannelGetLength(stream, BASS_POS_BYTE); }) == UINT64_MAX);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));
    REQUIRE(BASS_ChannelSetPosition(stream, expected / 2, BASS_POS_BYTE));
    REQUIRE(fixtures::WaitFor([=] { return BAOL_TestNetworkSeekInFlight(stream); }));
    REQUIRE(BASS_ChannelSetPosition(stream, 0, BASS_POS_BYTE));
    REQUIRE(fixtures::WaitFor([&] { return result.calls.load() == 1; }, 500));
    CHECK(result.error == BASS_OK);
    REQUIRE(fixtures::WaitFor([=] {
        const auto position = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
        return position > 0 && position < expected / 2;
    }, 500));
    CHECK(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);

    server.ReleaseBody();
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetLength(stream, BASS_POS_BYTE) == expected; }));
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("A pending HTTP seek does not block setters and the latest seek wins", "[net][nonblocking]")
{
    SeekResult result;
    bass_test::Device device(0);
    auto body = fixtures::MakeWav(44100, 1, 4.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.PauseAfter(32 * 1024);
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    const auto length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length == 44100 * 2 * 4);

    const QWORD first = length * 3 / 4;
    const QWORD last = length / 2;
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));
    const auto source = BAOL_TestAlObject(stream, FALSE);
    REQUIRE(source);
    ALint state = AL_INITIAL;
    alGetSourcei(source, AL_SOURCE_STATE, &state);
    REQUIRE(state == AL_PLAYING);
    REQUIRE(CompleteBeforeBody(server, [=] { return BASS_ChannelSetPosition(stream, first, BASS_POS_BYTE); }));
    alGetSourcei(source, AL_SOURCE_STATE, &state);
    // Paused, or already stopped if its queue ran dry before the seek.
    CHECK(state != AL_PLAYING);
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STALLED; }));
    REQUIRE(fixtures::WaitFor([=] { return BAOL_TestNetworkSeekInFlight(stream); }));
    REQUIRE(CompleteBeforeBody(server, [=] {
        return BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, 0.25f) &&
               BASS_ChannelSetPosition(stream, last, BASS_POS_BYTE | BASS_POS_FLUSH) &&
               BASS_ChannelPause(stream);
    }));
    CHECK(result.calls == 0);
    CHECK(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) < last);
    CHECK_FALSE(BASS_ChannelSetPosition(stream, length + 2, BASS_POS_BYTE));
    CHECK(BASS_ErrorGetCode() == BASS_ERROR_POSITION);

    server.ReleaseBody();
    REQUIRE(fixtures::WaitFor([&] { return result.calls.load() != 0; }));
    CHECK(result.calls == 1);
    CHECK(result.error == BASS_OK);
    CHECK(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PAUSED);
    CHECK(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == last);
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > last; }));
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("Stopping or freeing a URL stream does not strand a pending seek", "[net][nonblocking]")
{
    SeekResult result;
    bass_test::Device device(0);
    auto body = fixtures::MakeWav(44100, 1, 4.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.PauseAfter(32 * 1024);
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(CompleteBeforeBody(server, [=] {
        return BASS_ChannelSetPosition(stream, 44100 * 2 * 3, BASS_POS_BYTE);
    }));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STALLED; }));
    REQUIRE(fixtures::WaitFor([=] { return BAOL_TestNetworkSeekInFlight(stream); }));
    REQUIRE(CompleteBeforeBody(server, [=] { return BASS_ChannelStop(stream); }));
    CHECK(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    CHECK(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == 0);
    // Free still joins the workers, but abort must wake their network reads.
    REQUIRE(CompleteBeforeBody(server, [=] { return BASS_StreamFree(stream); }, 2000ms));
    CHECK(result.calls == 0);
}

TEST_CASE("An async seek failure on a truncated download does not report EOF", "[net][nonblocking]")
{
    SeekResult result;
    bass_test::Device device(0);
    fixtures::HttpServer server;
    server.SetBody(fixtures::MakeWav(44100, 1, 4.0));
    server.SetTruncateAt(64 * 1024);
    server.PauseAfter(32 * 1024);
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    REQUIRE(CompleteBeforeBody(server, [=] {
        return BASS_ChannelSetPosition(stream, 44100 * 2 * 3, BASS_POS_BYTE);
    }));
    REQUIRE(fixtures::WaitFor([=] { return BAOL_TestNetworkSeekInFlight(stream); }));
    server.ReleaseBody();
    REQUIRE(fixtures::WaitFor([&] { return result.calls.load() == 1; }));
    CHECK(result.error == BASS_ERROR_POSITION);
    CHECK(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == 0);
    CHECK(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("Stopping a finished URL stream resets the position before the rewind runs", "[net][nonblocking]")
{
    bass_test::Device device(0);
    fixtures::HttpServer server;
    server.SetBody(fixtures::MakeWav(44100, 1, 0.2));
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    const auto length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length == 44100 * 2 / 5);
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == length; }));
    bass_test::WaitForState(stream, BASS_ACTIVE_STOPPED);

    REQUIRE(BASS_ChannelLock(stream, TRUE));
    // The explicit lock keeps the pump from processing the rewind.
    const auto stopped = BASS_ChannelStop(stream);
    const auto position = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
    REQUIRE(BASS_ChannelLock(stream, FALSE));
    CHECK(stopped);
    CHECK(position == 0);
    REQUIRE(fixtures::WaitFor([=] {
        const auto buffered = BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE);
        return buffered != static_cast<DWORD>(-1) && buffered > 0;
    }));
    CHECK(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] {
        const auto pos = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
        return pos > 0 && pos < length;
    }));
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("A rewind to downloaded audio interrupts a blocked HTTP seek", "[net][nonblocking]")
{
    SeekResult result;
    bass_test::Device device(0);
    fixtures::HttpServer server;
    server.SetBody(fixtures::MakeWav(44100, 1, 4.0));
    server.PauseAfter(32 * 1024);
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(BASS_ChannelSetPosition(stream, 44100 * 2 * 3, BASS_POS_BYTE));
    REQUIRE(fixtures::WaitFor([=] { return BAOL_TestNetworkSeekInFlight(stream); }));
    REQUIRE(CompleteBeforeBody(server, [=] { return BASS_ChannelSetPosition(stream, 0, BASS_POS_BYTE); }));
    REQUIRE(fixtures::WaitFor([&] { return result.calls.load() == 1; }, 500));
    CHECK(result.error == BASS_OK);
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }, 500));
    CHECK(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);
    CHECK(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD) == 32 * 1024);
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("MP3 Info duration does not scan the rest of the download during open", "[net][nonblocking]")
{
    std::ifstream mp3(bass_test::TestDataPath("tone_mono_44100.mp3"), std::ios::binary);
    REQUIRE(mp3);
    std::vector<uint8_t> body{std::istreambuf_iterator<char>{mp3}, {}};
    REQUIRE(body.size() > 253);
    REQUIRE(std::memcmp(body.data() + 66, "Info", 4) == 0);
    const std::vector<uint8_t> frames(body.begin() + 253, body.end());
    constexpr unsigned repeats = 48;
    for (unsigned i = 1; i < repeats; ++i)
        body.insert(body.end(), frames.begin(), frames.end());
    // Update the Info frame count to match the extended test body.
    const unsigned expectedFrames = body[77] * repeats;
    body[76] = static_cast<uint8_t>(expectedFrames >> 8);
    body[77] = static_cast<uint8_t>(expectedFrames);

    bass_test::Device device(0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetContentType("audio/mpeg");
    server.PauseAfter(32 * 1024);
    REQUIRE(server.Start());
    const auto stream = CompleteBeforeBody(server, [&] {
        return BASS_StreamCreateURL(server.Url("/audio.mp3").c_str(), 0, 0, nullptr, nullptr);
    });
    REQUIRE(stream);
    CHECK(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);
    const auto length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length != UINT64_MAX);
    CHECK(length / 2 == expectedFrames * 1152 - (21 * 1152 - 22050));
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }, 500));
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("Async seek sync runs while output is paused and free waits for it", "[net][nonblocking]")
{
    struct Callback
    {
        std::promise<void> entered;
        std::shared_future<void> release;

        static void CALLBACK Proc(HSYNC, DWORD, DWORD, void* user)
        {
            auto& self = *static_cast<Callback*>(user);
            self.entered.set_value();
            self.release.wait();
        }
    };
    std::promise<void> release;
    Callback callback{{}, release.get_future().share()};
    auto entered = callback.entered.get_future();
    bass_test::Device device(0);
    fixtures::HttpServer server;
    server.SetBody(fixtures::MakeWav(44100, 1, 0.5));
    REQUIRE(server.Start());
    const auto stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream);
    REQUIRE(BASS_Pause());
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK | BASS_SYNC_ONETIME, 0, &Callback::Proc, &callback));
    REQUIRE(BASS_ChannelSetPosition(stream, 0, BASS_POS_BYTE));
    const auto callbackStatus = entered.wait_for(1s);
    std::promise<void> freeing;
    auto startedFree = freeing.get_future();
    auto freed = std::async(std::launch::async, [&] {
        freeing.set_value();
        return BASS_StreamFree(stream);
    });
    startedFree.wait();
    const auto freeStatus = freed.wait_for(100ms);
    release.set_value();
    CHECK(callbackStatus == std::future_status::ready);
    CHECK(freeStatus == std::future_status::timeout);
    REQUIRE(freed.get());
}

TEST_CASE("Device free inside a paused seek callback is rejected before teardown", "[file][callback-free]")
{
    struct Result {
        std::promise<int> error;
        static void CALLBACK Proc(HSYNC, DWORD, DWORD, void* p) {
            static_cast<Result*>(p)->error.set_value(BASS_Free() ? BASS_OK : BASS_ErrorGetCode());
        }
    } result;
    bass_test::Device device(0);
    const auto path = bass_test::TestDataPath("tone_mono_44100.mp3");
    const auto h = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE);
    REQUIRE(h);
    REQUIRE(BASS_Pause());
    REQUIRE(BASS_ChannelSetSync(h, BASS_SYNC_BAOL_SEEK, 0, &Result::Proc, &result));
    REQUIRE(BASS_ChannelSetPosition(h, 0, BASS_POS_BYTE));
    auto future = result.error.get_future();
    REQUIRE(future.wait_for(1s) == std::future_status::ready);
    CHECK(future.get() == BASS_ERROR_BUSY);
    REQUIRE(BASS_Start());
    REQUIRE(BASS_StreamFree(h));
}

TEST_CASE("A sync cannot synchronously free another stream", "[file][callback-free]")
{
    struct Attempt {
        HSTREAM other;
        int error = 0;
        static void CALLBACK Proc(HSYNC, DWORD, DWORD, void* p) {
            auto& self = *static_cast<Attempt*>(p);
            self.error = BASS_StreamFree(self.other) ? BASS_OK : BASS_ErrorGetCode();
        }
    };
    auto body = fixtures::MakeWav(44100, 1, 0.5);
    auto make = [&] { return BASS_StreamCreateFile(TRUE, body.data(), 0, body.size(), BASS_STREAM_DECODE); };
    const auto a = make();
    Attempt attempt{make()};
    REQUIRE(a);
    REQUIRE(attempt.other);
    REQUIRE(BASS_ChannelSetSync(a, BASS_SYNC_SETPOS, 0, &Attempt::Proc, &attempt));
    REQUIRE(BASS_ChannelSetPosition(a, 0, BASS_POS_BYTE));
    CHECK(attempt.error == BASS_ERROR_BUSY);
    CHECK(BASS_StreamFree(attempt.other));
    REQUIRE(BASS_StreamFree(a));
}

TEST_CASE("An exclusive channel lock postpones sync dispatch without blocking the update", "[file][sync-lock]")
{
    struct Restore {
        DWORD value = BASS_GetConfig(BASS_CONFIG_BAOL_LOOPBACK);
        ~Restore() { BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, value); }
    } restore;
    REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 1));
    SeekResult result;
    bass_test::Device device(0);
    const auto path = bass_test::TestDataPath("tone_mono_44100.mp3");
    const auto h = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE);
    REQUIRE(h);
    REQUIRE(BASS_ChannelSetSync(h, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    REQUIRE(BASS_ChannelSetPosition(h, 2000, BASS_POS_BYTE));
    REQUIRE(fixtures::WaitFor([&] { return BASS_ChannelGetPosition(h, BASS_POS_BYTE) == 2000; }));
    REQUIRE(BASS_ChannelLock(h, TRUE));
    auto update = std::async(std::launch::async, [] { return BASS_Update(0); });
    const auto status = update.wait_for(500ms);
    const auto calls = result.calls.load();
    REQUIRE(BASS_ChannelLock(h, FALSE));
    CHECK(status == std::future_status::ready);
    CHECK(calls == 0);
    REQUIRE(update.get());
    REQUIRE(BASS_Update(0));
    CHECK(result.calls == 1);
    REQUIRE(BASS_StreamFree(h));
}

TEST_CASE("An exclusive lock defers END together with autofree", "[file][end-lock]")
{
    struct Restore {
        DWORD value = BASS_GetConfig(BASS_CONFIG_BAOL_LOOPBACK);
        ~Restore() { BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, value); }
        static DWORD CALLBACK End(HSTREAM, void*, DWORD, void*) { return BASS_STREAMPROC_END; }
    } restore;
    REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 1));
    SeekResult result;
    bass_test::Device device(0);
    const auto h = BASS_StreamCreate(44100, 1, BASS_STREAM_AUTOFREE, &Restore::End, nullptr);
    REQUIRE(h);
    REQUIRE(BASS_ChannelSetSync(h, BASS_SYNC_END, 0, &SeekResult::Proc, &result));
    REQUIRE(BASS_ChannelPlay(h, FALSE));
    REQUIRE(BASS_ChannelUpdate(h, 0));
    REQUIRE(BASS_ChannelLock(h, TRUE));
    auto update = std::async(std::launch::async, [] { return BASS_Update(0); });
    const auto status = update.wait_for(200ms);
    CHECK(result.calls == 0);
    REQUIRE(BASS_ChannelLock(h, FALSE));
    CHECK(status == std::future_status::ready);
    REQUIRE(update.get());
    REQUIRE(BASS_Update(0));
    CHECK(result.calls == 1);
    CHECK_FALSE(BASS_StreamFree(h));
}

TEST_CASE("Download callbacks cannot destroy the device or another stream", "[net][download-free]")
{
    struct Result {
        HSTREAM other{};
        std::atomic<int> device{-1}, stream{-1};
        static void CALLBACK Proc(const void* p, DWORD, void* user) {
            if (p) return;
            auto& self = *static_cast<Result*>(user);
            self.stream = BASS_StreamFree(self.other) ? BASS_OK : BASS_ErrorGetCode();
            self.device = BASS_Free() ? BASS_OK : BASS_ErrorGetCode();
        }
    } result;
    bass_test::Device device(0);
    result.other = BASS_StreamCreate(44100, 1, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(result.other);
    fixtures::HttpServer server;
    server.SetBody(fixtures::MakeWav(44100, 1, 2));
    server.PauseAfter(32768);
    REQUIRE(server.Start());
    const auto h = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, &Result::Proc, &result);
    REQUIRE(h);
    server.ReleaseBody();
    REQUIRE(fixtures::WaitFor([&] { return result.device != -1; }));
    CHECK(result.device == BASS_ERROR_BUSY);
    CHECK(result.stream == BASS_ERROR_BUSY);
    CHECK(BASS_StreamFree(h));
    CHECK(BASS_StreamFree(result.other));
}

TEST_CASE("Cached MP3 playback opts into asynchronous file seeks", "[file][nonblocking]")
{
    SeekResult result;
    bass_test::Device device(0);
    const auto path = bass_test::TestDataPath("tone_mono_44100.mp3");
    const auto stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    const auto length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length == 22050 * 2);
    const auto target = length / 2;

    REQUIRE(BASS_ChannelLock(stream, TRUE));
    const auto accepted = BASS_ChannelSetPosition(stream, target, BASS_POS_BYTE);
    const auto before = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
    REQUIRE(BASS_ChannelLock(stream, FALSE));
    REQUIRE(accepted);
    CHECK(before == 0);
    REQUIRE(fixtures::WaitFor([&] { return result.calls.load() == 1; }));
    CHECK(result.error == BASS_OK);
    CHECK(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == target);
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > target; }));
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("Playing the buffered tail of an async file does not rewind it", "[file][nonblocking]")
{
    SeekResult result;
    bass_test::Device device(0);
    const auto path = bass_test::TestDataPath("tone_mono_44100.mp3");
    const auto stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_BAOL_SEEK, 0, &SeekResult::Proc, &result));
    const auto length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length == 44100);
    constexpr DWORD tail = 200;
    REQUIRE(BASS_ChannelSetPosition(stream, length - tail, BASS_POS_BYTE));
    REQUIRE(fixtures::WaitFor([&] { return result.calls.load() == 1; }));
    REQUIRE(fixtures::WaitFor([=] {
        return BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE) == tail;
    }));
    // A following pump pass can now reach decoder EOF, without any playback.
    REQUIRE(fixtures::WaitFor([=] { return BAOL_TestSourceEnded(stream); }));
    REQUIRE(BASS_ChannelPlay(stream, FALSE));
    bass_test::WaitForState(stream, BASS_ACTIVE_STOPPED);
    CHECK(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == length);
    CHECK(result.calls == 1);
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("Device free waits for published stream workers to finish starting", "[file][nonblocking]")
{
    bass_test::Device device(0);
    const auto path = bass_test::TestDataPath("tone_mono_44100.mp3");
    BAOL_TestHoldPumpStartup(TRUE);
    auto create = std::async(std::launch::async, [&] {
        return BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE);
    });
    const bool published = fixtures::WaitFor([] { return BAOL_TestPumpStartupWaiting(); });
    auto freed = std::async(std::launch::async, [] { return BASS_Free(); });
    const auto teardown = freed.wait_for(100ms);
    BAOL_TestHoldPumpStartup(FALSE);
    REQUIRE(published);
    CHECK(teardown == std::future_status::timeout);
    const auto handle = create.get();
    REQUIRE(freed.get());
    REQUIRE(BASS_GetConfig(BASS_CONFIG_HANDLES) == 0);
    CHECK_FALSE(BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE));
    if (handle)
        CHECK_FALSE(BASS_StreamFree(handle));
}

TEST_CASE("BASS_SYNC_SETPOS is supported on local decode channels", "[file][nonblocking]")
{
    SeekResult result;
    auto body = fixtures::MakeWav(44100, 1, 0.5);
    const auto stream = BASS_StreamCreateFile(TRUE, body.data(), 0, body.size(), BASS_STREAM_DECODE);
    REQUIRE(stream);
    REQUIRE(BASS_ChannelSetSync(stream, BASS_SYNC_SETPOS, 0, &SeekResult::Proc, &result));
    REQUIRE(BASS_ChannelSetPosition(stream, 44100 / 2, BASS_POS_BYTE));
    CHECK(result.calls == 1);
    CHECK(result.error == BASS_OK);
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("network stream downloads progressively with BASS file positions", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.5);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(4096);
    server.SetChunkDelay(std::chrono::milliseconds(8));
    REQUIRE(server.Start());

    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);

    BASS_CHANNELINFO info{};
    REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
    REQUIRE(info.freq == 44100);
    REQUIRE(info.chans == 1);

    // The length is resolvable even though the body is still being downloaded.
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    REQUIRE(length != static_cast<QWORD>(-1));
    REQUIRE(BASS_ChannelBytes2Seconds(stream, length) == Approx(0.5).margin(0.02));

    // BASS_FILEPOS_END is the size of the *file*, as served by the server.
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END) == body.size());

    const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
    REQUIRE(downloaded != static_cast<QWORD>(-1));

    // Wait for the transfer to finish; then everything arrived and the
    // connection is closed.
    REQUIRE(fixtures::WaitFor([stream] {
        return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
    }, 8000));
    REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD) == body.size());

    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.body.size() == body.size());
        REQUIRE(record.body == body);
        REQUIRE(record.endCalls == 1);
        REQUIRE(record.statusCalls == 0);  // BASS_STREAM_STATUS was not requested
    }

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("BASS_STREAM_STATUS delivers a BASS header block", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.3);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetHeader("X-Baol-Test", "yes");
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(4));
    REQUIRE(server.Start());

    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, BASS_STREAM_STATUS,
                                                &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);

    // The status block must be delivered before the first body block: a client
    // may detach the callback immediately after BASS_StreamCreateURL returns.
    REQUIRE(fixtures::WaitFor([&record] {
        std::lock_guard lock(record.mutex);
        return record.statusCalls > 0;
    }));
    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.bodyArrivedAfterStatus);
    }

    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.status.rfind("HTTP/1.1 200", 0) == 0);
        REQUIRE(record.Header("content-type") == "audio/wav");
        REQUIRE(record.Header("x-baol-test") == "yes");
        REQUIRE(record.Header("content-length") == std::to_string(body.size()));
    }

    REQUIRE(fixtures::WaitFor([stream] {
        return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
    }, 8000));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("network stream plays while downloading", "[net][playback]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 1.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(6));
    REQUIRE(server.Start());

    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream != 0);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }, 5000));

    const bool wasConnected = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1;
    INFO("connected while playing: " << wasConnected);

    // Seeking inside the already downloaded part works.
    REQUIRE(BASS_ChannelSetPosition(stream, 44100u * 2u / 2u, BASS_POS_BYTE | BASS_POS_FLUSH) == TRUE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("BASS_ATTRIB_DOWNLOADPROC can be removed and replaced", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 1.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(1024);
    server.SetChunkDelay(std::chrono::milliseconds(10));
    REQUIRE(server.Start());

    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);
    REQUIRE(fixtures::WaitFor([&record] {
        std::lock_guard lock(record.mutex);
        return !record.body.empty();
    }));

    // Detaching the callback after connecting: no more data blocks must be
    // delivered (the end-of-download notification still is).
    DOWNLOADPROC* none = nullptr;
    REQUIRE(BASS_ChannelSetAttributeEx(stream, BASS_ATTRIB_DOWNLOADPROC, &none, sizeof(none)) == TRUE);
    size_t sizeAtDetach = 0;
    {
        std::lock_guard lock(record.mutex);
        sizeAtDetach = record.body.size();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
        std::lock_guard lock(record.mutex);
        REQUIRE(record.body.size() == sizeAtDetach);
    }

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("freeing a stream mid-download cancels promptly", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 4.0);  // large enough to still download
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(4096);
    server.SetChunkDelay(std::chrono::milliseconds(20));
    REQUIRE(server.Start());

    for (int round = 0; round < 3; ++round)
    {
        const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
        REQUIRE(stream != 0);
        REQUIRE(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);

        const auto start = std::chrono::steady_clock::now();
        REQUIRE(BASS_StreamFree(stream) == TRUE);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        INFO("free took " << elapsed.count() << " ms");
        REQUIRE(elapsed < std::chrono::milliseconds(2000));
    }

    server.Stop();
}

TEST_CASE("a decode-only download can be cached and reopened as an async file", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 0.4);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetChunkSize(2048);
    server.SetChunkDelay(std::chrono::milliseconds(5));
    REQUIRE(server.Start());

    const std::string path = std::filesystem::temp_directory_path().string() + "/baol_download.wav";

    struct FileSink
    {
        std::FILE* file = nullptr;
        std::atomic<bool> completed{false};

        static void CALLBACK Proc(const void* buffer, DWORD length, void* user)
        {
            auto* sink = static_cast<FileSink*>(user);
            if (buffer == nullptr)
            {
                sink->completed = true;
                return;
            }
            if (length != 0 && sink->file != nullptr)
            {
                std::fwrite(buffer, 1, length, sink->file);
            }
        }
    } sink;

    sink.file = std::fopen(path.c_str(), "wb");
    REQUIRE(sink.file != nullptr);

    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, BASS_STREAM_DECODE, &FileSink::Proc, &sink);
    REQUIRE(stream != 0);

    REQUIRE(fixtures::WaitFor([&sink] { return sink.completed.load(); }, 8000));
    std::fclose(sink.file);
    sink.file = nullptr;

    // A completed transfer: BASS_FILEPOS_DOWNLOAD has reached BASS_FILEPOS_END.
    const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
    const QWORD end = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END);
    REQUIRE(downloaded == end);
    REQUIRE(downloaded == body.size());

    REQUIRE(BASS_StreamFree(stream) == TRUE);

    std::vector<uint8_t> written(body.size());
    std::FILE* file = std::fopen(path.c_str(), "rb");
    REQUIRE(file != nullptr);
    const size_t read = std::fread(written.data(), 1, written.size(), file);
    std::fclose(file);
    REQUIRE(read == body.size());
    REQUIRE(written == body);

    const auto cached = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_ASYNCFILE);
    REQUIRE(cached);
    REQUIRE(BASS_ChannelPlay(cached, FALSE));
    REQUIRE(fixtures::WaitFor([=] { return BASS_ChannelGetPosition(cached, BASS_POS_BYTE) > 0; }));
    REQUIRE(BASS_StreamFree(cached));
    bass_test::RemoveFile(path);
    server.Stop();
}

TEST_CASE("a body without a length is buffered in a bounded window", "[net]")
{
    constexpr QWORD window = 16 << 20;
    bass_test::Device device(0);
    // 8-bit mono: a sample never spans two network blocks.
    auto body = fixtures::MakeWav(44100, 1, 480.0);
    body[28] = 0x44; body[29] = 0xAC; body[30] = body[31] = 0;  // byte rate
    body[32] = 1;                                                 // block align
    body[34] = 8;                                                 // bits per sample
    REQUIRE(body.size() > 2 * window);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.OmitContentLength();
    REQUIRE(server.Start());
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, BASS_STREAM_DECODE, nullptr, nullptr);
    REQUIRE(stream != 0);

    // Nothing is read, so the transfer has to stop at the window.
    const auto downloaded = [=] { return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD); };
    REQUIRE(fixtures::WaitFor([&] { return downloaded() > window / 2; }, 8000));
    std::this_thread::sleep_for(700ms);
    const QWORD held = downloaded();
    CHECK(held <= window);
    CHECK(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 1);

    SECTION("reading resumes the transfer and loses nothing")
    {
        const HSTREAM local = BASS_StreamCreateFile(TRUE, body.data(), 0, body.size(), BASS_STREAM_DECODE);
        REQUIRE(local != 0);
        const auto expected = bass_test::DrainChannel(local, 128u << 20);
        REQUIRE(BASS_StreamFree(local));
        const size_t total = body.size() - 44;
        REQUIRE(expected.size() == total);
        std::vector<int16_t> pcm(total);
        size_t size = 0;
        QWORD lastPosition = 0;
        bool monotonic = true;
        while (size < pcm.size())
        {
            const DWORD got = BASS_ChannelGetData(
                stream, pcm.data() + size,
                static_cast<DWORD>(std::min<size_t>(1 << 20, (total - size) * sizeof(int16_t))));
            if (got == static_cast<DWORD>(-1) || got == 0)
            {
                break;
            }
            size += got / sizeof(int16_t);
            const QWORD position = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CURRENT);
            monotonic = monotonic && position >= lastPosition;
            lastPosition = position;
        }
        CHECK(monotonic);
        REQUIRE(size == total);
        CHECK(std::equal(pcm.begin(), pcm.end(), expected.begin()));
        REQUIRE(fixtures::WaitFor([=] {
            return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
        }));
        CHECK(downloaded() == body.size());
        CHECK(BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END) == body.size());
        // The start is gone.
        CHECK_FALSE(BASS_ChannelSetPosition(stream, 0, BASS_POS_BYTE));
        REQUIRE(BASS_StreamFree(stream));
    }

    SECTION("freeing the stream cancels a held transfer")
    {
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(BASS_StreamFree(stream));
        CHECK(std::chrono::steady_clock::now() - start < 2s);
    }
}

TEST_CASE("an unread decode channel still downloads a body without a length", "[net]")
{
    bass_test::Device device(0);
    const auto body = fixtures::MakeWav(44100, 2, 110.0);
    REQUIRE(body.size() > (16u << 20));
    fixtures::HttpServer server;
    server.SetBody(body);
    server.OmitContentLength();
    REQUIRE(server.Start());
    DownloadRecord record;
    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, BASS_STREAM_DECODE,
                                                &DownloadRecord::Proc, &record);
    REQUIRE(stream != 0);
    REQUIRE(fixtures::WaitFor([&record] {
        std::lock_guard lock(record.mutex);
        return record.endCalls == 1;
    }, 8000));
    {
        std::lock_guard lock(record.mutex);
        CHECK(record.body == body);
    }
    REQUIRE(BASS_StreamFree(stream));
}

TEST_CASE("network blocks may split a header or a sample", "[net][codec]")
{
    bass_test::Device device(0);
    std::vector<uint8_t> body;
    SECTION("stereo WAV") { body = fixtures::MakeWav(44100, 2, 1.0); }
    SECTION("FLAC")
    {
        std::ifstream file(bass_test::TestDataPath("tone_stereo_44100.flac"), std::ios::binary);
        body.assign(std::istreambuf_iterator<char>{file}, {});
    }
    REQUIRE(body.size() > 4096);
    const HSTREAM local = BASS_StreamCreateFile(TRUE, body.data(), 0, body.size(), BASS_STREAM_DECODE);
    REQUIRE(local != 0);
    const auto expected = bass_test::DrainChannel(local);
    REQUIRE(BASS_StreamFree(local));

    // The reader has to run dry at the odd offset before the rest arrives.
    for (const size_t split : {size_t(3), size_t(4001)})
    {
        INFO("split at byte " << split);
        fixtures::HttpServer server;
        server.SetBody(body);
        server.PauseAfter(split);
        REQUIRE(server.Start());
        auto release = std::async(std::launch::async, [&server] {
            std::this_thread::sleep_for(200ms);
            server.ReleaseBody();
        });
        const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, BASS_STREAM_DECODE, nullptr, nullptr);
        REQUIRE(stream != 0);
        CHECK(bass_test::DrainChannel(stream) == expected);
        REQUIRE(BASS_StreamFree(stream));
    }
}

TEST_CASE("a truncated transfer is reported as incomplete", "[net]")
{
    bass_test::Device device(0);

    auto body = fixtures::MakeWav(44100, 1, 1.0);
    fixtures::HttpServer server;
    server.SetBody(body);
    server.SetTruncateAt(body.size() / 2);  // header keeps the full length
    REQUIRE(server.Start());

    const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
    REQUIRE(stream != 0);

    // The usual client policy: connected == 0 and downloaded < end means
    // "failed".
    REQUIRE(fixtures::WaitFor([stream] {
        return BASS_StreamGetFilePosition(stream, BASS_FILEPOS_CONNECTED) == 0;
    }, 8000));

    const QWORD downloaded = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
    const QWORD end = BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END);
    REQUIRE(downloaded != static_cast<QWORD>(-1));
    // A failed transfer is never "complete": either the end position is unknown
    // (-1) or more was promised than delivered. This is the exact condition
    // the condition a caching client checks.
    REQUIRE((end == static_cast<QWORD>(-1) || downloaded < end));
    const bool looksComplete = (end != static_cast<QWORD>(-1)) && (downloaded >= end);
    REQUIRE_FALSE(looksComplete);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    server.Stop();
}

TEST_CASE("network stream errors are reported instead of hanging", "[net]")
{
    bass_test::Device device(0);

    SECTION("not an audio file")
    {
        fixtures::HttpServer server;
        const std::string garbage = "this is definitely not an audio file";
        server.SetBody(std::vector<uint8_t>(garbage.begin(), garbage.end()));
        server.SetContentType("text/plain");
        REQUIRE(server.Start());

        const HSTREAM stream = BASS_StreamCreateURL(server.Url().c_str(), 0, 0, nullptr, nullptr);
        REQUIRE(stream == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_FILEFORM);
        server.Stop();
    }

    SECTION("empty url")
    {
        REQUIRE(BASS_StreamCreateURL("", 0, 0, nullptr, nullptr) == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }
}
