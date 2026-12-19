#!/usr/bin/env bash
# Raw 10-bit BT.709 4:4:4 -> paired AV1 in a pipe -> raw 4:4:4.
# Build: cc -O3 -std=c11 live444.c -o /tmp/live444
# Both endpoints require the same dimensions and frame rate.
set -euo pipefail
if [[ $# != 4 || ! $2 =~ ^[0-9]+$ || ! $3 =~ ^[0-9]+$ || ! $4 =~ ^[0-9]+$ ]]; then
    echo 'Usage: bash live444.sh send|receive WIDTH HEIGHT FPS' >&2
    exit 2
fi
w=$2 h=$3 fps=$4
((w >= 2 && h >= 2 && w <= 8192 && h <= 8192 && w%2 == 0 && h%2 == 0 && fps > 0 && fps <= 240)) || exit 2
codec=${LIVE444_BIN:-/tmp/live444}
ff=(ffmpeg -nostdin -hide_banner -loglevel error -xerror)
color=(-colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv)
case $1 in
send)
    upload="pad=$(((w+63)/64*64)):$(((h+63)/64*64)):0:0,format=p010le,hwupload"
    "$codec" pack "$w" "$h" | "${ff[@]}" -vaapi_device "${LIVE444_DEVICE:-/dev/dri/renderD128}" \
        -f rawvideo -pixel_format yuv420p10le -video_size "${w}x$((2*h))" -framerate "$fps" "${color[@]}" -i pipe:0 \
        -filter_complex "[0:v]split[a][b];[a]crop=$w:$h:0:0,$upload[base];[b]crop=$w:$h:0:$h,$upload[aux]" \
        -map '[base]' -map '[aux]' -c:v av1_vaapi -bf 0 -g "$fps" -rc_mode CQP -global_quality 12 \
        "${color[@]}" -fps_mode passthrough -flush_packets 1 -f nut pipe:1
    ;;
receive)
    "${ff[@]}" -probesize 65536 -analyzeduration 1 -threads 4 -i pipe:0 \
        -filter_complex "[0:v:0]crop=$w:$h:0:0[a];[0:v:1]crop=$w:$h:0:0[b];[a][b]vstack=shortest=1[out]" \
        -map '[out]' -fps_mode passthrough -pix_fmt yuv420p10le -threads 1 -f rawvideo pipe:1 | \
        "$codec" unpack "$w" "$h"
    ;;
*) exit 2 ;;
esac
