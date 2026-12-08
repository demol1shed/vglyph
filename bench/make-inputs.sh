#!/bin/sh
# Writes the synthetic vglyph-bench inputs into a directory (never commit them).
# testsrc2 compresses far better than camera footage, so decode times are optimistic.
set -eu

out=${1:?usage: make-inputs.sh <out-dir>}
mkdir -p -- "$out"

for seconds in 10 60; do
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i testsrc2=size=1920x1080:rate=60 -t "$seconds" \
        -c:v libx264 -pix_fmt yuv420p "$out/bench-${seconds}s.mp4"
done

ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i testsrc2=size=3840x2160 -frames:v 1 "$out/still-4k.png"
