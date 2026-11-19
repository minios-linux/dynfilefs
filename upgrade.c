/* Offline format-400 -> upstream format-600 copy. Never modifies the source. */
#define _GNU_SOURCE
#include "upgrade.h"
#include "format.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHUNK (1024*1024)
struct legacy400 {
    const char *path;
    int fd, parts;
    uint64_t split, size, base;
    struct stat main_stat, *part_stat;
};

static int same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev==b->st_dev && a->st_ino==b->st_ino && a->st_size==b->st_size &&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec && a->st_mtim.tv_nsec==b->st_mtim.tv_nsec &&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec && a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}

static int source_header(int fd, uint64_t *split, uint64_t *size)
{
    uint64_t header[3];
    struct stat st;
    if (fstat(fd, &st)) return -errno;
    if (!S_ISREG(st.st_mode) || st.st_size < 4096) return -EINVAL;
    int result=read_at(fd, header, sizeof(header), 2048);
    if (result) return result;
    if (le64toh(header[0])!=400) return -EPROTONOSUPPORT;
    *split=le64toh(header[1]); *size=le64toh(header[2]);
    if (!*size || *size>INT64_MAX || *size%4096 ||
        !*split || *split>INT64_MAX || *split%4096) return -EINVAL;
    return 0;
}

static int open_part(struct legacy400 *source, int part, int check_identity)
{
    char suffix[32];
    snprintf(suffix, sizeof(suffix), ".%d", part);
    int fd=open_suffix(AT_FDCWD, source->path, suffix, O_RDONLY|O_NONBLOCK);
    if (fd<0) return fd;
    uint64_t split, size;
    struct stat st;
    int result=source_header(fd, &split, &size);
    if (!result && (split!=source->split || size!=source->size)) result=-EINVAL;
    if (!result && fstat(fd, &st)) result=-errno;
    if (!result && (uint64_t)st.st_size<source->base) result=-EIO;
    if (!result && check_identity && !same_file(&st, &source->part_stat[part])) result=-ESTALE;
    if (result) { close(fd); return result; }
    if (!check_identity) source->part_stat[part]=st;
    return fd;
}

static int compare_offset(const void *a, const void *b)
{
    uint64_t left=*(const uint64_t *)a, right=*(const uint64_t *)b;
    return (left>right)-(left<right);
}

// Validate every index, including unused entries, before allocating destination data.
static int validate_source(struct legacy400 *source)
{
    source->fd=open_suffix(AT_FDCWD, source->path, "", O_RDONLY|O_NONBLOCK);
    if (source->fd<0) return source->fd;
    if (flock(source->fd, LOCK_EX|LOCK_NB)) return -errno;
    int result=source_header(source->fd, &source->split, &source->size);
    if (result) return result;
    if (fstat(source->fd, &source->main_stat)) return -errno;
    uint64_t entries=source->split/4096, count=(source->size-1)/source->split+1;
    if (count>DYN_MAX_PARTS || entries>SIZE_MAX/8) return -EOVERFLOW;
    source->parts=(int)count; source->base=4096+entries*8;
    if (source->base>INT64_MAX-4096) return -EOVERFLOW;
    source->part_stat=calloc((size_t)source->parts, sizeof(*source->part_stat));
    uint64_t *offsets=malloc((size_t)entries*8);
    if (!source->part_stat || !offsets) { free(offsets); return -ENOMEM; }
    for (int part=0; part<source->parts && !result; part++)
    {
        int fd=open_part(source, part, 0);
        if (fd<0) { result=fd; break; }
        struct stat *st=&source->part_stat[part];
        if (st->st_dev==source->main_stat.st_dev && st->st_ino==source->main_stat.st_ino) result=-EIO;
        for (int other=0; other<part && !result; other++)
            if (st->st_dev==source->part_stat[other].st_dev && st->st_ino==source->part_stat[other].st_ino) result=-EIO;
        if (!result) result=read_at(fd, offsets, (size_t)entries*8, 4096);
        close(fd);
        size_t used=0;
        uint64_t bytes=source->size-(uint64_t)part*source->split;
        if (bytes>source->split) bytes=source->split;
        for (uint64_t index=0; index<entries && !result; index++)
        {
            uint64_t target=le64toh(offsets[index]);
            if (!target) continue;
            // Slot zero is reserved in 400; odd-MiB splits need not be 4 KiB aligned.
            if (index>=bytes/4096 || target<source->base+4096 ||
                target>=(uint64_t)st->st_size || (target-source->base)%4096) result=-EIO;
            else offsets[used++]=target;
        }
        if (!result)
        {
            qsort(offsets, used, sizeof(*offsets), compare_offset);
            for (size_t i=1; i<used; i++)
                if (offsets[i]==offsets[i-1]) { result=-EIO; break; }
        }
    }
    free(offsets);
    return result;
}

// Pin the legacy main inode throughout both passes; also detect replaced/changed parts.
static int source_unchanged(struct legacy400 *source)
{
    struct stat st;
    if (lstat(source->path, &st)) return -errno;
    if (!same_file(&st, &source->main_stat)) return -ESTALE;
    for (int part=0; part<source->parts; part++)
    {
        int fd=open_part(source, part, 1);
        if (fd<0) return fd;
        close(fd);
    }
    return 0;
}

// Copy logical bytes, not old headers/indexes. The second pass includes every hole.
static int transfer(struct legacy400 *source, struct storage *target, int verify)
{
    char *buffer=malloc(CHUNK), *actual=verify ? malloc(CHUNK) : NULL;
    uint64_t offsets[CHUNK/4096];
    int result=0;
    if (!buffer || (verify && !actual)) { result=-ENOMEM; goto done; }
    for (int part=0; part<source->parts && !result; part++)
    {
        int fd=open_part(source, part, 1);
        if (fd<0) { result=fd; break; }
        uint64_t start=(uint64_t)part*source->split;
        uint64_t limit=source->size-start;
        if (limit>source->split) limit=source->split;
        for (uint64_t pos=0; pos<limit && !result; )
        {
            size_t length=limit-pos>CHUNK ? CHUNK : (size_t)(limit-pos);
            memset(buffer, 0, length);
            result=read_at(fd, offsets, length/4096*8, 4096+(off_t)(pos/4096*8));
            for (size_t block=0; block<length/4096 && !result; )
            {
                uint64_t physical=le64toh(offsets[block]);
                if (!physical) { block++; continue; }
                size_t run=1;
                while ((block+run)*4096<length && le64toh(offsets[block+run])==physical+run*4096) run++;
                if (physical<source->base+4096 || physical>=(uint64_t)source->part_stat[part].st_size ||
                    (physical-source->base)%4096) { result=-EIO; break; }
                uint64_t available=(uint64_t)source->part_stat[part].st_size-physical;
                size_t bytes=run*4096;
                // Only the source's recorded final partial block may have an implicit zero tail.
                if (available<bytes) bytes=(size_t)available;
                result=read_at(fd, buffer+block*4096, bytes, (off_t)physical);
                block+=run;
            }
            if (!result && verify)
            {
                int count=storage_read(target, actual, length, (off_t)(start+pos));
                if (count!=(int)length) result=count<0 ? count : -EIO;
                else if (memcmp(buffer, actual, length)) result=-EIO;
            }
            else if (!result)
            {
                int count=storage_write(target, buffer, length, (off_t)(start+pos));
                if (count!=(int)length) result=count<0 ? count : -EIO;
            }
            pos+=length;
        }
        close(fd);
    }
done:
    free(buffer); free(actual);
    return result;
}

int upgrade400(const char *path, const char *destination)
{
    struct legacy400 source={.path=path, .fd=-1};
    struct storage *target=NULL;
    char staging[PATH_MAX]={0}, image[PATH_MAX];
    struct stat st;
    int published=0, result=0;
    if (!lstat(destination, &st)) return -EEXIST;
    if (errno!=ENOENT) return -errno;
    result=validate_source(&source);
    if (result) goto done;
    if (snprintf(staging, sizeof(staging), "%s.upgrade-XXXXXX", destination)>=(int)sizeof(staging))
    { result=-ENAMETOOLONG; staging[0]=0; goto done; }
    if (!mkdtemp(staging)) { result=-errno; staging[0]=0; goto done; }
    fprintf(stderr, "Copying format 400 into private directory %s\n", staging);
    if (snprintf(image, sizeof(image), "%s/changes.dat", staging)>=(int)sizeof(image))
    { result=-ENAMETOOLONG; goto done; }
    result=storage_open(&target, image, source.size, 0, UINT64_C(4000)*1048576, NULL, NULL, 0, 0);
    if (!result) result=transfer(&source, target, 0);
    if (!result) result=storage_finish(target);
    storage_close(target); target=NULL;
    if (result) goto done;
    // Reopen the committed destination: compare persisted mappings and all logical bytes.
    result=storage_open(&target, image, 0, 0, 0, NULL, NULL, 0, 0);
    if (!result) result=transfer(&source, target, 1);
    if (!result) result=source_unchanged(&source);
    if (!result) result=storage_finish(target);
    storage_close(target); target=NULL;
    if (!result) result=sync_directory(AT_FDCWD, image);
    if (result) goto done;
    // Never overwrite even an empty concurrently-created destination directory.
    if (syscall(SYS_renameat2, AT_FDCWD, staging, AT_FDCWD, destination, 1))
    { result=-errno; goto done; }
    published=1;
    result=sync_directory(AT_FDCWD, destination);
    if (!result) fprintf(stderr, "Verified format-600 copy published; original format-400 files are unchanged.\n");
done:
    storage_close(target);
    if (source.fd>=0) close(source.fd);
    free(source.part_stat);
    if (result && staging[0])
        fprintf(stderr, "%s retained at %s; original unchanged.\n",
                published ? "Published copy (directory durability uncertain)" : "Incomplete copy (not published)",
                published ? destination : staging);
    return result;
}

int upgrade_command(int argc, char **argv)
{
    if (argc!=4)
    {
        fprintf(stderr, "Usage: %s --upgrade400 SOURCE_METADATA NEW_DIRECTORY\n", argv[0]);
        return 2;
    }
    int result=upgrade400(argv[2], argv[3]);
    if (result) fprintf(stderr, "Format-400 upgrade failed: %s\n", strerror(-result));
    return result ? 1 : 0;
}
