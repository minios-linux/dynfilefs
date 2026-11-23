#!/usr/bin/env python3
"""Run upstream 6.04 fault, snapshot/cache tests and MiniOS-specific cases."""
import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
CORE=['storage.c','format.c','durable.c','journal.c','bitmap.c','migration.c','report.c']
TESTS=[
 ('io',['tests/io.c',*CORE],[],['pwrite','pwrite64','fsync']),
 ('cache',['tests/cache.c',*CORE],[],['pread','pread64','pwrite','pwrite64','fsync']),
 ('bitmap',['tests/bitmap.c','bitmap.c'],['-DTEST_ALLOC_FAILURE'],['malloc','calloc']),
 ('journal',['tests/journal.c','format.c','durable.c','journal.c'],[],[]),
 ('lock',['tests/lock.c','format.c','durable.c'],[],['flock','fsync']),
 ('snapshots',['tests/snapshots.c',*CORE],[],['pwrite','pwrite64','fsync']),
 ('freeze',['tests/freeze.c'],[],['ioctl']),
 ('upgrade',['tests/upgrade.c',*CORE],[],['pwrite','pwrite64','fsync']),
 ('reclaim',['tests/reclaim.c',*CORE],[],['pwrite','pwrite64','fsync','fallocate','fallocate64','ftruncate','ftruncate64']),
 ('relocation',['tests/relocation.c',*CORE],[],[]),
]

def main():
 parser=argparse.ArgumentParser()
 parser.add_argument('--binary',type=Path)
 args=parser.parse_args()
 if args.binary:
  binary=args.binary.resolve()
  help_text=subprocess.check_output([binary,'--help'])
  assert b'usage: ' in help_text and b'--upgrade400' not in help_text
  with tempfile.TemporaryDirectory() as empty:
   removed=subprocess.run([binary,'--upgrade400','source','target'],cwd=empty,stderr=subprocess.PIPE)
   assert removed.returncode == 1 and b'--help' in removed.stderr and not list(Path(empty).iterdir())
 compiler=shlex.split(os.environ.get('TEST_CC',os.environ.get('CC','cc')))
 flags=shlex.split(os.environ.get('TEST_CFLAGS','-O2 -g'))
 ldflags=shlex.split(os.environ.get('TEST_LDFLAGS',''))
 with tempfile.TemporaryDirectory(prefix='dynfilefs-604-test-binaries-') as directory:
  for name,sources,defines,wrapped in TESTS:
   binary=Path(directory)/name
   command=[*compiler,'-D_FILE_OFFSET_BITS=64',*flags,*defines,
    *(str(ROOT/name) for name in sources),'-pthread',*ldflags,
    *('-Wl,--wrap='+symbol for symbol in wrapped),'-o',str(binary)]
   subprocess.run(command,check=True,timeout=120)
   with tempfile.TemporaryDirectory(prefix='dynfilefs-test-'+name+'-',dir=os.getenv('TEST_DATA_DIR')) as data:
    print('RUN:',name,flush=True)
    subprocess.run([binary,data],check=True,timeout=350)

if __name__=='__main__':main()
