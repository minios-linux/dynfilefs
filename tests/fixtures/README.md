# Format-400 fixture generator

`dynfilefs400.c` is the MiniOS 4.6.0 implementation at commit `e9e3774`.
Only the optional Linux fallocate-header include is adapted for musl builds.
It is used only to generate format-400 files for `tests/upgrade-integration.py`.
Build it with libfuse 2, or use the frozen binary from `6b38fa6:static/dynfilefs400`.
License: GPL-2.0-or-later, as in the source and the project LICENSE file.
