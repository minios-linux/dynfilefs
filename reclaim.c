#define _GNU_SOURCE
#include "reclaim.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int reclaim_command(int argc, char **argv)
{
    struct reclaim_request request={0};
    if (!strcmp(argv[1], "--compact")) request.flags=RECLAIM_COMPACT;
    if (argc==4 && !strcmp(argv[3], "--scan-zeroes")) request.flags|=RECLAIM_ZEROES;
    else if (argc!=3)
    {
        fprintf(stderr, "Usage: %s --reclaim|--compact MOUNT/virtual.dat [--scan-zeroes]\n", argv[0]);
        return 2;
    }
    int fd=open(argv[2], O_RDWR|O_CLOEXEC);
    if (fd < 0) { perror(argv[2]); return 1; }
    uint64_t moved=0;
    do
    {
        uint64_t previous=request.cursor;
        if (ioctl(fd, DYNFILEFS_RECLAIM, &request))
        { perror("dynfilefs reclaim"); close(fd); return 1; }
        if ((!request.done && request.cursor==previous) || request.done > 1 ||
            request.moved_bytes > UINT64_MAX-moved)
        { fprintf(stderr, "Invalid reclaim response\n"); close(fd); return 1; }
        moved+=request.moved_bytes;
    } while (!request.done);
    close(fd);
    printf("Reclaim complete; moved bytes: %" PRIu64 "\n", moved);
    puts("Rollback and checkpoint blocks remain pinned. Measure allocated space with du.");
    return 0;
}
