# MiniOS enhancements to upstream DynFileFS 6.04

Upstream release: `dynfilefs-v6.04` / `8cdac32b82731d8980d4a86aee6cf4e3d407b1f6`
(19 November 2026). Debian package: `6.04-0minios2`. The storage format is **600**;
there is no MiniOS-only on-disk metadata and no custom fork of upstream's
snapshot, journal, allocator, or bounded 32 MiB index cache. The development
6.00 fork is kept separately in the `minios-6.00` branch; this work uses a fresh
upstream 6.04 base. The only runtime backend is `dynfilefs` using FUSE 3.

## Why MiniOS needs DynFileFS

MiniOS normally uses DynBlk when permitted by the boot environment. With
**active Secure Boot**, unsigned out-of-tree DynBlk kernel modules cannot load,
so MiniOS uses userspace DynFileFS as its fallback for thin, ext4-backed
persistence on FAT32, exFAT, NTFS, and other unsuitable host filesystems.
The main binary does not attempt to load any kernel module or bypass Secure Boot.

## Upstream behavior is retained

- Current format 600 and upstream automatic conversion from format 500.
- Automatic session snapshots, manual named snapshots, stable IDs, restore,
  `--protect`, snapshot reports, pause/resume controls, and immutable views.
- Upstream FAT32 write optimizations, bounded index cache, large FUSE transfers,
  read-buffer zero-copy, per-stripe synchronization and durable metadata journal.
- Upstream directory-descriptor handling across `pivot_root` and mount namespace
  transitions (the older MiniOS path-based patch is not reapplied).
- Upstream `--info`, `--snapshots`, `--json`, and `--metadata` functionality.

## MiniOS additions

**Discard:** A mounted loop device forwards FITRIM to FUSE as
`FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE`. Fully covered 4 KiB logical blocks
are unmapped, partial edges get copy-on-write zeroing. Removed data remains
pinned if an upstream snapshot, checkpoint or deferred splice read needs it.
Only after a successful checkpoint may eligible physical slots be punched or
truncated. Unsupported hole punching is not treated as a reason to move data.

**Space reclamation:** `dynfilefs --reclaim MOUNT/virtual.dat` reclaims
unreferenced backing regions in bounded batches, never moving live content.
`dynfilefs --compact MOUNT/virtual.dat` *explicitly* relocates eligible mapped
blocks and index pages into earlier free slots. `--scan-zeroes` optionally
checks mapped blocks for zero data. Both CLI modes use the same fixed 24-byte
ioctl supported by the MiniOS Session Manager. A writable file descriptor is
required; a read-only descriptor cannot request reclamation. A probe at the
virtual file's exact EOF is read-only and does not publish any metadata.

Because upstream 6.04 retains potentially many named or automatic snapshots,
there can be little immediately reclaimable space even after FITRIM. Saved
snapshots are **never deleted automatically by MiniOS reclaim**. The upstream
normal snapshot retention and explicit snapshot deletion rules are unchanged.
Compaction may issue extra writes to flash and is disabled by default.
Physical savings depend on the host filesystem and cannot be inferred from the
virtual image size; use `du` on the backing segments.

**Error handling:** After a potentially torn in-place overwrite, physical
truncation or hole-punch failure, the mounted backend stops accepting new
mutations and does not publish a potentially unsafe working checkpoint.
Upstream's retryable COW, journal and snapshot-publication errors keep their
existing behavior. No background maintenance daemon is introduced.

## Automatic migration

On the first normal mount of a format-400 or format-500 image with an
**even-MiB split**, `dynfilefs` uses the same path to convert its metadata
in place to format 600. This includes MiniOS's standard 4000 MiB
split. The converter checks the legacy parts and all index entries, refuses
duplicate mappings and respects the old daemon's main-inode lock. Existing
payload blocks stay at their physical offsets: no full data copy is required.
New metadata is synchronized before committing the format-600 main header.
Interrupted conversions can retry using their owned migration marker.

An **odd-MiB split** has unaligned physical offsets and is rejected without
modifying the source. There is no legacy runtime backend or `--upgrade400`
command. New volumes use format 600. LUKS2 ciphertext remains opaque during
conversion; no password or discard passthrough is required. Older binaries
cannot open converted stores, so retain a backup and ensure the boot initrd
contains the new helper before converting.

## Validation

`make check` runs current upstream C unit, journal, cache, snapshot and freeze
fault tests plus MiniOS upgrade, reclaim and root-transition suites. Additional
integration commands run on **disposable** stores; use a mount namespace and
sudo where kernel mount operations require it:

```sh
sudo unshare --mount --propagation private python3 tests/integration.py ./static/dynfilefs \
  --baseline /path/to/author-5.01 --peer /path/to/author-6.04
sudo unshare --mount --propagation private python3 tests/snapshots.py ./static/dynfilefs
sudo unshare --mount --propagation private python3 tests/pivot-root.py ./static/dynfilefs
sudo unshare --mount --propagation private python3 tests/reclaim-integration.py \
  ./static/dynfilefs --peer /path/to/author-6.04
git show 6b38fa6:static/dynfilefs400 > /tmp/opencode/dynfilefs400-test
chmod +x /tmp/opencode/dynfilefs400-test
sudo unshare --mount --propagation private python3 tests/upgrade-integration.py \
  ./static/dynfilefs --legacy /tmp/opencode/dynfilefs400-test --peer /path/to/author-6.04
```

Static i686 builds use `JOBS=4 sh static/build.sh`; the script validates pinned
source archives and checksum, creates the runtime binary and replaces published files
only after successful tests. The Bionic-based MiniOS image includes DynFileFS **only in initrd**: the
pinned static i686/musl binary `dynfilefs` is installed
by both LiveKit and Dracut initrd builders. No DynFileFS `.deb` is installed
in the Bionic root filesystem. MiniOS Session Manager can use the retained
`/run/initramfs/bin/dynfilefs` executable when an external mount/reclaim is
required; without an accessible helper it still lists and activates sessions,
but gracefully disables operations needing a DynFileFS executable.

For Debian Trixie, the `dynfilefs` package is compiled from C source against
system libfuse3, using the normal debhelper workflow. The static
binary for initrd is produced separately by the pinned `static/build.sh`
toolchain; the Debian package does not depend on the bundled static executables.

For Debian source packages use a tarball from the
**exact tagged upstream 6.04 commit** rather than a generated tarball from our
fork. MiniOS-specific changes must live in the Debian patch, not be called the
original author's 6.04 implementation.

See `benchmarks/README.md` for independent paired format-500 versus format-604
measurements, settings, and limitations. They use warm backing cache, not a real
USB endurance test.
