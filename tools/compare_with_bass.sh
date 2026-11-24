#!/usr/bin/env bash
#
# Compares libBAOL with the reference (proprietary) BASS implementation.
#
# Two modes, both running the same tools/pcm_dump.cpp source against either
# library, so the comparison is 1:1 on the API path:
#
#   tools/compare_with_bass.sh [file...]   decoding comparison (PCM per file)
#   tools/compare_with_bass.sh --dsp       processing comparison (effects, gain)
#
# Environment:
#   BASS_DIR   directory with the reference bass.h, lib/libbass.so and
#              lib/libbass_fx.so (required)
#   BAOL_LIB   directory with libBAOL.so (default: build/linux-native-shared)
#
# Reference numbers measured with the 2.4.17 Linux build:
#   decoding:  WAV bit-exact, MP3 identical length and 7/22050 samples +/-1 LSB,
#              OGG +/-1 LSB (stb_vorbis vs libvorbis), FLAC needs an add-on
#   processing: volume/FX_VOLUME/ECHO4 bit-exact; BQF (all 9 types) and PEAKEQ
#              within 1 LSB; DISTORTION diverges (the reference's wet path is
#              unstable for broadband input)
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BASS_DIR="${BASS_DIR:-}"
BAOL_LIB="${BAOL_LIB:-${repo_root}/build/linux-native-shared}"
CXX="${CXX:-c++}"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

if [ -z "${BASS_DIR}" ]; then
    echo "set BASS_DIR to a directory with include/bass.h, lib/libbass.so and lib/libbass_fx.so" >&2
    exit 2
fi
if [ ! -f "${BASS_DIR}/include/bass.h" ] || [ ! -f "${BASS_DIR}/lib/libbass.so" ]; then
    echo "reference BASS not found in ${BASS_DIR} (set BASS_DIR)" >&2
    exit 2
fi
if [ ! -f "${BAOL_LIB}/libBAOL.so" ]; then
    echo "libBAOL.so not found in ${BAOL_LIB} (build the linux-native-shared preset)" >&2
    exit 2
fi

echo "reference BASS: ${BASS_DIR}"
echo "BAOL:           ${BAOL_LIB}"

# -lbass_fx registers the add-on (its ELF constructor) so BASS_FX_BFX_* effects
# are available in the reference library.
"${CXX}" -O2 -std=c++17 "${repo_root}/tools/pcm_dump.cpp" \
    -I"${BASS_DIR}/include" -L"${BASS_DIR}/lib" -lbass -lbass_fx \
    -Wl,-rpath,"${BASS_DIR}/lib" -o "${work}/dump_ref"
"${CXX}" -O2 -std=c++17 "${repo_root}/tools/pcm_dump.cpp" \
    -I"${repo_root}/include" -L"${BAOL_LIB}" -lBAOL \
    -Wl,-rpath,"${BAOL_LIB}" -o "${work}/dump_baol"

compare_pcm() {
    # $1 = label, $2 = reference output, $3 = BAOL output
    python3 "${repo_root}/tools/pcm_compare.py" "$1" "$2" "$3"
}

if [ "${1:-}" = "--dsp" ]; then
    python3 - "${work}/noise.wav" <<'PYWAV'
import random, struct, sys
path = sys.argv[1]
random.seed(42)
data = bytearray()
for _ in range(44100):
    data += struct.pack('<h', max(-32768, min(32767, int((random.random() * 2 - 1) * 16000))))
header = (b'RIFF' + struct.pack('<I', 36 + len(data)) + b'WAVEfmt '
          + struct.pack('<IHHIIHH', 16, 1, 1, 44100, 88200, 2, 16)
          + b'data' + struct.pack('<I', len(data)))
open(path, 'wb').write(header + bytes(data))
PYWAV

    dsp() {
        local label="$1"
        shift
        if ! "${work}/dump_ref" "$@" "${work}/noise.wav" "${work}/dsp_ref.raw" >/dev/null 2>&1; then
            printf '%-44s reference rejected the parameters\n' "${label}"
            return 0
        fi
        if ! "${work}/dump_baol" "$@" "${work}/noise.wav" "${work}/dsp_baol.raw" >/dev/null 2>&1; then
            printf '%-44s BAOL rejected the parameters\n' "${label}"
            return 0
        fi
        compare_pcm "${label}" "${work}/dsp_ref.raw" "${work}/dsp_baol.raw"
    }

    echo "== processing (identical PCM and settings, 44.1 kHz noise) =="
    dsp "no effect (baseline)"
    dsp "BASS_ATTRIB_VOL 0.5" --vol 0.5
    dsp "BASS_FX_BFX_VOLUME 0.5" --bfx-volume 0.5
    dsp "BASS_FX_VOLUME target 0" --fx-volume 0 0 0
    dsp "BQF lowpass 1k q=0.707" --bqf 0 1000 0 0 0.707 0
    dsp "BQF lowpass 1k bw=1" --bqf 0 1000 0 1 0 0
    dsp "BQF highpass 1k q=0.707" --bqf 1 1000 0 0 0.707 0
    dsp "BQF bandpass 1k bw=1" --bqf 2 1000 0 1 0 0
    dsp "BQF notch 1k bw=1" --bqf 4 1000 0 1 0 0
    dsp "BQF allpass 1k bw=1" --bqf 5 1000 0 1 0 0
    dsp "BQF peaking 1k +6 bw=1" --bqf 6 1000 6 1 0 0
    dsp "BQF lowshelf 1k +6 s=0.707" --bqf 7 1000 6 0 0 0.707
    dsp "BQF highshelf 6k +6 s=0.707" --bqf 8 6000 6 0 0 0.707
    dsp "BQF lowpass 200 q=1" --bqf 0 200 0 0 1 0
    dsp "PEAKEQ +6 @1k bw=1" --peakeq 0 1 0 1000 6
    dsp "PEAKEQ -12 @200 bw=0.5" --peakeq 0 0.5 0 200 -12
    dsp "ECHO4 .5/.5 fb.3 delay .1" --echo4 0.5 0.5 0.3 0.1
    dsp "ECHO4 1/1 fb.9 delay .05" --echo4 1 1 0.9 0.05
    dsp "ECHO4 dry only" --echo4 1 0 0 0.02
    dsp "DISTORTION drive 2" --distortion 2 0.5 0.5 0 1
    exit 0
fi

files=("$@")
if [ ${#files[@]} -eq 0 ]; then
    files=("${repo_root}"/tests/data/*.mp3 "${repo_root}"/tests/data/*.ogg \
           "${repo_root}"/tests/data/*.flac)
fi

echo "== decoding (raw PCM per file) =="
for file in "${files[@]}"; do
    name="$(basename "${file}")"
    if ! "${work}/dump_ref" "${file}" "${work}/${name}.ref.raw" >/dev/null 2>"${work}/${name}.ref.err"; then
        printf '%-28s reference BASS could not decode it (%s)\n' "${name}" "$(cat "${work}/${name}.ref.err")"
        continue
    fi
    "${work}/dump_baol" "${file}" "${work}/${name}.baol.raw" >/dev/null
    compare_pcm "${name}" "${work}/${name}.ref.raw" "${work}/${name}.baol.raw"
done
