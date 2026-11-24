// The C++ facade (include/baol/baol.hpp): RAII wrappers, exceptions, helpers.
#include <atomic>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "baol/baol.hpp"

#include "bass_test.hpp"
#include "fixtures.hpp"

TEST_CASE("C++ facade: device, push stream and playback", "[facade]")
{
    baol::DeviceOptions options;
    options.index = 0;  // "no sound" device: deterministic in CI
    options.frequency = 48000;
    baol::Device device(options);

    baol::Channel voice = baol::Channel::Push(48000, 1);
    REQUIRE(voice.valid());
    voice.SetLowLatency().SetVolume(0.5f);
    REQUIRE(voice.Volume() == Catch::Approx(0.5f));

    std::vector<int16_t> block(4800, 1000);
    const size_t level = voice.Push(block.data(), block.size() * sizeof(int16_t));
    REQUIRE(level == block.size() * sizeof(int16_t));
    REQUIRE(voice.PendingPushData() == level);

    voice.Play();
    REQUIRE(voice.IsPlaying());
    REQUIRE(fixtures::WaitFor([&voice] { return voice.Position() > 0; }));

    voice.Pause();
    REQUIRE(voice.State() == baol::Active::Paused);
    voice.Stop();
    REQUIRE(voice.State() == baol::Active::Stopped);
}

TEST_CASE("C++ facade: decode channel, effects and duration", "[facade]")
{
    baol::DeviceOptions options;
    options.index = 0;
    baol::Device device(options);

    const std::string path = bass_test::TestDataPath("tone_mono_44100.ogg");
    baol::Channel channel = baol::Channel::Decode(path);
    REQUIRE(channel.DurationSeconds() == Catch::Approx(0.5).margin(0.1));

    baol::Fx lowpass = channel.AddEffect(BASS_FX_BFX_BQF);
    BASS_BFX_BQF parameters{};
    parameters.lChannel = BASS_BFX_CHANALL;
    parameters.lFilter = BASS_BFX_BQF_LOWPASS;
    parameters.fCenter = 200.0f;
    parameters.fQ = 0.707f;
    lowpass.SetParameters(parameters);

    const BASS_BFX_BQF readBack = lowpass.GetParameters<BASS_BFX_BQF>();
    REQUIRE(readBack.fCenter == Catch::Approx(200.0f));

    std::vector<int16_t> buffer(4096);
    const DWORD got = BASS_ChannelGetData(channel.handle(), buffer.data(),
                                         static_cast<DWORD>(buffer.size() * sizeof(int16_t)));
    REQUIRE(got == buffer.size() * sizeof(int16_t));

    channel.RemoveEffect(lowpass);
    channel.ResetEffects();
    REQUIRE(channel.SeekSeconds(0.1));
    REQUIRE(channel.PositionSeconds() == Catch::Approx(0.1).margin(0.02));
}

TEST_CASE("C++ facade: errors become exceptions and move-only ownership", "[facade]")
{
    baol::DeviceOptions options;
    options.index = 0;
    baol::Device device(options);

    SECTION("invalid file")
    {
        REQUIRE_THROWS_AS(baol::Channel::OpenFile("/definitely/not/here.wav"), baol::Error);
        try
        {
            baol::Channel::OpenFile("/definitely/not/here.wav");
        }
        catch (const baol::Error& error)
        {
            REQUIRE(error.code() == BASS_ERROR_FILEOPEN);
        }
    }

    SECTION("moving transfers ownership exactly once")
    {
        baol::Channel first = baol::Channel::Push(48000, 1);
        const HSTREAM handle = first.handle();
        baol::Channel second = std::move(first);
        REQUIRE_FALSE(first.valid());
        REQUIRE(second.handle() == handle);

        baol::Channel third;
        third = std::move(second);
        REQUIRE(third.handle() == handle);
        REQUIRE(third.Release() == handle);
        REQUIRE_FALSE(third.valid());
        BASS_StreamFree(handle);
    }
}

TEST_CASE("C++ facade: sync callbacks and device enumeration", "[facade]")
{
    baol::DeviceOptions options;
    options.index = 0;
    baol::Device device(options);

    const auto devices = baol::Device::Enumerate();
    REQUIRE_FALSE(devices.empty());
    REQUIRE(devices.front().isNullDevice);

    const std::string path = bass_test::WriteTempFile("facade_end.wav", fixtures::MakeWav(44100, 1, 0.15));
    {
        baol::Channel channel = baol::Channel::OpenFile(path);
        std::atomic<int> ended{0};
        channel.OnEnd([&ended] { ++ended; });
        channel.Play();
        REQUIRE(fixtures::WaitFor([&ended] { return ended.load() > 0; }, 5000));
        REQUIRE(ended.load() == 1);
    }
    bass_test::RemoveFile(path);
}
