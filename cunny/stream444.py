#!/usr/bin/env python3
"""Use a paired Sunshine desktop plus two synchronized AV1 tracks over SSH."""
import argparse
import contextlib
import os
from pathlib import Path
import signal
import sys
import subprocess as sp
import tempfile

ROOT = Path(__file__).resolve().parent


def stop(child):
    if child.poll() is not None:
        return
    with contextlib.suppress(ProcessLookupError):
        os.killpg(child.pid, signal.SIGTERM)
    try:
        child.wait(timeout=3)
    except sp.TimeoutExpired:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(child.pid, signal.SIGKILL)
        child.wait()


def pin_command():
    """Keep the receiver on performance cores of a hybrid Intel CPU.

    A receiver that migrates to slower cores can exceed the frame budget and
    build up a backlog. LIVE444_CPUS overrides the CPU list; empty disables it.
    """
    cpus = os.environ.get('LIVE444_CPUS')
    if cpus is None:
        try:
            cpus = Path('/sys/devices/cpu_core/cpus').read_text().strip()
        except OSError:
            cpus = ''
    if not cpus:
        return []
    command = ['taskset', '-c', cpus]
    try:
        usable = sp.run([*command, 'true'], stderr=sp.DEVNULL).returncode == 0
    except FileNotFoundError:
        usable = False
    if not usable:
        print(f'Live444: cannot pin the receiver to CPUs {cpus}', flush=True)
        return []
    print(f'Live444: receiver pinned to CPUs {cpus}', flush=True)
    return command


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host', help='SSH alias of the paired Sunshine host')
    parser.add_argument('computer', help='Moonlight computer name')
    parser.add_argument('app', nargs='?', default='Desktop')
    args = parser.parse_args()
    if args.host.startswith('-'):
        parser.error('invalid SSH host')
    with tempfile.TemporaryDirectory(dir=os.environ['XDG_RUNTIME_DIR']) as tmp, contextlib.ExitStack() as stack:
        shared = Path(tmp) / 'frame'
        shared.touch(mode=0o600)
        env = dict(os.environ, LIVE444_BIN=str(ROOT / 'live444'), MOONLIGHT_LIVE444_FILE=str(shared),
                   MOONLIGHT_FORCE_10BIT='1')
        client = sp.Popen([str(ROOT / 'moonlight-cunny'), 'stream', args.computer, args.app],
                          env=env, start_new_session=True)
        stack.callback(stop, client)
        try:
            return client.wait(timeout=2)
        except sp.TimeoutExpired:
            pass
        remote = sp.Popen(['ssh', '-T', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', args.host,
                           'bash ~/.local/lib/moonlight-cunny/capture444.sh'], stdout=sp.PIPE, start_new_session=True)
        stack.callback(stop, remote)
        native = ROOT / 'receive444'
        mode = os.environ.get('LIVE444_DECODER', 'vaapi')
        if native.is_file() and mode in ('vaapi', 'cpu'):
            command = [str(native), mode]
        else:
            command = ['bash', str(ROOT / 'live444.sh'), 'receive', '1920', '1080', '60']
        receiver = sp.Popen([*pin_command(), *command],
                            stdin=remote.stdout, stdout=sp.DEVNULL, env=env, start_new_session=True)
        remote.stdout.close()
        stack.callback(stop, receiver)
        while client.poll() is None:
            try:
                receiver.wait(timeout=0.2)
                break
            except sp.TimeoutExpired:
                continue
        if client.poll() is None:
            print('Live444: side channel ended; using Sunshine', flush=True)
            stop(remote)
        return client.wait()


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    raise SystemExit(main())
