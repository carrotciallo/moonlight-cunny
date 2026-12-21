#!/usr/bin/env python3
"""Repeatable baselines for the 4:4:4 receiver, the shader chain and real sessions.

  bench.py replay  -o a.json              paced encoded input -> mailbox latency, plus fidelity
  bench.py render  -o b.json              offline GPU cost of model and sharpening combinations
  bench.py session HOST COMPUTER -o c.json    real streams: 4:2:0/4:4:4 with LSFG off/on
  bench.py compare old.json new.json      print medians side by side

replay and render need no host. session opens fullscreen streams, so run it on an
otherwise idle client and host. Latency excludes host capture and encoding, network,
GPU upload and display. A/V skew and input-to-photon latency are not measured.
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import statistics
import subprocess as sp
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parent
DEPLOYED = Path.home() / '.local/lib/moonlight-cunny'
CACHE = Path.home() / '.cache/moonlight-cunny/bench'
W, H, FPS = 1920, 1080, 60
# Motion, saturated text-like edges and a 10-bit ramp, with full-resolution chroma.
SCENE = (f'testsrc2=s={W}x{H}:r={FPS},format=gbrp10le,'
         f"geq=r='if(gt(Y,900),X*1023/W,r(X,Y))':g='if(gt(Y,900),X*1023/W,g(X,Y))':b='if(gt(Y,900),X*1023/W,b(X,Y))',"
         'scale=out_color_matrix=bt709:out_range=tv,format=yuv444p10le')
FF = ['ffmpeg', '-nostdin', '-hide_banner', '-v', 'error']
SLOT = 1 << 63


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def percentile(values, q):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(q * len(ordered)))]


def fixture(frames, live444):
    """Encode once and keep it: a new driver or encoder would change the input."""
    CACHE.mkdir(parents=True, exist_ok=True)
    key = hashlib.sha256(SCENE.encode()).hexdigest()[:8]
    path = CACHE / f'replay-{key}-{frames}.nut'
    if path.exists():
        return path
    print(f'Encoding fixture {path}', flush=True)
    partial = path.with_suffix('.partial')
    with partial.open('wb') as out:
        source = sp.Popen([*FF, '-f', 'lavfi', '-i', SCENE, '-frames:v', str(frames), '-f', 'rawvideo', 'pipe:1'],
                          stdout=sp.PIPE)
        sender = sp.run(['bash', str(ROOT / 'live444.sh'), 'send', str(W), str(H), str(FPS)],
                        stdin=source.stdout, stdout=out, env=dict(os.environ, LIVE444_BIN=str(live444)))
        source.stdout.close()
        if source.wait() or sender.returncode:
            sys.exit('fixture encoding failed')
    partial.rename(path)
    return path


def frame_chunks(path, frames):
    """Split the NUT file so each chunk completes exactly one base/auxiliary pair."""
    probe = json.loads(sp.check_output(['ffprobe', '-v', 'error', '-show_entries',
                                        'packet=stream_index,pts,pos', '-of', 'json', str(path)]))
    packets = sorted(probe['packets'], key=lambda p: int(p['pos']))
    pairs = list(zip(packets[::2], packets[1::2]))
    if len(packets) != 2 * frames or any(a['pts'] != b['pts'] or a['stream_index'] == b['stream_index']
                                         for a, b in pairs):
        sys.exit(f'unexpected packet layout in {path}')
    data = path.read_bytes()
    cuts = [0, *(int(a['pos']) for a, _ in pairs[1:]), len(data)]
    return [data[a:b] for a, b in zip(cuts, cuts[1:])]


def replay_once(command, chunks):
    sent = []

    def feed(pipe, start):
        try:
            for i, chunk in enumerate(chunks):
                time.sleep(max(0.0, start + i / FPS - time.monotonic()))
                sent.append(time.monotonic())
                pipe.write(chunk)
            pipe.close()
        except BrokenPipeError:
            pass  # The receiver's exit status reports the failure.

    published = []
    with tempfile.NamedTemporaryFile(dir=os.environ['XDG_RUNTIME_DIR']) as mailbox:
        child = sp.Popen(command, stdin=sp.PIPE, bufsize=0, stderr=sp.PIPE,
                         env=dict(os.environ, MOONLIGHT_LIVE444_FILE=mailbox.name))
        feeder = threading.Thread(target=feed, args=(child.stdin, time.monotonic() + 0.5))
        feeder.start()
        last = 0
        while len(published) < len(chunks):
            raw = os.pread(mailbox.fileno(), 8, 0)
            header = int.from_bytes(raw, 'little')
            if header != last:
                # Slots strictly alternate, so an unchanged slot means a missed publication.
                if last and not (header ^ last) & SLOT:
                    child.kill()
                    sys.exit('poller missed a publication; rerun on an idle machine')
                published.append(time.monotonic())
                last = header
            elif child.poll() is not None:
                break
            else:
                time.sleep(0.0001)
        feeder.join()
        errors = child.communicate()[1].decode()
    if child.returncode or len(published) != len(chunks):
        sys.exit(f'receiver exit {child.returncode}, {len(published)}/{len(chunks)} frames\n{errors}')
    return [1000 * (b - a) for a, b in zip(sent, published)]


def fidelity(receiver, decoder, path, frames):
    """Hash the reconstructed sequence and compare it with the uncompressed scene."""
    child = sp.Popen([str(receiver), decoder], stdin=path.open('rb'), stdout=sp.PIPE, stderr=sp.DEVNULL,
                     env={k: v for k, v in os.environ.items() if k != 'MOONLIGHT_LIVE444_FILE'})
    psnr = sp.Popen(['ffmpeg', '-nostdin', '-hide_banner', '-v', 'info', '-f', 'rawvideo', '-pix_fmt', 'yuv444p10le',
                     '-video_size', f'{W}x{H}', '-framerate', str(FPS), '-colorspace', 'bt709', '-color_range', 'tv',
                     '-i', 'pipe:0', '-f', 'lavfi', '-i', SCENE,
                     # Pair by frame number; differing time bases otherwise slip by one frame.
                     '-lavfi', '[0:v]settb=1/1000,setpts=N[a];[1:v]settb=1/1000,setpts=N[b];[a][b]psnr=shortest=1',
                     '-fps_mode', 'passthrough', '-frames:v', str(frames), '-f', 'null', '-'],
                    stdin=sp.PIPE, stderr=sp.PIPE, text=False)
    digest, size = hashlib.sha256(), 0
    while block := child.stdout.read(6 * W * H):
        digest.update(block)
        size += len(block)
        psnr.stdin.write(block)
    report = psnr.communicate()[1].decode()
    found = re.search(r'PSNR y:(\S+) u:(\S+) v:(\S+)', report)
    if child.wait() or size != 6 * W * H * frames or not found:
        sys.exit(f'fidelity pass failed: exit {child.returncode}, {size} bytes\n{report[-500:]}')
    return {'sequence_sha256': digest.hexdigest(), **{f'psnr_{p}': float(v) for p, v in zip('yuv', found.groups())}}


def replay(args):
    receiver, live444 = args.bin_dir / 'receive444', args.bin_dir / 'live444'
    path = fixture(args.frames, live444)
    chunks = frame_chunks(path, args.frames)
    # Hybrid CPUs and custom schedulers can move a whole run into a slower mode.
    pin = ['taskset', '-c', args.cpus] if args.cpus else []
    runs = []
    for i in range(args.runs):
        # The first half second covers decoder start-up and clock ramping.
        ms = replay_once([*pin, str(receiver), args.decoder], chunks)[FPS // 2:]
        runs.append({'median_ms': statistics.median(ms), 'p95_ms': percentile(ms, .95),
                     'p99_ms': percentile(ms, .99), 'max_ms': max(ms),
                     'late': sum(v > 1000 / FPS for v in ms)})
        print(f'run {i+1}: ' + ', '.join(f'{k} {v:.2f}' for k, v in runs[-1].items()), flush=True)
    medians = [run['median_ms'] for run in runs]
    if max(medians) > 1.25 * min(medians):
        print(f'UNSTABLE: run medians span {min(medians):.2f}..{max(medians):.2f} ms', flush=True)
    return {'input': {'fixture_sha256': sha256(path), 'frames': args.frames, 'decoder': args.decoder, 'cpus': args.cpus},
            'receiver_sha256': sha256(receiver),
            'cases': {args.decoder: {'runs': runs, **fidelity(receiver, args.decoder, path, args.frames)}}}


def shader_chain(model, sharpness):
    shaders = ROOT / 'shaders'
    text = (shaders / f'CuNNy-{model}-NVL.glsl').read_text() if model != 'off' else ''
    if sharpness:
        sharpen, count = re.subn(r'(//!MAXIMUM 1\.0\n)\S+', rf'\g<1>{sharpness/100}',
                                 (shaders / 'sharpen.glsl').read_text())
        if count != 1:
            sys.exit('sharpen.glsl: strength parameter not found')
        text += '\n' + sharpen
    return text


def render(args):
    cases = {}
    with tempfile.TemporaryDirectory() as tmp:
        still, shader = Path(tmp) / 'still.png', Path(tmp) / 'chain.glsl'
        sp.run([*FF, '-f', 'lavfi', '-i', SCENE, '-frames:v', '1', '-pix_fmt', 'rgb48be', str(still)], check=True)
        chains = {f'{model}+sharpen{s}': shader_chain(model, s) for model in ('off', '4x32', '8x32') for s in (0, 50)}

        def run(name, frames, tail, sink):
            shader.write_text(chains[name])
            custom = f':custom_shader_path={shader}' if chains[name] else ''
            # One upload, then every loop iteration renders the same GPU frame.
            graph = (f'format=rgba64le,hwupload,loop=loop=-1:size=1,libplacebo=w={2*W}:h={2*H}:format=rgba64le'
                     f':upscaler=ewa_lanczos4sharpest:downscaler=mitchell:shader_cache={tmp}/cache-{custom}{tail}')
            start = time.monotonic()
            result = sp.run([*FF, '-init_hw_device', f'vulkan=vk:{args.gpu}', '-filter_hw_device', 'vk', '-i', str(still),
                             '-vf', graph, '-frames:v', str(frames), *sink], check=True, stdout=sp.PIPE)
            return time.monotonic() - start, result.stdout

        for name in chains:
            _, image = run(name, 1, ',hwdownload,format=rgba64le', ['-f', 'rawvideo', 'pipe:1'])
            cases[name] = {'output_sha256': hashlib.sha256(image).hexdigest(), 'runs': []}
        # Interleave the cases so clock or thermal drift does not favour one of them.
        for _ in range(args.runs):
            for name in chains:
                # The difference between two lengths cancels device and shader start-up.
                short, long = run(name, 20, '', ['-f', 'null', '-'])[0], run(name, 20 + args.frames, '', ['-f', 'null', '-'])[0]
                cases[name]['runs'].append({'ms_per_frame': 1000 * (long - short) / args.frames})
    for name, case in cases.items():
        print(name, ' '.join(f"{r['ms_per_frame']:.3f}" for r in case['runs']), 'ms/frame', flush=True)
    return {'input': {'scene': SCENE, 'frames': args.frames, 'gpu': args.gpu}, 'cases': cases}


def ssh(host, command):
    return sp.check_output(['ssh', '-T', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', host, command],
                           text=True, timeout=20)


def host_energy(host):
    """Package energy in joules and host uptime in seconds, from Linux RAPL."""
    joules, uptime = ssh(host, 'sudo -n cat /sys/class/powercap/intel-rapl:0/energy_uj; cut -d" " -f1 /proc/uptime').split()
    return int(joules) / 1e6, float(uptime)


STATS = {
    'received_fps': r'Incoming frame rate from network: ([\d.]+)',
    'rendered_fps': r'Rendering frame rate: ([\d.]+)',
    'host_latency_ms': r'Host processing latency min/max/average: [\d.]+/[\d.]+/([\d.]+)',
    'network_drop_pct': r'dropped by your network connection: ([\d.]+)',
    'jitter_drop_pct': r'dropped due to network jitter: ([\d.]+)',
    'decode_ms': r'Average decoding time: ([\d.]+)',
    'queue_ms': r'Average frame queue delay: ([\d.]+)',
    'render_ms': r'Average rendering time \(including monitor V-sync latency\): ([\d.]+)',
}


class SessionFailed(Exception):
    pass


def session_once(args, chroma, lsfg):
    env = dict(os.environ, MOONLIGHT_LSFG=str(lsfg), MOONLIGHT_FORCE_10BIT='1')
    command = ([str(DEPLOYED / 'stream444.py'), args.host, args.computer, args.app] if chroma == '444' else
               [str(DEPLOYED / 'moonlight-cunny'), 'stream', args.computer, args.app])
    with tempfile.TemporaryFile('w+') as output:
        child = sp.Popen(command, env=env, stdin=sp.DEVNULL, stdout=output, stderr=output)

        def exited():
            output.seek(0)
            errors = [line.strip()[:200] for line in output if re.search('error|fail', line, re.I)]
            return SessionFailed('\n  '.join([f'client exited early with {child.returncode}', *errors[:5]]))

        try:
            child.wait(timeout=8)
            raise exited()
        except sp.TimeoutExpired:
            pass
        first = host_energy(args.host)
        try:
            child.wait(timeout=args.seconds)
            raise exited()
        except sp.TimeoutExpired:
            last = host_energy(args.host)
        finally:
            if child.poll() is None:
                child.send_signal(signal.SIGTERM)
                child.wait(timeout=20)
        output.seek(0)
        console = output.read()
    log_path = re.search(r'Redirecting log output to (\S+)', console)
    log = console + (Path(log_path[1]).read_text(errors='replace') if log_path else '')
    totals = log.rpartition('Global video stats')[2]
    result = {key: float(m[1]) for key, pattern in STATS.items() if (m := re.search(pattern, totals))}
    if 'render_ms' not in result:
        raise SessionFailed(f'no global video statistics in {log_path and log_path[1]}')
    if last[0] > first[0]:  # The RAPL counter wraps; drop that sample.
        result['host_watts'] = (last[0] - first[0]) / (last[1] - first[1])
    if chroma == '444':
        rates = re.findall(r'Live444: \d+ frames, ([\d.]+) fps', log)
        result['side_fps'] = float(rates[-1]) if rates else 0.0
        result['side_starts'] = log.count('using reconstructed 10-bit 4:4:4')
        result['side_fallbacks'] = log.count('stale, reverting to Sunshine')
    pipeline = re.findall(r'Loaded libplacebo shader: \S*/(\S+)|(Sharpening strength: \d+%)', log)
    # Codec probing loads the chain several times.
    # Fullscreen settles last; earlier sizes belong to the initial window.
    size = re.findall(r'Vulkan output: (\d+x\d+)', log)[-1:]
    return result, [*size, *dict.fromkeys(a or b for a, b in pipeline)]


def session(args):
    cases = {f'{chroma}+lsfg{lsfg}': {'runs': []} for chroma in args.chroma for lsfg in args.lsfg}
    for _ in range(args.runs):
        for name, case in cases.items():
            chroma, lsfg = name.split('+lsfg')
            try:
                result, case['pipeline'] = session_once(args, chroma, lsfg)
            except SessionFailed as failure:
                print(f'{name} FAILED: {failure}', flush=True)
                continue
            case['runs'].append(result)
            print(name, json.dumps(result), case['pipeline'], flush=True)
            time.sleep(3)  # Let Sunshine finish its disconnect hooks.
    cases = {name: case for name, case in cases.items() if case['runs']}
    if not cases:
        sys.exit('no session completed')
    return {'input': {'seconds': args.seconds, 'app': args.app}, 'cases': cases}


def compare(args):
    old, new = (json.loads(p.read_text()) for p in (args.old, args.new))
    if (old['kind'], old['input']) != (new['kind'], new['input']):
        sys.exit(f"not comparable:\n{old['kind']} {old['input']}\n{new['kind']} {new['input']}")
    for name in old['cases'].keys() & new['cases'].keys():
        print(name)
        a, b = old['cases'][name], new['cases'][name]
        for key in a['runs'][0]:
            left, right = ([run[key] for run in case['runs'] if key in run] for case in (a, b))
            if left and right:
                print(f'  {key:18} {statistics.median(left):9.3f} -> {statistics.median(right):9.3f}'
                      f'   range {min(left):.3f}..{max(left):.3f} -> {min(right):.3f}..{max(right):.3f}')
        for key in a.keys() - {'runs'}:
            print(f'  {key:18} ' + ('unchanged' if a[key] == b.get(key) else f'{a[key]} -> {b.get(key)}'))


def positive(text):
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError('must be positive')
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    modes = parser.add_subparsers(dest='kind', required=True)
    p = modes.add_parser('replay')
    p.add_argument('--frames', type=positive, default=300)
    p.add_argument('--decoder', choices=['vaapi', 'cpu'], default='vaapi')
    p.add_argument('--bin-dir', type=Path, default=DEPLOYED, help='directory with receive444 and live444')
    p.add_argument('--cpus', help='pin the receiver, for example 0-15')
    p.set_defaults(run=replay, runs=5)
    p = modes.add_parser('render')
    p.add_argument('--frames', type=positive, default=120)
    p.add_argument('--gpu', default='0', help='FFmpeg Vulkan device index or name')
    p.set_defaults(run=render, runs=3)
    p = modes.add_parser('session')
    p.add_argument('host', help='SSH alias of the paired Sunshine host')
    p.add_argument('computer', help='Moonlight computer name')
    p.add_argument('app', nargs='?', default='Desktop')
    p.add_argument('--seconds', type=positive, default=20)
    p.add_argument('--chroma', nargs='+', choices=['420', '444'], default=['420', '444'])
    p.add_argument('--lsfg', nargs='+', type=int, choices=[0, 1], default=[0, 1])
    p.set_defaults(run=session, runs=1)
    for p in modes.choices.values():
        p.add_argument('--runs', type=positive, default=argparse.SUPPRESS)
        p.add_argument('-o', '--output', type=Path, required=True)
    p = modes.add_parser('compare')
    p.add_argument('old', type=Path)
    p.add_argument('new', type=Path)
    args = parser.parse_args()
    if args.kind == 'compare':
        return compare(args)
    if args.kind == 'session' and args.host.startswith('-'):
        parser.error('invalid SSH host')
    result = args.run(args)
    commit = sp.run(['git', '-C', str(ROOT), 'describe', '--always', '--dirty'], capture_output=True, text=True).stdout.strip()
    sched = Path('/sys/kernel/sched_ext/root/ops')
    args.output.write_text(json.dumps({'kind': args.kind, 'commit': commit, 'kernel': os.uname().release,
                                       'sched_ext': sched.read_text().strip() if sched.exists() else None,
                                       'date': datetime.datetime.now().astimezone().isoformat(timespec='seconds'),
                                       **result}, indent=1) + '\n')


if __name__ == '__main__':
    main()
