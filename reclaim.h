#ifndef DYNFILEFS_RECLAIM_H
#define DYNFILEFS_RECLAIM_H

#include <stdint.h>
#include <fcntl.h>
#if defined(__has_include)
# if __has_include(<linux/falloc.h>)
#  include <linux/falloc.h>
# endif
#endif
#include <sys/ioctl.h>

// Preserve MiniOS 4.6's fixed-width ioctl ABI for native and compat callers.
// The cursor is opaque except that virtual EOF is a non-mutating probe.
struct reclaim_request
{
    uint64_t cursor, moved_bytes;
    uint32_t flags, done;
};
_Static_assert(sizeof(struct reclaim_request)==24, "reclaim ioctl ABI");
#define RECLAIM_COMPACT 1U
#define RECLAIM_ZEROES 2U
#define DYNFILEFS_RECLAIM _IOWR(0xdf, 1, struct reclaim_request)
int reclaim_command(int argc, char **argv);

#endif
