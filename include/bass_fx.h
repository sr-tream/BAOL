/*
    BAOL - BASS Audio Open Library: the BASS_FX add-on API subset, implemented
    in software (see README.md for the list of supported effects).

    An open (MIT) implementation, drop-in compatible with the proprietary
    BASS_FX add-on from Un4seen Developments.

    Only the effects that BAOL implements are declared: BASS_FX_BFX_VOLUME,
    BASS_FX_BFX_BQF, BASS_FX_BFX_PEAKEQ, BASS_FX_BFX_ECHO4 and
    BASS_FX_BFX_DISTORTION. Effect ids, struct field order and the
    BASS_BFX_CHANxxx masks match BASS_FX 2.4, so BASS_FX client code compiles
    and runs unchanged against libBAOL.

    BASS_FX_GetVersion() reports 2.4.12 format (HIWORD == BASSVERSION).
*/

#ifndef BASS_FX_H
#define BASS_FX_H

#include "bass.h"

#ifdef __cplusplus
extern "C" {
#endif

/* BASS_FX add-ons declare their entry points with this macro; BAOL defines it
   for source compatibility with clients that load the add-on dynamically. */
#ifndef BASS_FXDEF
#define BASS_FXDEF(f) BASSDEF(f)
#endif

/* BASS_FX channel masks: 1-based bit per channel, -1 = all, 0 = none. */
#define BASS_BFX_CHANALL (-1)
#define BASS_BFX_CHANNONE 0
#define BASS_BFX_CHAN1 1
#define BASS_BFX_CHAN2 2
#define BASS_BFX_CHAN3 4
#define BASS_BFX_CHAN4 8
#define BASS_BFX_CHAN5 16
#define BASS_BFX_CHAN6 32
#define BASS_BFX_CHAN7 64
#define BASS_BFX_CHAN8 128
#define BASS_BFX_CHANNEL_N(n) (1 << ((n) - 1))

/* Effect type ids, values identical to the BASS_FX enumeration. */
enum
{
    BASS_FX_BFX_ROTATE = 0x10000,
    BASS_FX_BFX_ECHO,
    BASS_FX_BFX_FLANGER,
    BASS_FX_BFX_VOLUME,
    BASS_FX_BFX_PEAKEQ,
    BASS_FX_BFX_REVERB,
    BASS_FX_BFX_LPF,
    BASS_FX_BFX_MIX,
    BASS_FX_BFX_DAMP,
    BASS_FX_BFX_AUTOWAH,
    BASS_FX_BFX_ECHO2,
    BASS_FX_BFX_PHASER,
    BASS_FX_BFX_ECHO3,
    BASS_FX_BFX_CHORUS,
    BASS_FX_BFX_APF,
    BASS_FX_BFX_COMPRESSOR,
    BASS_FX_BFX_DISTORTION,
    BASS_FX_BFX_COMPRESSOR2,
    BASS_FX_BFX_VOLUME_ENV,
    BASS_FX_BFX_BQF,
    BASS_FX_BFX_ECHO4,
    BASS_FX_BFX_PITCHSHIFT,
    BASS_FX_BFX_FREEVERB
};

/* Volume */
typedef struct
{
    int lChannel;  /* BASS_BFX_CHANxxx flag/s or 0 for global volume control */
    float fVolume; /* [0....1....n] linear */
} BASS_BFX_VOLUME;

/* Peaking equalizer */
typedef struct
{
    int lBand;        /* [0...............n] */
    float fBandwidth; /* [0.1...........<10] octaves */
    float fQ;         /* [0...............1] used when fBandwidth is 0 */
    float fCenter;    /* [1Hz..<freq/2] in Hz */
    float fGain;      /* [-15dB...0...+15dB] */
    int lChannel;     /* BASS_BFX_CHANxxx flag/s */
} BASS_BFX_PEAKEQ;

/* Distortion */
typedef struct
{
    float fDrive;    /* [0<=...<=5] */
    float fDryMix;   /* [-5<=..<=5] */
    float fWetMix;   /* [-5<=..<=5] */
    float fFeedback; /* [-1<=..<=1] */
    float fVolume;   /* [0=<...<=2] */
    int lChannel;    /* BASS_BFX_CHANxxx flag/s */
} BASS_BFX_DISTORTION;

/* BiQuad filters */
enum
{
    BASS_BFX_BQF_LOWPASS,
    BASS_BFX_BQF_HIGHPASS,
    BASS_BFX_BQF_BANDPASS,
    BASS_BFX_BQF_BANDPASS_Q,
    BASS_BFX_BQF_NOTCH,
    BASS_BFX_BQF_ALLPASS,
    BASS_BFX_BQF_PEAKINGEQ,
    BASS_BFX_BQF_LOWSHELF,
    BASS_BFX_BQF_HIGHSHELF
};

typedef struct
{
    int lFilter;     /* BASS_BFX_BQF_xxx filter type */
    float fCenter;   /* [1Hz..<freq/2] cutoff/center frequency in Hz */
    float fGain;     /* [-15dB...0...+15dB], PEAKINGEQ/shelving only */
    float fBandwidth; /* [0.1...........<10] octaves, takes priority over fQ */
    float fQ;        /* [0.1.............1] */
    float fS;        /* [0.1.............1] shelf slope */
    int lChannel;    /* BASS_BFX_CHANxxx flag/s */
} BASS_BFX_BQF;

/* Echo 4 */
typedef struct
{
    float fDryMix;   /* [-2.......2] */
    float fWetMix;   /* [-2.......2] */
    float fFeedback; /* [-1.......1] */
    float fDelay;    /* delay in seconds [0<.......n] */
    BOOL bStereo;    /* TRUE = echo adjoining channels */
    int lChannel;    /* BASS_BFX_CHANxxx flag/s */
} BASS_BFX_ECHO4;

/* BASS_FX version: HIWORD is BASSVERSION, LOWORD is the BASS_FX revision. */
#define BASS_FX_VERSION_MAJOR 0x204
#define BASS_FX_VERSION_MINOR 12
DWORD BASS_FXDEF(BASS_FX_GetVersion)(void);

#ifdef __cplusplus
}
#endif

#endif /* BASS_FX_H */
