"""Pack planar 10-bit 4:4:4 into two synchronized 4:2:0 tracks and reverse it.

python3 split444.py encode input.yuv output.mkv 1920 1080
python3 split444.py decode output.mkv reconstructed.yuv 1920 1080
Raw input/output: yuv444p10le, BT.709 limited. Requires little-endian Python and FFmpeg. Offline files only.
"""
import argparse
import json
import subprocess
import tempfile
from pathlib import Path

from array import array


def pack(frame, width, height):
    size = width * height
    base = frame[:size]
    aux = array('H')
    right = array('H')
    for start in (size, 2 * size):
        for i in range(start, start + size, 2 * width):
            base.extend(frame[i:i + width:2])
            right.extend(frame[i + 1:i + width:2])
            aux.extend(frame[i + width:i + 2 * width])
    aux.extend(right)
    return base, aux


def unpack(base, aux, width, height):
    size = width * height
    frame = array('H', [0]) * (3 * size)
    frame[:size] = base[:size]
    for row in range(height):
        i = size + row * 2 * width
        j = size + row * width // 2
        frame[i:i + width:2] = base[j:j + width // 2]
        frame[i + 1:i + width:2] = aux[j:j + width // 2]
        frame[i + width:i + 2 * width] = aux[row * width:(row + 1) * width]
    return frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=['encode', 'decode'])
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('width', type=int)
    parser.add_argument('height', type=int)
    parser.add_argument('--fps', type=int, default=60)
    parser.add_argument('--device', default='/dev/dri/renderD128')
    args = parser.parse_args()
    w, h = args.width, args.height
    # Block-align both tracks before VAAPI upload, then crop after decode.
    coded_w, coded_h = (w + 63) // 64 * 64, (h + 63) // 64 * 64
    upload = f'pad={coded_w}:{coded_h}:0:0,format=p010le,hwupload'
    if min(w, h, args.fps) <= 0 or w % 2 or h % 2:
        parser.error('positive even dimensions and positive fps required')
    ff = ['ffmpeg', '-nostdin', '-v', 'error', '-n']
    with tempfile.TemporaryDirectory() as tmp:
        tracks = [str(Path(tmp) / name) for name in ('base.raw', 'chroma.raw')]
        if args.mode == 'encode':
            count = 3 * w * h
            if not args.source.stat().st_size or args.source.stat().st_size % (2 * count):
                parser.error('empty or incomplete frame')
            with args.source.open('rb') as src, open(tracks[0], 'wb') as a, open(tracks[1], 'wb') as b:
                while data := src.read(2 * count):
                    base, aux = pack(array('H', data), w, h)
                    base.tofile(a)
                    aux.tofile(b)
            ff += ['-vaapi_device', args.device]
            for track in tracks:
                ff += ['-f', 'rawvideo', '-pix_fmt', 'yuv420p10le', '-s', f'{w}x{h}',
                       '-framerate', str(args.fps), '-colorspace', 'bt709', '-color_range', 'tv',
                       '-color_trc', 'bt709', '-color_primaries', 'bt709', '-i', track]
            ff += ['-map', '0:v', '-map', '1:v', '-filter:v:0', upload,
                   '-filter:v:1', upload, '-fps_mode', 'passthrough',
                   '-c:v', 'av1_vaapi', '-bf', '0', '-rc_mode', 'CQP', '-global_quality', '12', '-colorspace', 'bt709',
                   '-color_trc', 'bt709', '-color_primaries', 'bt709', '-color_range', 'tv',
                   '-f', 'matroska', str(args.output)]
            subprocess.run(ff, check=True)
            return
        probe = subprocess.check_output([
            'ffprobe', '-v', 'error', '-select_streams', 'v', '-show_entries',
            'stream=width,height,pix_fmt:packet=stream_index,pts_time', '-of', 'json', str(args.source)])
        info = json.loads(probe)
        if len(info['streams']) != 2 or any((v['width'], v['height'], v['pix_fmt']) !=
                (coded_w, coded_h, 'yuv420p10le') for v in info['streams']):
            parser.error('expected two matching 10-bit 4:2:0 tracks')
        pts = [[p.get('pts_time') for p in info['packets'] if p['stream_index'] == i] for i in (0, 1)]
        if not pts[0] or None in pts[0] or pts[0] != pts[1]:
            parser.error('track timestamps differ')
        for i, track in enumerate(tracks):
            subprocess.run(ff + ['-i', str(args.source), '-map', f'0:v:{i}',
                                 '-vf', f'crop={w}:{h}:0:0:exact=1,format=yuv420p10le',
                                 '-fps_mode', 'passthrough', '-c:v', 'rawvideo', '-threads:v', '1',
                                 '-pix_fmt', 'yuv420p10le', '-f', 'rawvideo', track], check=True)
        sizes = [Path(track).stat().st_size for track in tracks]
        expected = len(pts[0]) * 3 * w * h
        if sizes != [expected, expected]:
            parser.error(f'expected {expected} bytes per track, decoded {sizes}')
        with open(tracks[0], 'rb') as a, open(tracks[1], 'rb') as b, args.output.open('xb') as out:
            count = 3 * w * h // 2
            for _ in range(sizes[0] // (2 * count)):
                unpack(array('H', a.read(2 * count)), array('H', b.read(2 * count)), w, h).tofile(out)


if __name__ == '__main__':
    main()
