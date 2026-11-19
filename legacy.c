#define _GNU_SOURCE
#include "legacy.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Resolve an installed sibling, never an executable injected through PATH.
int legacy400_exec(const char *file, const char *directory, uint64_t size,
                   uint64_t increase, uint64_t split, int debug, int norollback)
{
    if (norollback) return -EOPNOTSUPP;
    char executable[PATH_MAX], size_arg[32], split_arg[32];
    ssize_t length=readlink("/proc/self/exe", executable, sizeof(executable)-1);
    if (length<0) return -errno;
    if (length==(ssize_t)sizeof(executable)-1) return -ENAMETOOLONG;
    executable[length]=0;
    char *base=strrchr(executable, '/');
    if (!base || sizeof(executable)-(size_t)(base+1-executable)<sizeof("dynfilefs400")) return -ENAMETOOLONG;
    strcpy(base+1, "dynfilefs400");
    char *arguments[12]={executable, "-f", (char *)file, "-m", (char *)directory};
    int count=5;
    if (size || increase)
    {
        snprintf(size_arg, sizeof(size_arg), "%s%" PRIu64, increase ? "+" : "", (increase ? increase : size)/1048576);
        arguments[count++]="-s"; arguments[count++]=size_arg;
    }
    if (split)
    {
        snprintf(split_arg, sizeof(split_arg), "%" PRIu64, split/1048576);
        arguments[count++]="-p"; arguments[count++]=split_arg;
    }
    if (debug) arguments[count++]="-d";
    execv(executable, arguments);
    return -errno;
}
