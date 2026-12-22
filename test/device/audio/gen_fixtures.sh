#!/bin/sh
# Makes the playback fixtures for audio_test.py in ${1:-/tmp/audio_fixtures} (needs ffmpeg).
# Each file is a recognisable tone sequence, so wrong rate or framing is audible as a wrong
# pitch or speed: 440 Hz (A4) for 2 s, then 880 Hz for 2 s, then 660 Hz for 2 s.
set -e
OUT=${1:-/tmp/audio_fixtures}
mkdir -p "$OUT"
TONES="sine=frequency=440:duration=2[a];sine=frequency=880:duration=2[b];sine=frequency=660:duration=2[c];[a][b][c]concat=n=3:v=0:a=1"
gen() {  # name, ffmpeg output options
    name=$1; shift
    ffmpeg -loglevel error -y -filter_complex "$TONES" "$@" "$OUT/$name"
}
gen mp3_44k_stereo_cbr128.mp3 -ac 2 -ar 44100 -c:a libmp3lame -b:a 128k
gen mp3_48k_stereo_vbr.mp3    -ac 2 -ar 48000 -c:a libmp3lame -q:a 2
gen mp3_22k_mono_64k.mp3      -ac 1 -ar 22050 -c:a libmp3lame -b:a 64k
gen wav_48k_stereo_s16.wav    -ac 2 -ar 48000 -c:a pcm_s16le
gen wav_22k_mono_s16.wav      -ac 1 -ar 22050 -c:a pcm_s16le
gen wav_11k_mono_u8.wav       -ac 1 -ar 11025 -c:a pcm_u8
# Small file for the MCP base64 test (~190 KB decoded, well under the 1.5 MB limit).
gen mcp_16k_mono.wav          -ac 1 -ar 16000 -c:a pcm_s16le
# Big one for MCP: 8 s of 440 Hz, 44.1 kHz stereo = 1.41 MB, 1.88 MB as base64 (2 MB request cap).
ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=440:duration=8" -ac 2 -ar 44100 -c:a pcm_s16le "$OUT/mcp_big_44k_stereo.wav"
# Long file (60 s) for pause/resume and the busy tests.
ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=523:duration=60" -ac 2 -ar 44100 -c:a libmp3lame -b:a 128k "$OUT/long_60s.mp3"
ls -l "$OUT"
