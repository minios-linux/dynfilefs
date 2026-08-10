#!/bin/sh
set -eu

ROOT=$(CDPATH='' cd -- "$(dirname "$0")/.." && pwd)
BUILD_DIR=${TMPDIR:-/tmp}/dynblk-tests-$$
trap 'rm -rf "$BUILD_DIR"' EXIT INT TERM
mkdir -p "$BUILD_DIR"

${CC:-cc} -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
    -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE=1 -D_LARGE_FILES \
    ${TEST_CFLAGS:-} \
    -I"$ROOT/tests" "$ROOT/tests/test_dynblk.c" -pthread \
    -o "$BUILD_DIR/test_dynblk"

failed=0
"$BUILD_DIR/test_dynblk" mount-options || failed=1
"$BUILD_DIR/test_dynblk" size-parsing || failed=1
"$BUILD_DIR/test_dynblk" read-at-eof || failed=1
"$BUILD_DIR/test_dynblk" failed-write || failed=1
"$BUILD_DIR/test_dynblk" metadata-io || failed=1
"$BUILD_DIR/test_dynblk" index-mapping || failed=1
"$BUILD_DIR/test_dynblk" index-validation || failed=1
"$BUILD_DIR/test_dynblk" duplicate-index || failed=1
"$BUILD_DIR/test_dynblk" allocator-recovery || failed=1
"$BUILD_DIR/test_dynblk" fsync-barrier || failed=1
"$BUILD_DIR/test_dynblk" truncate-semantics || failed=1
"$BUILD_DIR/test_dynblk" fuse-metadata || failed=1
"$BUILD_DIR/test_dynblk" segment-layout || failed=1
"$BUILD_DIR/test_dynblk" safe-open || failed=1
"$BUILD_DIR/test_dynblk" storage-lock || failed=1
"$BUILD_DIR/test_dynblk" degraded-latch || failed=1
"$BUILD_DIR/test_dynblk" data-write-enospc || failed=1
"$BUILD_DIR/test_dynblk" full-block-deferred-index || failed=1
"$BUILD_DIR/test_dynblk" retryable-index-write || failed=1
"$BUILD_DIR/test_dynblk" short-index-write || failed=1
"$BUILD_DIR/test_dynblk" retryable-index-sync || failed=1
"$BUILD_DIR/test_dynblk" write-serialization || failed=1
"$BUILD_DIR/test_dynblk" large-file-ranges || failed=1
"$BUILD_DIR/test_dynblk" fsync-failure-degraded || failed=1
exit "$failed"
