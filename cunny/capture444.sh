#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
export LIVE444_BIN="$PWD/live444"
# Keep the RGB plane intact until full-resolution chroma conversion.
sudo -n /usr/bin/ffmpeg -nostdin -v error -device /dev/dri/card1 -framerate 60 -f kmsgrab -i - \
    -vf 'hwmap=derive_device=vaapi,scale_vaapi=format=bgra,hwdownload,format=bgra,scale=1920:1080:out_color_matrix=bt709:out_range=tv,format=yuv444p10le' \
    -threads 4 -pix_fmt yuv444p10le -f rawvideo pipe:1 | bash live444.sh send 1920 1080 60
