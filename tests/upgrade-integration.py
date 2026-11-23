#!/usr/bin/env python3
"""Format-400 in-place migration with frozen legacy FUSE and an upstream peer."""
import argparse
import contextlib
import hashlib
import os
from pathlib import Path
import random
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
        if process.returncode:
            log.seek(0)
            raise AssertionError(log.read().decode(errors='replace'))


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def parts(base):
    return sorted(p for p in base.parent.glob(base.name + '.*')
                  if p.name.removeprefix(base.name + '.').isdecimal())


def fingerprints(paths):
    return {path: digest(path) for path in paths}


def fingerprinted_source(base):
    return fingerprints([base, *parts(base)])


def inspect(binary, base):
    text = run(binary, '--info', '-f', base).stdout.decode()
    return {key: int(value) if value.isdecimal() else value for key, value in (line.split(':', 1) for line in text.splitlines())}


def rejected_mount(binary, base, mount):
    mount.mkdir(exist_ok=True)
    try:
        result = subprocess.run([binary, '-d', '-f', base, '-m', mount],
                                capture_output=True, timeout=10)
        assert result.returncode, 'Legacy source was unexpectedly mounted'
        return result.stderr
    finally:
        if os.path.ismount(mount):
            run('fusermount3', '-u', mount)


def ext4_fixture(legacy, base, mount, split, payload):
    with attached(legacy, base, mount, '-s', '32', '-p', split) as image:
        run('/usr/sbin/mke2fs', '-q', '-F', '-t', 'ext4', image)
        run('/usr/sbin/debugfs', '-w', '-R', f'write {payload} /payload', image)
        with image.open('rb+') as stream:
            os.fsync(stream.fileno())
        return digest(image)


def check_ext4(image, expected, payload, extracted):
    assert digest(image) == expected
    run('/usr/sbin/e2fsck', '-f', '-n', image)
    run('/usr/sbin/debugfs', '-R', f'dump /payload {extracted}', image)
    assert extracted.read_bytes() == payload.read_bytes()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('binary', type=Path)
    parser.add_argument('--legacy', type=Path, required=True,
                        help='frozen format-400 generator from 6b38fa6 or tests/fixtures/dynfilefs400.c')
    parser.add_argument('--peer', type=Path, required=True,
                        help='unmodified upstream format-600 dynfilefs')
    args = parser.parse_args()
    binary, legacy, peer = (p.resolve() for p in (args.binary, args.legacy, args.peer))
    with tempfile.TemporaryDirectory(prefix='dynfilefs-migration-real-') as tmp:
        root = Path(tmp)
        mount, probe_mount = root/'fuse', root/'probe-fuse'
        payload = root/'payload'
        payload.write_bytes(random.Random(400600).randbytes(512*1024))

        odd = root/'odd.dat'
        odd_hash = ext4_fixture(legacy, odd, mount, 3, payload)
        assert inspect(binary, odd)['version'] == 400
        before = fingerprinted_source(odd)
        assert b'requires an even split size in MiB' in rejected_mount(binary, odd, probe_mount)
        assert fingerprinted_source(odd) == before
        assert not odd.with_suffix('.dat.migrate').exists()
        assert inspect(binary, odd)['version'] == 400
        with attached(legacy, odd, mount) as image:
            assert digest(image) == odd_hash
        print('PASS: odd-split format 400 is refused unchanged and remains readable by the legacy generator', flush=True)

        aligned = root/'aligned.dat'
        aligned_hash = ext4_fixture(legacy, aligned, mount, 4, payload)
        assert inspect(binary, aligned)['version'] == 400
        with attached(legacy, aligned, mount):
            before = fingerprinted_source(aligned)
            assert b'Cannot open storage:' in rejected_mount(binary, aligned, probe_mount)
            assert fingerprinted_source(aligned) == before
        assert not aligned.with_suffix('.dat.migrate').exists()
        assert inspect(binary, aligned)['version'] == 400
        print('PASS: a running legacy daemon blocks first-mount migration', flush=True)

        extra = aligned.with_suffix('.dat.9')
        os.link(aligned.with_suffix('.dat.0'), extra)
        before = fingerprinted_source(aligned)
        assert b'Cannot open storage:' in rejected_mount(binary, aligned, probe_mount)
        assert fingerprinted_source(aligned) == before
        assert not aligned.with_suffix('.dat.migrate').exists()
        assert inspect(binary, aligned)['version'] == 400
        extra.unlink()
        print('PASS: an unowned numeric hard link prevents migration without changing format 400', flush=True)

        original_parts = fingerprints(parts(aligned))
        assert len(original_parts) > 1
        for index, program in enumerate((binary, peer, binary)):
            with attached(program, aligned, mount, '--no-auto-snapshots') as image:
                check_ext4(image, aligned_hash, payload, root/f'extracted-{index}')
            assert fingerprints(original_parts) == original_parts
            assert inspect(binary, aligned)['version'] == 600
        print('PASS: even-split format 400 converts in place and passes e2fsck and hash checks on both binaries', flush=True)

        # Reproduce a stopped attempt with a persisted marker and a partial
        # leaf part. Raw data should survive retry without filesystem parsing.
        opaque = root/'opaque.dat'
        with attached(legacy, opaque, mount, '-s', '12', '-p', '4') as image:
            with image.open('rb+') as stream:
                for block in range(4):
                    data = random.Random(block).randbytes(1024*1024)
                    assert os.pwrite(stream.fileno(), data, block*len(data)) == len(data)
                os.fsync(stream.fileno())
            expected = digest(image)
        assert inspect(binary, opaque)['version'] == 400
        original_parts = fingerprints(parts(opaque))
        marker = opaque.with_suffix('.dat.migrate')
        marker.write_bytes(opaque.read_bytes()[:4096])
        opaque.with_suffix(f'.dat.{len(original_parts)}').write_bytes(b'incomplete leaf')
        with attached(binary, opaque, mount, '--no-auto-snapshots') as image:
            assert digest(image) == expected
        assert inspect(binary, opaque)['version'] == 600
        assert not marker.exists() and fingerprints(original_parts) == original_parts
        with attached(peer, opaque, mount, '--no-auto-snapshots') as image:
            assert digest(image) == expected
        print('PASS: interrupted in-place conversion retries and preserves opaque bytes and holes', flush=True)


if __name__ == '__main__':
    main()
