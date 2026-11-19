#!/usr/bin/env python3
"""Format-400 upgrade with real legacy FUSE, ext4 tools and upstream format-600 peer."""
import argparse
import contextlib
import hashlib
import os
from pathlib import Path
import random
import signal
import subprocess
import tempfile
import time


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, capture_output=True, **kwargs)


@contextlib.contextmanager
def attached(binary, base, mount, *options):
    mount.mkdir(exist_ok=True)
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen([str(binary), '-d', '-f', str(base), '-m', str(mount),
                                    *map(str, options)], stdout=log, stderr=log)
        path = mount / 'virtual.dat'
        try:
            for _ in range(500):
                if path.exists() or process.poll() is not None:
                    break
                time.sleep(.01)
            if process.poll() is not None or not path.exists():
                log.seek(0)
                raise AssertionError(log.read().decode(errors='replace'))
            yield path
        finally:
            if os.path.ismount(mount):
                run('fusermount3', '-u', mount)
            if process.poll() is None:
                try:
                    process.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    raise
            assert process.returncode == 0, process.returncode


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fingerprints(base):
    return {p.name: digest(p) for p in sorted(base.parent.glob(base.name + '*')) if p.is_file()}


def inspect(binary, base):
    text = run(binary, '--info', '-f', base).stdout.decode()
    return {key: int(value) if value.isdecimal() else value for key, value in (line.split(':', 1) for line in text.splitlines())}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('binary', type=Path)
    parser.add_argument('--legacy', type=Path, required=True)
    parser.add_argument('--peer', type=Path, required=True)
    args = parser.parse_args()
    binary, legacy, peer = (p.resolve() for p in (args.binary, args.legacy, args.peer))
    with tempfile.TemporaryDirectory(prefix='dynfilefs-upgrade-real-') as tmp:
        root = Path(tmp)
        base, mount = root/'changes.dat', root/'fuse'
        payload = root/'payload'
        payload.write_bytes(random.Random(400600).randbytes(512*1024))
        with attached(legacy, base, mount, '-s', '32', '-p', '3') as image:
            run('/usr/sbin/mke2fs', '-q', '-F', '-t', 'ext4', image)
            run('/usr/sbin/debugfs', '-w', '-R', f'write {payload} /payload', image)
            fd = os.open(image, os.O_RDWR)
            os.fsync(fd)
            os.close(fd)
        assert inspect(binary, base)['version'] == 400
        # Normal mounting dispatches to the retained legacy implementation, not conversion.
        with attached(binary, base, mount) as image:
            original = digest(image)
            refused = subprocess.run([str(binary), '--upgrade400', str(base), str(root/'busy')], capture_output=True)
            assert refused.returncode and not (root/'busy').exists()
        assert inspect(binary, base)['version'] == 400
        print('PASS: existing400 dispatcher, legacy main lock, no implicit conversion', flush=True)
        before = fingerprints(base)
        output = root/'new-session'
        run(binary, '--upgrade400', base, output)
        assert fingerprints(base) == before
        converted = output/'changes.dat'
        assert inspect(binary, converted)['version'] == 600
        for program in (peer, binary):
            with attached(program, converted, mount) as image:
                assert digest(image) == original
                run('/usr/sbin/e2fsck', '-f', '-n', image)
                extracted = root/'extracted'
                if extracted.exists():
                    extracted.unlink()
                run('/usr/sbin/debugfs', '-R', f'dump /payload {extracted}', image)
                assert extracted.read_bytes() == payload.read_bytes()
        print('PASS: actual legacy ext4 -> verified600 -> upstream, e2fsck and file hash', flush=True)
        # Deliberately interrupt a larger opaque-data copy. Only a private partial directory may remain.
        opaque = root/'opaque.dat'
        with attached(legacy, opaque, mount, '-s', '128', '-p', '32') as image:
            fd = os.open(image, os.O_RDWR)
            for block in range(32):
                os.pwrite(fd, random.Random(block).randbytes(1024*1024), block*1024*1024)
            os.fsync(fd)
            os.close(fd)
        before = fingerprints(opaque)
        interrupted = root/'interrupted'
        with tempfile.TemporaryFile() as log:
            proc = subprocess.Popen([str(binary), '--upgrade400', str(opaque), str(interrupted)], stdout=log, stderr=log)
            for _ in range(10000):
                if list(root.glob('interrupted.upgrade-*')) or proc.poll() is not None:
                    break
                time.sleep(.001)
            assert proc.poll() is None, 'Fixture completed before interruption could be injected'
            proc.kill()
            proc.wait(timeout=10)
        assert not interrupted.exists() and fingerprints(opaque) == before
        run(binary, '--upgrade400', opaque, interrupted)
        assert fingerprints(opaque) == before
        print('PASS: SIGKILL leaves source intact, final name absent, clean retry succeeds', flush=True)
        # Opaque encrypted data needs no key: this is an exact virtual-disk copy, not export.
        with attached(legacy, opaque, mount) as image:
            expected = digest(image)
        with attached(peer, interrupted/'changes.dat', mount) as image:
            assert digest(image) == expected
        print('PASS: opaque bytes copied exactly without filesystem parsing or encryption keys', flush=True)


if __name__ == '__main__':
    main()
