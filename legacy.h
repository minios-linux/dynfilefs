#ifndef DYNFILEFS_LEGACY_H
#define DYNFILEFS_LEGACY_H
#include <stdint.h>
int legacy400_exec(const char *file, const char *directory, uint64_t size,
                   uint64_t increase, uint64_t split, int debug, int norollback);
#endif
