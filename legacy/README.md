# Format-400 compatibility backend

`dynfilefs.c` is the MiniOS 4.6.0 implementation at commit `e9e3774`.
Only the optional Linux fallocate-header include is adapted for musl builds.
The backend is built from source as `dynfilefs400` using libfuse 2.9.9.
The primary executable dispatches existing format-400 stores to this sibling
binary; new stores use format 600. No format conversion occurs during dispatch.
It is retained for rollback to old sessions and for an explicit offline upgrade.
License: GPL-2.0-or-later, as in the source and the project LICENSE file.
