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

static ma_uint64 baol_mp3_byte_position(const ma_dr_mp3* mp3)
{
    return mp3->streamCursor - mp3->dataSize;
}

/*
    Builds a sample accurate seek table for an MP3 decoder; does nothing for other
    formats. Moves the decoder: the caller has to seek afterwards.

    miniaudio's own table is not accurate. After a jump dr_mp3 silently skips the frames whose bit reservoir is missing,
    but the table assumes that every frame was decoded, so a seek lands several
    frames late and loses the end of the file. Find the frame each point really
    lands on, then take its PCM position from a linear pass. Both passes only
    parse the frames. A point that cannot be verified is cut off with the rest.
*/
void baol_build_mp3_seek_table(ma_decoder* decoder, ma_uint32 pointCount)
{
    ma_decoding_backend_config config;
    ma_dr_mp3* mp3;
    ma_dr_mp3_seek_point* points;
    ma_uint32 count;
    ma_uint32 i;
    ma_uint32 frame;
    ma_uint64 pcm = 0;

    if (decoder->pBackendVTable != &g_ma_decoding_backend_vtable_mp3)
    {
        return;
    }
    mp3 = &((ma_mp3*)decoder->pBackend)->dr;
    if (mp3->pSeekPoints != NULL)
    {
        return;
    }
    /* miniaudio returns to the current position by decoding up to it: make that the start. */
    if (!ma_dr_mp3_seek_to_start_of_stream(mp3))
    {
        return;
    }
    config = ma_decoding_backend_config_init(ma_format_f32, pointCount);
    if (ma_mp3_generate_seek_table((ma_mp3*)decoder->pBackend, &config, &decoder->allocationCallbacks) != MA_SUCCESS)
    {
        ma_dr_mp3_seek_to_start_of_stream(mp3);
        return;
    }
    points = mp3->pSeekPoints;
    count = mp3->seekPointCount;
    if (count == 0 || points[0].mp3FramesToDiscard == 0)
    {
        ma_dr_mp3_seek_to_start_of_stream(mp3);
        return; /* a tiny file whose only point is the start */
    }

    for (i = 0; i < count; ++i)
    {
        if (!ma_dr_mp3__on_seek_64(mp3, points[i].seekPosInBytes, ma_dr_mp3_seek_origin_start))
        {
            break;
        }
        ma_dr_mp3_reset(mp3);
        for (frame = 0; frame < points[i].mp3FramesToDiscard; ++frame)
        {
            if (ma_dr_mp3_decode_next_frame_ex(mp3, NULL) == 0)
            {
                break;
            }
        }
        if (frame < points[i].mp3FramesToDiscard)
        {
            break;
        }
        /* Until the linear pass: the byte position after the landing frame. */
        points[i].pcmFrameIndex = baol_mp3_byte_position(mp3);
    }
    count = i;

    i = 0;
    if (ma_dr_mp3_seek_to_start_of_stream(mp3))
    {
        while (i < count)
        {
            const ma_uint32 samples = ma_dr_mp3_decode_next_frame_ex(mp3, NULL);
            const ma_uint64 end = baol_mp3_byte_position(mp3);
            if (samples == 0 || end > points[i].pcmFrameIndex)
            {
                break;
            }
            for (; i < count && points[i].pcmFrameIndex == end; ++i)
            {
                /* The landing frame lacks the overlap of the previous one: use
                   the point only for targets after it. */
                points[i].pcmFrameIndex = pcm + samples;
                points[i].pcmFramesToDiscard = (ma_uint16)samples;
            }
            pcm += samples;
        }
    }
    mp3->seekPointCount = i;
    ma_dr_mp3_seek_to_start_of_stream(mp3);
}

#undef STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c"
