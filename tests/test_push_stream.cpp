// Push ("STREAMPROC_PUSH") streams: the low-latency path used for voice chat and
// other streamed PCM, including BASS_StreamPutData / BASS_DATA_AVAILABLE
// buffer accounting.
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

namespace
{
constexpr DWORD kRate = 48000;
constexpr DWORD kChans = 1;

std::vector<int16_t> MakeSine(size_t frames, double frequency = 440.0, uint32_t rate = kRate)
{
    std::vector<int16_t> samples(frames);
    for (size_t i = 0; i < frames; ++i)
    {
        const double t = static_cast<double>(i) / static_cast<double>(rate);
        samples[i] = static_cast<int16_t>(12000.0 * std::sin(2.0 * M_PI * frequency * t));
    }
    return samples;
}
}  // namespace

TEST_CASE("push stream carries BASS push semantics", "[push]")
{
    bass_test::Device device(0, kRate);

    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    BASS_CHANNELINFO info{};
    REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
    REQUIRE(info.freq == kRate);
    REQUIRE(info.chans == kChans);
    REQUIRE(info.ctype == BASS_CTYPE_STREAM);

    // Nothing queued yet.
    REQUIRE(BASS_StreamPutData(stream, nullptr, 0) == 0);
    REQUIRE(BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE) == 0);
    REQUIRE(BASS_ChannelGetLength(stream, BASS_POS_BYTE) == static_cast<QWORD>(-1));

    // A push stream cannot play before initialisation of the device, but here it
    // is initialised: it starts and immediately reports a stall (no data).
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STALLED);

    const auto pcm = MakeSine(kRate / 10);  // 100 ms
    const DWORD bytes = static_cast<DWORD>(pcm.size() * sizeof(int16_t));

    // BASS_StreamPutData returns the new level of the push buffer.
    REQUIRE(BASS_StreamPutData(stream, pcm.data(), bytes) == bytes);
    REQUIRE(BASS_StreamPutData(stream, nullptr, 0) == bytes);
    REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING; }));

    // The feeder moves data from the push buffer into the playback buffer, so the
    // two counters together never exceed what was pushed.
    REQUIRE(fixtures::WaitFor([&] {
        const DWORD pending = BASS_StreamPutData(stream, nullptr, 0);
        const DWORD playback = BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE);
        return pending == 0 && playback > 0;
    }));

    // Position advances in bytes at the stream's rate.
    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));

    // Real sample data cannot be retrieved from a playback channel.
    std::vector<uint8_t> buffer(1024);
    REQUIRE(BASS_ChannelGetData(stream, buffer.data(), static_cast<DWORD>(buffer.size())) ==
            static_cast<DWORD>(-1));
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_NOTAVAIL);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    REQUIRE(BASS_ErrorGetCode() == BASS_OK);
}

TEST_CASE("push stream input is bounded by the buffer level", "[push]")
{
    bass_test::Device device(0, kRate);
    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    // The usual streaming guard: pending + playback + length must stay within
    // the stream's budget.
    const size_t maxBufferedBytes = static_cast<size_t>(kRate) * sizeof(int16_t) / 2;  // 500 ms

    const auto pcm = MakeSine(kRate / 50);  // 20 ms blocks
    const DWORD blockBytes = static_cast<DWORD>(pcm.size() * sizeof(int16_t));

    size_t accepted = 0;
    for (int i = 0; i < 200; ++i)
    {
        const DWORD pending = BASS_StreamPutData(stream, nullptr, 0);
        const DWORD playback = BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE);
        REQUIRE(pending != static_cast<DWORD>(-1));
        REQUIRE(playback != static_cast<DWORD>(-1));
        const size_t buffered = static_cast<size_t>(pending) + static_cast<size_t>(playback);
        REQUIRE(buffered <= maxBufferedBytes);

        if (buffered + blockBytes > maxBufferedBytes)
        {
            break;
        }
        REQUIRE(BASS_StreamPutData(stream, pcm.data(), blockBytes) != static_cast<DWORD>(-1));
        ++accepted;
    }
    REQUIRE(accepted > 0);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor([&] {
        return BASS_StreamPutData(stream, nullptr, 0) == 0 &&
               BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE) == 0;
    }));

    // With the buffers empty the stream reports BASS_ACTIVE_STALLED again.
    REQUIRE(fixtures::WaitFor([stream] { return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STALLED; }));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("push stream honours BASS_ATTRIB_NOBUFFER and pause/resume", "[push]")
{
    bass_test::Device device(0, kRate);
    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, BASS_SAMPLE_3D, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    // The low-latency hint a voice-chat client sets.
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_NOBUFFER, 1.0f) == TRUE);
    float noBuffer = 0.0f;
    REQUIRE(BASS_ChannelGetAttribute(stream, BASS_ATTRIB_NOBUFFER, &noBuffer) == TRUE);
    REQUIRE(noBuffer == 1.0f);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(BASS_ChannelPause(stream) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PAUSED);

    const auto pcm = MakeSine(kRate / 10);
    REQUIRE(BASS_StreamPutData(stream, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(int16_t))) > 0);

    const QWORD pausedPosition = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == pausedPosition);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING);

    REQUIRE(BASS_ChannelStop(stream) == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("low latency push playback keeps PCM continuous at the mixer cadence", "[push][voice]")
{
    constexpr size_t packetFrames = kRate / 10;
    auto pcm = MakeSine(packetFrames * 10, 997);
    // Optional private voice fixture: 48 kHz mono signed 16-bit PCM.
    if (const auto* path = std::getenv("BAOL_TEST_VOICE_PCM"))
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        REQUIRE(file);
        const auto bytes = static_cast<std::streamoff>(file.tellg());
        REQUIRE(bytes >= static_cast<std::streamoff>(packetFrames * sizeof(int16_t)));
        REQUIRE(bytes % sizeof(int16_t) == 0);
        pcm.resize(static_cast<size_t>(bytes) / sizeof(int16_t));
        file.seekg(0);
        REQUIRE(file.read(reinterpret_cast<char*>(pcm.data()), bytes));
    }

    struct LoopbackGuard
    {
        ~LoopbackGuard()
        {
            BASS_Free();
            BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 0);
        }
    } guard;
    REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 1));
    REQUIRE(BASS_Init(0, kRate, 0, nullptr, nullptr));

    for (const DWORD quantum : {960, 1024})
    {
        CAPTURE(quantum);
        const auto render = [&](bool lowLatency) {
            const auto stream = BASS_StreamCreate(kRate, kChans, 0, STREAMPROC_PUSH, nullptr);
            REQUIRE(stream);
            REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_NOBUFFER, lowLatency ? 1.0f : 0.0f));
            REQUIRE(BASS_ChannelPlay(stream, FALSE));

            const size_t renderFrames = ((pcm.size() + quantum - 1) / quantum + 1) * quantum;
            std::vector<int16_t> mix(renderFrames * 2);
            size_t fed = 0;
            for (size_t played = 0; played < renderFrames; played += quantum)
            {
                // Deliver ~100 ms of PCM at a time, before the mixer needs it.
                while (fed < pcm.size() && fed <= played + quantum)
                {
                    const auto count = std::min(packetFrames, pcm.size() - fed);
                    REQUIRE(BASS_StreamPutData(stream, pcm.data() + fed, count * sizeof(int16_t)) !=
                            static_cast<DWORD>(-1));
                    fed += count;
                }
                REQUIRE(BASS_BAOL_RenderMix(mix.data() + played * 2, quantum) == quantum * 2 * sizeof(int16_t));
            }
            REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) == pcm.size() * sizeof(int16_t));
            REQUIRE(BASS_StreamFree(stream));
            return mix;
        };

        const auto reference = render(false);
        const auto lowLatency = render(true);
        int peak = 0;
        int maxError = 0;
        size_t firstMismatch = reference.size();
        for (size_t i = 0; i < reference.size(); ++i)
        {
            peak = std::max(peak, std::abs(static_cast<int>(reference[i])));
            const auto error = std::abs(static_cast<int>(reference[i]) - lowLatency[i]);
            maxError = std::max(maxError, error);
            if (error > 4)
                firstMismatch = std::min(firstMismatch, i);
        }
        CAPTURE(firstMismatch);
        REQUIRE(peak > 100);
        // Allow only the loopback mixer's integer dithering.
        CHECK(maxError <= 4);
    }
}

TEST_CASE("a repeated Play keeps buffered audio and the position", "[push]")
{
    bass_test::Device device(0, kRate);
    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    const auto pcm = MakeSine(kRate * 2);  // 2 s
    REQUIRE(BASS_StreamPutData(stream, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(int16_t))) > 0);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));

    const DWORD buffered = BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE);
    const QWORD position = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);

    // Playing an already playing channel is a no-op: the OpenAL source and its
    // queue must survive, otherwise audio is dropped mid-stream.
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);
    REQUIRE(BASS_ChannelGetData(stream, nullptr, BASS_DATA_AVAILABLE) + 8192 >= buffered);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) + 8192 >= position);

    // Restarting is explicit: it rewinds and drops the queue.
    REQUIRE(BASS_ChannelPlay(stream, TRUE) == TRUE);
    REQUIRE(fixtures::WaitFor(
        [stream, position] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) < position; }));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("STREAMPROC push flag combinations and invalid arguments", "[push]")
{
    bass_test::Device device(0, kRate);

    // 3D requires mono channels.
    REQUIRE(BASS_StreamCreate(kRate, 2, BASS_SAMPLE_3D, STREAMPROC_PUSH, nullptr) == 0);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_FORMAT);

    REQUIRE(BASS_StreamCreate(0, 1, 0, STREAMPROC_PUSH, nullptr) == 0);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);

    REQUIRE(BASS_StreamCreate(kRate, 1, 0, nullptr, nullptr) == 0);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);

    const HSTREAM stream = BASS_StreamCreate(kRate, 1, BASS_SAMPLE_FLOAT, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    // Float push streams take 32-bit samples; BASS_ChannelBytes2Seconds uses the
    // 4-byte sample size.
    REQUIRE(BASS_ChannelBytes2Seconds(stream, static_cast<QWORD>(kRate) * 4) == Approx(1.0));
    REQUIRE(BASS_ChannelSeconds2Bytes(stream, 1.0) == static_cast<QWORD>(kRate) * 4);

    const std::vector<float> floats(4800, 0.25f);
    REQUIRE(BASS_StreamPutData(stream, floats.data(), static_cast<DWORD>(floats.size() * sizeof(float))) ==
            static_cast<DWORD>(floats.size() * sizeof(float)));

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("a decode stream may free itself from its own data callback", "[push][lifetime]")
{
    // Regression: Decoder::Read runs the user's STREAMPROC, which is allowed to
    // call BASS_StreamFree. The decoder and the channel buffers must survive that
    // re-entrant free instead of being used after destruction.
    bass_test::Device device(0, kRate);

    struct State
    {
        std::atomic<int> calls{0};
        std::atomic<bool> nestedReturned{false};
        HSTREAM handle{0};
    } state;

    auto proc = +[](HSTREAM handle, void* buffer, DWORD length, void* user) -> DWORD {
        auto* s = static_cast<State*>(user);
        if (s->calls.fetch_add(1) == 0)
        {
            // A nested read from inside the callback must be rejected, not
            // allowed to resize the buffers the outer read is filling - request
            // much more than the outer call so a reallocation would show up.
            std::vector<char> nested(static_cast<size_t>(length) * 16);
            s->nestedReturned =
                BASS_ChannelGetData(handle, nested.data(), static_cast<DWORD>(nested.size())) == 0;
            REQUIRE(BASS_StreamFree(handle) == TRUE);
            std::memset(buffer, 0, length);
            return length;  // data for a stream that no longer exists
        }
        std::memset(buffer, 0, length);
        return length;
    };

    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, BASS_STREAM_DECODE, proc, &state);
    REQUIRE(stream != 0);
    state.handle = stream;

    std::vector<int16_t> pcm(256 * kChans);
    // The callback frees the stream, so the read must report no frames and the
    // handle must be gone afterwards - without touching freed memory.
    REQUIRE(BASS_ChannelGetData(stream, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(int16_t))) == 0);
    REQUIRE(state.calls.load() == 1);
    REQUIRE(state.nestedReturned.load());
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
}

TEST_CASE("a playing stream may free itself from its STREAMPROC", "[push][lifetime]")
{
    // The playback path nests two operations (ServiceAudio -> PumpSource), so this
    // catches accounting that subtracts the whole nesting depth instead of the one
    // token the thread holds.
    bass_test::Device device(0, kRate);

    struct State
    {
        std::atomic<int> calls{0};
        std::atomic<bool> freed{false};
        HSTREAM handle{0};
    } state;

    auto proc = +[](HSTREAM handle, void* buffer, DWORD length, void* user) -> DWORD {
        auto* s = static_cast<State*>(user);
        if (s->calls.fetch_add(1) == 0)
        {
            s->freed = BASS_StreamFree(handle) == TRUE;
            std::memset(buffer, 0, length);
            return length;
        }
        std::memset(buffer, 0, length);
        return length;
    };

    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, 0, proc, &state);
    REQUIRE(stream != 0);
    state.handle = stream;
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    REQUIRE(fixtures::WaitFor([&] { return state.calls.load() > 0; }, 3000));
    REQUIRE(state.freed.load());

    // The free happened while playing: the handle must be gone and nothing may
    // deadlock waiting for the playback operation to finish.
    REQUIRE(fixtures::WaitFor([&] {
        return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED &&
               BASS_ErrorGetCode() == BASS_ERROR_HANDLE;
    }, 3000));
}

extern "C" int BASSDEF(BAOL_TestActiveOps)(DWORD);
extern "C" DWORD BASSDEF(BAOL_TestCost)(DWORD);
extern "C" BOOL BASSDEF(BAOL_TestInlineQueue)(DWORD);

namespace
{
DWORD CALLBACK CountBlocks(HSTREAM, void* buf, DWORD n, void* user)
{
    std::memset(buf, 0, n);
    ++*static_cast<std::atomic<unsigned>*>(user);
    return n;
}
}

TEST_CASE("exclusive section does not starve another feeder channel", "[perf][lock]")
{
    std::atomic<unsigned> calls{0};
    bass_test::Device device(0, kRate);
    auto a = BASS_StreamCreate(kRate, 1, 0, &CountBlocks, &calls);
    REQUIRE(a);
    REQUIRE(BASS_ChannelPlay(a, FALSE));
    DWORD flags = 0;
    SECTION("decode channel") { flags = BASS_STREAM_DECODE; }
    SECTION("playback channel") {}
    auto b = BASS_StreamCreate(kRate, 1, flags, STREAMPROC_PUSH, nullptr);
    REQUIRE(b);
    REQUIRE(BASS_ChannelLock(b, TRUE));
    const unsigned baseline = calls.load();
    const bool progressed = fixtures::WaitFor([&] { return calls.load() >= baseline + 12; }, 1500);
    REQUIRE(BASS_ChannelLock(b, FALSE));
    REQUIRE(progressed);
}

TEST_CASE("stable local playback has bounded feeder bookkeeping", "[perf]")
{
    std::atomic<unsigned> calls{0};
    bass_test::Device device(0, kRate);
    auto h = BASS_StreamCreate(kRate, 1, 0, &CountBlocks, &calls);
    REQUIRE(h);
    REQUIRE(BASS_ChannelPlay(h, FALSE));
    REQUIRE(fixtures::WaitFor([&] { return calls.load() >= 16; }));
    const auto growths = BAOL_TestCost(0), queries = BAOL_TestCost(1);
    const auto base = calls.load();
    REQUIRE(fixtures::WaitFor([&] { return calls.load() >= base + 12; }));
    CHECK(BAOL_TestCost(0) - growths == 0);
    CHECK(BAOL_TestCost(1) - queries == 0);
    CHECK(BAOL_TestInlineQueue(h));
}

TEST_CASE("push backlog stays ordered without relocating unread bytes", "[perf][push]")
{
    const auto pcm = MakeSine(131072);
    auto h = BASS_StreamCreate(kRate, 1, BASS_STREAM_DECODE, STREAMPROC_PUSH, nullptr);
    REQUIRE(h);
    constexpr DWORD batch = 65536;
    REQUIRE(BASS_StreamPutData(h, pcm.data(), 3 * batch) == 3 * batch);
    const auto base = BAOL_TestCost(2);
    std::vector<int16_t> out(pcm.size());
    REQUIRE(BASS_ChannelGetData(h, out.data(), batch) == batch);
    REQUIRE(BASS_StreamPutData(h, pcm.data() + 3 * batch / 2, batch) == 3 * batch);
    CHECK(BAOL_TestCost(2) - base == 0);
    REQUIRE(BASS_ChannelGetData(h, out.data() + batch / 2, 3 * batch) == 3 * batch);
    CHECK(out == pcm);
    REQUIRE(BASS_StreamFree(h));
}

TEST_CASE("float push data survives split samples and growth of a wrapped FIFO", "[push][perf]")
{
    const std::array<float, 9> input{0.5f, -0.25f, 0.125f, -0.75f, 0.875f,
                                     0.25f, 0.75f, -0.125f, -0.875f};
    const auto* bytes = reinterpret_cast<const uint8_t*>(input.data());
    auto h = BASS_StreamCreate(kRate, 1, BASS_STREAM_DECODE | BASS_SAMPLE_FLOAT, STREAMPROC_PUSH, nullptr);
    REQUIRE(h);
    std::array<float, 9> out{};
    REQUIRE(BASS_StreamPutData(h, bytes, 13) == 13);
    REQUIRE(BASS_ChannelGetData(h, out.data(), 8) == 8);
    REQUIRE(BASS_StreamPutData(h, bytes + 13, 9) == 14);
    REQUIRE(BASS_ChannelGetData(h, out.data() + 2, 4) == 4);
    REQUIRE(BASS_StreamPutData(h, bytes + 22, 14) == 24);
    REQUIRE(BASS_ChannelGetData(h, out.data() + 3, 24) == 24);
    REQUIRE(out == input);
    REQUIRE(BASS_StreamFree(h));
}

TEST_CASE("a self-free drains after an operation admitted on another thread", "[lifetime][concurrency]")
{
    // The deadlock this guards against: thread A frees its stream from inside a
    // STREAMPROC while thread B is already admitted to the same channel. The
    // teardown must not run inside A's frame (it would wait for B while holding a
    // lock B needs), and it must still complete once both frames are gone.
    // Decode streams need no device: only these two readers can take tokens.
    struct State
    {
        std::atomic<bool> inProc{false};
        std::atomic<bool> observed{false};
        std::atomic<bool> freed{false};
    } state;

    auto proc = +[](HSTREAM handle, void* buffer, DWORD length, void* user) -> DWORD {
        auto* s = static_cast<State*>(user);
        if (!s->inProc.exchange(true))
        {
            // Hold the first frame open until the second thread has entered.
            s->observed = fixtures::WaitFor([handle] { return BAOL_TestActiveOps(handle) == 2; }, 5000);
            s->freed = BASS_StreamFree(handle) == TRUE;
        }
        std::memset(buffer, 0, length);
        return length;
    };

    const HSTREAM stream = BASS_StreamCreate(kRate, kChans, BASS_STREAM_DECODE, proc, &state);
    REQUIRE(stream != 0);

    std::thread first([&] {
        std::vector<int16_t> pcm(256 * kChans);
        BASS_ChannelGetData(stream, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(int16_t)));
    });

    const bool entered = fixtures::WaitFor([&] { return state.inProc.load(); }, 5000);

    std::thread second([&] {
        std::vector<int16_t> pcm(256 * kChans);
        BASS_ChannelGetData(stream, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(int16_t)));
    });

    // CTest owns the process timeout; neither worker may outlive state.
    first.join();
    second.join();
    REQUIRE(entered);
    REQUIRE(state.observed.load());
    REQUIRE(state.freed.load());
    REQUIRE(fixtures::WaitFor([&] {
        return BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED &&
               BASS_ErrorGetCode() == BASS_ERROR_HANDLE;
    }, 5000));
}

TEST_CASE("free and final unlock in STREAMPROC do not drain the current operation", "[lifetime][lock]")
{
    bass_test::Device device(0, kRate);
    bool unlocked = false;
    auto proc = +[](HSTREAM h, void* buffer, DWORD length, void* user) -> DWORD {
        *static_cast<bool*>(user) = BASS_StreamFree(h) && BASS_ChannelLock(h, FALSE);
        std::memset(buffer, 0, length);
        return length;
    };
    auto h = BASS_StreamCreate(kRate, 1, BASS_STREAM_DECODE, proc, &unlocked);
    REQUIRE(h != 0);
    REQUIRE(BASS_ChannelLock(h, TRUE));
    int16_t sample{};
    BASS_ChannelGetData(h, &sample, sizeof(sample));
    REQUIRE(unlocked);
    REQUIRE_FALSE(BASS_StreamFree(h));
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
}

TEST_CASE("callback free joins an existing close request without waiting", "[lifetime][concurrency]")
{
    bass_test::Device device(0, kRate);
    struct State { std::atomic<bool> entered{false}; bool sawClose{}, freed{}; } state;
    auto proc = +[](HSTREAM h, void* buffer, DWORD length, void* user) -> DWORD {
        auto& s = *static_cast<State*>(user);
        s.entered = true;
        // While open this operation cannot upgrade (NOTAVAIL). HANDLE
        // means the foreign closer actually closed admission to the gate.
        s.sawClose = fixtures::WaitFor([h] {
            return !BASS_ChannelLock(h, TRUE) && BASS_ErrorGetCode() == BASS_ERROR_HANDLE;
        }, 5000);
        s.freed = BASS_StreamFree(h);
        std::memset(buffer, 0, length);
        return length;
    };
    auto h = BASS_StreamCreate(kRate, 1, BASS_STREAM_DECODE, proc, &state);
    REQUIRE(h != 0);
    std::thread reader([h] {
        int16_t sample{};
        BASS_ChannelGetData(h, &sample, sizeof(sample));
    });
    const bool entered = fixtures::WaitFor([&] { return state.entered.load(); }, 5000);
    const bool freed = BASS_StreamFree(h);
    reader.join();
    REQUIRE(entered);
    REQUIRE(freed);
    REQUIRE(state.sawClose);
    REQUIRE(state.freed);
    REQUIRE_FALSE(BASS_StreamFree(h));
}
