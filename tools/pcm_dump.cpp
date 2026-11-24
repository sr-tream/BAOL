/*
    pcm_dump - decodes an audio file through the BASS API and writes raw
    interleaved PCM to a file.

    Used to compare libBAOL's output with the reference BASS implementation:
    build the same source once against each library and diff the resulting .raw
    files (see tools/compare_with_bass.sh).

    Both sides follow the same path: BASS_Init -> BASS_StreamCreateFile (decode
    channel) -> BASS_ChannelGetData loop -> BASS_StreamFree. Only the implemented
    subset of the API is used, so it compiles against either header.
*/
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "bass.h"
#include "bass_fx.h"

// DSP options, applied before the PCM is pulled. The goal is to feed exactly
// the same processing settings to both libraries.
struct DspOptions
{
    float freq = 0.0f;  // BASS_ATTRIB_FREQ, 0 = untouched
    enum class Fx
    {
        None,
        Volume,      // BASS_ATTRIB_VOL
        BfxVolume,   // BASS_FX_BFX_VOLUME
        Bqf,         // BASS_FX_BFX_BQF
        Peakeq,      // BASS_FX_BFX_PEAKEQ
        Echo4,       // BASS_FX_BFX_ECHO4
        Distortion,  // BASS_FX_BFX_DISTORTION
        FxVolume,    // BASS_FX_VOLUME (built-in)
    } fx = Fx::None;
    float a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;
};

int main(int argc, char** argv)
{
    const char* path = nullptr;
    const char* outPath = nullptr;
    bool useFloat = false;
    DspOptions dsp;

    for (int i = 1; i < argc; ++i)
    {
        const char* arg = argv[i];
        auto next = [&](int count) {
            if (i + count >= argc)
            {
                std::fprintf(stderr, "%s needs %d value(s)\n", arg, count);
                std::exit(2);
            }
        };
        if (std::strcmp(arg, "--float") == 0)
        {
            useFloat = true;
        }
        else if (std::strcmp(arg, "--freq") == 0)
        {
            next(1);
            dsp.freq = static_cast<float>(std::atof(argv[++i]));
        }
        else if (std::strcmp(arg, "--vol") == 0)
        {
            next(1);
            dsp.fx = DspOptions::Fx::Volume;
            dsp.a = static_cast<float>(std::atof(argv[++i]));
        }
        else if (std::strcmp(arg, "--bfx-volume") == 0)
        {
            next(1);
            dsp.fx = DspOptions::Fx::BfxVolume;
            dsp.a = static_cast<float>(std::atof(argv[++i]));
        }
        else if (std::strcmp(arg, "--bqf") == 0)
        {
            next(6);
            dsp.fx = DspOptions::Fx::Bqf;
            dsp.a = static_cast<float>(std::atoi(argv[++i]));  // filter type
            dsp.b = static_cast<float>(std::atof(argv[++i]));  // center
            dsp.c = static_cast<float>(std::atof(argv[++i]));  // gain
            dsp.d = static_cast<float>(std::atof(argv[++i]));  // bandwidth
            dsp.e = static_cast<float>(std::atof(argv[++i]));  // q
            dsp.f = static_cast<float>(std::atof(argv[++i]));  // shelf slope
        }
        else if (std::strcmp(arg, "--peakeq") == 0)
        {
            next(5);
            dsp.fx = DspOptions::Fx::Peakeq;
            dsp.a = static_cast<float>(std::atoi(argv[++i]));  // band
            dsp.b = static_cast<float>(std::atof(argv[++i]));  // bandwidth
            dsp.c = static_cast<float>(std::atof(argv[++i]));  // q
            dsp.d = static_cast<float>(std::atof(argv[++i]));  // center
            dsp.e = static_cast<float>(std::atof(argv[++i]));  // gain
        }
        else if (std::strcmp(arg, "--echo4") == 0)
        {
            next(4);
            dsp.fx = DspOptions::Fx::Echo4;
            dsp.a = static_cast<float>(std::atof(argv[++i]));  // dry
            dsp.b = static_cast<float>(std::atof(argv[++i]));  // wet
            dsp.c = static_cast<float>(std::atof(argv[++i]));  // feedback
            dsp.d = static_cast<float>(std::atof(argv[++i]));  // delay (s)
        }
        else if (std::strcmp(arg, "--distortion") == 0)
        {
            next(5);
            dsp.fx = DspOptions::Fx::Distortion;
            dsp.a = static_cast<float>(std::atof(argv[++i]));  // drive
            dsp.b = static_cast<float>(std::atof(argv[++i]));  // dry
            dsp.c = static_cast<float>(std::atof(argv[++i]));  // wet
            dsp.d = static_cast<float>(std::atof(argv[++i]));  // feedback
            dsp.e = static_cast<float>(std::atof(argv[++i]));  // volume
        }
        else if (std::strcmp(arg, "--fx-volume") == 0)
        {
            next(3);
            dsp.fx = DspOptions::Fx::FxVolume;
            dsp.a = static_cast<float>(std::atof(argv[++i]));  // target
            dsp.b = static_cast<float>(std::atof(argv[++i]));  // time (s)
            dsp.c = static_cast<float>(std::atoi(argv[++i]));  // curve
        }
        else if (arg[0] != '-' && path == nullptr)
        {
            path = arg;
        }
        else if (arg[0] != '-' && outPath == nullptr)
        {
            outPath = arg;
        }
    }

    if (path == nullptr || outPath == nullptr)
    {
        std::fprintf(stderr,
                     "usage: %s [--float] [--freq hz] [--vol f] [--bfx-volume f]"
                     " [--bqf type center gain bw q s] [--peakeq band bw q center gain]"
                     " [--echo4 dry wet fb delay] [--distortion drive dry wet fb vol]"
                     " [--fx-volume target time curve] <file> <out.raw>\n",
                     argv[0]);
        return 2;
    }

    if (BASS_Init(0, 44100, 0, nullptr, nullptr) == FALSE)
    {
        std::fprintf(stderr, "BASS_Init failed: %d\n", BASS_ErrorGetCode());
        return 1;
    }

    const DWORD flags = BASS_STREAM_DECODE | (useFloat ? BASS_SAMPLE_FLOAT : 0);
    HSTREAM stream = BASS_StreamCreateFile(FALSE, path, 0, 0, flags);
    if (stream == 0)
    {
        std::fprintf(stderr, "create failed: %d\n", BASS_ErrorGetCode());
        BASS_Free();
        return 1;
    }

    // BASS_FX add-on types need the add-on in the reference library (BAOL
    // implements them natively, so a failed load is not an error here). The
    // loader does not search DT_RUNPATH for dlopen(), so an explicit path via
    // BASS_FX_PATH is supported.
    const char* fxPath = std::getenv("BASS_FX_PATH");
    if (fxPath == nullptr || BASS_PluginLoad(fxPath, 0) == 0)
    {
        BASS_ErrorGetCode();
        if (BASS_PluginLoad("libbass_fx.so", 0) == 0)
        {
            BASS_ErrorGetCode();
        }
    }

    if (dsp.freq > 0.0f)
    {
        BASS_ChannelSetAttribute(stream, BASS_ATTRIB_FREQ, dsp.freq);
    }
    if (dsp.fx == DspOptions::Fx::Volume)
    {
        BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, dsp.a);
    }
    else if (dsp.fx != DspOptions::Fx::None)
    {
        DWORD type = 0;
        switch (dsp.fx)
        {
            case DspOptions::Fx::BfxVolume: type = BASS_FX_BFX_VOLUME; break;
            case DspOptions::Fx::Bqf: type = BASS_FX_BFX_BQF; break;
            case DspOptions::Fx::Peakeq: type = BASS_FX_BFX_PEAKEQ; break;
            case DspOptions::Fx::Echo4: type = BASS_FX_BFX_ECHO4; break;
            case DspOptions::Fx::Distortion: type = BASS_FX_BFX_DISTORTION; break;
            case DspOptions::Fx::FxVolume: type = BASS_FX_VOLUME; break;
            default: break;
        }
        const HFX fx = BASS_ChannelSetFX(stream, type, 0);
        if (fx == 0)
        {
            std::fprintf(stderr, "BASS_ChannelSetFX(%u) failed: %d\n", type, BASS_ErrorGetCode());
            BASS_StreamFree(stream);
            BASS_Free();
            return 1;
        }

        BOOL ok = FALSE;
        switch (dsp.fx)
        {
            case DspOptions::Fx::BfxVolume:
            {
                BASS_BFX_VOLUME p{};
                p.lChannel = BASS_BFX_CHANALL;
                p.fVolume = dsp.a;
                ok = BASS_FXSetParameters(fx, &p);
                break;
            }
            case DspOptions::Fx::Bqf:
            {
                BASS_BFX_BQF p{};
                p.lChannel = BASS_BFX_CHANALL;
                p.lFilter = static_cast<int>(dsp.a);
                p.fCenter = dsp.b;
                p.fGain = dsp.c;
                p.fBandwidth = dsp.d;
                p.fQ = dsp.e;
                p.fS = dsp.f;
                ok = BASS_FXSetParameters(fx, &p);
                break;
            }
            case DspOptions::Fx::Peakeq:
            {
                BASS_BFX_PEAKEQ p{};
                p.lChannel = BASS_BFX_CHANALL;
                p.lBand = static_cast<int>(dsp.a);
                p.fBandwidth = dsp.b;
                p.fQ = dsp.c;
                p.fCenter = dsp.d;
                p.fGain = dsp.e;
                ok = BASS_FXSetParameters(fx, &p);
                break;
            }
            case DspOptions::Fx::Echo4:
            {
                BASS_BFX_ECHO4 p{};
                p.lChannel = BASS_BFX_CHANALL;
                p.fDryMix = dsp.a;
                p.fWetMix = dsp.b;
                p.fFeedback = dsp.c;
                p.fDelay = dsp.d;
                p.bStereo = FALSE;
                ok = BASS_FXSetParameters(fx, &p);
                break;
            }
            case DspOptions::Fx::Distortion:
            {
                BASS_BFX_DISTORTION p{};
                p.lChannel = BASS_BFX_CHANALL;
                p.fDrive = dsp.a;
                p.fDryMix = dsp.b;
                p.fWetMix = dsp.c;
                p.fFeedback = dsp.d;
                p.fVolume = dsp.e;
                ok = BASS_FXSetParameters(fx, &p);
                break;
            }
            case DspOptions::Fx::FxVolume:
            {
                BASS_FX_VOLUME_PARAM p{};
                p.fTarget = dsp.a;
                p.fCurrent = -1.0f;
                p.fTime = dsp.b;
                p.lCurve = static_cast<DWORD>(dsp.c);
                ok = BASS_FXSetParameters(fx, &p);
                break;
            }
            default: break;
        }
        if (ok == FALSE)
        {
            std::fprintf(stderr, "BASS_FXSetParameters failed: %d\n", BASS_ErrorGetCode());
            BASS_StreamFree(stream);
            BASS_Free();
            return 1;
        }
    }

    BASS_CHANNELINFO info{};
    BASS_ChannelGetInfo(stream, &info);
    const QWORD length = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    std::printf("%s: %u Hz, %u ch, length=%llu bytes, %g s\n", path, info.freq, info.chans,
                static_cast<unsigned long long>(length), BASS_ChannelBytes2Seconds(stream, length));

    std::FILE* out = std::fopen(outPath, "wb");
    if (out == nullptr)
    {
        std::fprintf(stderr, "cannot open %s\n", outPath);
        BASS_StreamFree(stream);
        BASS_Free();
        return 1;
    }

    std::vector<unsigned char> buffer(64 * 1024);
    unsigned long long total = 0;
    for (;;)
    {
        const DWORD got = BASS_ChannelGetData(stream, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (got == static_cast<DWORD>(-1) || got == 0)
        {
            break;
        }
        std::fwrite(buffer.data(), 1, got, out);
        total += got;
    }
    std::fclose(out);
    std::printf("wrote %llu bytes\n", total);

    BASS_StreamFree(stream);
    BASS_Free();
    return 0;
}
