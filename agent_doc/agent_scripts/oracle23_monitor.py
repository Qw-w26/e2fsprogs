#!/usr/bin/env python3
"""Measure changes using real FUSE operations, with labels only in the driver."""
import argparse
import csv
import os
from pathlib import Path
import random
import re
import subprocess
import time

from oracle2 import run


def read_stats(mount):
    values = os.getxattr(mount, 'user.e2fs_agent.monitor').decode().split(',')
    return dict(zip(('detections', 'invocations', 'switches', 'operations'),
                    map(int, values)))


def replay(root, output, config, phases, enabled, iterations, calibration=False,
           seed=23):
    output.mkdir()
    image = output / 'disk.img'
    mount = output / 'mnt'
    mount.mkdir()
    run('truncate', '-s', '256M', image)
    run(root / 'build/misc/mke2fs', '-q', '-F', '-o', 'Linux', '-t', 'ext4',
        '-b', '4096', image)
    device = run('losetup', '--find', '--show', '--direct-io=on', image).strip()
    env = os.environ.copy()
    env.pop('E2FS_AGENT_CONFIG', None)
    env.pop('E2FS_AGENT_PROMPT', None)
    env.pop('E2FS_AGENT_CALIBRATION_TRACE', None)
    if calibration:
        env['E2FS_AGENT_CALIBRATION_TRACE'] = '1'
    if enabled:
        env['E2FS_AGENT_CONFIG'] = str(config)
    logfile = output / 'mount.log'
    rows = []
    daemon = None
    try:
        with logfile.open('w') as log:
            daemon = subprocess.Popen([root / 'build/fuse4fs/fuse4fs', '-f',
                                       device, mount], stdout=log, stderr=log, env=env)
        deadline = time.monotonic() + 75
        while time.monotonic() < deadline:
            if daemon.poll() is not None:
                raise RuntimeError('mount failed')
            log = logfile.read_text()
            if enabled and 'policy unavailable' in log:
                raise RuntimeError('initial policy failed')
            if os.path.ismount(mount) and (not enabled or 'policy loaded' in log):
                mount.stat()
                break
            time.sleep(.05)
        else:
            raise RuntimeError('mount timeout')
        rng = random.Random(seed)
        start = time.monotonic()
        for phase, kind in enumerate(phases):
            before = read_stats(mount)
            total_bytes = io_ns = 0
            count = iterations
            if output.name.startswith('pulse-') and phase == 1:
                count = 8
            if not calibration and output.name.startswith('sudden-') and phase == 2:
                count *= 5
            for i in range(count):
                # Small variation preserves the dominant write size.
                size = 4096 if kind == 'small' else 8192 if kind == 'variation' and rng.random() < .1 else 4096 if kind == 'variation' else 65536
                data = bytes([i % 251]) * size
                path = mount / ('f%d' % (i % 8))
                tick = time.monotonic_ns()
                with path.open('wb', buffering=0) as f:
                    f.write(data)
                    if kind == 'large':
                        f.write(data)
                    os.fsync(f.fileno())
                expected = data * (2 if kind == 'large' else 1)
                with path.open('rb', buffering=0) as f:
                    if f.read() != expected:
                        raise RuntimeError('readback mismatch')
                path.unlink()
                io_ns += time.monotonic_ns() - tick
                total_bytes += len(expected) * 2
                # Pace only the driver so the real-time cooldown can expire.
                time.sleep(.005)
                if (i + 1) % 200 == 0 or i + 1 == count:
                    now = read_stats(mount)
                    rows.append(dict(phase=phase, workload=kind, iteration=i+1,
                                     seconds=time.monotonic()-start,
                                     phase_begin_ops=before['operations'],
                                     bytes=total_bytes, io_ns=io_ns, **now))
            print(output.name, phase, kind, read_stats(mount), flush=True)
        with (output / 'phases.csv').open('w') as file:
            writer = csv.DictWriter(file, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
    finally:
        if os.path.ismount(mount):
            run('umount', mount)
        if daemon is not None:
            daemon.wait(timeout=90)
        run('losetup', '-d', device)
    with (output / 'fsck.log').open('w') as file:
        subprocess.run([root / 'build/e2fsck/e2fsck', '-fn', image],
                       stdout=file, stderr=subprocess.STDOUT, check=True)
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('output', type=Path)
    parser.add_argument('--config', required=True, type=Path)
    parser.add_argument('--iterations', type=int, default=1200)
    parser.add_argument('--cases', nargs='+', default=['fixed', 'minor', 'sudden', 'repeated'])
    parser.add_argument('--calibration', action='store_true')
    parser.add_argument('--seed', type=int, default=23)
    args = parser.parse_args()
    root = Path.cwd()
    output = args.output.resolve()
    output.mkdir()
    phases = {'fixed': ['small', 'small'], 'minor': ['small', 'variation'],
              'sudden': ['small', 'large', 'large'],
              'repeated': ['small', 'large', 'small', 'large'],
              'pulse': ['small', 'large', 'small']}
    for name in args.cases:
        for enabled in ((True,) if args.calibration else (True, False)):
            target = output / (name + ('-on' if enabled else '-off'))
            replay(root, target, args.config.resolve(), phases[name], enabled,
                   args.iterations, args.calibration, args.seed)
    if not args.calibration:
        summarize(output, args.cases)


def summarize(output, cases):
    results = []
    for name in cases:
        with (output / (name + '-on') / 'phases.csv').open() as file:
            on = {int(row['phase']): row for row in csv.DictReader(file)}
        with (output / (name + '-off') / 'phases.csv').open() as file:
            off = {int(row['phase']): row for row in csv.DictReader(file)}
        log = (output / (name + '-on') / 'mount.log').read_text()
        detections = list(map(int, re.findall(r'allocation_agent_detection ops=(\d+)', log)))
        for phase, row in on.items():
            begin, end = int(row['phase_begin_ops']), int(row['operations'])
            hits = [op for op in detections if begin < op <= end]
            expected = (name == 'sudden' and phase == 1) or (name == 'repeated' and phase > 0)
            previous = on.get(phase - 1, {})
            results.append(dict(case=name, phase=phase, workload=row['workload'],
                                expected=int(expected), detections=len(hits),
                                delay_ops=hits[0]-begin if hits and expected else '',
                                invocations=int(row['invocations'])-int(previous.get('invocations', 0)),
                                switches=int(row['switches'])-int(previous.get('switches', 0)),
                                on_mib_s=int(row['bytes'])/int(row['io_ns'])*1e9/1048576,
                                off_mib_s=int(off[phase]['bytes'])/int(off[phase]['io_ns'])*1e9/1048576))
    with (output / 'summary.csv').open('w') as file:
        writer = csv.DictWriter(file, fieldnames=list(results[0]))
        writer.writeheader()
        writer.writerows(results)


if __name__ == '__main__':
    main()
