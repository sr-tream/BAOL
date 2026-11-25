/*
    BAOL - BASS Audio Open Library.

    An open (MIT) implementation of the BASS 2.4 audio API on top of
    OpenAL-Soft, intended as a drop-in replacement for the proprietary
    libbass from Un4seen Developments.

    This header declares the subset of the BASS 2.4 C API that BAOL implements.
    Names, prototype shapes and numeric constant values match the original BASS
    2.4 header so that existing BASS client code compiles and links unchanged,
    with libBAOL providing the symbols instead of bass.so/bass.dll.

    Not implemented here (see README): MOD music, samples, plugins, DSP callbacks,
    tags/metadata, links, FFT/level analysis. Functions for those do not exist,
    so a client that needs them fails at compile time instead of at runtime.
*/

#ifndef BASS_H
#define BASS_H

/* Symbol visibility: empty for the default static library, import/export
   decoration when libBAOL is built as a shared library (BAOL_SHARED). */
#if defined(BAOL_SHARED) && defined(_WIN32)
#if defined(BAOL_BUILDING_LIBRARY)
#define BAOL_API __declspec(dllexport)
#else
#define BAOL_API __declspec(dllimport)
#endif
#else
/* ELF/Mach-O shared builds export the whole library: an attribute in this
   position would bind to the return type for pointer-returning functions. */
#define BAOL_API
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
// windows.h defines min/max as macros, which breaks every std::min/std::max in
// C++ clients of this header.
#define NOMINMAX
#endif
#include <windows.h>
typedef unsigned __int64 QWORD;
#ifndef BASSDEF
#define BASSDEF(f) BAOL_API WINAPI f
#endif
#else
#include <stdint.h>
#ifndef WINAPI
#define WINAPI
#endif
#ifndef CALLBACK
#define CALLBACK
#endif
typedef uint8_t BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef uint64_t QWORD;
typedef int BOOL;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#ifndef LOBYTE
#define LOBYTE(a) (BYTE)(a)
#define HIBYTE(a) (BYTE)((a) >> 8)
#define LOWORD(a) (WORD)(a)
#define HIWORD(a) (WORD)((a) >> 16)
#define MAKEWORD(a, b) (WORD)(((a) & 0xff) | ((b) << 8))
#define MAKELONG(a, b) (DWORD)(((a) & 0xffff) | ((b) << 16))
#endif
#ifndef BASSDEF
#define BASSDEF(f) BAOL_API f
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* BAOL reports itself as BASS 2.4 so that BASSVERSION checks in clients pass. */
#define BASSVERSION 0x204
#define BASSVERSIONTEXT "2.4"

typedef DWORD HMUSIC;   /* MOD music handle (unsupported) */
typedef DWORD HSAMPLE;  /* sample handle (unsupported) */
typedef DWORD HCHANNEL; /* sample playback handle */
typedef DWORD HSTREAM;  /* stream handle */
typedef DWORD HRECORD;  /* recording handle */
typedef DWORD HSYNC;    /* synchronizer handle */
typedef DWORD HDSP;     /* DSP handle (unsupported) */
typedef DWORD HFX;      /* effect handle */
typedef DWORD HPLUGIN;  /* plugin handle (unsupported) */

/* Error codes returned by BASS_ErrorGetCode */
#define BASS_OK 0
#define BASS_ERROR_MEM 1
#define BASS_ERROR_FILEOPEN 2
#define BASS_ERROR_DRIVER 3
#define BASS_ERROR_BUFLOST 4
#define BASS_ERROR_HANDLE 5
#define BASS_ERROR_FORMAT 6
#define BASS_ERROR_POSITION 7
#define BASS_ERROR_INIT 8
#define BASS_ERROR_START 9
#define BASS_ERROR_SSL 10
#define BASS_ERROR_REINIT 11
#define BASS_ERROR_ALREADY 14
#define BASS_ERROR_NOTAUDIO 17
#define BASS_ERROR_NOCHAN 18
#define BASS_ERROR_ILLTYPE 19
#define BASS_ERROR_ILLPARAM 20
#define BASS_ERROR_NO3D 21
#define BASS_ERROR_NOEAX 22
#define BASS_ERROR_DEVICE 23
#define BASS_ERROR_NOPLAY 24
#define BASS_ERROR_FREQ 25
#define BASS_ERROR_NOTFILE 27
#define BASS_ERROR_NOHW 29
#define BASS_ERROR_EMPTY 31
#define BASS_ERROR_NONET 32
#define BASS_ERROR_CREATE 33
#define BASS_ERROR_NOFX 34
#define BASS_ERROR_NOTAVAIL 37
#define BASS_ERROR_DECODE 38
#define BASS_ERROR_DX 39
#define BASS_ERROR_TIMEOUT 40
#define BASS_ERROR_FILEFORM 41
#define BASS_ERROR_SPEAKER 42
#define BASS_ERROR_VERSION 43
#define BASS_ERROR_CODEC 44
#define BASS_ERROR_ENDED 45
#define BASS_ERROR_BUSY 46
#define BASS_ERROR_UNSTREAMABLE 47
#define BASS_ERROR_PROTOCOL 48
#define BASS_ERROR_DENIED 49
#define BASS_ERROR_UNKNOWN -1

/* BASS_SetConfig options */
#define BASS_CONFIG_BUFFER 0
#define BASS_CONFIG_UPDATEPERIOD 1
#define BASS_CONFIG_GVOL_SAMPLE 4
#define BASS_CONFIG_GVOL_STREAM 5
#define BASS_CONFIG_GVOL_MUSIC 6
#define BASS_CONFIG_CURVE_VOL 7
#define BASS_CONFIG_3DALGORITHM 10
#define BASS_CONFIG_NET_TIMEOUT 11
#define BASS_CONFIG_NET_BUFFER 12
#define BASS_CONFIG_NET_PREBUF 15
#define BASS_CONFIG_REC_BUFFER 19
#define BASS_CONFIG_DEV_BUFFER 27
#define BASS_CONFIG_NET_READTIMEOUT 37
#define BASS_CONFIG_HANDLES 41
#define BASS_CONFIG_FLOAT 54
#define BASS_CONFIG_NET_SEEK 56
#define BASS_CONFIG_AM_DISABLE 58
#define BASS_CONFIG_DEV_PERIOD 53

/* BAOL extensions, outside the BASS option range on purpose. */
#define BASS_CONFIG_BAOL_DEVICE 0x1000    /* const char*: force an OpenAL device name */
#define BASS_CONFIG_BAOL_NULL_DEVICE 0x1001 /* const char*: name of the "No Sound" device */
#define BASS_CONFIG_BAOL_LENGTH_WAIT 0x1002 /* DWORD ms: opt-in wait for URL duration, default 0 */
#define BASS_CONFIG_BAOL_LOOPBACK 0x1003    /* DWORD 1: open OpenAL-Soft's loopback device (offline rendering) */
#define BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT 0x1004 /* DWORD, default 1; sampled by BASS_Init */
#define BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT  0x1005 /* DWORD, default 1; sampled by BASS_RecordInit */
#define BASS_CONFIG_BAOL_TLS_ALLOW_UNTRUSTED 0x1006 /* DWORD, default 0; skip peer trust verification for new HTTPS streams */
#define BASS_CONFIG_BAOL_FOLLOW_DEFAULT BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT /* output-only compatibility name */

/* BASS_SetConfigPtr options */
#define BASS_CONFIG_NET_AGENT 16
#define BASS_CONFIG_NET_PROXY 17

/* BASS_Init flags */
#define BASS_DEVICE_8BITS 1
#define BASS_DEVICE_MONO 2
#define BASS_DEVICE_3D 4
#define BASS_DEVICE_16BITS 8
#define BASS_DEVICE_REINIT 128
#define BASS_DEVICE_LATENCY 0x100
#define BASS_DEVICE_SPEAKERS 0x800
#define BASS_DEVICE_NOSPEAKER 0x1000
#define BASS_DEVICE_FREQ 0x4000
#define BASS_DEVICE_STEREO 0x8000
#define BASS_DEVICE_HOG 0x10000

/* Device info structure */
typedef struct
{
    const char* name;   /* description */
    const char* driver; /* driver / backend name, NULL for the "no sound" device */
    DWORD flags;
} BASS_DEVICEINFO;

/* BASS_DEVICEINFO flags */
#define BASS_DEVICE_ENABLED 1
#define BASS_DEVICE_DEFAULT 2
#define BASS_DEVICE_INIT 4
#define BASS_DEVICE_LOOPBACK 8

#define BASS_DEVICE_TYPE_MASK 0xff000000
#define BASS_DEVICE_TYPE_NETWORK 0x01000000
#define BASS_DEVICE_TYPE_SPEAKERS 0x02000000
#define BASS_DEVICE_TYPE_LINE 0x03000000
#define BASS_DEVICE_TYPE_HEADPHONES 0x04000000
#define BASS_DEVICE_TYPE_MICROPHONE 0x05000000
#define BASS_DEVICE_TYPE_HEADSET 0x06000000
#define BASS_DEVICE_TYPE_HANDSET 0x07000000
#define BASS_DEVICE_TYPE_DIGITAL 0x08000000
#define BASS_DEVICE_TYPE_SPDIF 0x09000000
#define BASS_DEVICE_TYPE_HDMI 0x0a000000
#define BASS_DEVICE_TYPE_DISPLAYPORT 0x40000000

typedef struct
{
    DWORD flags;     /* device capabilities (DSCAPS_xxx flags) */
    DWORD hwsize;    /* unused */
    DWORD hwfree;    /* unused */
    DWORD freesam;   /* unused */
    DWORD free3d;    /* unused */
    DWORD minrate;   /* unused */
    DWORD maxrate;   /* unused */
    BOOL eax;        /* unused */
    DWORD minbuf;    /* recommended minimum buffer length in ms */
    DWORD dsver;     /* unused */
    DWORD latency;   /* average delay (in ms) before start of playback */
    DWORD initflags; /* BASS_Init "flags" parameter */
    DWORD speakers;  /* number of speakers available */
    DWORD freq;      /* current output rate */
} BASS_INFO;

#define DSCAPS_EMULDRIVER 0x00000020
#define DSCAPS_CERTIFIED 0x00000040
#define DSCAPS_HARDWARE 0x80000000

/* Recording device info structure */
typedef struct
{
    DWORD flags;    /* device capabilities */
    DWORD formats;  /* supported standard formats (WAVE_FORMAT_xxx flags) */
    DWORD inputs;   /* number of inputs */
    BOOL singlein;  /* TRUE = only 1 input can be set at a time */
    DWORD freq;     /* current input rate */
} BASS_RECORDINFO;

#define DSCCAPS_EMULDRIVER DSCAPS_EMULDRIVER
#define DSCCAPS_CERTIFIED DSCAPS_CERTIFIED

#ifndef WAVE_FORMAT_1M08
#define WAVE_FORMAT_1M08 0x00000001
#define WAVE_FORMAT_1S08 0x00000002
#define WAVE_FORMAT_1M16 0x00000004
#define WAVE_FORMAT_1S16 0x00000008
#define WAVE_FORMAT_2M08 0x00000010
#define WAVE_FORMAT_2S08 0x00000020
#define WAVE_FORMAT_2M16 0x00000040
#define WAVE_FORMAT_2S16 0x00000080
#define WAVE_FORMAT_4M08 0x00000100
#define WAVE_FORMAT_4S08 0x00000200
#define WAVE_FORMAT_4M16 0x00000400
#define WAVE_FORMAT_4S16 0x00000800
#endif

/* Channel sample flags shared by streams */
#define BASS_SAMPLE_8BITS 1
#define BASS_SAMPLE_FLOAT 256
#define BASS_SAMPLE_MONO 2
#define BASS_SAMPLE_LOOP 4
#define BASS_SAMPLE_3D 8
#define BASS_SAMPLE_MUTEMAX 32
#define BASS_SAMPLE_OVER_VOL 0x10000
#define BASS_SAMPLE_OVER_POS 0x20000
#define BASS_SAMPLE_OVER_DIST 0x30000

#define BASS_STREAM_PRESCAN 0x20000
#define BASS_ASYNCFILE 0x40000000 /* file playback: worker handles decoding and seeks */
#define BASS_STREAM_AUTOFREE 0x40000
#define BASS_STREAM_RESTRATE 0x80000
#define BASS_STREAM_BLOCK 0x100000
#define BASS_STREAM_DECODE 0x200000
#define BASS_STREAM_STATUS 0x800000

#define BASS_MP3_IGNOREDELAY 0x200
#define BASS_MP3_SETPOS BASS_STREAM_PRESCAN

#define BASS_SPEAKER_FRONT 0x1000000
#define BASS_SPEAKER_REAR 0x2000000
#define BASS_SPEAKER_CENLFE 0x3000000
#define BASS_SPEAKER_SIDE 0x4000000
#define BASS_SPEAKER_N(n) ((n) << 24)
#define BASS_SPEAKER_LEFT 0x10000000
#define BASS_SPEAKER_RIGHT 0x20000000

#define BASS_RECORD_ECHOCANCEL 0x2000
#define BASS_RECORD_AGC 0x4000
#define BASS_RECORD_PAUSE 0x8000

/* Channel info structure */
typedef struct
{
    DWORD freq;   /* default playback rate */
    DWORD chans;  /* channels */
    DWORD flags;
    DWORD ctype;  /* type of channel */
    DWORD origres; /* original resolution */
    HPLUGIN plugin;
    HSAMPLE sample;
    const char* filename;
} BASS_CHANNELINFO;

#define BASS_ORIGRES_FLOAT 0x10000

#define BASS_CTYPE_SAMPLE 1
#define BASS_CTYPE_RECORD 2
#define BASS_CTYPE_STREAM 0x10000
#define BASS_CTYPE_STREAM_VORBIS 0x10002
#define BASS_CTYPE_STREAM_OGG 0x10002
#define BASS_CTYPE_STREAM_MP1 0x10003
#define BASS_CTYPE_STREAM_MP2 0x10004
#define BASS_CTYPE_STREAM_MP3 0x10005
#define BASS_CTYPE_STREAM_AIFF 0x10006
#define BASS_CTYPE_STREAM_WAV 0x40000
#define BASS_CTYPE_STREAM_WAV_PCM 0x50001
#define BASS_CTYPE_STREAM_WAV_FLOAT 0x50003
#define BASS_CTYPE_STREAM_FLAC 0x1000b

/* 3D vector (for 3D positions/velocities/orientations) */
typedef struct BASS_3DVECTOR
{
#ifdef __cplusplus
    BASS_3DVECTOR() {}
    BASS_3DVECTOR(float _x, float _y, float _z) : x(_x), y(_y), z(_z) {}
#endif
    float x; /* +=right, -=left */
    float y; /* +=up, -=down */
    float z; /* +=front, -=behind */
} BASS_3DVECTOR;

/* 3D channel modes */
#define BASS_3DMODE_NORMAL 0
#define BASS_3DMODE_RELATIVE 1
#define BASS_3DMODE_OFF 2

/* software 3D mixing algorithms (used with BASS_CONFIG_3DALGORITHM) */
#define BASS_3DALG_DEFAULT 0
#define BASS_3DALG_OFF 1
#define BASS_3DALG_FULL 2
#define BASS_3DALG_LIGHT 3

typedef DWORD(CALLBACK STREAMPROC)(HSTREAM handle, void* buffer, DWORD length, void* user);

#define BASS_STREAMPROC_END 0x80000000

#define STREAMPROC_DUMMY ((STREAMPROC*)0)
#define STREAMPROC_PUSH ((STREAMPROC*)-1)
#define STREAMPROC_DEVICE ((STREAMPROC*)-2)
#define STREAMPROC_DEVICE_3D ((STREAMPROC*)-3)

/* BASS_StreamCreateFileUser file systems */
#define STREAMFILE_NOBUFFER 0
#define STREAMFILE_BUFFER 1
#define STREAMFILE_BUFFERPUSH 2

typedef void(CALLBACK FILECLOSEPROC)(void* user);
typedef QWORD(CALLBACK FILELENPROC)(void* user);
typedef DWORD(CALLBACK FILEREADPROC)(void* buffer, DWORD length, void* user);
typedef BOOL(CALLBACK FILESEEKPROC)(QWORD offset, void* user);

typedef struct
{
    FILECLOSEPROC* close;
    FILELENPROC* length;
    FILEREADPROC* read;
    FILESEEKPROC* seek;
} BASS_FILEPROCS;

#define BASS_FILEDATA_END 0

/* BASS_StreamGetFilePosition modes */
#define BASS_FILEPOS_CURRENT 0
#define BASS_FILEPOS_DECODE BASS_FILEPOS_CURRENT
#define BASS_FILEPOS_DOWNLOAD 1
#define BASS_FILEPOS_END 2
#define BASS_FILEPOS_START 3
#define BASS_FILEPOS_CONNECTED 4
#define BASS_FILEPOS_BUFFER 5
#define BASS_FILEPOS_SOCKET 6
#define BASS_FILEPOS_SIZE 8
#define BASS_FILEPOS_AVAILABLE 10

typedef void(CALLBACK DOWNLOADPROC)(const void* buffer, DWORD length, void* user);

/* BASS_ChannelSetSync types */
#define BASS_SYNC_POS 0
#define BASS_SYNC_END 2
#define BASS_SYNC_META 4
#define BASS_SYNC_SLIDE 5
#define BASS_SYNC_STALL 6
#define BASS_SYNC_DOWNLOAD 7
#define BASS_SYNC_FREE 8
#define BASS_SYNC_SETPOS 11
#define BASS_SYNC_BAOL_SEEK 0x7e /* async seek result, data = BASS_OK or BASS_ERROR_POSITION */
#define BASS_SYNC_THREAD 0x20000000
#define BASS_SYNC_MIXTIME 0x40000000
#define BASS_SYNC_ONETIME 0x80000000

typedef void(CALLBACK SYNCPROC)(HSYNC handle, DWORD channel, DWORD data, void* user);

typedef BOOL(CALLBACK RECORDPROC)(HRECORD handle, const void* buffer, DWORD length, void* user);

/* BASS_ChannelIsActive return values */
#define BASS_ACTIVE_STOPPED 0
#define BASS_ACTIVE_PLAYING 1
#define BASS_ACTIVE_STALLED 2
#define BASS_ACTIVE_PAUSED 3
#define BASS_ACTIVE_PAUSED_DEVICE 4

/* Channel attributes */
#define BASS_ATTRIB_FREQ 1
#define BASS_ATTRIB_VOL 2
#define BASS_ATTRIB_PAN 3
#define BASS_ATTRIB_NOBUFFER 5
#define BASS_ATTRIB_BITRATE 12
#define BASS_ATTRIB_BUFFER 13
#define BASS_ATTRIB_GRANULE 14
#define BASS_ATTRIB_USER 15
#define BASS_ATTRIB_PUSH_LIMIT 17
#define BASS_ATTRIB_DOWNLOADPROC 18

/* BASS_ChannelSlideAttribute flags */
#define BASS_SLIDE_LOG 0x1000000

/* BASS_ChannelGetData flags */
#define BASS_DATA_AVAILABLE 0
#define BASS_DATA_NOREMOVE 0x10000000
#define BASS_DATA_FIXED 0x20000000
#define BASS_DATA_FLOAT 0x40000000

/* BASS_ChannelGetLength/GetPosition/SetPosition modes */
#define BASS_POS_BYTE 0
#define BASS_POS_END 0x10
#define BASS_POS_ENCOUNTERED 0x12
#define BASS_POS_LOOP 0x11
#define BASS_POS_FLUSH 0x1000000
#define BASS_POS_RESET 0x2000000
#define BASS_POS_RELATIVE 0x4000000
#define BASS_POS_INEXACT 0x8000000
#define BASS_POS_DECODE 0x10000000
#define BASS_POS_DECODETO 0x20000000
#define BASS_POS_SCAN 0x40000000

#define BASS_NODEVICE 0x20000

/* BASS_RecordSetInput flags */
#define BASS_INPUT_OFF 0x10000
#define BASS_INPUT_ON 0x20000
#define BASS_INPUT_TYPE_MASK 0xff000000
#define BASS_INPUT_TYPE_UNDEF 0x00000000
#define BASS_INPUT_TYPE_DIGITAL 0x01000000
#define BASS_INPUT_TYPE_LINE 0x02000000
#define BASS_INPUT_TYPE_MIC 0x03000000
#define BASS_INPUT_TYPE_SYNTH 0x04000000
#define BASS_INPUT_TYPE_CD 0x05000000
#define BASS_INPUT_TYPE_PHONE 0x06000000
#define BASS_INPUT_TYPE_SPEAKER 0x07000000
#define BASS_INPUT_TYPE_WAVE 0x08000000
#define BASS_INPUT_TYPE_AUX 0x09000000
#define BASS_INPUT_TYPE_ANALOG 0x0a000000

/* BASS_ChannelSetFX effect types (DirectX 8 effects are unsupported) */
#define BASS_FX_DX8_CHORUS 0
#define BASS_FX_DX8_COMPRESSOR 1
#define BASS_FX_DX8_DISTORTION 2
#define BASS_FX_DX8_ECHO 3
#define BASS_FX_DX8_FLANGER 4
#define BASS_FX_DX8_GARGLE 5
#define BASS_FX_DX8_I3DL2REVERB 6
#define BASS_FX_DX8_PARAMEQ 7
#define BASS_FX_DX8_REVERB 8
#define BASS_FX_VOLUME 9

typedef struct
{
    float fTarget;
    float fCurrent;
    float fTime;
    DWORD lCurve;
} BASS_FX_VOLUME_PARAM;

/* Configuration */
BOOL BASSDEF(BASS_SetConfig)(DWORD option, DWORD value);
DWORD BASSDEF(BASS_GetConfig)(DWORD option);
BOOL BASSDEF(BASS_SetConfigPtr)(DWORD option, const void* value);
const void* BASSDEF(BASS_GetConfigPtr)(DWORD option);
DWORD BASSDEF(BASS_GetVersion)(void);
int BASSDEF(BASS_ErrorGetCode)(void);

/* Device */
BOOL BASSDEF(BASS_GetDeviceInfo)(DWORD device, BASS_DEVICEINFO* info);
BOOL BASSDEF(BASS_Init)(int device, DWORD freq, DWORD flags, void* win, const void* dsguid);
BOOL BASSDEF(BASS_Free)(void);
BOOL BASSDEF(BASS_SetDevice)(DWORD device);
DWORD BASSDEF(BASS_GetDevice)(void);
BOOL BASSDEF(BASS_GetInfo)(BASS_INFO* info);
BOOL BASSDEF(BASS_Start)(void);
BOOL BASSDEF(BASS_Stop)(void);
BOOL BASSDEF(BASS_Pause)(void);
DWORD BASSDEF(BASS_IsStarted)(void);
BOOL BASSDEF(BASS_Update)(DWORD length);
float BASSDEF(BASS_GetCPU)(void);
BOOL BASSDEF(BASS_SetVolume)(float volume);
float BASSDEF(BASS_GetVolume)(void);

/* 3D listener */
BOOL BASSDEF(BASS_Set3DFactors)(float distf, float rollf, float doppf);
BOOL BASSDEF(BASS_Get3DFactors)(float* distf, float* rollf, float* doppf);
BOOL BASSDEF(BASS_Set3DPosition)(const BASS_3DVECTOR* pos,
                                 const BASS_3DVECTOR* vel,
                                 const BASS_3DVECTOR* front,
                                 const BASS_3DVECTOR* top);
BOOL BASSDEF(BASS_Get3DPosition)(BASS_3DVECTOR* pos,
                                 BASS_3DVECTOR* vel,
                                 BASS_3DVECTOR* front,
                                 BASS_3DVECTOR* top);
void BASSDEF(BASS_Apply3D)(void);

/* Plugins (no-ops, kept for source compatibility) */
HPLUGIN BASSDEF(BASS_PluginLoad)(const char* file, DWORD flags);
BOOL BASSDEF(BASS_PluginFree)(HPLUGIN handle);

/* Streams */
HSTREAM BASSDEF(BASS_StreamCreate)(DWORD freq, DWORD chans, DWORD flags, STREAMPROC* proc, void* user);
HSTREAM BASSDEF(BASS_StreamCreateFile)(BOOL mem, const void* file, QWORD offset, QWORD length, DWORD flags);
HSTREAM BASSDEF(BASS_StreamCreateURL)(const char* url, DWORD offset, DWORD flags, DOWNLOADPROC* proc, void* user);
HSTREAM BASSDEF(BASS_StreamCreateFileUser)(DWORD system, DWORD flags, const BASS_FILEPROCS* proc, void* user);
BOOL BASSDEF(BASS_StreamFree)(HSTREAM handle);
QWORD BASSDEF(BASS_StreamGetFilePosition)(HSTREAM handle, DWORD mode);
DWORD BASSDEF(BASS_StreamPutData)(HSTREAM handle, const void* buffer, DWORD length);
DWORD BASSDEF(BASS_StreamPutFileData)(HSTREAM handle, const void* buffer, DWORD length);

/* Recording */
BOOL BASSDEF(BASS_RecordGetDeviceInfo)(DWORD device, BASS_DEVICEINFO* info);
BOOL BASSDEF(BASS_RecordInit)(int device);
BOOL BASSDEF(BASS_RecordFree)(void);
BOOL BASSDEF(BASS_RecordSetDevice)(DWORD device);
DWORD BASSDEF(BASS_RecordGetDevice)(void);
BOOL BASSDEF(BASS_RecordGetInfo)(BASS_RECORDINFO* info);
const char* BASSDEF(BASS_RecordGetInputName)(int input);
BOOL BASSDEF(BASS_RecordSetInput)(int input, DWORD flags, float volume);
DWORD BASSDEF(BASS_RecordGetInput)(int input, float* volume);
HRECORD BASSDEF(BASS_RecordStart)(DWORD freq, DWORD chans, DWORD flags, RECORDPROC* proc, void* user);

/* Channels */
double BASSDEF(BASS_ChannelBytes2Seconds)(DWORD handle, QWORD pos);
QWORD BASSDEF(BASS_ChannelSeconds2Bytes)(DWORD handle, double pos);
DWORD BASSDEF(BASS_ChannelGetDevice)(DWORD handle);
BOOL BASSDEF(BASS_ChannelSetDevice)(DWORD handle, DWORD device);
DWORD BASSDEF(BASS_ChannelIsActive)(DWORD handle);
BOOL BASSDEF(BASS_ChannelGetInfo)(DWORD handle, BASS_CHANNELINFO* info);
DWORD BASSDEF(BASS_ChannelFlags)(DWORD handle, DWORD flags, DWORD mask);
BOOL BASSDEF(BASS_ChannelLock)(DWORD handle, BOOL lock);
BOOL BASSDEF(BASS_ChannelFree)(DWORD handle);
BOOL BASSDEF(BASS_ChannelPlay)(DWORD handle, BOOL restart);
BOOL BASSDEF(BASS_ChannelStart)(DWORD handle);
BOOL BASSDEF(BASS_ChannelStop)(DWORD handle);
BOOL BASSDEF(BASS_ChannelPause)(DWORD handle);
BOOL BASSDEF(BASS_ChannelUpdate)(DWORD handle, DWORD length);
BOOL BASSDEF(BASS_ChannelSetAttribute)(DWORD handle, DWORD attrib, float value);
BOOL BASSDEF(BASS_ChannelGetAttribute)(DWORD handle, DWORD attrib, float* value);
BOOL BASSDEF(BASS_ChannelSlideAttribute)(DWORD handle, DWORD attrib, float value, DWORD time);
BOOL BASSDEF(BASS_ChannelIsSliding)(DWORD handle, DWORD attrib);
BOOL BASSDEF(BASS_ChannelSetAttributeEx)(DWORD handle, DWORD attrib, void* value, DWORD size);
DWORD BASSDEF(BASS_ChannelGetAttributeEx)(DWORD handle, DWORD attrib, void* value, DWORD size);
BOOL BASSDEF(BASS_ChannelSet3DAttributes)(DWORD handle,
                                          int mode,
                                          float min,
                                          float max,
                                          int iangle,
                                          int oangle,
                                          float outvol);
BOOL BASSDEF(BASS_ChannelGet3DAttributes)(DWORD handle,
                                          DWORD* mode,
                                          float* min,
                                          float* max,
                                          DWORD* iangle,
                                          DWORD* oangle,
                                          float* outvol);
BOOL BASSDEF(BASS_ChannelSet3DPosition)(DWORD handle,
                                        const BASS_3DVECTOR* pos,
                                        const BASS_3DVECTOR* orient,
                                        const BASS_3DVECTOR* vel);
BOOL BASSDEF(BASS_ChannelGet3DPosition)(DWORD handle,
                                        BASS_3DVECTOR* pos,
                                        BASS_3DVECTOR* orient,
                                        BASS_3DVECTOR* vel);
QWORD BASSDEF(BASS_ChannelGetLength)(DWORD handle, DWORD mode);
BOOL BASSDEF(BASS_ChannelSetPosition)(DWORD handle, QWORD pos, DWORD mode);
QWORD BASSDEF(BASS_ChannelGetPosition)(DWORD handle, DWORD mode);
DWORD BASSDEF(BASS_ChannelGetData)(DWORD handle, void* buffer, DWORD length);
HSYNC BASSDEF(BASS_ChannelSetSync)(DWORD handle, DWORD type, QWORD param, SYNCPROC* proc, void* user);
BOOL BASSDEF(BASS_ChannelRemoveSync)(DWORD handle, HSYNC sync);
HFX BASSDEF(BASS_ChannelSetFX)(DWORD handle, DWORD type, int priority);
BOOL BASSDEF(BASS_ChannelRemoveFX)(DWORD handle, HFX fx);

/* BAOL extension: renders `frames` stereo frames of the current mix into
   `buffer` (16-bit interleaved). Requires BASS_CONFIG_BAOL_LOOPBACK before
   BASS_Init; intended for offline render tests and headless mixing. */
DWORD BASSDEF(BASS_BAOL_RenderMix)(void* buffer, DWORD frames);

/* Borrow a live playback ALCcontext* from the same OpenAL implementation.
   The caller keeps it and its device alive through BASS_Free. */
BOOL BASSDEF(BASS_BAOL_InitWithContext)(void* context, DWORD flags);

/* Effects */
BOOL BASSDEF(BASS_FXSetParameters)(HFX handle, const void* params);
BOOL BASSDEF(BASS_FXGetParameters)(HFX handle, void* params);
BOOL BASSDEF(BASS_FXSetPriority)(HFX handle, int priority);
BOOL BASSDEF(BASS_FXReset)(DWORD handle);

#ifdef __cplusplus
}

#if defined(_WIN32) && !defined(NOBASSOVERLOADS)
/* wchar_t convenience overloads, matching the original BASS header. */
static inline HSTREAM BASS_StreamCreateFile(BOOL mem, const wchar_t* file, QWORD offset, QWORD length, DWORD flags)
{
    return BASS_StreamCreateFile(mem, (const void*)file, offset, length, flags);
}
static inline HSTREAM BASS_StreamCreateURL(const wchar_t* url, DWORD offset, DWORD flags, DOWNLOADPROC* proc, void* user)
{
    return BASS_StreamCreateURL((const char*)url, offset, flags, proc, user);
}
#endif
#endif

#endif /* BASS_H */
