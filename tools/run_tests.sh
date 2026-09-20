#!/usr/bin/env bash
# Exercises the plugin through tools/test_host across the configurations
# Resolve can ask for, then decodes the result to check the audio really is
# there. Needs ffmpeg/ffprobe on PATH.
set -u

cd "$(dirname "$0")/.."

PLUGIN=${PLUGIN:-bin/aac_encoder_plugin.dvcp}
HOST=${HOST:-bin/test_host}
WORK=${WORK:-$(mktemp -d)}
FAILED=0
PASSED=0

if [ ! -f "$PLUGIN" ] || [ ! -f "$HOST" ]; then
    echo "build first: make && make test-host"
    exit 2
fi

ok()   { PASSED=$((PASSED+1)); echo "  PASS  $1"; }
bad()  { FAILED=$((FAILED+1)); echo "  FAIL  $1"; }

# run_case <name> <extra test_host args...>
run_case() {
    local name=$1; shift
    local out="$WORK/$name"
    local log="$out.log"

    if ! "$HOST" --plugin "$PLUGIN" --out "$out" --quiet "$@" >"$log" 2>&1; then
        bad "$name (test_host reported a problem)"
        sed -n '/^FAIL/p' "$log" | sed 's/^/        /'
        return
    fi
    ok "$name"

    # The stream has to survive a real decoder as well.
    if [ -f "$out.adts.aac" ] && command -v ffprobe >/dev/null 2>&1; then
        local profile
        profile=$(ffprobe -v error -select_streams a:0 -show_entries stream=profile -of csv=p=0 "$out.adts.aac" 2>/dev/null)
        if [ "$profile" = "LC" ]; then
            ok "$name: decodes as AAC-LC"
        else
            bad "$name: decoder reports profile '$profile'"
        fi

        # ... and it must not be silent.
        local vol
        vol=$(ffmpeg -hide_banner -nostats -i "$out.adts.aac" -af volumedetect -f null - 2>&1 \
              | sed -n 's/.*max_volume: \(-*[0-9.]*\) dB/\1/p' | tail -1)
        if [ -n "$vol" ] && [ "${vol%%.*}" -gt -60 ] 2>/dev/null; then
            ok "$name: audible (max volume ${vol} dB)"
        else
            bad "$name: decoded to silence (max volume '${vol}')"
        fi
    fi
}

echo "=== library the plugin binds to ==="
ldd "$PLUGIN" | grep -E "libav(codec|util)" | sed 's/^/  /'
if ldd "$PLUGIN" | grep -qE "libavcodec.so.60|libavutil.so.58"; then
    bad "built against FFmpeg 6.x - Resolve bundles those same SONAMEs without an AAC encoder"
else
    ok "no SONAME clash with Resolve's bundled FFmpeg"
fi

echo
echo "=== encoder cases ==="
run_case stereo-48k-16bit  --rate 48000 --channels 2 --bitdepth 16
run_case stereo-48k-24bit  --rate 48000 --channels 2 --bitdepth 24
run_case stereo-44k1-16bit --rate 44100 --channels 2 --bitdepth 16
run_case mono-48k          --rate 48000 --channels 1 --bitdepth 16
run_case surround-51-48k   --rate 48000 --channels 6 --bitdepth 24
run_case bitrate-320       --rate 48000 --channels 2 --bitrate 320
run_case bitrate-64        --rate 48000 --channels 2 --bitrate 64
# The bug report was originally filed as "quiet timelines export silent":
# a near-silent start must encode exactly like a loud one.
run_case quiet-start       --rate 48000 --channels 2 --amplitude 0.0008
# Resolve does not hand over neat 1024 sample blocks.
run_case odd-chunk-777     --rate 48000 --channels 2 --chunk 777
run_case odd-chunk-4099    --rate 48000 --channels 2 --chunk 4099
run_case short-clip        --rate 48000 --channels 2 --duration 0.05

echo
echo "=== running inside Resolve's library environment ==="
# Resolve puts its own FFmpeg first on the library path. If the plugin picks
# those up it loses the AAC encoder, which is what "no sound" looked like.
if LD_LIBRARY_PATH=/opt/resolve/libs "$HOST" --plugin "$PLUGIN" --out "$WORK/resolve-env" --duration 0.5 \
     >"$WORK/resolve-env.log" 2>&1; then
    ok "encodes with LD_LIBRARY_PATH=/opt/resolve/libs"
    grep -o "libavcodec [0-9.]* in use.*" "$WORK/resolve-env.log" | sed 's/^/        /'
else
    if grep -q "no AAC encoder" "$WORK/resolve-env.log"; then
        bad "Resolve's stripped libavcodec was loaded instead of the system one"
    else
        bad "failed under Resolve's library path"
    fi
    sed -n '/^FAIL/p;/AAC Plugin/p' "$WORK/resolve-env.log" | sed 's/^/        /'
fi

echo
echo "=== the codec config that goes into the MP4 'esds' atom ==="
if [ -f "$WORK/stereo-48k-16bit.cookie" ]; then
    echo "  AudioSpecificConfig: $(xxd -p "$WORK/stereo-48k-16bit.cookie" | sed 's/../& /g')"
    ffmpeg -v error -y -i "$WORK/stereo-48k-16bit.adts.aac" -c copy "$WORK/remux.mp4" 2>/dev/null
    probe=$(ffprobe -v error -select_streams a:0 -show_entries stream=profile,extradata_size -of csv=p=0 "$WORK/remux.mp4" 2>/dev/null)
    echo "  remuxed into MP4 -> profile,extradata_size = $probe"
    case "$probe" in
        LC,0|*,-1|-1,*) bad "the remuxed MP4 still has no decoder config" ;;
        *) ok "MP4 carries a complete AAC decoder config" ;;
    esac
fi

echo
echo "=== $PASSED passed, $FAILED failed ==="
echo "artifacts in $WORK"
[ "$FAILED" -eq 0 ]
