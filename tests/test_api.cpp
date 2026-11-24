// Device, configuration, error handling and enumeration.
#include <array>
#include <atomic>
#include <AL/al.h>
#include <AL/alc.h>
#include <chrono>
#include <cstring>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

TEST_CASE("version reports BASS 2.4 for BASS and BASS_FX", "[api]")
{
    REQUIRE(HIWORD(BASS_GetVersion()) == BASSVERSION);
    REQUIRE(HIWORD(BASS_FX_GetVersion()) == BASSVERSION);
}

TEST_CASE("error codes are per-thread and cleared on read", "[api]")
{
    BASS_ErrorGetCode();

    SECTION("invalid handle")
    {
        REQUIRE(BASS_ChannelIsActive(0xDEADBEEF) == BASS_ACTIVE_STOPPED);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
        // Reading clears the slot.
        REQUIRE(BASS_ErrorGetCode() == BASS_OK);
    }

    SECTION("operations without initialisation fail with BASS_ERROR_INIT")
    {
        REQUIRE(BASS_StreamCreateFile(FALSE, "/does/not/exist.wav", 0, 0, 0) == 0);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_INIT);
        REQUIRE(BASS_ChannelPlay(1, FALSE) == FALSE);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
    }
}

TEST_CASE("configuration options round-trip", "[api]")
{
    REQUIRE(BASS_GetConfig(BASS_CONFIG_BUFFER) == 500);
    REQUIRE(BASS_GetConfig(BASS_CONFIG_GVOL_STREAM) == 10000);
    REQUIRE(BASS_GetConfig(BASS_CONFIG_NET_READTIMEOUT) == 10000);

    REQUIRE(BASS_SetConfig(BASS_CONFIG_BUFFER, 250) == TRUE);
    REQUIRE(BASS_GetConfig(BASS_CONFIG_BUFFER) == 250);
    REQUIRE(BASS_SetConfig(BASS_CONFIG_BUFFER, 500) == TRUE);

    REQUIRE(BASS_SetConfigPtr(BASS_CONFIG_NET_AGENT, "baol-test-agent") == TRUE);
    const void* agent = BASS_GetConfigPtr(BASS_CONFIG_NET_AGENT);
    REQUIRE(agent != nullptr);
    REQUIRE(std::strcmp(static_cast<const char*>(agent), "baol-test-agent") == 0);
    REQUIRE(BASS_GetConfigPtr(BASS_CONFIG_NET_PROXY) == nullptr);
}

TEST_CASE("config options enforce key type and access", "[api][config]")
{
    for (DWORD option : {2u, 0x1006u, 0xabcdeu, 0xffffffffu})
    {
        CHECK_FALSE(BASS_SetConfig(option, 73));
        CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        CHECK(BASS_GetConfig(option) == static_cast<DWORD>(-1));
        CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        CHECK_FALSE(BASS_SetConfigPtr(option, "unused"));
        CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        CHECK(BASS_GetConfigPtr(option) == nullptr);
        CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }
    for (DWORD option : {BASS_CONFIG_NET_AGENT, BASS_CONFIG_BAOL_DEVICE})
    {
        CHECK_FALSE(BASS_SetConfig(option, 12));
        CHECK(BASS_GetConfig(option) == static_cast<DWORD>(-1));
        CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }
    CHECK_FALSE(BASS_SetConfigPtr(BASS_CONFIG_BAOL_LOOPBACK, "0"));
    CHECK(BASS_GetConfigPtr(BASS_CONFIG_BUFFER) == nullptr);
    CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    CHECK_FALSE(BASS_SetConfig(BASS_CONFIG_HANDLES, 100));
    CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    auto before = BASS_GetConfig(BASS_CONFIG_HANDLES);
    auto h = BASS_StreamCreate(44100, 1, BASS_STREAM_DECODE, STREAMPROC_PUSH, nullptr);
    REQUIRE(h);
    CHECK(BASS_ChannelSetFX(h, BASS_FX_VOLUME, 0) != 0);
    CHECK(BASS_GetConfig(BASS_CONFIG_HANDLES) == before + 1);
    CHECK(BASS_StreamFree(h));
    CHECK(BASS_GetConfig(BASS_CONFIG_HANDLES) == before);
    CHECK(BASS_SetConfigPtr(BASS_CONFIG_NET_PROXY, ""));
    auto empty = static_cast<const char*>(BASS_GetConfigPtr(BASS_CONFIG_NET_PROXY));
    CHECK((empty && empty[0] == '\0'));
    CHECK_FALSE(BASS_SetConfigPtr(BASS_CONFIG_NET_PROXY, nullptr));
    CHECK(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    CHECK(BASS_GetConfigPtr(BASS_CONFIG_NET_PROXY) == nullptr);
    CHECK(BASS_ErrorGetCode() == BASS_OK);
    CHECK(BASS_SetConfigPtr(BASS_CONFIG_BAOL_DEVICE, ""));
    CHECK(BASS_GetConfigPtr(BASS_CONFIG_BAOL_DEVICE) != nullptr);
    CHECK(BASS_SetConfigPtr(BASS_CONFIG_BAOL_DEVICE, nullptr));
    CHECK(BASS_GetConfigPtr(BASS_CONFIG_BAOL_DEVICE) == nullptr);
}

TEST_CASE("following the default output is enabled unless explicitly disabled", "[api][output-watch]")
{
    CHECK(BASS_GetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT) == 1);
    CHECK(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT, 0));
    CHECK(BASS_GetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT) == 1);
    CHECK(BASS_GetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT) == 0);
    REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT, 1));
    CHECK(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT, 0));
    CHECK(BASS_GetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT) == 1);
    REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT, 1));
}

extern "C" void BASSDEF(BAOL_TestDefaultOutput)(const char*);
extern "C" DWORD BASSDEF(BAOL_TestOutputWatchCount)(BOOL);
extern "C" void BASSDEF(BAOL_TestDisconnectOnce)();
extern "C" BOOL BASSDEF(BAOL_TestCanWatchOutput)();
extern "C" DWORD BASSDEF(BAOL_TestAlObject)(DWORD, BOOL);

TEST_CASE("borrowed output preserves host context and never starts a watcher", "[api][external-context]")
{
    REQUIRE_FALSE(BASS_BAOL_InitWithContext(nullptr, 0));
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    struct Host {
        ALCdevice* device = alcOpenDevice(nullptr);
        ALCcontext* external = device ? alcCreateContext(device, nullptr) : nullptr;
        ALCcontext* other = device ? alcCreateContext(device, nullptr) : nullptr;
        bool attached = false;
        ~Host() {
            if (attached) BASS_Free();
            alcMakeContextCurrent(nullptr);
            if (other) alcDestroyContext(other);
            if (external) alcDestroyContext(external);
            if (device) alcCloseDevice(device);
        }
    } host;
    REQUIRE(host.external);
    REQUIRE(host.other);
    using SetThread = ALCboolean (ALC_APIENTRY*)(ALCcontext*);
    using GetThread = ALCcontext* (ALC_APIENTRY*)();
    auto set = reinterpret_cast<SetThread>(alcGetProcAddress(host.device, "alcSetThreadContext"));
    auto get = reinterpret_cast<GetThread>(alcGetProcAddress(host.device, "alcGetThreadContext"));
    if (!alcIsExtensionPresent(host.device, "ALC_EXT_direct_context"))
    {
        REQUIRE_FALSE(BASS_BAOL_InitWithContext(host.external, 0));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_NOTAVAIL);
        return;
    }
    struct RestoreThread {
        SetThread set;
        ALCcontext* saved;
        ~RestoreThread() { if (set) set(saved); }
    } restore{set, get ? get() : nullptr};
    if (set) REQUIRE(set(nullptr));
    REQUIRE(alcMakeContextCurrent(host.external));
    ALuint source = 0;
    alGenSources(1, &source);
    REQUIRE(source);
    alListenerf(AL_GAIN, 0.375f);
    REQUIRE(alcMakeContextCurrent(host.other));
    auto starts = BAOL_TestOutputWatchCount(FALSE);
    REQUIRE(BASS_BAOL_InitWithContext(host.external, 0));
    host.attached = true;
    REQUIRE(BAOL_TestOutputWatchCount(FALSE) == starts);
    REQUIRE(alcGetCurrentContext() == host.other);
    if (get) REQUIRE(get() == nullptr);
    if (set) REQUIRE(set(host.other));
    REQUIRE_FALSE(BASS_BAOL_InitWithContext(host.external, 0));
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ALREADY);
    auto h = BASS_StreamCreate(44100, 1, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(h);
    REQUIRE(BASS_ChannelLock(h, TRUE));
    REQUIRE(BASS_ChannelPlay(h, FALSE));
    const auto baolSource = BAOL_TestAlObject(h, FALSE);
    const auto nextBuffer = BAOL_TestAlObject(h, TRUE);
    REQUIRE(baolSource);
    REQUIRE(nextBuffer);
    REQUIRE_FALSE(alIsSource(baolSource)); // other context has no such source
    if (set) REQUIRE(set(nullptr));
    REQUIRE(alcMakeContextCurrent(host.external));
    REQUIRE(alIsSource(baolSource));

    // Force one real upload failure: AL refuses to rewrite an attached buffer.
    int16_t silence = 0;
    alBufferData(nextBuffer, AL_FORMAT_MONO16, &silence, sizeof(silence), 44100);
    alSourcei(source, AL_BUFFER, static_cast<ALint>(nextBuffer));
    REQUIRE(alGetError() == AL_NO_ERROR);
    std::array<int16_t, 220> shortBlock{};
    REQUIRE(BASS_StreamPutData(h, shortBlock.data(), sizeof(shortBlock)) == sizeof(shortBlock));
    REQUIRE(BASS_ChannelUpdate(h, 0));
    ALint queued = -1;
    alGetSourcei(baolSource, AL_BUFFERS_QUEUED, &queued);
    REQUIRE(queued == 0);
    REQUIRE(BASS_ChannelGetData(h, nullptr, BASS_DATA_AVAILABLE) == sizeof(shortBlock));
    alSourcei(source, AL_BUFFER, 0);
    alSourcei(0, AL_BUFFER, 0); // leave a stale host error before the retry
    REQUIRE(BASS_ChannelUpdate(h, 0));
    alGetSourcei(baolSource, AL_BUFFERS_QUEUED, &queued);
    REQUIRE(queued == 1);
    // Freeze the AL cursor inside this buffer while the feeder is excluded.
    alSourcePlay(baolSource);
    alSourcePause(baolSource);
    alSourcei(baolSource, AL_SAMPLE_OFFSET, 80);
    REQUIRE(alGetError() == AL_NO_ERROR);
    const auto offset = BASS_ChannelGetPosition(h, BASS_POS_BYTE);
    REQUIRE(offset > 0);
    REQUIRE(offset != static_cast<QWORD>(-1));
    alSourcei(0, AL_BUFFER, 0);
    REQUIRE(BASS_ChannelGetPosition(h, BASS_POS_BYTE) == offset);
    REQUIRE(alcMakeContextCurrent(host.other));
    if (set) REQUIRE(set(host.other));
    std::vector<int16_t> pcm(44100, 1);
    REQUIRE(BASS_StreamPutData(h, pcm.data(), 88200) == 88200);
    REQUIRE(BASS_ChannelLock(h, FALSE));
    REQUIRE(fixtures::WaitFor([h] {
        auto pos = BASS_ChannelGetPosition(h, BASS_POS_BYTE);
        return pos != static_cast<QWORD>(-1) && pos > 30000;
    }));
    BASS_Apply3D();
    REQUIRE(alcGetCurrentContext() == host.other);
    REQUIRE(BASS_Free());
    host.attached = false;
    if (get && set) REQUIRE(get() == host.other);
    if (set) REQUIRE(set(nullptr));
    REQUIRE(alcGetCurrentContext() == host.other);
    REQUIRE(alcMakeContextCurrent(host.external));
    REQUIRE(alIsSource(source));
    REQUIRE_FALSE(alIsSource(baolSource));
    REQUIRE_FALSE(alIsBuffer(nextBuffer));
    ALfloat gain{};
    alGetListenerf(AL_GAIN, &gain);
    REQUIRE(gain == 0.375f);
    alDeleteSources(1, &source);
}

TEST_CASE("default output monitor reopens in place only for unpinned output", "[api][output-watch]")
{
    struct Cleanup {
        ~Cleanup() {
            BAOL_TestDefaultOutput(nullptr);
            BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT, 1);
            BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 0);
            BASS_SetConfigPtr(BASS_CONFIG_BAOL_DEVICE, nullptr);
        }
    } cleanup;
    const auto starts = BAOL_TestOutputWatchCount(FALSE);
    SECTION("changed default preserves a playing stream")
    {
        BAOL_TestDefaultOutput("output A");
        bass_test::Device device(-1);
        const auto reopens = BAOL_TestOutputWatchCount(TRUE);
        auto silence = +[](HSTREAM, void* buf, DWORD n, void*) -> DWORD {
            std::memset(buf, 0, n);
            return n;
        };
        const auto h = BASS_StreamCreate(44100, 1, 0, silence, nullptr);
        REQUIRE(h);
        REQUIRE(BASS_ChannelPlay(h, FALSE));
        if (!BAOL_TestCanWatchOutput())
        {
            REQUIRE(BAOL_TestOutputWatchCount(FALSE) == starts);
            REQUIRE(BASS_StreamFree(h));
            return;
        }
        REQUIRE(BAOL_TestOutputWatchCount(FALSE) == starts + 1);
        BAOL_TestDisconnectOnce(); // first backend reset reports a disconnect
        BAOL_TestDefaultOutput("output B"); // synthetic change, real OpenAL reopen
        REQUIRE(fixtures::WaitFor([&] { return BAOL_TestOutputWatchCount(TRUE) == reopens + 1; }, 9000));
        REQUIRE(BASS_ChannelIsActive(h) == BASS_ACTIVE_PLAYING);
        const auto pos = BASS_ChannelGetPosition(h, BASS_POS_BYTE);
        REQUIRE(fixtures::WaitFor([&] { return BASS_ChannelGetPosition(h, BASS_POS_BYTE) > pos; }));
        REQUIRE(BASS_StreamFree(h));
    }
    SECTION("no worker")
    {
        int index = -1;
        SECTION("opt out") { REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT, 0)); }
        SECTION("no output") { index = 0; }
        SECTION("explicit device") { index = 1; }
        SECTION("forced name") { REQUIRE(BASS_SetConfigPtr(BASS_CONFIG_BAOL_DEVICE, "No Output")); }
        SECTION("loopback") { REQUIRE(BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 1)); }
        bass_test::Device device(index);
        REQUIRE(BAOL_TestOutputWatchCount(FALSE) == starts);
    }
}

TEST_CASE("device enumeration exposes the no-sound device at index 0", "[api][device]")
{
    BASS_DEVICEINFO info{};
    REQUIRE(BASS_GetDeviceInfo(0, &info) == TRUE);
    REQUIRE(info.name != nullptr);
    REQUIRE(info.driver == nullptr);
    REQUIRE((info.flags & BASS_DEVICE_ENABLED) != 0);

    // Real OpenAL devices follow, up to the first out-of-range index.
    int count = 0;
    for (DWORD index = 1;; ++index)
    {
        BASS_DEVICEINFO device{};
        if (BASS_GetDeviceInfo(index, &device) == 0)
        {
            REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_DEVICE);
            break;
        }
        REQUIRE(device.name != nullptr);
        REQUIRE(device.driver != nullptr);
        REQUIRE((device.flags & BASS_DEVICE_ENABLED) != 0);
        ++count;
        REQUIRE(index < 64);
    }
    REQUIRE(count >= 1);
}

TEST_CASE("init, info, pause/start and free", "[api][device]")
{
    bass_test::Device device(0, 44100, BASS_DEVICE_3D);

    BASS_INFO info{};
    REQUIRE(BASS_GetInfo(&info) == TRUE);
    REQUIRE(info.freq > 0);
    REQUIRE(info.speakers >= 2);
    REQUIRE((info.initflags & BASS_DEVICE_3D) != 0);

    // A second initialisation must not succeed.
    REQUIRE(BASS_Init(0, 44100, 0, nullptr, nullptr) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ALREADY);

    REQUIRE(BASS_IsStarted() == 1);
    REQUIRE(BASS_Pause() == TRUE);
    REQUIRE(BASS_IsStarted() == 0);
    REQUIRE(BASS_Start() == TRUE);
    REQUIRE(BASS_IsStarted() == 1);

    REQUIRE(BASS_Stop() == TRUE);
    REQUIRE(BASS_IsStarted() == 0);
    REQUIRE(BASS_Start() == TRUE);

    REQUIRE(BASS_SetVolume(0.25f) == TRUE);
    REQUIRE(BASS_GetVolume() == 0.25f);
    REQUIRE(BASS_SetVolume(1.0f) == TRUE);

    REQUIRE(BASS_Free() == TRUE);
    REQUIRE(BASS_Free() == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_INIT);
}

TEST_CASE("3D factors and listener position round-trip", "[api][3d]")
{
    bass_test::Device device(0);

    REQUIRE(BASS_Set3DFactors(2.0f, 0.5f, 1.5f) == TRUE);
    float dist = 0, roll = 0, doppler = 0;
    REQUIRE(BASS_Get3DFactors(&dist, &roll, &doppler) == TRUE);
    REQUIRE(dist == 2.0f);
    REQUIRE(roll == 0.5f);
    REQUIRE(doppler == 1.5f);

    const BASS_3DVECTOR position{1.0f, 2.0f, 3.0f};
    const BASS_3DVECTOR velocity{0.1f, 0.0f, 0.0f};
    const BASS_3DVECTOR front{0.0f, -1.0f, 0.0f};
    const BASS_3DVECTOR top{0.0f, 0.0f, 1.0f};
    REQUIRE(BASS_Set3DPosition(&position, &velocity, &front, &top) == TRUE);

    BASS_3DVECTOR outPosition{}, outVelocity{}, outFront{}, outTop{};
    REQUIRE(BASS_Get3DPosition(&outPosition, &outVelocity, &outFront, &outTop) == TRUE);
    REQUIRE(outPosition.x == 1.0f);
    REQUIRE(outPosition.y == 2.0f);
    REQUIRE(outPosition.z == 3.0f);
    REQUIRE(outFront.y == -1.0f);
    REQUIRE(outTop.z == 1.0f);

    BASS_Apply3D();

    // Leaving values untouched by passing NULL keeps the previous ones.
    REQUIRE(BASS_Set3DPosition(nullptr, nullptr, nullptr, nullptr) == TRUE);
    REQUIRE(BASS_Get3DPosition(&outPosition, nullptr, nullptr, nullptr) == TRUE);
    REQUIRE(outPosition.x == 1.0f);
}

TEST_CASE("unsupported plugins fail instead of pretending", "[api]")
{
    REQUIRE(BASS_PluginLoad("libbass_aac.so", 0) == 0);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_NOTAVAIL);
    REQUIRE(BASS_PluginFree(1) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
}

TEST_CASE("BASS_ChannelLock provides real cross-thread exclusion", "[api][lock]")
{
    bass_test::Device device(0);
    const HSTREAM stream = BASS_StreamCreate(48000, 1, BASS_STREAM_DECODE, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    // An unlock without a matching lock is an error, not a silent success.
    REQUIRE(BASS_ChannelLock(stream, FALSE) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ALREADY);

    // Recursive locking by the same thread is allowed and needs matching unlocks.
    REQUIRE(BASS_ChannelLock(stream, TRUE) == TRUE);
    REQUIRE(BASS_ChannelLock(stream, TRUE) == TRUE);

    // No Catch2 assertion may run on the worker thread (Catch2 is not thread
    // safe, and TSan flags it), so it only records what it observed.
    std::atomic<bool> otherEntered{false};
    std::atomic<bool> otherLocked{false};
    std::atomic<bool> otherUnlocked{false};
    std::atomic<bool> otherReady{false};
    std::thread other([&] {
        otherReady = true;                                     // about to block
        otherLocked = BASS_ChannelLock(stream, TRUE) == TRUE;   // blocks while we hold it
        otherEntered = true;
        otherUnlocked = BASS_ChannelLock(stream, FALSE) == TRUE;
    });
    while (!otherReady.load())
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    REQUIRE(otherEntered.load() == false);  // still excluded

    REQUIRE(BASS_ChannelLock(stream, FALSE) == TRUE);  // depth 2 -> 1
    REQUIRE(otherEntered.load() == false);             // still excluded
    REQUIRE(BASS_ChannelLock(stream, FALSE) == TRUE);  // depth 1 -> 0, releases
    other.join();
    REQUIRE(otherLocked.load());
    REQUIRE(otherEntered.load());
    REQUIRE(otherUnlocked.load());

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("freeing a locked channel waits for its owner", "[api][lock]")
{
    bass_test::Device device(0);
    const HSTREAM stream = BASS_StreamCreate(48000, 1, BASS_STREAM_DECODE, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelLock(stream, TRUE) == TRUE);

    std::atomic<bool> attempted{false};
    std::atomic<bool> freed{false};
    std::thread other([&] {
        attempted = true;
        freed = BASS_StreamFree(stream) == TRUE;  // must block until we unlock
    });
    while (!attempted.load())
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    REQUIRE(freed.load() == false);  // still waiting

    REQUIRE(BASS_ChannelLock(stream, FALSE) == TRUE);
    other.join();
    REQUIRE(freed.load());
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
}

TEST_CASE("freeing a channel from inside its own lock completes on unlock", "[api][lock]")
{
    bass_test::Device device(0);
    const HSTREAM stream = BASS_StreamCreate(48000, 1, BASS_STREAM_DECODE, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelLock(stream, TRUE) == TRUE);

    // BASS completes the free when the last lock is released, so the call itself
    // returns TRUE and the handle stays usable until then.
    REQUIRE(BASS_StreamFree(stream) == TRUE);
    REQUIRE(BASS_ChannelLock(stream, TRUE) == TRUE);   // still resolvable
    REQUIRE(BASS_ChannelLock(stream, FALSE) == TRUE);  // depth 2 -> 1
    REQUIRE(BASS_ChannelLock(stream, FALSE) == TRUE);  // last unlock frees it

    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_STOPPED);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
}

TEST_CASE("device free invalidates channels locked by its caller", "[api][lock]")
{
    bass_test::Device device(0);
    auto h = BASS_StreamCreate(48000, 1, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(h);
    REQUIRE(BASS_ChannelLock(h, TRUE));
    REQUIRE(BASS_Free());
    REQUIRE_FALSE(BASS_ChannelLock(h, FALSE));
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);
}
