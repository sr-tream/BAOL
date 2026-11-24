// 3D channels: attributes, positions, mono requirement and device modes.
#include <algorithm>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

TEST_CASE("3D channel attributes round-trip", "[3d]")
{
    bass_test::Device device(0, 48000, BASS_DEVICE_3D);

    const HSTREAM stream = BASS_StreamCreate(48000, 1, BASS_SAMPLE_3D, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    BASS_CHANNELINFO info{};
    REQUIRE(BASS_ChannelGetInfo(stream, &info) == TRUE);
    REQUIRE((info.flags & BASS_SAMPLE_3D) != 0);

    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_NORMAL, 3.0f, 75.0f, 180, 360, 0.25f) == TRUE);

    DWORD mode = 0;
    float min = 0, max = 0, outvol = 0;
    DWORD inner = 0, outer = 0;
    REQUIRE(BASS_ChannelGet3DAttributes(stream, &mode, &min, &max, &inner, &outer, &outvol) == TRUE);
    REQUIRE(mode == BASS_3DMODE_NORMAL);
    REQUIRE(min == 3.0f);
    REQUIRE(max == 75.0f);
    REQUIRE(inner == 180u);
    REQUIRE(outer == 360u);
    REQUIRE(outvol == 0.25f);

    // -1 keeps the previous value.
    REQUIRE(BASS_ChannelSet3DAttributes(stream, -1, -1.0f, -1.0f, -1, -1, -1.0f) == TRUE);
    REQUIRE(BASS_ChannelGet3DAttributes(stream, &mode, &min, &max, &inner, &outer, &outvol) == TRUE);
    REQUIRE(min == 3.0f);
    REQUIRE(max == 75.0f);

    const BASS_3DVECTOR position{1.0f, 0.0f, 5.0f};
    const BASS_3DVECTOR orientation{0.0f, 1.0f, 0.0f};
    const BASS_3DVECTOR velocity{0.0f, 0.0f, -1.0f};
    REQUIRE(BASS_ChannelSet3DPosition(stream, &position, &orientation, &velocity) == TRUE);

    BASS_3DVECTOR readPosition{}, readOrientation{}, readVelocity{};
    REQUIRE(BASS_ChannelGet3DPosition(stream, &readPosition, &readOrientation, &readVelocity) == TRUE);
    REQUIRE(readPosition.z == 5.0f);
    REQUIRE(readOrientation.y == 1.0f);
    REQUIRE(readVelocity.z == -1.0f);

    // Switching 3D processing off must be allowed.
    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_OFF, -1.0f, -1.0f, -1, -1, -1.0f) == TRUE);
    REQUIRE(BASS_ChannelGet3DAttributes(stream, &mode, nullptr, nullptr, nullptr, nullptr, nullptr) == TRUE);
    REQUIRE(mode == BASS_3DMODE_OFF);

    // And back on, relative to the listener.
    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_RELATIVE, -1.0f, -1.0f, -1, -1, -1.0f) == TRUE);
    REQUIRE(BASS_ChannelGet3DAttributes(stream, &mode, nullptr, nullptr, nullptr, nullptr, nullptr) == TRUE);
    REQUIRE(mode == BASS_3DMODE_RELATIVE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("3D calls on a non-3D channel report BASS_ERROR_NO3D", "[3d]")
{
    bass_test::Device device(0, 48000);

    const HSTREAM stream = BASS_StreamCreate(48000, 1, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    const BASS_3DVECTOR position{0.0f, 0.0f, 1.0f};
    REQUIRE(BASS_ChannelSet3DPosition(stream, &position, nullptr, nullptr) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_NO3D);
    REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_NORMAL, 1.0f, 10.0f, 90, 180, 0.0f) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_NO3D);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("3D voice channel: measured attenuation, panning and cone", "[3d][voice]")
{
    // Offline rendering through OpenAL-Soft's loopback device: the mix is
    // generated on demand, so the spatialisation is measured, not assumed.
    constexpr DWORD kRate = 48000;
    constexpr float kInputLevel = 8000.0f;

    // The loopback device is chosen at BASS_Init time and the configuration is
    // process wide, so it has to be reset when the test is done.
    struct LoopbackGuard
    {
        LoopbackGuard() { BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 1); }
        ~LoopbackGuard()
        {
            BASS_Free();
            BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 0);
        }
    } loopbackGuard;

    bass_test::Device device(0);
    REQUIRE(BASS_Free() == TRUE);
    REQUIRE(BASS_Init(0, kRate, 0, nullptr, nullptr) == TRUE);
    REQUIRE(BASS_Set3DFactors(1.0f, 1.0f, 1.0f) == TRUE);
    const BASS_3DVECTOR front{0.0f, 0.0f, 1.0f};
    const BASS_3DVECTOR top{0.0f, 1.0f, 0.0f};
    REQUIRE(BASS_Set3DPosition(nullptr, nullptr, &front, &top) == TRUE);
    BASS_Apply3D();

    const HSTREAM voice = BASS_StreamCreate(kRate, 1, BASS_SAMPLE_3D | BASS_SAMPLE_MONO, STREAMPROC_PUSH, nullptr);
    REQUIRE(voice != 0);
    // The measurements need a queue deep enough to cover one render call, so the
    // low-latency hint of the voice path is not used here.
    REQUIRE(BASS_ChannelSetAttribute(voice, BASS_ATTRIB_BUFFER, 1.0f) == TRUE);

    // A steady tone, pushed while the mix is rendered.
    std::vector<int16_t> block(4800);
    for (size_t i = 0; i < block.size(); ++i)
    {
        block[i] = static_cast<int16_t>(kInputLevel *
                                        std::sin(2.0 * M_PI * 1000.0 * static_cast<double>(i) / kRate));
    }

    struct Level
    {
        double left;   // peak amplitude, left channel
        double right;  // peak amplitude, right channel
        double total() const { return std::hypot(left, right); }
    };

    // Keeps the channel playing and only moves the source: the queued buffers are
    // flushed by rendering 16 windows (16*256 frames > 4*960 frames of queue), so
    // the peaks of the last windows belong to the new position only. Peak values
    // are used instead of RMS so a partially silent window cannot dilute them.
    auto measure = [&](float x, float y, float z, const BASS_3DVECTOR* orientation) {
        const BASS_3DVECTOR position{x, y, z};
        REQUIRE(BASS_ChannelSet3DPosition(voice, &position, orientation, nullptr) == TRUE);

        std::vector<int16_t> mix(256 * 2);
        int peakLeft = 0;
        int peakRight = 0;
        for (int window = 0; window < 24; ++window)
        {
            REQUIRE(BASS_StreamPutData(voice, block.data(),
                                       static_cast<DWORD>(block.size() * sizeof(int16_t))) != static_cast<DWORD>(-1));
            REQUIRE(BASS_BAOL_RenderMix(mix.data(), 256) == 256u * 2u * sizeof(int16_t));
            if (window == 23)
            {
                // The last window is fully past the queue flush.
                for (size_t i = 0; i < 256; ++i)
                {
                    peakLeft = std::max(peakLeft, std::abs(static_cast<int>(mix[2 * i])));
                    peakRight = std::max(peakRight, std::abs(static_cast<int>(mix[2 * i + 1])));
                }
            }
        }
        REQUIRE(peakLeft > 0);
        return Level{static_cast<double>(peakLeft), static_cast<double>(peakRight)};
    };

    // No projection cone and no distance attenuation at the reference distance.
    REQUIRE(BASS_ChannelSet3DAttributes(voice, BASS_3DMODE_NORMAL, 3.0f, 300.0f, 0, 0, 1.0f) == TRUE);
    // Start playback once; measure() only moves the source afterwards.
    REQUIRE(BASS_ChannelPlay(voice, FALSE) == TRUE);
    // Warm up: the first renders still fill the ring and the OpenAL queue.
    (void)measure(0.0f, 0.0f, 3.0f, nullptr);
    (void)measure(0.0f, 0.0f, 3.0f, nullptr);
    const Level atReference = measure(0.0f, 0.0f, 3.0f, nullptr);
    const double full = atReference.total();
    INFO("level at the reference distance: " << full << " (input " << kInputLevel << ")");
    REQUIRE(full > kInputLevel * 0.4);

    SECTION("distance attenuation follows BASS's linear min->max law")
    {
        // gain = 1 - rolloff * (d - min) / (max - min), min = 3, max = 300. The
        // levels are compared relatively: an absolute anchor would depend on
        // OpenAL's near-field handling, while the *slope* is the model that has to
        // match BASS.
        auto gain = [](double distance) { return 1.0 - (distance - 3.0) / 297.0; };

        // `near`/`far` are legacy Windows macros, so the level is named at75.
        const Level at75 = measure(0.0f, 0.0f, 75.0f, nullptr);
        REQUIRE(at75.total() > kInputLevel * 0.3);

        // An explicit array keeps clang (llvm-mingw) and GCC happy: a braced
        // initializer list with a deduced pair type is not portable.
        const std::pair<float, double> distances[] = {{151.5f, 0.5}, {250.0f, gain(250.0)}};
        for (const auto& [distance, expected] : distances)
        {
            const Level level = measure(0.0f, 0.0f, distance, nullptr);
            const double ratio = level.total() / at75.total();
            INFO("d=" << distance << " ratio to d=75: " << ratio << " expected "
                      << expected / gain(75.0));
            // OpenAL-Soft adds its own near-field handling on top of the linear
            // model, so a few percent of residual is expected; the tolerance is
            // constant over the whole three-decade range instead of growing.
            REQUIRE(ratio == Approx(expected / gain(75.0)).epsilon(0.06));
            // Attenuation must never increase with distance.
            REQUIRE(level.total() <= at75.total());
        }

        // Close to the reference distance the source is clearly louder than at 75.
        const Level atMin = measure(0.0f, 0.0f, 3.0f, nullptr);
        INFO("d=3 level=" << atMin.total() << " d=75 level=" << at75.total());
        REQUIRE(atMin.total() > at75.total());

        // Near the maximum distance the source is effectively silent (the model
        // reaches 0 at max = 300); single-window peaks are dominated by rounding
        // there, so only the magnitude is asserted.
        // `far` is a legacy Windows macro as well, hence at299.
        const Level at299 = measure(0.0f, 0.0f, 299.0f, nullptr);
        INFO("d=299 level=" << at299.total() << " d=75 level=" << at75.total());
        REQUIRE(at299.total() < at75.total() * 0.05);
    }

    SECTION("panning follows the source direction")
    {
        const Level rightSide = measure(4.0f, 0.0f, 3.0f, nullptr);
        INFO("right: L=" << rightSide.left << " R=" << rightSide.right);
        REQUIRE(rightSide.right > rightSide.left * 2.0);

        const Level leftSide = measure(-4.0f, 0.0f, 3.0f, nullptr);
        INFO("left: L=" << leftSide.left << " R=" << leftSide.right);
        REQUIRE(leftSide.left > leftSide.right * 2.0);
    }

    SECTION("projection cone: 45/270 degrees with outvol 0.4, as used for voice")
    {
        // The voice channel uses BASS_ChannelSet3DAttributes(normal, 3, 300, 45, 270, 0.4):
        // a source facing the listener is heard at full volume, while one facing
        // away is attenuated by outvol.
        REQUIRE(BASS_ChannelSet3DAttributes(voice, BASS_3DMODE_NORMAL, 3.0f, 300.0f, 45, 270, 0.4f) == TRUE);

        const BASS_3DVECTOR towardsListener{0.0f, 0.0f, -1.0f};
        const BASS_3DVECTOR awayFromListener{0.0f, 0.0f, 1.0f};

        const Level facing = measure(0.0f, 0.0f, 50.0f, &towardsListener);
        const Level facingAway = measure(0.0f, 0.0f, 50.0f, &awayFromListener);
        INFO("facing: " << facing.total() << " facing away: " << facingAway.total());
        REQUIRE(facing.total() > facingAway.total() * 1.5);
        // Outside the cone the level is scaled by outvol (0.4) on top of the
        // distance attenuation, which is the same for both measurements.
        REQUIRE(facingAway.total() == Approx(facing.total() * 0.4).epsilon(0.1));
    }

    SECTION("0/0 projection angles mean omnidirectional, as in BASS")
    {
        // Also used by the caller: (5, 25, 0, 0, 0.6). BASS applies no cone
        // there, so the outside volume must not attenuate the source.
        REQUIRE(BASS_ChannelSet3DAttributes(voice, BASS_3DMODE_NORMAL, 5.0f, 25.0f, 0, 0, 0.6f) == TRUE);
        const Level withOutvol = measure(0.0f, 0.0f, 5.0f, nullptr);
        REQUIRE(BASS_ChannelSet3DAttributes(voice, BASS_3DMODE_NORMAL, 5.0f, 25.0f, 0, 0, 1.0f) == TRUE);
        const Level withUnity = measure(0.0f, 0.0f, 5.0f, nullptr);
        INFO("outvol 0.6: " << withOutvol.total() << " outvol 1.0: " << withUnity.total());
        REQUIRE(withOutvol.total() == Approx(withUnity.total()).epsilon(0.02));
    }

    SECTION("BASS_3DMODE_OFF disables the spatialisation")
    {
        REQUIRE(BASS_ChannelSet3DAttributes(voice, BASS_3DMODE_OFF, -1.0f, -1.0f, -1, -1, -1.0f) == TRUE);
        const Level off = measure(4.0f, 0.0f, 3.0f, nullptr);
        INFO("mode off: L=" << off.left << " R=" << off.right);
        REQUIRE(off.left == Approx(off.right).epsilon(0.05));
    }

    REQUIRE(BASS_StreamFree(voice) == TRUE);
}

TEST_CASE("2D mono channels play at full level in both channels", "[3d][voice]")
{
    // BASS plays a mono stream at full level in both channels. OpenAL's pan law
    // makes a centred mono source 4.5 dB quieter, so BAOL duplicates mono to
    // stereo for non-3D channels. Measured through the loopback device.
    constexpr DWORD kRate = 48000;
    constexpr int kAmplitude = 8000;

    struct LoopbackGuard
    {
        LoopbackGuard() { BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 1); }
        ~LoopbackGuard()
        {
            BASS_Free();
            BASS_SetConfig(BASS_CONFIG_BAOL_LOOPBACK, 0);
        }
    } loopbackGuard;

    bass_test::Device device(0);
    REQUIRE(BASS_Free() == TRUE);
    REQUIRE(BASS_Init(0, kRate, 0, nullptr, nullptr) == TRUE);

    const HSTREAM stream = BASS_StreamCreate(kRate, 1, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelSetAttribute(stream, BASS_ATTRIB_BUFFER, 1.0f) == TRUE);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    std::vector<int16_t> tone(4800);
    for (size_t i = 0; i < tone.size(); ++i)
    {
        tone[i] = static_cast<int16_t>(kAmplitude * std::sin(2.0 * M_PI * 1000.0 *
                                                            static_cast<double>(i) / kRate));
    }

    std::vector<int16_t> mix(256 * 2);
    int peakLeft = 0;
    int peakRight = 0;
    for (int chunk = 0; chunk < 24; ++chunk)
    {
        REQUIRE(BASS_StreamPutData(stream, tone.data(),
                                   static_cast<DWORD>(tone.size() * sizeof(int16_t))) != static_cast<DWORD>(-1));
        REQUIRE(BASS_BAOL_RenderMix(mix.data(), 256) == 256u * 2u * sizeof(int16_t));
        if (chunk >= 8)
        {
            for (size_t i = 0; i < 256; ++i)
            {
                peakLeft = std::max(peakLeft, std::abs(static_cast<int>(mix[2 * i])));
                peakRight = std::max(peakRight, std::abs(static_cast<int>(mix[2 * i + 1])));
            }
        }
    }
    INFO("peak L=" << peakLeft << " R=" << peakRight << " input=" << kAmplitude);
    REQUIRE(peakLeft > kAmplitude * 0.97);
    REQUIRE(peakRight > kAmplitude * 0.97);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}

TEST_CASE("3D playback with a moving listener stays consistent", "[3d][playback]")
{
    bass_test::Device device(0, 48000, BASS_DEVICE_3D);

    REQUIRE(BASS_Set3DFactors(1.0f, 0.6f, 1.0f) == TRUE);
    const BASS_3DVECTOR front{0.0f, -1.0f, 0.0f};
    const BASS_3DVECTOR top{0.0f, 0.0f, 1.0f};
    REQUIRE(BASS_Set3DPosition(nullptr, nullptr, &front, &top) == TRUE);
    BASS_Apply3D();

    const HSTREAM stream = BASS_StreamCreate(48000, 1, BASS_SAMPLE_3D, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);
    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    std::vector<int16_t> block(4800);
    for (size_t i = 0; i < block.size(); ++i)
    {
        block[i] = static_cast<int16_t>(8000 * std::sin(2.0 * M_PI * 440.0 * static_cast<double>(i) / 48000.0));
    }

    for (int step = 0; step < 40; ++step)
    {
        const auto x = static_cast<float>(step) * 0.5f;
        const BASS_3DVECTOR position{x, 0.0f, 4.0f};
        const BASS_3DVECTOR velocity{1.0f, 0.0f, 0.0f};
        REQUIRE(BASS_ChannelSet3DPosition(stream, &position, nullptr, &velocity) == TRUE);
        REQUIRE(BASS_ChannelSet3DAttributes(stream, BASS_3DMODE_NORMAL, 3.0f, 75.0f, -1, -1, -1.0f) == TRUE);
        REQUIRE(BASS_StreamPutData(stream, block.data(),
                                   static_cast<DWORD>(block.size() * sizeof(int16_t))) !=
                static_cast<DWORD>(-1));
        BASS_Apply3D();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING);
    REQUIRE(BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0);

    // Device level pause keeps the API state reportable.
    REQUIRE(BASS_Pause() == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PAUSED_DEVICE);
    REQUIRE(BASS_Start() == TRUE);
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
}
