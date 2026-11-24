// BAOL (BASS Audio Open Library) - software implementations of the BASS_FX effects used by BASS clients.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "internal.hpp"

namespace baol::impl
{

namespace
{
constexpr float kPi = 3.14159265358979323846f;

inline bool AffectsChannel(int mask, uint32_t channel)
{
    if (mask == BASS_BFX_CHANALL)
    {
        return true;
    }
    if (mask == BASS_BFX_CHANNONE)
    {
        return false;
    }
    return (static_cast<unsigned>(mask) & (1u << channel)) != 0;
}

// ---------------------------------------------------------------------------
// Biquad (RBJ audio EQ cookbook), transposed direct form II.
// ---------------------------------------------------------------------------
struct Biquad
{
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float z1 = 0.0f, z2 = 0.0f;

    void Reset() { z1 = z2 = 0.0f; }

    inline float Process(float x)
    {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    // `q` is the linear quality factor, `bandwidth` is the octave bandwidth that
    // BASS gives priority over `q`, `gainDb` only applies to peaking/shelf
    // filters and `shelfSlope` only to the shelving filters.
    void Design(int filter,
                float centerHz,
                float q,
                float bandwidth,
                float gainDb,
                float shelfSlope,
                float sampleRate)
    {
        const float nyquist = sampleRate * 0.5f;
        const float f0 = std::clamp(centerHz, 1.0f, nyquist * 0.999f);
        const float w0 = 2.0f * kPi * f0 / sampleRate;
        const float cosw0 = std::cos(w0);
        const float sinw0 = std::sin(w0);
        // RBJ cookbook: an octave bandwidth modifies alpha directly, which is what
        // BASS_FX does (verified sample-exact against the reference add-on).
        float alpha;
        if (bandwidth >= 0.1f)
        {
            const float bw = std::clamp(bandwidth, 0.1f, 10.0f);
            alpha = sinw0 * std::sinh(0.34657359f * bw * w0 / std::max(sinw0, 1e-6f));
        }
        else
        {
            alpha = sinw0 / (2.0f * std::max(q, 0.01f));
        }
        const float a = std::pow(10.0f, gainDb / 40.0f);
        const float slope = std::clamp(shelfSlope, 0.01f, 1.0f);
        const float shelfAlpha =
            sinw0 / 2.0f * std::sqrt((a + 1.0f / a) * (1.0f / slope - 1.0f) + 2.0f);

        float nb0 = 1, nb1 = 0, nb2 = 0, na0 = 1, na1 = 0, na2 = 0;
        switch (filter)
        {
            case BASS_BFX_BQF_LOWPASS:
                nb0 = (1.0f - cosw0) * 0.5f;
                nb1 = 1.0f - cosw0;
                nb2 = nb0;
                na0 = 1.0f + alpha;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha;
                break;
            case BASS_BFX_BQF_HIGHPASS:
                nb0 = (1.0f + cosw0) * 0.5f;
                nb1 = -(1.0f + cosw0);
                nb2 = nb0;
                na0 = 1.0f + alpha;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha;
                break;
            case BASS_BFX_BQF_BANDPASS: /* constant 0 dB peak gain */
                nb0 = alpha;
                nb1 = 0.0f;
                nb2 = -alpha;
                na0 = 1.0f + alpha;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha;
                break;
            case BASS_BFX_BQF_BANDPASS_Q: /* constant skirt gain, peak gain = Q */
                nb0 = sinw0 * 0.5f;
                nb1 = 0.0f;
                nb2 = -sinw0 * 0.5f;
                na0 = 1.0f + alpha;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha;
                break;
            case BASS_BFX_BQF_NOTCH:
                nb0 = 1.0f;
                nb1 = -2.0f * cosw0;
                nb2 = 1.0f;
                na0 = 1.0f + alpha;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha;
                break;
            case BASS_BFX_BQF_ALLPASS:
                nb0 = 1.0f - alpha;
                nb1 = -2.0f * cosw0;
                nb2 = 1.0f + alpha;
                na0 = 1.0f + alpha;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha;
                break;
            case BASS_BFX_BQF_PEAKINGEQ:
                nb0 = 1.0f + alpha * a;
                nb1 = -2.0f * cosw0;
                nb2 = 1.0f - alpha * a;
                na0 = 1.0f + alpha / a;
                na1 = -2.0f * cosw0;
                na2 = 1.0f - alpha / a;
                break;
            case BASS_BFX_BQF_LOWSHELF: {
                const float twoSqrtAAlpha = 2.0f * std::sqrt(a) * shelfAlpha;
                nb0 = a * ((a + 1.0f) - (a - 1.0f) * cosw0 + twoSqrtAAlpha);
                nb1 = 2.0f * a * ((a - 1.0f) - (a + 1.0f) * cosw0);
                nb2 = a * ((a + 1.0f) - (a - 1.0f) * cosw0 - twoSqrtAAlpha);
                na0 = (a + 1.0f) + (a - 1.0f) * cosw0 + twoSqrtAAlpha;
                na1 = -2.0f * ((a - 1.0f) + (a + 1.0f) * cosw0);
                na2 = (a + 1.0f) + (a - 1.0f) * cosw0 - twoSqrtAAlpha;
                break;
            }
            case BASS_BFX_BQF_HIGHSHELF: {
                const float twoSqrtAAlpha = 2.0f * std::sqrt(a) * shelfAlpha;
                nb0 = a * ((a + 1.0f) + (a - 1.0f) * cosw0 + twoSqrtAAlpha);
                nb1 = -2.0f * a * ((a - 1.0f) + (a + 1.0f) * cosw0);
                nb2 = a * ((a + 1.0f) + (a - 1.0f) * cosw0 - twoSqrtAAlpha);
                na0 = (a + 1.0f) - (a - 1.0f) * cosw0 + twoSqrtAAlpha;
                na1 = 2.0f * ((a - 1.0f) - (a + 1.0f) * cosw0);
                na2 = (a + 1.0f) - (a - 1.0f) * cosw0 - twoSqrtAAlpha;
                break;
            }
            default:
                break;
        }

        b0 = nb0 / na0;
        b1 = nb1 / na0;
        b2 = nb2 / na0;
        a1 = na1 / na0;
        a2 = na2 / na0;
    }
};

// ---------------------------------------------------------------------------
// BASS_FX_VOLUME (built-in BASS effect, type 9)
// ---------------------------------------------------------------------------
class VolumeFx final : public Fx
{
public:
    VolumeFx() : Fx(BASS_FX_VOLUME, 0) {}

    bool SetParams(const void* params) override
    {
        BASS_FX_VOLUME_PARAM p{};
        p.fTarget = 1.0f;
        p.fCurrent = -1.0f;
        p.fTime = 0.0f;
        p.lCurve = 0;
        if (params != nullptr)
        {
            p = *static_cast<const BASS_FX_VOLUME_PARAM*>(params);
        }
        if (p.fTarget < 0.0f)
        {
            p.fTarget = 0.0f;
        }

        std::lock_guard lock(mutex);
        if (p.fCurrent >= 0.0f)
        {
            _current = p.fCurrent;
            _target = p.fCurrent;
        }
        _target = p.fTarget;
        _curve = p.lCurve;
        _timeSeconds = std::max(p.fTime, 0.0f);
        _elapsedSeconds = 0.0f;
        return true;
    }

    bool GetParams(void* params) const override
    {
        if (params == nullptr)
        {
            return false;
        }
        std::lock_guard lock(mutex);
        auto* p = static_cast<BASS_FX_VOLUME_PARAM*>(params);
        p->fTarget = _target;
        p->fCurrent = _current;
        p->fTime = _timeSeconds;
        p->lCurve = _curve;
        return true;
    }

    void Reset() override
    {
        std::lock_guard lock(mutex);
        _current = _target;
        _elapsedSeconds = _timeSeconds;
    }

    void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) override
    {
        std::lock_guard lock(mutex);
        if (_timeSeconds <= 0.0f || _elapsedSeconds >= _timeSeconds)
        {
            _current = _target;
            if (_current != 1.0f)
            {
                const size_t samples = frameCount * chans;
                for (size_t i = 0; i < samples; ++i)
                {
                    frames[i] *= _current;
                }
            }
            return;
        }

        const float start = _current;
        const float secondsPerFrame = 1.0f / static_cast<float>(std::max(rate, 1u));
        for (size_t f = 0; f < frameCount; ++f)
        {
            float t = _elapsedSeconds / _timeSeconds;
            t = std::clamp(t, 0.0f, 1.0f);
            float gain = start + (_target - start) * t;
            if (_curve != 0 && start > 0.0f && _target > 0.0f)
            {
                // Logarithmic curve, as documented for BASS_FX_VOLUME.
                gain = start * std::pow(_target / start, t);
            }
            for (uint32_t c = 0; c < chans; ++c)
            {
                frames[f * chans + c] *= gain;
            }
            _elapsedSeconds += secondsPerFrame;
            _current = gain;
        }
        if (_elapsedSeconds >= _timeSeconds)
        {
            _current = _target;
        }
    }

private:
    float _target = 1.0f;
    float _current = 1.0f;
    float _timeSeconds = 0.0f;
    float _elapsedSeconds = 0.0f;
    DWORD _curve = 0;
};

// ---------------------------------------------------------------------------
// BASS_FX_BFX_VOLUME
// ---------------------------------------------------------------------------
class BfxVolumeFx final : public Fx
{
public:
    BfxVolumeFx(int priority) : Fx(BASS_FX_BFX_VOLUME, priority) {}

    bool SetParams(const void* params) override
    {
        std::lock_guard lock(mutex);
        if (params == nullptr)
        {
            _volume = 1.0f;
            _mask = BASS_BFX_CHANALL;
            return true;
        }
        const auto* p = static_cast<const BASS_BFX_VOLUME*>(params);
        _mask = p->lChannel;
        _volume = std::max(p->fVolume, 0.0f);
        return true;
    }

    bool GetParams(void* params) const override
    {
        if (params == nullptr)
        {
            return false;
        }
        std::lock_guard lock(mutex);
        auto* p = static_cast<BASS_BFX_VOLUME*>(params);
        p->lChannel = _mask;
        p->fVolume = _volume;
        return true;
    }

    void Reset() override {}

    void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) override
    {
        (void)rate;
        std::lock_guard lock(mutex);
        if (_volume == 1.0f)
        {
            return;
        }
        for (size_t f = 0; f < frameCount; ++f)
        {
            for (uint32_t c = 0; c < chans; ++c)
            {
                if (AffectsChannel(_mask, c))
                {
                    frames[f * chans + c] *= _volume;
                }
            }
        }
    }

private:
    float _volume = 1.0f;
    int _mask = BASS_BFX_CHANALL;
};

// ---------------------------------------------------------------------------
// BASS_FX_BFX_BQF
// ---------------------------------------------------------------------------
class BqfFx final : public Fx
{
public:
    BqfFx(int priority) : Fx(BASS_FX_BFX_BQF, priority) {}

    void Attach(uint32_t rate, uint32_t chans) override
    {
        std::lock_guard lock(mutex);
        _rate = rate;
        _chans = chans;
        _dirty = true;
    }

    bool SetParams(const void* params) override
    {
        std::lock_guard lock(mutex);
        if (params == nullptr)
        {
            _filter = BASS_BFX_BQF_LOWPASS;
            _center = 1000.0f;
            _gain = 0.0f;
            _bandwidth = 0.0f;
            _q = 0.707f;
            _shelf = 0.707f;
            _mask = BASS_BFX_CHANALL;
            _dirty = true;
            return true;
        }

        const auto* p = static_cast<const BASS_BFX_BQF*>(params);
        if (p->lFilter < BASS_BFX_BQF_LOWPASS || p->lFilter > BASS_BFX_BQF_HIGHSHELF)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        // The rules below are exactly what BASS_FX enforces: it rejects a
        // non-zero shelf slope on non-shelf filters, non-zero bandwidth/Q on
        // shelf filters, a zero centre, a centre at or above Nyquist, and a
        // filter with neither a usable bandwidth nor a positive Q.
        const bool shelving = p->lFilter == BASS_BFX_BQF_LOWSHELF || p->lFilter == BASS_BFX_BQF_HIGHSHELF;
        if (shelving)
        {
            if (!(p->fS > 0.0f) || p->fBandwidth != 0.0f || p->fQ != 0.0f)
            {
                return Fail(BASS_ERROR_ILLPARAM);
            }
        }
        else
        {
            if (p->fS != 0.0f)
            {
                return Fail(BASS_ERROR_ILLPARAM);
            }
            if (p->fBandwidth < 0.1f && p->fQ <= 0.0f)
            {
                return Fail(BASS_ERROR_ILLPARAM);
            }
        }
        if (!(p->fCenter > 0.0f) || (_rate > 0 && p->fCenter >= static_cast<float>(_rate) * 0.5f))
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }

        _filter = p->lFilter;
        _center = p->fCenter;
        _gain = p->fGain;
        // BASS_FX zeroes the unused parameter: bandwidth wins over Q.
        _bandwidth = p->fBandwidth >= 0.1f ? p->fBandwidth : 0.0f;
        _q = _bandwidth > 0.0f ? 0.0f : p->fQ;
        _shelf = p->fS;
        _mask = p->lChannel;
        _dirty = true;
        return true;
    }

    bool GetParams(void* params) const override
    {
        if (params == nullptr)
        {
            return false;
        }
        std::lock_guard lock(mutex);
        auto* p = static_cast<BASS_BFX_BQF*>(params);
        p->lFilter = _filter;
        p->fCenter = _center;
        p->fGain = _gain;
        p->fBandwidth = _bandwidth;
        p->fQ = _q;
        p->fS = _shelf;
        p->lChannel = _mask;
        return true;
    }

    void Reset() override
    {
        std::lock_guard lock(mutex);
        for (auto& biquad : _biquads)
        {
            biquad.Reset();
        }
    }

    void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) override
    {
        std::lock_guard lock(mutex);
        if (_biquads.size() != chans || _rate != rate)
        {
            _biquads.assign(chans, Biquad{});
            _rate = rate;
            _dirty = true;
        }
        if (_dirty)
        {
            for (auto& biquad : _biquads)
            {
                biquad.Reset();
                biquad.Design(_filter, _center, _q, _bandwidth, _gain, _shelf, static_cast<float>(rate));
            }
            _dirty = false;
        }

        for (uint32_t c = 0; c < chans; ++c)
        {
            if (!AffectsChannel(_mask, c))
            {
                continue;
            }
            Biquad& biquad = _biquads[c];
            for (size_t f = 0; f < frameCount; ++f)
            {
                float& sample = frames[f * chans + c];
                sample = biquad.Process(sample);
            }
        }
    }

private:
    int _filter = BASS_BFX_BQF_LOWPASS;
    float _center = 1000.0f;
    float _gain = 0.0f;
    float _bandwidth = 0.0f;
    float _q = 0.707f;
    float _shelf = 0.707f;
    int _mask = BASS_BFX_CHANALL;
    uint32_t _rate = 0;
    uint32_t _chans = 0;
    bool _dirty = true;
    std::vector<Biquad> _biquads;
};

// ---------------------------------------------------------------------------
// BASS_FX_BFX_PEAKEQ
// ---------------------------------------------------------------------------
class PeakeqFx final : public Fx
{
    // BASS_FX accepts at least 16 bands.
    static constexpr int kMaxBands = 32;

public:
    PeakeqFx(int priority) : Fx(BASS_FX_BFX_PEAKEQ, priority), _bands(kMaxBands) {}

    void Attach(uint32_t rate, uint32_t chans) override
    {
        (void)chans;
        std::lock_guard lock(mutex);
        _rate = rate;
    }

    bool SetParams(const void* params) override
    {
        std::lock_guard lock(mutex);
        if (params == nullptr)
        {
            for (auto& band : _bands)
            {
                band.active = false;
            }
            return true;
        }
        const auto* p = static_cast<const BASS_BFX_PEAKEQ*>(params);
        if (p->lBand < 0 || p->lBand >= kMaxBands)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        // Same rules as BASS_FX: a positive centre below Nyquist and either a
        // usable bandwidth or a positive Q.
        if (!(p->fCenter > 0.0f) || (_rate > 0 && p->fCenter >= static_cast<float>(_rate) * 0.5f))
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }
        if (p->fBandwidth < 0.1f && p->fQ <= 0.0f)
        {
            return Fail(BASS_ERROR_ILLPARAM);
        }

        Band& band = _bands[static_cast<size_t>(p->lBand)];
        band.center = p->fCenter;
        band.gain = p->fGain;
        band.bandwidth = p->fBandwidth >= 0.1f ? p->fBandwidth : 0.0f;
        band.q = band.bandwidth > 0.0f ? 0.0f : p->fQ;
        band.mask = p->lChannel;
        band.active = p->lChannel != BASS_BFX_CHANNONE;
        band.dirty = true;
        return true;
    }

    bool GetParams(void* params) const override
    {
        if (params == nullptr)
        {
            return false;
        }
        std::lock_guard lock(mutex);
        auto* p = static_cast<BASS_BFX_PEAKEQ*>(params);
        if (p->lBand < 0 || p->lBand >= kMaxBands)
        {
            return false;
        }
        const Band& band = _bands[static_cast<size_t>(p->lBand)];
        p->fCenter = band.center;
        p->fGain = band.gain;
        p->fBandwidth = band.bandwidth;
        p->fQ = band.q;
        p->lChannel = band.mask;
        return true;
    }

    void Reset() override
    {
        std::lock_guard lock(mutex);
        for (auto& band : _bands)
        {
            for (auto& biquad : band.biquads)
            {
                biquad.Reset();
            }
        }
    }

    void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) override
    {
        std::lock_guard lock(mutex);
        bool any = false;
        for (const auto& band : _bands)
        {
            if (band.active && band.gain != 0.0f)
            {
                any = true;
                break;
            }
        }
        if (!any)
        {
            return;
        }

        for (auto& band : _bands)
        {
            if (!band.active || band.gain == 0.0f)
            {
                continue;
            }
            if (band.biquads.size() != chans || band.rate != rate)
            {
                band.biquads.assign(chans, Biquad{});
                band.rate = rate;
                band.dirty = true;
            }
            if (band.dirty)
            {
                for (auto& biquad : band.biquads)
                {
                    biquad.Reset();
                    biquad.Design(BASS_BFX_BQF_PEAKINGEQ, band.center, band.q, band.bandwidth, band.gain,
                                  0.707f, static_cast<float>(rate));
                }
                band.dirty = false;
            }
            for (uint32_t c = 0; c < chans; ++c)
            {
                if (!AffectsChannel(band.mask, c))
                {
                    continue;
                }
                Biquad& biquad = band.biquads[c];
                for (size_t f = 0; f < frameCount; ++f)
                {
                    float& sample = frames[f * chans + c];
                    sample = biquad.Process(sample);
                }
            }
        }
    }

private:
    struct Band
    {
        bool active = false;
        bool dirty = true;
        float center = 1000.0f;
        float gain = 0.0f;
        float bandwidth = 0.0f;
        float q = 0.707f;
        int mask = BASS_BFX_CHANALL;
        uint32_t rate = 0;
        std::vector<Biquad> biquads;
    };

    std::vector<Band> _bands;
    uint32_t _rate = 0;
};

// ---------------------------------------------------------------------------
// BASS_FX_BFX_ECHO4
// ---------------------------------------------------------------------------
class Echo4Fx final : public Fx
{
public:
    Echo4Fx(int priority) : Fx(BASS_FX_BFX_ECHO4, priority) {}

    bool SetParams(const void* params) override
    {
        std::lock_guard lock(mutex);
        if (params == nullptr)
        {
            _dryMix = 0.5f;
            _wetMix = 0.5f;
            _feedback = 0.0f;
            _delay = 0.5f;
            _stereo = 0;
            _mask = BASS_BFX_CHANALL;
        }
        else
        {
            const auto* p = static_cast<const BASS_BFX_ECHO4*>(params);
            _dryMix = p->fDryMix;
            _wetMix = p->fWetMix;
            _feedback = std::clamp(p->fFeedback, -1.0f, 1.0f);
            _delay = std::max(p->fDelay, 0.001f);
            _stereo = p->bStereo;
            _mask = p->lChannel;
        }
        _dirty = true;
        return true;
    }

    bool GetParams(void* params) const override
    {
        if (params == nullptr)
        {
            return false;
        }
        std::lock_guard lock(mutex);
        auto* p = static_cast<BASS_BFX_ECHO4*>(params);
        p->fDryMix = _dryMix;
        p->fWetMix = _wetMix;
        p->fFeedback = _feedback;
        p->fDelay = _delay;
        p->bStereo = _stereo;
        p->lChannel = _mask;
        return true;
    }

    void Reset() override
    {
        std::lock_guard lock(mutex);
        std::fill(_buffer.begin(), _buffer.end(), 0.0f);
        std::fill(_prevWet.begin(), _prevWet.end(), 0.0f);
        _writePos = 0;
    }

    void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) override
    {
        std::lock_guard lock(mutex);
        // Structure measured from the reference add-on's impulse response: the
        // line holds round(delay*rate) samples, the wet tap reads one slot ahead
        // of the write pointer (so the first echo lands at N-1 and the repeats
        // every N), and the feedback of the *previous* delayed sample is written
        // together with the input.
        const auto requested = static_cast<size_t>(std::lround(_delay * static_cast<float>(rate)));
        const size_t delayFrames = std::max<size_t>(1, requested);
        if (_buffer.size() != delayFrames * chans || _chans != chans)
        {
            _buffer.assign(delayFrames * chans, 0.0f);
            _prevWet.assign(chans, 0.0f);
            _chans = chans;
            _writePos = 0;
        }
        _dirty = false;

        for (size_t f = 0; f < frameCount; ++f)
        {
            const size_t readPos = (_writePos + 1) % delayFrames;
            for (uint32_t c = 0; c < chans; ++c)
            {
                if (!AffectsChannel(_mask, c))
                {
                    continue;
                }
                const size_t echoChannel = (chans > 1 && _stereo) ? (1u - std::min(c, 1u)) : c;
                const float in = frames[f * chans + c];
                const float delayed = _buffer[readPos * chans + echoChannel];
                frames[f * chans + c] = in * _dryMix + delayed * _wetMix;
                // The feedback uses the delayed value seen on the previous sample,
                // which is what makes the repeats land exactly N samples apart.
                float& slot = _buffer[_writePos * chans + echoChannel];
                slot = in + _prevWet[echoChannel] * _feedback;
                _prevWet[echoChannel] = delayed;
            }
            _writePos = readPos;
        }
    }

private:
    float _dryMix = 0.5f;
    float _wetMix = 0.5f;
    float _feedback = 0.0f;
    float _delay = 0.5f;
    BOOL _stereo = 0;
    int _mask = BASS_BFX_CHANALL;
    uint32_t _chans = 0;
    bool _dirty = true;
    std::vector<float> _buffer;
    std::vector<float> _prevWet;
    size_t _writePos = 0;
};

// ---------------------------------------------------------------------------
// BASS_FX_BFX_DISTORTION
// ---------------------------------------------------------------------------
class DistortionFx final : public Fx
{
public:
    DistortionFx(int priority) : Fx(BASS_FX_BFX_DISTORTION, priority) {}

    bool SetParams(const void* params) override
    {
        std::lock_guard lock(mutex);
        if (params == nullptr)
        {
            _drive = 0.0f;
            _dryMix = 1.0f;
            _wetMix = 0.0f;
            _feedback = 0.0f;
            _volume = 1.0f;
            _mask = BASS_BFX_CHANALL;
        }
        else
        {
            const auto* p = static_cast<const BASS_BFX_DISTORTION*>(params);
            _drive = std::clamp(p->fDrive, 0.0f, 5.0f);
            _dryMix = p->fDryMix;
            _wetMix = p->fWetMix;
            _feedback = std::clamp(p->fFeedback, -1.0f, 1.0f);
            _volume = p->fVolume;
            _mask = p->lChannel;
        }
        return true;
    }

    bool GetParams(void* params) const override
    {
        if (params == nullptr)
        {
            return false;
        }
        std::lock_guard lock(mutex);
        auto* p = static_cast<BASS_BFX_DISTORTION*>(params);
        p->fDrive = _drive;
        p->fDryMix = _dryMix;
        p->fWetMix = _wetMix;
        p->fFeedback = _feedback;
        p->fVolume = _volume;
        p->lChannel = _mask;
        return true;
    }

    void Reset() override
    {
        std::lock_guard lock(mutex);
        std::fill(std::begin(_lastWet), std::end(_lastWet), 0.0f);
    }

    void Process(float* frames, size_t frameCount, uint32_t chans, uint32_t rate) override
    {
        (void)rate;
        std::lock_guard lock(mutex);
        const float gain = 1.0f + _drive * 10.0f;
        for (size_t f = 0; f < frameCount; ++f)
        {
            for (uint32_t c = 0; c < chans; ++c)
            {
                if (!AffectsChannel(_mask, c) || c >= 2)
                {
                    continue;
                }
                const float in = frames[f * chans + c];
                const float shaped = std::tanh(in * gain + _lastWet[c] * _feedback);
                _lastWet[c] = shaped;
                frames[f * chans + c] = (in * _dryMix + shaped * _wetMix) * _volume;
            }
        }
    }

private:
    float _drive = 0.0f;
    float _dryMix = 1.0f;
    float _wetMix = 0.0f;
    float _feedback = 0.0f;
    float _volume = 1.0f;
    int _mask = BASS_BFX_CHANALL;
    float _lastWet[2] = {0.0f, 0.0f};
};

}  // namespace

std::shared_ptr<Fx> CreateFx(DWORD type, int priority, int* error)
{
    switch (type)
    {
        case BASS_FX_VOLUME:
            return std::make_shared<VolumeFx>();
        case BASS_FX_BFX_VOLUME:
            return std::make_shared<BfxVolumeFx>(priority);
        case BASS_FX_BFX_BQF:
            return std::make_shared<BqfFx>(priority);
        case BASS_FX_BFX_PEAKEQ:
            return std::make_shared<PeakeqFx>(priority);
        case BASS_FX_BFX_ECHO4:
            return std::make_shared<Echo4Fx>(priority);
        case BASS_FX_BFX_DISTORTION:
            return std::make_shared<DistortionFx>(priority);
        default:
            if (error != nullptr)
            {
                *error = BASS_ERROR_ILLTYPE;
            }
            return nullptr;
    }
}

}  // namespace baol::impl
