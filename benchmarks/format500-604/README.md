# DynFileFS — format 500 versus 6.04 (2026-11-19)

Full raw results: `results.json`, `no-auto-snapshots.json`, `provenance.json`.
Exact upstream 5.01/format500 and upstream 6.04 binaries were obtained from
source tags; their SHA256 hashes are retained. MiniOS uses the 6.04 upstream
format 600 with additional reclaim, discard and format400 conversion.

Tested on the *same* WSL2 host with hot backing cache. Three independent runs
per workload, each with rotating binary order. A real inner ext4 filesystem
is created afresh, 256 MiB of input plus 1000 × 16 KiB files are copied, `syncfs`
is included, `e2fsck` and SHA-256 of all contents are checked after remount.
FAT32 backing is a file-backed loop mount; no physical USB flash was tested.

## Practical workload, medians

| Backing | Metric | Original 500 | Upstream 6.04 | MiniOS 6.04 | Units |
|---|---|---:|---:|---:|---|
| ext4 | 256 MiB write+syncfs | 25.75 | 26.87 | 27.52 | MiB/s |
| ext4 | 1000 × 16 KiB write+syncfs | 579.06 | 544.77 | 610.28 | files/s |
| ext4 | 256 MiB direct read after remount | 275.74 | 35.05 | 37.00 | MiB/s |
| vfat | 256 MiB write+syncfs | 24.61 | 24.67 | 24.53 | MiB/s |
| vfat | 1000 × 16 KiB write+syncfs | 529.83 | 577.06 | 524.77 | files/s |
| vfat | 256 MiB direct read after remount | 451.43 | 35.68 | 33.77 | MiB/s |

**Major upstream regression:** the post-remount direct read of the inner ext4
file falls to roughly 34–37 MiB/s in both 6.04 binaries, versus 276–451 MiB/s
in the author's 5.01/500. Initial writes remain broadly comparable. This is
not a performance regression introduced solely by MiniOS: the unmodified
upstream 6.04 yields the same slow result under the identical workload.

## Raw virtual-file fio microbenchmarks (ext4 backing)

| Workload | Original 500 | Upstream 6.04 | MiniOS 6.04 | Units |
|---|---:|---:|---:|---|
| 512 MiB initial write | 292.1 | 294.4 | 294.6 | MiB/s |
| Fresh data, 1 MiB direct reads | 4683.7 | 3103.4 | 2786.1 | MiB/s |
| Existing data, 1 MiB direct reads | 3807.6 | 2686.7 | 3170.9 | MiB/s |
| First overwrite of checkpoint | 1610.1 | 551.7 | 523.5 | MiB/s |
| Repeated in-place writes | 1320.7 | 1298.7 | 1300.6 | MiB/s |
| Eight-worker 4 KiB random reads | 22642.7 | 15996.0 | 15999.5 | IOPS |
| Eight-worker 4 KiB random writes | 5425.1 | 5118.0 | 5585.8 | IOPS |
| 4 KiB write + per-write fsync | 440.1 | 183.1 | 174.4 | IOPS |

Large raw-image reads run much faster than reads of a file within the mounted
ext4 image. Therefore the practical regression may involve request sizes,
physical mapping locality or interactions between loop/ext4/FUSE; attributing
it to one internal subsystem without profiling would be premature. The newer
format has different checkpoint and snapshot durability guarantees, so the
workload does not measure equal durability cost per operation.

## Test with automatic snapshots disabled

Two additional alternating runs created new stores with `--no-auto-snapshots`
on **both 6.04 implementations**; format 500 remained unchanged. Results for
reading the 256 MiB file after remount (ext4 backing):

| Variant | Read throughput, median | Units |
|---|---:|---|
| upstream500 | 457.15 | MiB/s |
| upstream604 | 34.64 | MiB/s |
| minios604 | 35.40 | MiB/s |

Disabling automatic snapshots **does not remove the slow read path** on 6.04.
It is not appropriate to disable snapshots in MiniOS solely as a throughput
workaround. Exact benchmark settings and every sample are available in JSON.

## Re-running

```sh
sudo unshare --mount --propagation private env LD_LIBRARY_PATH=/path/to/fio/libs \
  python3 benchmarks/compare500.py --binaries /absolute/path/with/upstream500/upstream604/minios604 \
  --fio /path/to/fio --workdir /path/on/ext4 --output results.json \
  --rounds 3 --seconds 2 --large-mib 256 --filesystems ext4 vfat --mode both
```

To reproduce the supplemental test, use the same command with
`--no-auto-snapshots --filesystems ext4 --mode practical --rounds 2`.
The flag applies to the two 6.04 binaries, never the original 5.01/500.
This supplemental run does not replace the main three-repeat result.
