/*
    miniaudio implementation TU, compiled once for BAOL.

    Only the decoding part of miniaudio is used: BAOL plays through OpenAL, so
    devices, the engine, the resource manager, node graphs, waveform generators
    and encoders are all compiled out.

    Vorbis (OGG) support comes from the bundled stb_vorbis: miniaudio only enables
    its Vorbis backend when the stb_vorbis header was included first, and the
    implementation has to be compiled with the header-only guard temporarily
    undefined (this is the pattern documented by the audioconverter tool).
*/

#define _CRT_SECURE_NO_WARNINGS
#define STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c" /* enables Vorbis decoding */

#define MINIAUDIO_IMPLEMENTATION

#define MA_NO_DEVICE_IO
#define MA_NO_ENGINE
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_GENERATION
#define MA_NO_ENCODING

/* Decode-only build: do not pull in the platform audio backends. */
#define MA_NO_NULL
#define MA_NO_ALSA
#define MA_NO_PULSEAUDIO
#define MA_NO_JACK
#define MA_NO_COREAUDIO
#define MA_NO_SNDIO
#define MA_NO_AUDIO4
#define MA_NO_OSS
#define MA_NO_AAUDIO
#define MA_NO_OPENSL
#define MA_NO_WEBAUDIO
#define MA_NO_WASAPI
#define MA_NO_DSOUND
#define MA_NO_WINMM

#include "miniaudio.h"

#undef STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c"
