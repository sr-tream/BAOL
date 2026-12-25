# BAOL — BASS Audio Open Library

**BAOL** (BASS Audio Open Library) is an open, MIT-licensed implementation of the
**BASS 2.4 audio API** (plus a subset of the BASS_FX effects) on top of
**OpenAL-Soft**, using **CPR**/libcurl for network streams. It is meant as a
replacement for the proprietary `bass.so` / `bass.dll` / `bass_fx` libraries from
Un4seen Developments: client code built against `libBAOL` keeps calling
`BASS_Init`, `BASS_StreamCreateURL`, `BASS_ChannelPlay`, `BASS_ChannelSetFX`,
`BASS_RecordStart`, … unchanged.

No code from Un4seen is used or shipped: `bass.h` / `bass_fx.h` re-declare the
public API surface (names, prototypes and numeric constants only) and the
implementation is independent — see [License](#license). Third-party libraries
are used as dependencies, not copied into the sources: OpenAL-Soft, CPR/curl,
miniaudio (with bundled stb_vorbis), Catch2 for the tests, and CPM for the build.

## Contents

```
include/bass.h, include/bass_fx.h   public (drop-in) API headers
include/baol/baol.hpp               C++ facade (RAII wrappers)
src/                                implementation (overview in src/internal.hpp)
tests/                              Catch2 test suite with CTest integration
tools/pcm_dump.cpp                  raw PCM dumper that runs over the BASS API
tools/compare_with_bass.sh          A/B comparison against the reference library
cmake/, CMakePresets.json           CPM bootstrap and cross toolchains
```

```
                 ┌─────────────── client code (BASS 2.4 API) ───────────────┐
                 │  bass.h / bass_fx.h                                     │
                 └───────────────────────────┬─────────────────────────────┘
                                             │ C ABI, BASS-compatible
   ┌─────────────────────────────────────────▼──────────────────────────────┐
   │ registry · attributes · 3D · syncs · FX chain · recording · config      │
   ├──────────────┬───────────────┬──────────────┬───────────────┬──────────┤
   │ feeder thread│ pump threads  │ software FX  │ ALC capture   │ core     │
   │ (OpenAL fill)│ (HTTP source) │ (BASS_FX)    │ (BASS_Record) │ (config) │
   └──────┬───────┴───────┬───────┴──────────────┴───────┬───────┴──────────┘
          │ AL source +   │ HTTP(S) via CPR/libcurl      │
          │ buffer queue  │ + progressive spool          │
   ┌──────▼───────────────▼─────────────────────────────▼───────────────────┐
   │ OpenAL-Soft (device, mixer, resampler, 3D, ALC capture)                 │
   └─────────────────────────────────────────────────────────────────────────┘
   decoding: miniaudio (WAV/FLAC/MP3/Vorbis + stb_vorbis) feeding float rings
```

## Dependencies (all pulled with CPM.cmake)

| dependency   | version | why |
|--------------|---------|-----|
| OpenAL-Soft  | 1.24.2  | device, mixing, resampling, 3D, capture. `-DBAOL_USE_SYSTEM_OPENAL=ON` uses an installed OpenAL instead |
| CPR          | 1.11.1  | `BASS_StreamCreateURL` / `DOWNLOADPROC`; CPR builds curl 8.10.1 when no system curl is used (`-DBAOL_USE_SYSTEM_CURL=ON` on desktop) |
| miniaudio    | 0.11.22 | decoding (WAV, FLAC, MP3, Vorbis via bundled stb_vorbis) |
| Catch2       | 3.8.1   | tests (only when `BAOL_BUILD_TESTS=ON`) |
| CPM.cmake    | 0.40.1  | vendored in `cmake/CPM.cmake`; the bootstrap itself needs no network, but the dependencies are fetched on the first configure |

`CPM_SOURCE_CACHE` (e.g. `~/.cache/CPM`) makes re-configures fast and is what
makes a *fully offline* configure possible: once the cache is populated, the
dependency sources are reused as-is and nothing is downloaded.

## Build

```bash
# native
cmake --preset linux-native && cmake --build build/linux-native -j
ctest --test-dir build/linux-native --output-on-failure

# other presets: cmake --list-presets
cmake --preset windows-msvc-clang        # clang-cl + MSVC/SDK from /opt/msvc
cmake --preset windows-mingw-llvm        # llvm-mingw x86_64 from /opt/llvm-mingw
cmake --preset windows-mingw-mxe-i686    # MXE i686 static.posix from /mxe
cmake --preset macos-cross-arm64         # macOS SDK + ld64.lld
cmake --preset macos-cross-x86_64
cmake --preset linux-native-shared       # shared libBAOL.so instead of a static archive
cmake --preset linux-native-sanitize     # ASan + UBSan
cmake --preset linux-native-tsan         # ThreadSanitizer
```

Cross-compilation is configured entirely by the toolchain files in
`cmake/toolchains/`; they resolve their paths from the environment so that
nested `try_compile` projects see the same toolchain:

| toolchain file | parameters (env or `-D`) |
|---|---|
| `windows-msvc-clang.cmake` | `BAOL_MSVC_ROOT` (default `/opt/msvc`) |
| `windows-llvm-mingw.cmake` | `BAOL_LLVM_MINGW_ROOT` (default `/opt/llvm-mingw`), `BAOL_MINGW_TRIPLE` (default `x86_64-w64-mingw32`) |
| `windows-mingw-mxe.cmake` | `BAOL_MXE_ROOT` (default `/mxe`), `BAOL_MXE_TARGET` (default `i686-w64-mingw32.static.posix`) |
| `macos-cross.cmake` | `BAOL_MACOS_ARCH` (`arm64`/`x86_64`), `BAOL_MACOS_CROSS_MODE` (`sdk`/`osxcross`), `BAOL_MACOS_SDK_ROOT`, `BAOL_OSXCROSS_ROOT` |

Verified build matrix (Linux host):

| target | status |
|---|---|
| Linux x86_64 (GCC, Ninja) | 80 cases; capture integration requires an input device and is skipped with the TSan null driver |
| Linux x86_64, shared `libBAOL.so` | builds, tests pass, 83 exported `BASS_*` symbols (82 BASS + the BAOL render extension) |
| Windows x64, clang-cl + MSVC 14.52 + SDK 10.0.26100 (`/opt/msvc`) | `BAOL.lib` (pe-x86-64) |
| Windows x86_64, llvm-mingw (`/opt/llvm-mingw`) | `libBAOL.a` (pe-x86-64) |
| Windows i686, MXE (`/mxe`, GCC) | `libBAOL.a` (pe-i386) |
| macOS arm64 / x86_64, cross with SDK + `ld64.lld` | `libBAOL.a` (mach-o arm64 / x86-64) |
| Windows 11 ARM64 (real hardware, llvm-mingw) | 78 pass, 2 capture cases skipped with the null driver |
| macOS 27.2 arm64 (real hardware, Apple Silicon) | 78 pass, 2 capture cases skipped with the null driver |

Cross builds do not run tests (there is no target execution environment); only
the library target is built there (`BAOL_BUILD_TESTS=OFF` in the presets).

## Using it as a BASS drop-in

```cmake
add_subdirectory(BAOL)
target_link_libraries(your_target PRIVATE BAOL::BAOL)
# put <BAOL>/include before the BASS SDK include dir and drop the BASS binaries
```

The public headers are `include/bass.h` and `include/bass_fx.h`: same type names,
same function names, same numeric constants (`BASS_ATTRIB_*`, `BASS_SAMPLE_*`,
`BASS_FX_BFX_*`, error codes, `MAKELONG(BASS_RECORD_PAUSE, period)` recording
flags, …), so existing code compiles without edits. `BASS_GetVersion()` reports
`HIWORD == BASSVERSION (0x204)` and `BASS_FX_GetVersion()` reports 2.4.12, which
is what BASS clients sanity-check at startup.

A modern C++ facade can be used instead of the C API (see
`include/baol/baol.hpp`):

```cpp
baol::Device device;                                              // default device
baol::Channel music = baol::Channel::OpenFile("music.ogg");
music.SetVolume(0.8f).SetLoop(true).Play();

baol::Channel voice = baol::Channel::Push(48000, 1);               // voice chat
voice.SetLowLatency().Play();
voice.Push(pcmFrames, byteCount);

baol::Fx muffle = channel.AddEffect(BASS_FX_BFX_BQF);
muffle.SetParameters(BASS_BFX_BQF{ BASS_BFX_BQF_LOWPASS, 700.0f, 0.0f, 0.0f, 0.8f, 0.0f, BASS_BFX_CHANALL });
```

Two client-side details are worth knowing, because they read naturally but mean
something else in BASS:

* `BASS_StreamPutData` returns the **new level of the push buffer**, not the
  number of bytes consumed. Advance your read cursor by the bytes you wrote.
* `BASS_GetDeviceInfo(i).driver` is the OpenAL device name; matching a specific
  backend by string only works if that OpenAL build reports it. Falling back to
  `BASS_Init(-1, …)` (default device) is the portable choice.

## Implemented API

### Device / configuration
`BASS_Init`, `BASS_Free`, `BASS_GetDeviceInfo`, `BASS_GetInfo`, `BASS_GetDevice`,
`BASS_Start`, `BASS_Stop`, `BASS_Pause`, `BASS_IsStarted`, `BASS_Update`,
`BASS_GetCPU`, `BASS_SetVolume`, `BASS_GetVolume`, `BASS_SetConfig`,
`BASS_GetConfig`, `BASS_SetConfigPtr`, `BASS_GetConfigPtr`, `BASS_GetVersion`,
`BASS_ErrorGetCode`, `BASS_Set3DFactors`, `BASS_Get3DFactors`,
`BASS_Set3DPosition`, `BASS_Get3DPosition`, `BASS_Apply3D`.

Configuration keys are limited to the options declared in `bass.h`.
An unknown key or a key passed to the wrong accessor reports
`BASS_ERROR_ILLPARAM`. `BASS_CONFIG_HANDLES` is read-only and counts live
channels, not FX or sync handles.

### Streams
`BASS_StreamCreate` (`STREAMPROC_PUSH`, `STREAMPROC_DUMMY` and user `STREAMPROC`),
`BASS_StreamCreateFile` (file + memory), `BASS_StreamCreateURL`,
`BASS_StreamCreateFileUser` (`STREAMFILE_NOBUFFER`), `BASS_StreamFree`,
`BASS_StreamGetFilePosition`, `BASS_StreamPutData`.

### Channels
`BASS_ChannelPlay/Start/Stop/Pause/Update/Free/IsActive/GetInfo/Flags/Lock`,
`BASS_ChannelSetAttribute` (`VOL`, `PAN`, `FREQ`, `NOBUFFER`, `BUFFER`,
`PUSH_LIMIT`, `GRANULE`/`USER`/`BITRATE` accepted), `BASS_ChannelGetAttribute`,
`BASS_ChannelSlideAttribute`, `BASS_ChannelIsSliding`, `BASS_ChannelSetAttributeEx`
(`DOWNLOADPROC`), `BASS_ChannelGetAttributeEx`, `BASS_ChannelGetLength`,
`BASS_ChannelGetPosition`, `BASS_ChannelSetPosition`, `BASS_ChannelGetData`
(`BASS_DATA_AVAILABLE`, `BASS_DATA_FLOAT`, decode channels),
`BASS_ChannelBytes2Seconds`, `BASS_ChannelSeconds2Bytes`,
`BASS_ChannelSet3DAttributes`, `BASS_ChannelGet3DAttributes`,
`BASS_ChannelSet3DPosition`, `BASS_ChannelGet3DPosition`,
`BASS_ChannelSetSync` (`END`, `POS`, `SLIDE`), `BASS_ChannelRemoveSync`,
`BASS_ChannelSetFX`, `BASS_ChannelRemoveFX`.

### Recording
`BASS_RecordInit`, `BASS_RecordFree`, `BASS_RecordGetDeviceInfo`,
`BASS_RecordGetInfo`, `BASS_RecordGetDevice`, `BASS_RecordGetInputName`,
`BASS_RecordSetInput`, `BASS_RecordGetInput`, `BASS_RecordStart`
(`BASS_RECORD_PAUSE`, period in the high word, `RECORDPROC` return value stops
recording); recording channels accept `BASS_ChannelPlay/Pause/Stop/SetFX/...`.

### BASS_FX
`BASS_FX_GetVersion`, `BASS_FXSetParameters`, `BASS_FXGetParameters`,
`BASS_FXSetPriority`, `BASS_FXReset`, and these effects — all implemented in
software in the mixer feed path, so they also work on decode channels:

| effect | struct |
|---|---|
| `BASS_FX_BFX_VOLUME` | `BASS_BFX_VOLUME` |
| `BASS_FX_BFX_BQF` (all 9 RBJ filter types) | `BASS_BFX_BQF` |
| `BASS_FX_BFX_PEAKEQ` (16 bands) | `BASS_BFX_PEAKEQ` |
| `BASS_FX_BFX_ECHO4` | `BASS_BFX_ECHO4` |
| `BASS_FX_BFX_DISTORTION` | `BASS_BFX_DISTORTION` |
| `BASS_FX_VOLUME` (built-in, type 9) | `BASS_FX_VOLUME_PARAM` |

Any other effect type makes `BASS_ChannelSetFX` return `0` with
`BASS_ERROR_ILLTYPE`.

## Not implemented

Absent by design (a client that needs them fails at compile time or gets a
documented BASS error):

* samples (`BASS_Sample*`), MOD music (`BASS_Music*`), plugins (`BASS_Plugin*`
  returns `0`/`BASS_ERROR_NOTAVAIL`);
* DSP callbacks (`BASS_ChannelSetDSP`), links (`BASS_ChannelSetLink`),
  `BASS_ChannelGetTags`, `BASS_ChannelGetLevel(Ex)`, FFT data, BASS_CONFIG
  callbacks;
* `BASS_StreamPutFileData` (`STREAMFILE_BUFFER`/`BUFFERPUSH`), `BASS_SetDevice`,
  `BASS_ChannelSetDevice` (`BASS_ERROR_NOTAVAIL`);
* AAC/WMA/MP4 and any format miniaudio does not decode.

## Semantics and deliberate deviations

The goal is BASS behaviour; the differences below are the places where that is
either impossible or where BASS's documentation leaves a choice.

* **Device indices.** `BASS_Init(-1, …)` opens the default OpenAL device,
  `BASS_Init(0, …)` opens OpenAL-Soft's `"No Output"` (null) device — the BASS
  "no sound" device, for which `BASS_GetDeviceInfo(0)` reports `driver == NULL`.
  `BASS_Init(1..n, …)` selects enumerated OpenAL devices. If the requested
  device cannot be opened, BAOL falls back to the default device.
* **Follow the default output.** For `BASS_Init(-1, …)` without a forced
  device name, a low-priority worker polls OpenAL Soft's playback list every
  two seconds. If the default name changes, it reopens the existing output
  with `ALC_SOFT_reopen_device`, retaining the context and stream handles.
  This requires `ALC_ENUMERATE_ALL_EXT` and a backend that exposes the change;
  an OS route change hidden behind the same name cannot be detected this way.
  To avoid creating the worker, call
  `BASS_SetConfig(BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT, 0)` **before** `BASS_Init`
  (`BASS_CONFIG_BAOL_FOLLOW_DEFAULT` remains an output-only alias).
  Explicit indices, forced device names and offline loopback do not start it.
  Changing the option later affects the next initialization, not the current one.
* **Use a host OpenAL playback context.** Instead of `BASS_Init`, call
  `BASS_BAOL_InitWithContext(existingAlcContext, flags)` (C++:
  `baol::DeviceOptions::alContext`). BAOL creates its own sources and buffers,
  but does not create, reopen, close or destroy the host's device or context.
  No output watcher is created, regardless of `BASS_CONFIG_BAOL_FOLLOW_DEFAULT_OUTPUT`;
  microphone tracking is independent. The host selects the device and mix rate
  and controls the listener, distance model and Doppler settings. `BASS_Apply3D`
  does not overwrite that shared listener. BAOL addresses the context directly,
  without altering global or thread-local bindings. This requires
  `ALC_EXT_direct_context` (available in the bundled OpenAL Soft); otherwise initialization fails
  with `BASS_ERROR_NOTAVAIL`.

  Keep both objects alive until `BASS_Free` returns. Host and BAOL must use the
  **same OpenAL library instance**: a context from a separate statically linked
  copy is not interchangeable. For a shared BAOL and a host that already loads
  a shared OpenAL Soft, build BAOL with `BAOL_USE_SYSTEM_OPENAL=ON` and link
  both to that same runtime.
  Check errors from your own AL calls before calling BAOL on the same thread:
  BAOL consumes pending AL errors when checking its operations on this context.
* **Follow the default microphone independently.** `BASS_RecordInit(-1)` starts
  a low-priority input observer shared by recording streams. Every two seconds
  it refreshes the backend's default capture name. An active capture worker opens
  and starts the new mic at the same format and waits for its first sample
  before releasing the old one. A paused stream checks on resume.
  `HRECORD`, callback, FX and period are retained;
  a partial period from the old mic is discarded. If opening or starting the
  new mic fails, or no samples arrive within two seconds, BAOL keeps the old
  route and retries on a later poll. This requires distinct backend names and
  permission to open the new endpoint while the old one is still open.
  Set `BASS_CONFIG_BAOL_FOLLOW_DEFAULT_INPUT` to `0` **before `BASS_RecordInit`**
  to avoid creating the input observer. Explicit microphone indices are never
  followed. Both input and output tracking default to `1`.
* **Mix rate.** The requested `freq` becomes `ALC_FREQUENCY`. Channels keep their
  own rate and channel count; OpenAL resamples per source. 3D channels must be
  mono (`chans > 1` + `BASS_SAMPLE_3D` → `BASS_ERROR_FORMAT`), like BASS.
* **3D coordinates.** BASS uses a left-handed system (`x` right, `y` up, `z`
  forward); OpenAL is right-handed. BAOL negates `z` for positions, velocities
  and listener orientation, which is the only conversion consistent with both
  APIs. Distance attenuation uses `AL_LINEAR_DISTANCE` with
  `reference = minDist · distFactor`, `max = maxDist · distFactor` and
  `rolloff = rolloffFactor`, matching BASS's linear min→max falloff.
  `BASS_3DMODE_OFF`/`RELATIVE` map to `AL_SOURCE_RELATIVE` with rolloff 0, and
  `BASS_ChannelSet3DAttributes(-1, …)` keeps the previous values.
  A 3D channel defaults to `BASS_3DMODE_NORMAL` (as in BASS), and
  `iangle = oangle = 0` means "no projection cone" — OpenAL would read a 0/0
  cone as "outside the cone in every direction" and apply `outvol` everywhere,
  so BAOL widens the cone to 360° and ignores `outvol` in that case.
* **3D is measured, not assumed.** `BASS_CONFIG_BAOL_LOOPBACK` +
  `BASS_BAOL_RenderMix` render the mix offline through OpenAL-Soft's loopback
  device, which is how `test_3d.cpp` verifies the linear distance law, the
  left/right panning, the projection cone, the "no cone" case and
  `BASS_3DMODE_OFF` on the audio itself. Measured on the mix, for a voice-style
  channel (`3..300 m`, `45/270°`, `outvol 0.4`):

  | position | measured gain |
  |---|---|
  | reference distance (3 m) | 1.00 |
  | 75 m | 0.76 |
  | half way (151.5 m) | 0.50 |
  | 250 m | 0.17 |
  | 299 m | ~0.003 |
  | facing away from the listener | ×0.4 (cone) |
  | 0/0 projection angles | omnidirectional, `outvol` ignored |

* **Mono channels.** BASS plays a mono stream at full level in both channels,
  while OpenAL's pan law makes a centred mono source 4.5 dB quieter than a
  hard-panned one. Non-3D channels are therefore duplicated to stereo before
  they reach OpenAL (measured: full scale in both channels); 3D channels stay
  mono, because OpenAL can only spatialise a mono source, so a centred 3D source
  keeps OpenAL's pan law.
* **`BASS_ATTRIB_VOL`** is applied as `AL_GAIN` per source, multiplied by
  `BASS_CONFIG_GVOL_STREAM` and `BASS_SetVolume`. **`BASS_ATTRIB_PAN`** pans 2D
  channels through a source-relative position (`pan · 2`, `0`, `-1`, rolloff 0)
  and is only stored for 3D channels, where OpenAL positions the source anyway.
  **`BASS_ATTRIB_FREQ`** maps to `AL_PITCH = freq / nativeFreq`; the reported
  byte position does not follow the pitch shift, so it is meant for small
  corrections.
* **`BASS_ChannelSlideAttribute`** is advanced by the feeder thread (~2 ms), so
  slides are smooth, resolution-limited ramps; `BASS_SYNC_SLIDE` fires once the
  slide reaches its target and `BASS_SLIDE_LOG` is honoured.
* **Syncs** (`BASS_SYNC_END/POS/SLIDE`) run on the feeder thread but are always
  dispatched *outside* every internal lock, after the current mixing pass. This
  makes `BASS_StreamFree(channel)` inside a sync callback safe (the fade-out
  stop pattern), which in turn means callbacks are guaranteed exactly once per
  trigger and never for a channel that has already been freed.
* **Push streams** (`STREAMPROC_PUSH`). `BASS_StreamPutData(handle, data, len)`
  returns the new level of the push buffer and `-1` when the limit is reached
  (`BASS_ATTRIB_PUSH_LIMIT`, default 4 MiB or twice `BASS_CONFIG_BUFFER`);
  `BASS_StreamPutData(handle, NULL, 0)` queries the level.
  `BASS_ChannelGetData(handle, NULL, BASS_DATA_AVAILABLE)` returns everything
  buffered for playback after the push buffer (software ring + OpenAL queue),
  so a client can bound its latency with `pending + buffered + n <= budget`.
  When the push buffer and the playback queue run dry the channel reports
  `BASS_ACTIVE_STALLED` and returns to `BASS_ACTIVE_PLAYING` as soon as data is
  pushed again.
* **Positions.** `BASS_POS_BYTE` is counted in the channel's external sample
  format (2 bytes per sample, 4 with `BASS_SAMPLE_FLOAT`). Playing channels
  report `processed buffers + AL_SEC_OFFSET`, looping channels report the
  position inside the file, and a finished stream reports its length.
  `BASS_ChannelSetPosition(BASS_POS_LOOP, …)` sets the loop start used by
  `BASS_SAMPLE_LOOP`.
* **Network streams.** `BASS_StreamCreateURL` starts a CPR download thread and
  returns once the format header is decoded. `DOWNLOADPROC` receives body blocks
  from that thread, `NULL, 0` at the end, and — with `BASS_STREAM_STATUS` — the
  `"HTTP/1.1 …\0Header: value\0…\0\0"` block before the first body block.
  `BASS_StreamGetFilePosition`: `BASS_FILEPOS_END` = `Content-Length` (file
  bytes) or `-1` when the transfer failed, `BASS_FILEPOS_DOWNLOAD` = bytes
  received, `BASS_FILEPOS_CONNECTED` = 1 while the transfer is open,
  `BASS_FILEPOS_CURRENT`/`BUFFER` describe the decode cursor. A failed or
  truncated transfer therefore always looks incomplete (`DOWNLOAD < END` or
  `END == -1`), which is the condition a caching client checks.
  `BASS_ChannelSetAttributeEx(…, BASS_ATTRIB_DOWNLOADPROC, &proc, …)`
  replaces/detaches the callback; `BASS_StreamFree` cancels the transfer, joins
  its thread and guarantees that all download callbacks (including the terminal
  one) have finished before it returns.
  For URL playback, `BASS_ChannelGetLength` returns the cached duration or `-1`
  immediately by default. A separate metadata worker resolves the duration after download when
  the header doesn't provide it (e.g. MP3 without Xing or Ogg Vorbis); poll
  again later if the duration matters. `BASS_CONFIG_BAOL_LENGTH_WAIT` is an
  opt-in wait in milliseconds (default `0`); leave it at `0` on a game thread.
  `BASS_ChannelSetPosition` queues URL playback seeks without waiting on the
  decoder or network. `TRUE` means accepted, not completed; a target beyond a
  known duration is rejected immediately. Pending requests coalesce to the
  latest one; a new seek interrupts an older request's HTTP read without
  cancelling the download. Playback stalls rather than feeding old PCM while a seek is
  pending, and `BASS_ChannelGetPosition` reports the applied position, not the
  requested one. `BASS_SYNC_BAOL_SEEK` reports the result of a non-superseded seek
  with `data = BASS_OK` or `BASS_ERROR_POSITION`, even while output is paused.
  `BASS_SYNC_SETPOS` signals a successful position change. An async seek failure
  stops playback. `BASS_ChannelStop` queues its decoder rewind.
* **Local file playback.** Use `BASS_ASYNCFILE` with `BASS_StreamCreateFile`
  to read, decode and seek on a worker with the same queued seek semantics.
  Opening the file and inspecting its metadata still happen in the creation
  call; move creation off latency-sensitive threads. Without that flag,
  local playback seeks remain synchronous, as do decode-only seeks.
  The first seek in a local MP3 (except to the start) reads the whole file to
  build a seek table; later seeks don't decode the file from the start.
* **Threading.** One feeder thread per initialised device drives output.
  URL and async file playback use an additional pump per channel. URL streams
  without header duration also use a metadata worker until completion.
  Public API calls are safe from any thread. Each channel buffers about
  4×20 ms of audio by default. With `BASS_ATTRIB_NOBUFFER=1` the default
  queue holds 2×5 ms for decoder streams and 3×20 ms for push streams.
  Push streams need enough queued PCM to survive an entire hardware mix
  period before the feeder can run again.
  Inside a channel operation (including sync callbacks), `BASS_Free` and
  freeing an unrelated channel return `BASS_ERROR_BUSY`; schedule those calls
  after the callback returns. Freeing the current channel remains supported.
  Queued syncs on a channel locked by another thread wait for a later update
  without holding up playback of other channels.
* **Recording** uses `ALC_EXT_CAPTURE` (`alcCaptureOpenDevice`) and delivers
  interleaved 16-bit blocks of the requested period (high word of `flags`,
  default 100 ms) to `RECORDPROC` after the channel's volume and FX chain.
  Devices are enumerated with `BASS_DEVICE_TYPE_MICROPHONE` flags. Pause keeps
  the capture device open for a quick resume, `BASS_ChannelStop` releases it
  (holding an exclusive microphone would block the next session) and
  `BASS_ChannelPlay` reopens it. Freeing a recording handle from inside its own
  `RECORDPROC` is safe: the capture thread finishes and then releases the state.
* **Memory.** A network stream with a `Content-Length` keeps the bytes it has
  downloaded (BASS behaves the same way) so that backwards seeks work.
  A stream without a length may be an endless radio, so at most 16 MiB of it is
  kept. When the window is full, BAOL drops the played part, or holds the
  transfer while less than half of the window is played. The exception is a
  `BASS_STREAM_DECODE` channel with a `DOWNLOADPROC`: the client may only be
  saving the body, so an unread part grows without a limit. After a drop, backwards seeks fail when the decoder needs the
  dropped part (WAV and MP3 rewind to the start first); the `BASS_FILEPOS_*`
  values still count from the start of the body.
* **`BASS_CONFIG_3DALGORITHM`** is accepted and ignored (OpenAL-Soft always
  mixes in high quality); `BASS_CONFIG_AM_DISABLE` is accepted for client
  portability.

BAOL extensions: `BASS_CONFIG_BAOL_DEVICE` (`const char*`, force an OpenAL device
name), `BASS_CONFIG_BAOL_NULL_DEVICE` (name of the "no sound" backend, default
`"No Output"`), `BASS_CONFIG_BAOL_LENGTH_WAIT` (see above),
`BASS_CONFIG_BAOL_LOOPBACK` (set before `BASS_Init` to mix without an output
device) and `BASS_BAOL_RenderMix(buffer, frames)` (renders `frames` stereo
16-bit frames of the current mix; the feeder thread is idle in this mode).

## PCM comparison against the reference BASS

Decoding is not only covered by tests but compared **directly with the reference
BASS 2.4 build**: the same `tools/pcm_dump.cpp` is compiled twice, once against
`libBAOL.so` and once against `libbass.so`, and the raw PCM is compared
sample by sample.

```bash
BASS_DIR=/path/to/bass/sdk tools/compare_with_bass.sh
```

| file (44.1 kHz) | ref / baol samples | differing | max abs | RMS(diff) |
|---|---|---|---|---|
| WAV mono 1 s | 44100 / 44100 | **0** | 0 | **bit-exact** |
| WAV stereo 48 kHz | 48000 / 48000 | **0** | 0 | **bit-exact** |
| MP3 (LAME delay 576 / padding 1566) | 22050 / 22050 | 7 | 1 LSB | −103.8 dB |
| OGG Vorbis | 22050 / 22050 | 49.4 % | 1 LSB | −72.3 dB |
| FLAC | reference needs the `bassflac` add-on | — | — | BAOL decodes it natively |

Two fixes came out of the decoding comparison and would have been missed
otherwise:

* the `float → int16` conversion has to be `round(x · 32768)` with clipping; the
  previous `trunc(x · 32767)` differed by 1 LSB on almost every sample (measured
  separately: in the float domain a WAV decode is **bit-identical** to BASS);
* BASS trims the MP3 encoder delay and the end padding (Xing/LAME tag) by
  default, and `BASS_MP3_IGNOREDELAY` disables that. Without the trim the MP3
  duration was off by 3294 samples (0.075 s); it now matches exactly, including
  the 529-sample MP3 synthesis filterbank delay that `dr_mp3` does not
  compensate.

Residual differences: OGG uses a different Vorbis decoder (`stb_vorbis` vs
`libvorbis`), so only the last bit differs; MP3 differs in 7 samples of 22050 at
frame boundaries. The WAV/AIFF path (and FLAC, which the reference BASS needs an
add-on for) is bit-exact.

## Processing parity (same PCM, same settings)

Decoding differences are one thing; the DSP path is compared the same way: both
libraries decode the *same* PCM and apply the *same* effect settings, then the
outputs are diffed sample by sample (`tools/compare_with_bass.sh --dsp`). The
reference BASS applies `BASS_ChannelSetFX` and `BASS_ATTRIB_FREQ` to decode
channels as well, which makes this a 1:1 comparison of the processing code.

| processing | result |
|---|---|
| no effect (baseline) | **bit-exact** |
| `BASS_ATTRIB_VOL` | **bit-exact** (both apply it to playback only) |
| `BASS_FX_BFX_VOLUME` | **bit-exact** |
| `BASS_FX_VOLUME` (ramps included) | **bit-exact** |
| `BASS_FX_BFX_BQF` — all 9 filter types, centre 200 Hz…6 kHz, `fQ`/`fBandwidth`/`fS` sweeps | within **1 LSB** (max abs diff 1, −80…−115 dB re signal) |
| `BASS_FX_BFX_PEAKEQ` — bandwidth and Q forms, ±12 dB | within **1 LSB** |
| `BASS_FX_BFX_ECHO4` — dry/wet/feedback, delays 1 ms…20 ms | **bit-exact** |
| `BASS_FX_BFX_DISTORTION` | **differs** (see below) |

What the comparison required:

* **`fBandwidth` is applied RBJ-style** (`alpha = sin(w0)·sinh(ln2/2·BW·w0/sin(w0))`),
  not through a Q approximation; that was the whole residual difference for the
  biquads and the peaking EQ.
* **BASS_FX's parameter validation** is mirrored, because clients branch on it:
  a non-zero `fS` on a non-shelf filter, a non-zero `fBandwidth`/`fQ` on a shelf
  filter, a centre outside `(0, rate/2)`, and a filter with neither a usable
  bandwidth nor a positive `Q` all produce `BASS_ERROR_ILLPARAM`.
* **ECHO4's delay structure** was identified from the reference impulse response:
  the line holds `round(delay·rate)` samples, the first echo lands at `N−1`, the
  repeats every `N`, and the feedback uses the previous delayed sample. Matching
  that made the effect bit-exact, including with feedback.
* **`BASS_ATTRIB_FREQ` is not a decode-channel operation**: the reference leaves
  the PCM untouched (measured: identical output for `freq` and `2·freq`), and so
  does BAOL. On playback the rate is delegated to OpenAL's resampler
  (`AL_PITCH`), so sample-level parity there would require taking the resampler
  away from OpenAL — the reference does not expose its mixer output
  (`BASS_ChannelGetData` on a `STREAMPROC_DEVICE` stream returns
  `BASS_ERROR_NOTAVAIL` in this build), so the same applies to 3D panning.
  BAOL's 3D mapping is verified against BASS's documented model and unit-tested
  (`test_3d.cpp`), not against a bit-exact reference mix.

`BASS_FX_BFX_DISTORTION` is the one effect that does not match: with the
documented `BASS_BFX_DISTORTION` parameters the reference build drives its wet
path to the rails even at `fDrive = 0` for broadband input (its small-signal gain
is 0.69 and it becomes unstable as soon as the input is louder), so there is no
sensible reference output to match. BAOL implements the documented, stable
`tanh`-based shaper; `test_fx.cpp` pins its behaviour.

## Tests

80 Catch2 test cases (capture coverage depends on the host), run through CTest (also with ASan+UBSan
and against the shared `libBAOL.so`):

```bash
ctest --test-dir build/linux-native --output-on-failure
./build/linux-native/tests/baol_tests --list-tags
```

They run against OpenAL-Soft's null backend (`BASS_Init(0, …)`), so they work on
headless machines.

### HTTP and TLS faults

The native Unix shared build registers `baol_network_faults` when Python 3 and
the OpenSSL CLI are available. It serves WAV files on loopback and exercises
TCP resets, HTTP errors, no response, and stalls, premature closes and
recovery after a partial download. A local TLS listener presents a fresh
self-signed certificate; the DNS case uses the system resolver with a reserved
`.invalid` hostname. No external audio service is needed.

```bash
ctest --test-dir build/linux-native-shared -R '^baol_network_faults$' --output-on-failure
python3 tests/run_network_faults.py --reference /path/to/libbass.so
```

BAOL reports failed opens as `BASS_ERROR_FILEOPEN` for DNS, connection and HTTP
failures, `BASS_ERROR_TIMEOUT` for a real timeout and `BASS_ERROR_SSL` for TLS
validation/handshake failures. HTTP error bodies never reach the audio sink.
On a mid-download drop or read timeout, BAOL can make one attempt to resume the
same resolved URL, without following new redirects. The server must advertise
`Accept-Ranges: bytes` and a known length for an uncompressed response.
BAOL sends `Range` from the first missing byte and
`If-Range` when an entity validator is available. The response must be a
matching `206 Partial Content`. Without an entity validator, a same-length
replacement at the same URL cannot be detected. If recovery fails, the stream
disconnects and the partial download does not look complete. There is no retry
on a mirror.

`BASS_SetConfig(BASS_CONFIG_BAOL_TLS_ALLOW_UNTRUSTED, 1)` lets new HTTPS streams
accept a server's self-signed certificate without a CA file. The option is off
by default. It disables certificate trust verification (not just for
self-signed certificates), so it exposes those streams to impersonation even
though name matching remains enabled. Use it only in controlled environments.
Set it back to `0` to restore normal certificate verification for new streams.

### ThreadSanitizer

```bash
cmake --preset linux-native-tsan
cmake --build build/linux-native-tsan -j
TSAN_OPTIONS=suppressions=cmake/tsan.supp ALSOFT_DRIVERS=null \
  ./build/linux-native-tsan/tests/baol_tests
```

The `linux-native-tsan` test preset already sets both variables, so
`ctest --preset linux-native-tsan` is enough (the preset is what loads the
environment; `--test-dir` alone does not). The suite runs with
`ALSOFT_DRIVERS=null` to keep the run deterministic and to keep libpulse (which
is not built with TSan) out of the picture; `cmake/tsan.supp` suppresses
OpenAL-Soft's internal buffer bookkeeping and the remaining uninstrumented
system libraries. With that configuration the whole suite reports **zero**
warnings, so any new report is a real finding in BAOL or in a test.

Two rules keep it that way: callbacks are dispatched with the channel and queue
locks released (a callback may legally call back into BASS, but must not rely on
*no* lock being held - `BASS_ChannelGetData` holds the channel lock across its
read), and no Catch2 assertion may run on a worker thread: callbacks record their
observation in an atomic and the test thread asserts on it.

Coverage:

| file | what it pins down |
|---|---|
| `test_api.cpp` | version/error/config semantics, device enumeration, init/pause/start/free, 3D listener, plugin stubs |
| `test_push_stream.cpp` | push buffer accounting (`PutData` level, `BASS_DATA_AVAILABLE`), stall/resume, `NOBUFFER`, pause/stop, float streams |
| `test_file_stream.cpp` | decode channels (WAV/MP3/OGG/FLAC), bit-exact 16-bit round-trip, MP3 gapless trimming, memory and `BASS_FILEPROCS` sources, positions/seek, looping, `BASS_SYNC_END`, `BASS_STREAM_AUTOFREE` |
| `test_fx.cpp` | BQF filter attenuation, peaking EQ, echo, distortion, volume effects, effect list maintenance, BASS_FX parameter validation rules, ECHO4 delay-line timing |
| `test_network.cpp` | progressive HTTP download, `BASS_STREAM_STATUS` header block ordering, `BASS_FILEPOS_*`, truncated transfers, `DOWNLOADPROC` detach, cancel-on-free, download-to-file |
| `test_record.cpp` | capture device enumeration, `MAKELONG(BASS_RECORD_PAUSE, period)`, callback delivery, volume FX, stop-on-FALSE, start/stop cycles |
| `test_3d.cpp` | 3D attributes/positions round-trip, mono requirement, moving listener, device pause state; a loopback-rendered voice channel (distance law, panning, projection cone, "no cone", `BASS_3DMODE_OFF`) and the full-level mono/2D path, all measured on the rendered mix |
| `test_client_scenarios.cpp` | end-to-end client patterns: voice push stream with a latency bound, player initialisation, vehicle muffle, fade-out `BASS_SYNC_SLIDE` free, browser float 3D push path, URL soundtrack lifecycle, concurrent channel churn |
| `test_cpp_facade.cpp` | the C++ RAII facade in `include/baol/baol.hpp` |

Regression tests for behaviour that is easy to get wrong: a failed
`BASS_StreamCreateFileUser` must not invoke the user's close proc (clients free
their state themselves), the `BASS_STREAM_STATUS` block must arrive *before* the
first body block, a truncated transfer must not look complete
(`DOWNLOAD < END` or `END == -1`), a repeated `BASS_ChannelPlay` must keep the
queued audio, and record start/stop cycles must release the capture device.

The C++ facade lives in `namespace baol`, the implementation in `baol::impl`;
they never share a type name, so both can be used in one binary.

## Known limitations

* One download spool keeps the whole HTTP body in memory when its length is
  known (see *Memory* above).
* The push-buffer limit is a safety cap (4 MiB / twice `BASS_CONFIG_BUFFER`);
  BASS grows on demand. `BASS_ATTRIB_PUSH_LIMIT` lowers it.
* Effects are per-channel software DSP; there is no global device-mix FX and no
  `BASS_FX_TempoCreate`/`BASS_FX_ReverseCreate`.
* `BASS_ATTRIB_FREQ` changes pitch only; time-stretching would need a tempo
  processor.
* Freeing a stream from inside a *data* `DOWNLOADPROC` block is tolerated (the
  download thread keeps its own reference to the source) but the terminal
  notification is the supported place to tear the download state down.

## License

BAOL is released under the **MIT** license (see [LICENSE](LICENSE)). It is an
independent implementation: it contains no code from Un4seen Developments, and
`bass.h`/`bass_fx.h` only re-declare the public BASS 2.4 API surface (names,
prototypes and constant values) so that existing client code compiles unchanged.

BASS and BASS_FX are proprietary products of Un4seen Developments
(https://www.un4seen.com/). Use the original libraries if you need their full
feature set (MOD music, the AAC/FLAC/Opus add-ons, `BASS_FX_TempoCreate`, …);
BAOL covers the API surface that application code typically uses.
