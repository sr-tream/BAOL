// Software BASS_FX effects: verification through decode channels.
#include <cmath>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "bass_test.hpp"

namespace
{
// Decodes a 0.25 s tone through the given channel and returns its RMS.
double ToneRms(HSTREAM stream)
{
    REQUIRE(BASS_ChannelSetPosition(stream, 0, BASS_POS_BYTE | BASS_POS_FLUSH) == TRUE);
    const auto samples = bass_test::DrainChannel(stream, 200000);
    REQUIRE(samples.size() > 1000);
    return bass_test::Rms(samples.data(), samples.size());
}

std::string MakeToneFile(const char* name, double toneHz)
{
    return bass_test::WriteTempFile(name, fixtures::MakeWav(44100, 1, 0.25, toneHz, 0.5));
}
}  // namespace

TEST_CASE("BASS_FX_BFX_BQF filters attenuate the expected band", "[fx]")
{
    bass_test::Device device(0);
    const std::string path = MakeToneFile("fx_bqf.wav", 6000.0);
    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);

    const double unfiltered = ToneRms(stream);
    REQUIRE(unfiltered > 0.2);

    const HFX lowpass = BASS_ChannelSetFX(stream, BASS_FX_BFX_BQF, 0);
    REQUIRE(lowpass != 0);

    BASS_BFX_BQF parameters{};
    parameters.lChannel = BASS_BFX_CHANALL;
    parameters.lFilter = BASS_BFX_BQF_LOWPASS;
    parameters.fCenter = 300.0f;
    parameters.fQ = 0.707f;
    REQUIRE(BASS_FXSetParameters(lowpass, &parameters) == TRUE);

    BASS_BFX_BQF readBack{};
    REQUIRE(BASS_FXGetParameters(lowpass, &readBack) == TRUE);
    REQUIRE(readBack.fCenter == 300.0f);
    REQUIRE(readBack.lFilter == BASS_BFX_BQF_LOWPASS);
    REQUIRE(readBack.lChannel == BASS_BFX_CHANALL);

    const double filtered = ToneRms(stream);
    INFO("unfiltered=" << unfiltered << " filtered=" << filtered);
    REQUIRE(filtered < unfiltered * 0.2);

    // A high-pass at the same place lets the tone through again.
    parameters.lFilter = BASS_BFX_BQF_HIGHPASS;
    parameters.fCenter = 1000.0f;
    REQUIRE(BASS_FXSetParameters(lowpass, &parameters) == TRUE);
    const double passed = ToneRms(stream);
    INFO("passed=" << passed);
    REQUIRE(passed > unfiltered * 0.5);

    // Removing the effect restores the untouched signal.
    REQUIRE(BASS_ChannelRemoveFX(stream, lowpass) == TRUE);
    const double restored = ToneRms(stream);
    REQUIRE(restored == Approx(unfiltered).epsilon(0.05));

    REQUIRE(BASS_ChannelSetFX(stream, BASS_FX_BFX_BQF, 0) != 0);
    REQUIRE(BASS_FXReset(stream) == TRUE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("volume effects scale the signal", "[fx]")
{
    bass_test::Device device(0);
    const std::string path = MakeToneFile("fx_volume.wav", 1000.0);
    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);

    const double full = ToneRms(stream);
    REQUIRE(full > 0.2);

    SECTION("BASS_FX_BFX_VOLUME")
    {
        const HFX volume = BASS_ChannelSetFX(stream, BASS_FX_BFX_VOLUME, 0);
        REQUIRE(volume != 0);
        BASS_BFX_VOLUME parameters{};
        parameters.lChannel = BASS_BFX_CHANALL;
        parameters.fVolume = 0.25f;
        REQUIRE(BASS_FXSetParameters(volume, &parameters) == TRUE);

        const double quiet = ToneRms(stream);
        REQUIRE(quiet == Approx(full * 0.25).epsilon(0.05));
    }

    SECTION("BASS_FX_VOLUME (built-in) with a zero ramp time")
    {
        const HFX volume = BASS_ChannelSetFX(stream, BASS_FX_VOLUME, 0);
        REQUIRE(volume != 0);
        BASS_FX_VOLUME_PARAM parameters{};
        parameters.fTarget = 0.0f;
        parameters.fCurrent = -1.0f;
        parameters.fTime = 0.0f;
        REQUIRE(BASS_FXSetParameters(volume, &parameters) == TRUE);

        const double silent = ToneRms(stream);
        REQUIRE(silent < 0.01);

        BASS_FX_VOLUME_PARAM readBack{};
        REQUIRE(BASS_FXGetParameters(volume, &readBack) == TRUE);
        REQUIRE(readBack.fTarget == 0.0f);
    }

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("peaking equalizer boosts its band, echo and distortion stay stable", "[fx]")
{
    bass_test::Device device(0);
    const std::string path = MakeToneFile("fx_eq.wav", 1000.0);

    SECTION("BASS_FX_BFX_PEAKEQ")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
        REQUIRE(stream != 0);
        const double flat = ToneRms(stream);

        const HFX eq = BASS_ChannelSetFX(stream, BASS_FX_BFX_PEAKEQ, 0);
        REQUIRE(eq != 0);
        BASS_BFX_PEAKEQ parameters{};
        parameters.lChannel = BASS_BFX_CHANALL;
        parameters.lBand = 0;
        parameters.fCenter = 1000.0f;
        parameters.fBandwidth = 1.0f;
        parameters.fQ = 0.707f;
        parameters.fGain = 12.0f;
        REQUIRE(BASS_FXSetParameters(eq, &parameters) == TRUE);

        const double boosted = ToneRms(stream);
        INFO("flat=" << flat << " boosted=" << boosted);
        REQUIRE(boosted > flat * 1.5);

        BASS_BFX_PEAKEQ readBack{};
        readBack.lBand = 0;
        REQUIRE(BASS_FXGetParameters(eq, &readBack) == TRUE);
        REQUIRE(readBack.fGain == 12.0f);

        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }

    SECTION("BASS_FX_BFX_ECHO4")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
        REQUIRE(stream != 0);
        const HFX echo = BASS_ChannelSetFX(stream, BASS_FX_BFX_ECHO4, 0);
        REQUIRE(echo != 0);
        BASS_BFX_ECHO4 parameters{};
        parameters.lChannel = BASS_BFX_CHANALL;
        parameters.fDryMix = 0.0f;
        parameters.fWetMix = 1.0f;
        parameters.fFeedback = 0.3f;
        parameters.fDelay = 0.1f;
        parameters.bStereo = FALSE;
        REQUIRE(BASS_FXSetParameters(echo, &parameters) == TRUE);

        std::vector<int16_t> buffer(4410);
        const DWORD got = BASS_ChannelGetData(stream, buffer.data(),
                                             static_cast<DWORD>(buffer.size() * sizeof(int16_t)));
        REQUIRE(got == buffer.size() * sizeof(int16_t));
        // Dry mix is zero and the delay has not elapsed yet: the output is silent.
        REQUIRE(bass_test::Rms(buffer.data(), buffer.size()) < 0.01);

        BASS_BFX_ECHO4 readBack{};
        REQUIRE(BASS_FXGetParameters(echo, &readBack) == TRUE);
        REQUIRE(readBack.fDelay == Approx(0.1f));
        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }

    SECTION("BASS_FX_BFX_DISTORTION")
    {
        const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
        REQUIRE(stream != 0);
        const double clean = ToneRms(stream);

        const HFX distortion = BASS_ChannelSetFX(stream, BASS_FX_BFX_DISTORTION, 0);
        REQUIRE(distortion != 0);
        BASS_BFX_DISTORTION parameters{};
        parameters.lChannel = BASS_BFX_CHANALL;
        parameters.fDrive = 5.0f;
        parameters.fDryMix = 0.0f;
        parameters.fWetMix = 1.0f;
        parameters.fFeedback = 0.0f;
        parameters.fVolume = 1.0f;
        REQUIRE(BASS_FXSetParameters(distortion, &parameters) == TRUE);

        const double distorted = ToneRms(stream);
        INFO("clean=" << clean << " distorted=" << distorted);
        REQUIRE(distorted > clean);

        REQUIRE(BASS_StreamFree(stream) == TRUE);
    }

    bass_test::RemoveFile(path);
}

TEST_CASE("BASS_FX parameter validation matches the reference add-on", "[fx]")
{
    // Every rule below was measured on the reference BASS_FX implementation,
    // which returns BASS_ERROR_ILLPARAM for exactly these cases.
    bass_test::Device device(0);
    const std::string path = bass_test::WriteTempFile("fx_rules.wav", fixtures::MakeWav(44100, 1, 0.1));
    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);
    const HFX bqf = BASS_ChannelSetFX(stream, BASS_FX_BFX_BQF, 0);
    REQUIRE(bqf != 0);

    auto setBqf = [bqf](int filter, float center, float gain, float bandwidth, float q, float s) {
        BASS_BFX_BQF p{};
        p.lChannel = BASS_BFX_CHANALL;
        p.lFilter = filter;
        p.fCenter = center;
        p.fGain = gain;
        p.fBandwidth = bandwidth;
        p.fQ = q;
        p.fS = s;
        return BASS_FXSetParameters(bqf, &p) != FALSE;
    };

    SECTION("non-shelf filters reject a shelf slope")
    {
        REQUIRE(setBqf(BASS_BFX_BQF_LOWPASS, 1000.0f, 0.0f, 0.0f, 0.707f, 0.0f));
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWPASS, 1000.0f, 0.0f, 0.0f, 0.707f, 0.5f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }

    SECTION("shelf filters require a slope and no bandwidth/Q")
    {
        REQUIRE(setBqf(BASS_BFX_BQF_LOWSHELF, 1000.0f, 6.0f, 0.0f, 0.0f, 0.707f));
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWSHELF, 1000.0f, 6.0f, 0.0f, 0.0f, 0.0f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWSHELF, 1000.0f, 6.0f, 0.0f, 0.707f, 0.707f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_HIGHSHELF, 1000.0f, 6.0f, 1.0f, 0.0f, 0.707f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }

    SECTION("a filter needs a usable bandwidth or Q")
    {
        REQUIRE(setBqf(BASS_BFX_BQF_LOWPASS, 1000.0f, 0.0f, 0.1f, 0.0f, 0.0f));
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWPASS, 1000.0f, 0.0f, 0.09f, 0.0f, 0.0f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWPASS, 1000.0f, 0.0f, 0.0f, 0.0f, 0.0f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }

    SECTION("the centre must be positive and below Nyquist")
    {
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWPASS, 0.0f, 0.0f, 0.0f, 0.707f, 0.0f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        REQUIRE_FALSE(setBqf(BASS_BFX_BQF_LOWPASS, 22050.0f, 0.0f, 0.0f, 0.707f, 0.0f));
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        REQUIRE(setBqf(BASS_BFX_BQF_LOWPASS, 22049.0f, 0.0f, 0.0f, 0.707f, 0.0f));
    }

    SECTION("bandwidth wins over Q and the unused parameter is zeroed")
    {
        REQUIRE(setBqf(BASS_BFX_BQF_LOWPASS, 1000.0f, 0.0f, 1.0f, 0.707f, 0.0f));
        BASS_BFX_BQF readBack{};
        REQUIRE(BASS_FXGetParameters(bqf, &readBack) == TRUE);
        REQUIRE(readBack.fBandwidth == 1.0f);
        REQUIRE(readBack.fQ == 0.0f);
    }

    SECTION("PEAKEQ follows the same rules")
    {
        const HFX eq = BASS_ChannelSetFX(stream, BASS_FX_BFX_PEAKEQ, 0);
        REQUIRE(eq != 0);
        BASS_BFX_PEAKEQ p{};
        p.lChannel = BASS_BFX_CHANALL;
        p.lBand = 0;
        p.fCenter = 1000.0f;
        p.fGain = 6.0f;
        p.fBandwidth = 1.0f;
        REQUIRE(BASS_FXSetParameters(eq, &p) == TRUE);
        p.fBandwidth = 0.0f;
        p.fQ = 0.0f;
        REQUIRE(BASS_FXSetParameters(eq, &p) == FALSE);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
        p.fQ = 0.707f;
        p.fCenter = 0.0f;
        REQUIRE(BASS_FXSetParameters(eq, &p) == FALSE);
        REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLPARAM);
    }

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("ECHO4 delay line matches the reference timing", "[fx]")
{
    // Reference BASS_FX impulse response: the delay line holds round(delay*rate)
    // samples, the first echo lands at N-1 and the repeats every N samples.
    bass_test::Device device(0);
    const auto impulse = fixtures::MakeWav(44100, 1, 0.05, 0.0);  // silence...
    std::vector<uint8_t> wav = impulse;
    // ...with a single full-scale sample right after the header.
    const int16_t peak = 20000;
    std::memcpy(wav.data() + 44, &peak, sizeof(peak));
    const std::string path = bass_test::WriteTempFile("echo_impulse.wav", wav);

    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);
    const HFX echo = BASS_ChannelSetFX(stream, BASS_FX_BFX_ECHO4, 0);
    REQUIRE(echo != 0);

    const float delay = 0.01f;  // 441 samples at 44.1 kHz
    BASS_BFX_ECHO4 p{};
    p.lChannel = BASS_BFX_CHANALL;
    p.fDryMix = 1.0f;
    p.fWetMix = 1.0f;
    p.fFeedback = 0.5f;
    p.fDelay = delay;
    REQUIRE(BASS_FXSetParameters(echo, &p) == TRUE);

    const auto samples = bass_test::DrainChannel(stream);
    REQUIRE(samples.size() > 1500);

    const size_t period = 441;  // round(0.01 * 44100)
    struct Expected
    {
        size_t index;
        int16_t amplitude;
    };
    const Expected echoes[] = {{0, 20000}, {period - 1, 20000}, {2 * period - 1, 10000}, {3 * period - 1, 5000}};
    for (const auto& expected : echoes)
    {
        INFO("echo at " << expected.index);
        REQUIRE(samples[expected.index] == expected.amplitude);
    }
    // ... and nothing in between.
    REQUIRE(samples[period] == 0);
    REQUIRE(samples[2 * period] == 0);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("unsupported effect types are rejected", "[fx]")
{
    bass_test::Device device(0);
    const std::string path = MakeToneFile("fx_unsupported.wav", 440.0);
    const HSTREAM stream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_STREAM_DECODE);
    REQUIRE(stream != 0);

    REQUIRE(BASS_ChannelSetFX(stream, BASS_FX_BFX_FREEVERB, 0) == 0);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLTYPE);
    REQUIRE(BASS_ChannelSetFX(stream, BASS_FX_DX8_REVERB, 0) == 0);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_ILLTYPE);

    REQUIRE(BASS_ChannelRemoveFX(stream, 0x1234) == FALSE);
    REQUIRE(BASS_ErrorGetCode() == BASS_ERROR_HANDLE);

    REQUIRE(BASS_StreamFree(stream) == TRUE);
    bass_test::RemoveFile(path);
}

TEST_CASE("effects apply to playback streams without disturbing them", "[fx][playback]")
{
    bass_test::Device device(0, 48000);
    const HSTREAM stream = BASS_StreamCreate(48000, 1, 0, STREAMPROC_PUSH, nullptr);
    REQUIRE(stream != 0);

    const HFX lowpass = BASS_ChannelSetFX(stream, BASS_FX_BFX_BQF, 0);
    REQUIRE(lowpass != 0);
    BASS_BFX_BQF parameters{};
    parameters.lChannel = BASS_BFX_CHANALL;
    parameters.lFilter = BASS_BFX_BQF_LOWPASS;
    parameters.fCenter = 800.0f;
    parameters.fQ = 0.707f;
    REQUIRE(BASS_FXSetParameters(lowpass, &parameters) == TRUE);
    REQUIRE(BASS_FXSetPriority(lowpass, 5) == TRUE);

    REQUIRE(BASS_ChannelPlay(stream, FALSE) == TRUE);

    std::vector<int16_t> block(4800);
    for (size_t i = 0; i < block.size(); ++i)
    {
        block[i] = static_cast<int16_t>(10000 * std::sin(2.0 * M_PI * 440.0 * static_cast<double>(i) / 48000.0));
    }
    for (int i = 0; i < 10; ++i)
    {
        REQUIRE(BASS_StreamPutData(stream, block.data(), static_cast<DWORD>(block.size() * sizeof(int16_t))) !=
                static_cast<DWORD>(-1));
    }

    REQUIRE(fixtures::WaitFor(
        [stream] { return BASS_ChannelGetPosition(stream, BASS_POS_BYTE) > 0; }));
    REQUIRE(BASS_ChannelIsActive(stream) == BASS_ACTIVE_PLAYING);

    REQUIRE(BASS_ChannelRemoveFX(stream, lowpass) == TRUE);
    REQUIRE(BASS_StreamFree(stream) == TRUE);
}
