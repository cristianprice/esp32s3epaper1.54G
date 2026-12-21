#!/bin/sh
# Generates MP3 test files and their reference decodes into $1 (default /tmp/au_fixtures).
# Encoder: ffmpeg (libmp3lame) if present, else lame. Reference decode: ffmpeg (s16le raw at
# the native rate and channel count). The signal has chirps so the alignment search finds
# one unambiguous lag. Writes manifest.txt:
#   name rate channels vbr(0/1) duration_ms
# Without ffmpeg the MP3 tests are skipped (manifest absent).
set -e
OUT=${1:-/tmp/au_fixtures}
mkdir -p "$OUT"
if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "gen_fixtures: no ffmpeg, MP3 tests will be SKIPPED"
    rm -f "$OUT/manifest.txt"
    exit 0
fi
FF="ffmpeg -hide_banner -loglevel error -y"
MAN="$OUT/manifest.txt.tmp"
: > "$MAN"

# name rate channels mode(cbr:<kbit>|vbr:<q>) seconds id3(0/1)
gen() {
    name=$1; rate=$2; ch=$3; mode=$4; secs=$5; id3=$6
    if [ "$ch" = 1 ]; then
        expr="0.4*sin(2*PI*440*t)+0.3*sin(2*PI*(150*t+300*t*t))"
    else
        expr="0.4*sin(2*PI*440*t)+0.3*sin(2*PI*(150*t+300*t*t))|0.3*sin(2*PI*660*t)+0.3*sin(2*PI*(2000*t-250*t*t))"
    fi
    wav="$OUT/$name.src.wav"
    $FF -f lavfi -i "aevalsrc=$expr:s=$rate:d=$secs" -ac "$ch" -c:a pcm_s16le "$wav"
    case $mode in
        cbr:*) br=${mode#cbr:}; enc="-b:a ${br}k" ;;
        vbr:*) q=${mode#vbr:}; enc="-q:a $q" ;;
    esac
    meta=""
    if [ "$id3" = 1 ]; then
        meta="-id3v2_version 3 -metadata title=AudioSvcTest -metadata artist=host-test -write_id3v1 1"
    else
        meta="-id3v2_version 0 -write_xing 1"
    fi
    # shellcheck disable=SC2086
    $FF -i "$wav" -c:a libmp3lame $enc $meta "$OUT/$name.mp3"
    $FF -i "$OUT/$name.mp3" -f s16le -ac "$ch" -ar "$rate" "$OUT/$name.ref.raw"
    vbr=0; case $mode in vbr:*) vbr=1 ;; esac
    ms=$(awk "BEGIN{printf \"%d\", $secs*1000}")
    echo "$name $rate $ch $vbr $ms" >> "$MAN"
    rm -f "$wav"
}

gen cbr128_44k_st   44100 2 cbr:128 3 1
gen vbr_48k_st      48000 2 vbr:2   3 0
gen cbr64_32k_mono  32000 1 cbr:64  2 0
gen cbr320_48k_st   48000 2 cbr:320 2 1
gen cbr32_22k_mono  22050 1 cbr:32  2 0
gen vbr_16k_st      16000 2 vbr:4   2 1
# MPEG 2.5: must be rejected cleanly (libhelix is built without it)
gen cbr24_11k_mono  11025 1 cbr:24  2 0
mv "$MAN" "$OUT/manifest.txt"
echo "gen_fixtures: $(wc -l < "$OUT/manifest.txt") MP3 fixtures in $OUT"
