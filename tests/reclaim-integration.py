#!/usr/bin/env python3
"""Disposable FUSE tests for MiniOS additions; no root/loop devices required."""
import argparse
import concurrent.futures
import ctypes
import errno
import fcntl
import importlib.util
import json
import os
import random
from pathlib import Path
import signal
import struct
import subprocess
import tempfile
import time

SPEC = importlib.util.spec_from_file_location('upstream_tests', Path(__file__).with_name('integration.py'))
UPSTREAM = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(UPSTREAM)
REAL_RUN = subprocess.run

# The upstream fixture assumes root's umount. Use the FUSE owner's helper here.
def run(args, *pos, **kwargs):
    if args[0] == 'umount':
        args = ['fusermount3', '-u', *args[1:]]
    return REAL_RUN(args, *pos, **kwargs)

UPSTREAM.subprocess.run = run
MIB = 1024 * 1024
IOCTL = 0xc018df01
LIBC = ctypes.CDLL(None, use_errno=True)
LIBC.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_longlong, ctypes.c_longlong]
LIBC.fallocate.restype = ctypes.c_int


def punch(fd, start, size, mode=3):
    if LIBC.fallocate(fd, mode, start, size):
        code = ctypes.get_errno()
        raise OSError(code, os.strerror(code))


def reclaim(binary, path, compact=False, zeroes=False):
    args = [binary, '--compact' if compact else '--reclaim', str(path)]
    if zeroes:
        args.append('--scan-zeroes')
    result = REAL_RUN(args, check=True, capture_output=True, text=True)
    prefix = 'Reclaim complete; moved bytes: '
    return int(next(line[len(prefix):] for line in result.stdout.splitlines() if line.startswith(prefix)))


def allocation(base):
    parts = [p for p in base.parent.glob(base.name + '.*') if p.suffix[1:].isdigit()]
    return sum(p.stat().st_blocks * 512 for p in parts), sum(p.stat().st_size for p in parts)


def check_features(binary, peer, root):
    base, mount = root / 'features', root / 'features-mount'
    wanted = bytearray(8 * MIB)
    wanted[:4*MIB] = random.Random(600).randbytes(4*MIB)
    with UPSTREAM.mounted(binary, base, mount, split=8) as path:
        fd = os.open(path, os.O_RDWR)
        try:
            assert os.pwrite(fd, wanted[:4*MIB], 0) == 4*MIB
            os.fsync(fd)
            probe = bytearray(struct.pack('=QQII', len(wanted), 0, 0, 0))
            fcntl.ioctl(fd, IOCTL, probe, True)
            assert struct.unpack('=QQII', probe) == (len(wanted), 0, 0, 1)
            readonly = os.open(path, os.O_RDONLY)
            try:
                try:
                    fcntl.ioctl(readonly, IOCTL, probe, True)
                except OSError as error:
                    assert error.errno in (errno.EBADF, errno.EPERM)
                else:
                    raise AssertionError('read-only reclaim accepted')
            finally:
                os.close(readonly)
            try:
                punch(fd, 0, 4096, mode=0)
            except OSError as error:
                assert error.errno == errno.EOPNOTSUPP
            else:
                raise AssertionError('unsupported fallocate mode accepted')
            try:
                os.ftruncate(fd, 4096)
            except OSError as error:
                assert error.errno == errno.EOPNOTSUPP
            else:
                raise AssertionError('virtual size silently truncated')
            before = allocation(base)
            punch(fd, 17, 2*MIB+79)
            wanted[17:2*MIB+96] = bytes(2*MIB+79)
            assert os.pread(fd, len(wanted), 0) == wanted
            assert reclaim(binary, path) == 0
            after_trim = allocation(base)
            moved = reclaim(binary, path, compact=True)
            after_compact = allocation(base)
            assert moved > 0 and after_compact[1] < after_trim[1]
            assert os.pread(fd, len(wanted), 0) == wanted
            # Mapped zero payload is only scanned on an explicit request.
            assert os.pwrite(fd, bytes(4096), 3*MIB) == 4096
            wanted[3*MIB:3*MIB+4096] = bytes(4096)
            os.fsync(fd)
            assert reclaim(binary, path, zeroes=True) == 0
            print('PASS: FUSE discard/ioctl/access checks, explicit compaction and zero scan', flush=True)
            metrics = dict(before=before, after_trim=after_trim, after_compact=after_compact, moved_bytes=moved)
        finally:
            os.close(fd)
    with UPSTREAM.mounted(peer, base, mount, split=8) as path:
        assert path.read_bytes() == wanted
        fd = os.open(path, os.O_RDWR)
        os.pwrite(fd, b'peer', 5*MIB)
        os.fsync(fd)
        os.close(fd)
        wanted[5*MIB:5*MIB+4] = b'peer'
    with UPSTREAM.mounted(binary, base, mount, split=8) as path:
        assert path.read_bytes() == wanted
    print('PASS: reclaimed image remains writable by unmodified upstream and back', flush=True)
    return metrics


def snapshot_control(mount, command):
    with (mount / 'snapshot').open('wb', buffering=0) as control:
        assert control.write(command.encode()) == len(command.encode())


def snapshot_id(mount, name):
    history = json.loads((mount / 'snapshots.json').read_text())
    return next(item['id'] for item in history['snapshots']
                if item['name'] == name and not item['deleted'])


def check_snapshots(binary, peer, root):
    base, mount = root/'snapshots', root/'snapshots-mount'
    original = random.Random(601).randbytes(4*MIB) + bytes(4*MIB)
    with UPSTREAM.mounted(peer, base, mount) as path:
        fd = os.open(path, os.O_RDWR)
        os.pwrite(fd, original, 0)
        os.fsync(fd)
        os.close(fd)
        snapshot_control(mount, 'create keep-this')
    for crash in (False, True):
        current = bytearray(original)
        with UPSTREAM.mounted(binary, base, mount, stop_signal=signal.SIGKILL if crash else None) as path:
            fd = os.open(path, os.O_RDWR)
            punch(fd, 31, 3*MIB)
            os.close(fd)
            current[31:3*MIB+31] = bytes(3*MIB)
            reclaim(binary, path, compact=True)
            assert path.read_bytes() == current
            identity = snapshot_id(mount, 'keep-this')
            saved = mount/'snapshots'/(identity + '.dat')
            assert saved.read_bytes() == original
            assert (mount/'stats').exists()
        with UPSTREAM.mounted(peer, base, mount) as path:
            assert path.read_bytes() == current
            identity = snapshot_id(mount, 'keep-this')
            saved = mount/'snapshots'/(identity + '.dat')
            assert saved.read_bytes() == original
    # Restoring a snapshot is now an explicit start-from-name operation,
    # not the old format-600 rollback flag protocol.
    with UPSTREAM.mounted(binary, base, mount, mount_options='restore=keep-this') as path:
        assert path.read_bytes() == original
        assert snapshot_id(mount, 'keep-this')
    print('PASS: saved 6.04 snapshots survive discard, compaction, crash and unmodified upstream remount', flush=True)


def check_parallel(binary, root):
    base, mount = root/'parallel', root/'parallel-mount'
    with UPSTREAM.mounted(binary, base, mount, size=16, split=4) as path:
        fd = os.open(path, os.O_RDWR)
        os.pwrite(fd, b'T'*(4*MIB), 0); os.fsync(fd)
        def worker(index):
            local = os.open(path, os.O_RDWR)
            payload = bytes([index+1])*4096
            for turn in range(96):
                offset=(8+index)*MIB+turn*4096
                assert os.pwrite(local,payload,offset)==4096
                assert os.pread(local,4096,offset)==payload
                if turn%16==0:
                    os.fsync(local)
            os.close(local)
        with concurrent.futures.ThreadPoolExecutor(max_workers=5) as pool:
            writers = [pool.submit(worker,i) for i in range(4)]
            for start in range(0,4*MIB,2*4096):
                punch(fd,start,4096)
            compact = pool.submit(reclaim,binary,path,True)
            for future in writers:
                future.result(timeout=60)
            compact.result(timeout=60)
        for i in range(4):
            assert os.pread(fd,96*4096,(8+i)*MIB)==bytes([i+1])*(96*4096)
        os.close(fd)
    print('PASS: four writers plus fsync/discard/compaction without changing disjoint data', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary')
    parser.add_argument('--peer', required=True, help='Unmodified format-600 upstream binary')
    parser.add_argument('--directory', help='Filesystem for disposable stores')
    parser.add_argument('--output', help='Optional JSON space measurements')
    args = parser.parse_args()
    binary, peer = str(Path(args.binary).resolve()), str(Path(args.peer).resolve())
    with tempfile.TemporaryDirectory(prefix='dynfilefs-minios600-', dir=args.directory) as folder:
        root = Path(folder)
        metrics = check_features(binary,peer,root)
        check_snapshots(binary,peer,root)
        check_parallel(binary,root)
    if args.output:
        Path(args.output).write_text(json.dumps(metrics,indent=2)+'\n')
