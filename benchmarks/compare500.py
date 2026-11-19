#!/usr/bin/env python3
"""Paired static-binary comparison: warm-cache raw I/O and real ext4 payloads.

Compare the author's released format-500 5.01 against released 6.04 and MiniOS 6.04.

Use a private mount namespace as root. All images/stores are disposable regular
files. Never drops global caches, changes CPU governors or touches raw devices.
"""
import argparse
import concurrent.futures
import contextlib
import ctypes
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import statistics
import subprocess
import tempfile
import time

MIB = 1024 * 1024
VARIANTS = ('upstream500', 'upstream604', 'minios604')
DISABLE_AUTO_SNAPSHOTS = False
LIBC = ctypes.CDLL(None, use_errno=True)
LIBC.syncfs.argtypes = [ctypes.c_int]
LIBC.syncfs.restype = ctypes.c_int


def command(args, **kwargs):
    result = subprocess.run(list(map(str, args)), capture_output=True, **kwargs)
    if result.returncode:
        raise RuntimeError(f'{args!r}: exit {result.returncode}\n{result.stdout!r}\n{result.stderr!r}')
    return result


def digest(file):
    with Path(file).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def synchronize(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        if LIBC.syncfs(fd):
            raise OSError(ctypes.get_errno(), 'syncfs')
    finally:
        os.close(fd)


def process_args(pid):
    try:
        return (Path('/proc')/str(pid)/'cmdline').read_bytes()
    except (FileNotFoundError, ProcessLookupError):
        return b''


def alive(pid):
    try:
        return (Path('/proc')/str(pid)/'stat').read_text().split(') ', 1)[1][0] != 'Z'
    except (FileNotFoundError, ProcessLookupError):
        return False


def cpu_seconds(pid):
    parts = (Path('/proc')/str(pid)/'stat').read_text().split(') ', 1)[1].split()
    return (int(parts[11]) + int(parts[12])) / os.sysconf('SC_CLK_TCK')


def allocation(root):
    files = [f for f in root.glob('storage*') if f.is_file()]
    return dict(allocated_bytes=sum(f.stat().st_blocks * 512 for f in files),
                apparent_bytes=sum(f.stat().st_size for f in files), parts=len(files))


@contextlib.contextmanager
def mounted(binary, root, size_mib=512, split_mib=128):
    point = root/'fuse'
    point.mkdir(exist_ok=True)
    base = root/'storage'
    started = time.perf_counter()
    args = [binary, '-f', base, '-m', point, '-s', size_mib, '-p', split_mib]
    if DISABLE_AUTO_SNAPSHOTS and Path(binary).name in ('upstream604', 'minios604'):
        args.append('--no-auto-snapshots')
    command(args)
    for _ in range(500):
        if (point/'virtual.dat').exists():
            break
        time.sleep(.01)
    assert (point/'virtual.dat').exists(), 'No FUSE image'
    needle = str(base).encode() + b'\0'
    pids = [int(f.name) for f in Path('/proc').iterdir()
            if f.name.isdigit() and needle in process_args(f.name)]
    assert len(pids) == 1, pids
    state = dict(pid=pids[0], path=point/'virtual.dat', mount_seconds=time.perf_counter()-started)
    try:
        yield state
    finally:
        before = time.perf_counter()
        command(['umount', point])
        for _ in range(3000):
            if not alive(state['pid']):
                break
            time.sleep(.01)
        else:
            raise RuntimeError(f"Daemon {state['pid']} did not complete unmount")
        state['unmount_seconds'] = time.perf_counter()-before


def fio(executable, path, rw, bs, seconds=0, jobs=1, each_sync=False,
        end_sync=True, size_mib=512):
    args = [executable, '--name=paired', '--filename='+str(path), '--rw='+rw,
            '--bs='+bs, '--ioengine=psync', '--direct=1', '--size='+str(size_mib)+'M',
            '--numjobs='+str(jobs), '--group_reporting=1', '--output-format=json',
            '--randrepeat=1', '--randseed=500600', '--refill_buffers=1',
            '--end_fsync='+str(int(end_sync)), '--eta=never']
    if jobs > 1:
        args += ['--size='+str(size_mib//jobs)+'M', '--offset_increment='+str(size_mib//jobs)+'M']
    if seconds:
        args += ['--time_based=1', '--runtime='+str(seconds)]
    if each_sync:
        args += ['--fsync=1']
    data = json.loads(command(args).stdout)
    assert all(j['error'] == 0 for j in data['jobs']), data
    j = data['jobs'][0]
    direction = j['read'] if rw.endswith('read') else j['write']
    return dict(mib_s=direction['bw_bytes']/MIB, iops=direction['iops'],
                latency_us=direction['clat_ns']['mean']/1000,
                sync_us=j.get('sync', {}).get('lat_ns', {}).get('mean', 0)/1000,
                io_bytes=direction['io_bytes'], io_runtime_ms=direction['runtime'])


def micro(binary, parent, executable, seconds):
    output = {}
    def measure(live, cases):
        path, pid = live['path'], live['pid']
        for name, rw, bs, runtime, jobs, sync, end in cases:
            before_cpu = cpu_seconds(pid)
            started = time.perf_counter()
            value = fio(executable, path, rw, bs, runtime, jobs, sync, end)
            elapsed = time.perf_counter() - started
            value['wall_seconds'] = elapsed
            value['daemon_cpu_percent'] = 100 * (cpu_seconds(pid)-before_cpu)/elapsed
            output[name] = value
    with tempfile.TemporaryDirectory(prefix='dyn-compare-raw-', dir=parent) as tmp:
        root = Path(tmp)
        with mounted(binary, root) as live:
            measure(live, [
                ('first-write-512m', 'write', '128K', 0, 1, False, True),
                ('current-session-read-128k', 'read', '128K', seconds, 1, False, False),
                ('current-session-read-1m', 'read', '1M', seconds, 1, False, False)])
        output['first-lifecycle'] = {k: live[k] for k in ('mount_seconds', 'unmount_seconds')}
        # Format 600 can splice baseline-pinned data but not arbitrary working
        # blocks. Measure both states rather than accidentally hiding that cost.
        with mounted(binary, root) as live:
            measure(live, [
                ('remount-read-128k', 'read', '128K', seconds, 1, False, False),
                ('remount-read-1m', 'read', '1M', seconds, 1, False, False),
                ('first-overwrite-after-sync-512m', 'write', '1M', 0, 1, False, False),
                ('seq-overwrite-inplace-1m', 'write', '1M', seconds, 1, False, True),
                ('rand-read-4k-8', 'randread', '4K', seconds, 8, False, False),
                ('rand-write-4k-8', 'randwrite', '4K', seconds, 8, False, True),
                ('fsync-4k', 'randwrite', '4K', seconds, 1, True, True)])
            output['allocation'] = allocation(root)
        output['lifecycle'] = {k: live[k] for k in ('mount_seconds', 'unmount_seconds')}
    return output


@contextlib.contextmanager
def backing(parent, filesystem):
    with tempfile.TemporaryDirectory(prefix='dyn-compare-'+filesystem+'-', dir=parent) as tmp:
        root = Path(tmp)
        if filesystem == 'ext4':
            # Native host ext4 path; no extra loop layer in this row.
            yield root
        else:
            image, point = root/'backing.img', root/'backing'
            point.mkdir()
            with image.open('wb') as stream:
                stream.truncate(8 * 1024**3)
            command(['mkfs.fat', '-F', '32', image] if filesystem == 'vfat'
                    else ['mkfs.exfat', image])
            command(['mount', '-o', 'loop,noatime', image, point])
            try:
                yield point
            finally:
                command(['umount', point])
            command(['fsck.fat', '-n', image] if filesystem == 'vfat'
                    else ['fsck.exfat', '-n', image])


def prepare_source(root, mib=1024, files=1000):
    large = root/'large'
    with large.open('wb') as stream:
        for _ in range(mib):
            stream.write(os.urandom(MIB))
    small = root/'small'
    small.mkdir()
    for index in range(files):
        (small/f'{index:04d}').write_bytes(os.urandom(16384))
    return large, list(sorted(small.iterdir()))


def practical(binary, root, large, small):
    expected_large = digest(large)
    expected_small = {f.name: digest(f) for f in small}
    with tempfile.TemporaryDirectory(prefix='payload-', dir=root) as tmp:
        store = Path(tmp)
        inner = store/'ext4'
        inner.mkdir()
        with mounted(binary, store, 2048, 256) as live:
            start = time.perf_counter()
            command(['mke2fs', '-q', '-F', '-t', 'ext4', '-E',
                     'nodiscard,lazy_itable_init=0,lazy_journal_init=0', live['path']])
            mkfs_seconds = time.perf_counter()-start
            command(['mount', '-o', 'loop,noatime', live['path'], inner])
            try:
                synchronize(inner)
                start = time.perf_counter()
                command(['cp', '--reflink=never', large, inner/'large'])
                synchronize(inner)
                large_seconds = time.perf_counter()-start
                target = inner/'small'
                target.mkdir()
                synchronize(inner)
                start = time.perf_counter()
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                    list(pool.map(lambda f: shutil.copyfile(f, target/f.name), small))
                synchronize(inner)
                small_seconds = time.perf_counter()-start
                space = allocation(store)
            finally:
                start = time.perf_counter()
                command(['umount', inner])
                inner_unmount = time.perf_counter()-start
        first_unmount = live['unmount_seconds']
        with mounted(binary, store, 2048, 256) as live:
            command(['e2fsck', '-f', '-n', live['path']])
            command(['mount', '-o', 'loop,noatime', live['path'], inner])
            try:
                start = time.perf_counter()
                command(['dd', 'if='+str(inner/'large'), 'of=/dev/null', 'bs=1M',
                         'iflag=direct', 'status=none'])
                read_seconds = time.perf_counter()-start
                assert digest(inner/'large') == expected_large
                assert {f.name: digest(f) for f in (inner/'small').iterdir()} == expected_small
            finally:
                command(['umount', inner])
        return dict(large_seconds=large_seconds, large_mib_s=large.stat().st_size/MIB/large_seconds,
                    small_seconds=small_seconds, small_files_s=len(small)/small_seconds,
                    read_seconds=read_seconds, read_mib_s=large.stat().st_size/MIB/read_seconds,
                    mkfs_seconds=mkfs_seconds, inner_unmount_seconds=inner_unmount,
                    backend_unmount_seconds=first_unmount, **space, verified_sha256=True, e2fsck=True)


def save(path, data):
    temporary = path.with_suffix('.json.new')
    temporary.write_text(json.dumps(data, indent=2)+'\n')
    temporary.replace(path)


def summarize(data):
    result = {}
    for category in ('micro', 'practical'):
        result[category] = {}
        for fs, variants in data.get(category, {}).items():
            result[category][fs] = {}
            for variant, samples in variants.items():
                if not samples:
                    continue
                if category == 'practical':
                    metrics = {key: [s[key] for s in samples] for key in samples[0]
                               if isinstance(samples[0][key], (int, float)) and not isinstance(samples[0][key], bool)}
                else:
                    metrics = {case+'.'+key: [s[case][key] for s in samples]
                               for case in samples[0] for key in samples[0][case]}
                result[category][fs][variant] = {key: dict(median=statistics.median(values),
                    minimum=min(values), maximum=max(values), samples=values) for key, values in metrics.items()}
    return result


def main():
    def interrupted(signum, frame):
        raise KeyboardInterrupt(f"Interrupted by signal {signum}")
    signal.signal(signal.SIGTERM, interrupted)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--no-auto-snapshots', action='store_true', help='Disable 6.04 automatic snapshots in a supplemental workload')
    parser.add_argument('--binaries', type=Path, required=True)
    parser.add_argument('--fio', required=True)
    parser.add_argument('--workdir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--seconds', type=int, default=3)
    parser.add_argument('--large-mib', type=int, default=256)
    parser.add_argument('--filesystems', nargs='+', choices=('ext4','vfat','exfat'), default=['ext4','vfat','exfat'])
    parser.add_argument('--mode', choices=('micro','practical','both'), default='both')
    parser.add_argument('--variants', nargs='+', choices=VARIANTS, default=list(VARIANTS))
    args = parser.parse_args()
    global DISABLE_AUTO_SNAPSHOTS
    DISABLE_AUTO_SNAPSHOTS = args.no_auto_snapshots
    if os.geteuid() != 0:
        parser.error('Run as root in a private mount namespace')
    args.workdir.mkdir(parents=True, exist_ok=True)
    if command(['findmnt','-n','-o','FSTYPE','-T',args.workdir],text=True).stdout.strip() != 'ext4':
        parser.error('--workdir must reside on ext4 for the labelled host-ext4 case')
    binaries = {name: (args.binaries/name).resolve() for name in args.variants}
    data = dict(environment=dict(kernel=platform.release(), uname=platform.uname()._asdict(),
        cpus=os.cpu_count(), cpu=command(['lscpu'],text=True).stdout,
        fio=command([args.fio,'--version'],text=True).stdout.strip(),
        fs=command(['findmnt','-n','-o','SOURCE,FSTYPE,OPTIONS','-T',args.workdir],text=True).stdout,
        binary_sha256={name:digest(file) for name,file in binaries.items()},
        python=platform.python_version(), load_start=os.getloadavg()),
        settings=dict(rounds=args.rounds, runtime_seconds=args.seconds, direct_frontend=True,
        backing_cache='enabled; warm-cache tests, not physical USB or cold-disk performance',
        order='cyclic Latin-square rotation, same order per filesystem in each round',
        no_auto_snapshots=args.no_auto_snapshots,
        backing_filesystems=args.filesystems, large_mib=args.large_mib, small_files=1000, small_bytes=16384, workers=8),
        run_order=[],micro={},practical={})
    save(args.output,data)
    if args.mode in ('micro','both'):
        for fs, parent in [('ext4',args.workdir),('tmpfs',Path('/dev/shm'))]:
            data['micro'][fs] = {v:[] for v in binaries}
            for turn in range(args.rounds):
                variants=list(binaries);order=variants[turn%len(variants):]+variants[:turn%len(variants)]
                for variant in order:
                    print(f'BEGIN micro {fs} round={turn+1} {variant}',flush=True)
                    data['run_order'].append(['micro',fs,turn,variant])
                    data['micro'][fs][variant].append(micro(str(binaries[variant]),parent,args.fio,args.seconds))
                    data['summary']=summarize(data);save(args.output,data)
                    print(f'PASS micro {fs} round={turn+1} {variant}',flush=True)
    if args.mode in ('practical','both'):
        with tempfile.TemporaryDirectory(prefix='dyn-source-',dir='/dev/shm') as tmp:
            large,small=prepare_source(Path(tmp), mib=args.large_mib)
            data['source_sha256']=dict(large=digest(large),small={f.name:digest(f) for f in small})
            for fs in args.filesystems:
                data['practical'][fs] = {v:[] for v in binaries}
                for turn in range(args.rounds):
                    variants=list(binaries);order=variants[turn%len(variants):]+variants[:turn%len(variants)]
                    for variant in order:
                        print(f'BEGIN practical {fs} round={turn+1} {variant}',flush=True)
                        data['run_order'].append(['practical',fs,turn,variant])
                        with backing(args.workdir,fs) as root:
                            result=practical(str(binaries[variant]),root,large,small)
                        data['practical'][fs][variant].append(result)
                        data['summary']=summarize(data);save(args.output,data)
                        print(f'PASS practical {fs} round={turn+1} {variant}: '+json.dumps(result),flush=True)
    data['environment']['load_end']=os.getloadavg()
    data['complete']=True;data['summary']=summarize(data);save(args.output,data)


if __name__ == '__main__':
    main()
