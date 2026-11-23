#define _GNU_SOURCE
#include "format.h"
#include "durable.h"
#include "bitmap.h"
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// Decode the released format-500 and 400 headers. Both use the same logical
// index layout; format 400 additionally reserves the first physical data slot.
static int legacy_header(int fd, uint64_t *split, uint64_t *size, uint64_t *version)
{
    uint64_t header[3];
    char magic[8];
    struct stat st;
    if (fstat(fd, &st)) return -errno;
    if (st.st_size < DYN_BLOCK_SIZE) return -EIO;
    int result=read_at(fd, magic, sizeof(magic), 0);
    if (!result) result=read_at(fd, header, sizeof(header), 2048);
    if (result) return result;
    if (!memcmp(magic, "DYNFS", 5)) return -EPROTONOSUPPORT;
    *version=le64toh(header[0]);
    if (*version!=400 && *version!=500)
    {
        fprintf(stderr, "Conversion requires storage format 400 or 500 (found %llu).\n", (unsigned long long)*version);
        return -EPROTONOSUPPORT;
    }
    *split=le64toh(header[1]);
    *size=le64toh(header[2]);
    return 0;
}

static int same_inode(const struct stat *a, const struct stat *b)
{
    return a->st_dev==b->st_dev && a->st_ino==b->st_ino;
}

// Detect replacement or mutation by writers that do not take the format-400 lock.
static int same_file(const struct stat *a, const struct stat *b)
{
    return same_inode(a, b) && a->st_size==b->st_size &&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec &&
        a->st_mtim.tv_nsec==b->st_mtim.tv_nsec &&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec &&
        a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}

static int aliases_400_source(const struct stat *st, const struct stat *main,
                              const struct stat *parts, int count)
{
    if (same_inode(st, main)) return 1;
    for (int part=0; part<count; part++)
        if (same_inode(st, &parts[part])) return 1;
    return 0;
}

// The redo journal and retry marker must never share an inode with old data.
static int check_400_companions(int directory, const char *path, const struct stat *main,
                                const struct stat *parts, int count)
{
    const char *suffixes[]={".migrate", ".txn", ".txn.lock", ".lock"};
    for (size_t i=0; i < sizeof(suffixes)/sizeof(*suffixes); i++)
    {
        char name[PATH_MAX];
        int result=storage_name(name, path, suffixes[i]);
        if (result) return result;
        struct stat st;
        if (fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW))
        {
            if (errno==ENOENT) continue;
            return -errno;
        }
        if (aliases_400_source(&st, main, parts, count)) return -EIO;
    }
    return 0;
}

// Format 600 discovers every canonical numeric sibling, even past the used
// bitmap. Import no unowned names or aliases as reusable physical storage.
static int check_400_part_names(int directory, const char *path, const struct stat *main,
                                const struct stat *parts, int first_output, int outputs)
{
    char prefix[PATH_MAX];
    int result=storage_name(prefix, path, ".");
    if (result) return result;
    size_t length=strlen(prefix);
    int fd=openat(directory, ".", O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return -errno;
    DIR *dir=fdopendir(fd);
    if (!dir) { result=-errno; close(fd); return result; }
    for (;;)
    {
        errno=0;
        struct dirent *entry=readdir(dir);
        if (!entry) { result=-errno; break; }
        if (strncmp(entry->d_name, prefix, length)) continue;
        const char *number=entry->d_name+length;
        if (*number<'0' || *number>'9' || (*number=='0' && number[1])) continue;
        char *end;
        unsigned long index=strtoul(number, &end, 10);
        if (*end) continue;
        if (errno || index>=DYN_MAX_PARTS) { result=-EFBIG; break; }
        if (index<(unsigned long)first_output) continue; // Validated legacy part.
        if (index-(unsigned long)first_output>=(unsigned long)outputs)
        { result=-EEXIST; break; }
        struct stat st;
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW))
        { result=-errno; break; }
        if (!S_ISREG(st.st_mode) || aliases_400_source(&st, main, parts, first_output))
        { result=-EIO; break; }
    }
    closedir(dir);
    return result;
}

// Legacy format 400 validates even index entries outside the final part's
// virtual size; otherwise conversion could silently ignore damaged mappings.
static int compare_offset(const void *a, const void *b)
{
    uint64_t left=*(const uint64_t *)a, right=*(const uint64_t *)b;
    return (left>right)-(left<right);
}

static int validate_400_part(int fd, uint64_t split, uint64_t bytes,
                             uint64_t data_start, uint64_t length)
{
    uint64_t count=split/DYN_BLOCK_SIZE;
    if (count>SIZE_MAX/sizeof(uint64_t)) return -EOVERFLOW;
    uint64_t *offsets=malloc((size_t)count*sizeof(*offsets));
    if (!offsets) return -ENOMEM;
    int result=read_at(fd, offsets, (size_t)count*8, DYN_BLOCK_SIZE);
    size_t used=0;
    for (uint64_t block=0; block<count && !result; block++)
    {
        uint64_t offset=le64toh(offsets[block]);
        if (!offset) continue;
        if (block>=bytes/DYN_BLOCK_SIZE || offset<data_start+DYN_BLOCK_SIZE ||
            offset>=length || (offset-data_start)%DYN_BLOCK_SIZE)
            result=-EIO;
        else offsets[used++]=offset;
    }
    if (!result)
    {
        qsort(offsets, used, sizeof(*offsets), compare_offset);
        for (size_t i=1; i<used; i++)
            if (offsets[i]==offsets[i-1]) { result=-EIO; break; }
    }
    free(offsets);
    return result;
}

// Own the possible output names durably before creating them, so retries are safe.
static int prepare_conversion(int directory, const char *path, const char *header, int first, int count,
                              const struct stat *main, const struct stat *parts)
{
    char name[PATH_MAX], saved[DYN_BLOCK_SIZE];
    int fd=open_suffix(directory, path, ".migrate", O_RDONLY), result=0, retry=fd>=0;
    if (retry)
    {
        struct stat st;
        if (fstat(fd, &st)) result=-errno;
        if (!result && st.st_size!=DYN_BLOCK_SIZE) result=-EIO;
        if (!result) result=read_at(fd, saved, sizeof(saved), 0);
        if (!result && memcmp(saved, header, sizeof(saved))) result=-EIO;
        close(fd);
        if (result) return result;
    }
    else if (fd!=-ENOENT) return fd;
    if (parts)
    {
        result=check_400_part_names(directory, path, main, parts, first, retry ? count : 0);
        if (result) return result;
    }
    for (int part=first; part < first+count; part++)
    {
        char suffix[32];
        snprintf(suffix, sizeof(suffix), ".%d", part);
        result=storage_name(name, path, suffix);
        if (result) return result;
        if (retry)
        {
            result=durable_reset(directory, path, name);
            if (result) return result;
        }
        else
        {
            struct stat st;
            if (!fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW)) return -EEXIST;
            if (errno!=ENOENT) return -errno;
        }
    }
    if (retry) return sync_directory(directory, path);
    result=storage_name(name, path, ".migrate");
    if (!result) result=durable_write(directory, path, name, header, DYN_BLOCK_SIZE, -1, -1, NULL);
    return result;
}

// The caller holds the stable storage lock through conversion and the following mount.
int migration_convert(int directory, const char *path)
{
    struct snapshot snapshot={0};
    struct block_map map={0};
    uint64_t split, size, version=0, index_size, data_start, part_slots, output_position=0;
    uint64_t *lengths=NULL;
    struct stat legacy_stat={0}, *part_stat=NULL;
    char header[DYN_BLOCK_SIZE];
    int source=-1, legacy_main=-1, output=-1, result=0, parts=0, created=0, publishing=0;
    const char *companions[]={".work", ".log", ".snapshots"};
    for (size_t i=0; i < sizeof(companions)/sizeof(*companions); i++)
    {
        int fd=open_suffix(directory, path, companions[i], O_RDONLY);
        if (fd >= 0) { close(fd); result=-EEXIST; goto done; }
        if (fd!=-ENOENT) { result=fd; goto done; }
    }
    source=open_suffix(directory, path, "", O_RDONLY);
    if (source < 0) { result=source; goto done; }
    result=legacy_header(source, &split, &size, &version);
    if (result) goto done;
    if (version==400)
    {
        // The old daemon locks the main inode, not the .lock companion.
        if (flock(source, LOCK_EX|LOCK_NB) || fstat(source, &legacy_stat))
        { result=-errno; goto done; }
        if (!S_ISREG(legacy_stat.st_mode)) { result=-EINVAL; goto done; }
        // Geometry may have changed before we acquired the lock.
        result=legacy_header(source, &split, &size, &version);
        if (result) goto done;
        if (version!=400) { result=-ESTALE; goto done; }
    }
    if (!result) result=read_at(source, header, sizeof(header), 0);
    if (result) goto done;
    if (!split || split > INT64_MAX || !size || size > INT64_MAX || size%DYN_BLOCK_SIZE)
    { result=-EINVAL; goto done; }
    if (split%(2*1024*1024))
    {
        fprintf(stderr, "Format-%llu conversion requires an even split size in MiB.\n", (unsigned long long)version);
        result=-EINVAL; goto done;
    }
    index_size=split/DYN_BLOCK_SIZE*8;
    data_start=DYN_BLOCK_SIZE+index_size;
    if (split > INT64_MAX-data_start-(version==400 ? DYN_BLOCK_SIZE : 0) ||
        (size-1)/split >= DYN_MAX_PARTS)
    { result=-EOVERFLOW; goto done; }
    snapshot.size=size;
    // Format 400 reserves one extra physical block after its old index;
    // a fully occupied old part can extend one block beyond format 500.
    snapshot.part_size=split+data_start+(version==400 ? DYN_BLOCK_SIZE : 0);
    uint64_t roots=(size-1)/(DYN_BLOCK_SIZE*DYN_LEAF_ENTRIES)+1;
    part_slots=snapshot.part_size/DYN_BLOCK_SIZE;
    parts=(int)((size-1)/split+1);
    if (roots > SIZE_MAX/8 || (uint64_t)parts > UINT64_MAX/part_slots)
    { result=-EOVERFLOW; goto done; }
    if (version==400 && part_slots > (UINT64_MAX-1)/DYN_MAX_PARTS)
    { result=-EOVERFLOW; goto done; }
    snapshot.root_count=(size_t)roots;
    snapshot.root=calloc(snapshot.root_count, sizeof(*snapshot.root));
    lengths=malloc((size_t)parts*sizeof(*lengths));
    if (!snapshot.root || !lengths) { result=-ENOMEM; goto done; }
    if (version==400)
    {
        part_stat=calloc((size_t)parts, sizeof(*part_stat));
        if (!part_stat) { result=-ENOMEM; goto done; }
    }
    if (version==400) { legacy_main=source; source=-1; }
    else { close(source); source=-1; }

    int source_flags=O_RDONLY|(version==400 ? O_NONBLOCK : 0);
    // Validate all part headers and (for format 400) complete indexes before creating new files.
    for (int part=0; part < parts; part++)
    {
        char suffix[32];
        snprintf(suffix, sizeof(suffix), ".%d", part);
        source=open_suffix(directory, path, suffix, source_flags);
        if (source < 0) { result=source; goto done; }
        uint64_t stored_split, stored_size;
        uint64_t stored_version;
        result=legacy_header(source, &stored_split, &stored_size, &stored_version);
        if (result) goto done;
        struct stat st;
        if (fstat(source, &st)) { result=-errno; goto done; }
        if (stored_version!=version) { result=-EPROTONOSUPPORT; goto done; }
        if (stored_split!=split || stored_size!=size || st.st_size < 0)
        { result=-EINVAL; goto done; }
        lengths[part]=(uint64_t)st.st_size;
        if (lengths[part] < data_start || lengths[part] > snapshot.part_size)
        { result=-EIO; goto done; }
        if (version==400)
        {
            if (!S_ISREG(st.st_mode)) { result=-EINVAL; goto done; }
            // Publishing the new main header must not overwrite any old part.
            // Distinct part names must also describe distinct payload storage.
            if (same_inode(&st, &legacy_stat)) { result=-EIO; goto done; }
            for (int other=0; other<part; other++)
                if (same_inode(&st, &part_stat[other])) { result=-EIO; goto done; }
            part_stat[part]=st;
            uint64_t bytes=size-(uint64_t)part*split;
            if (bytes>split) bytes=split;
            result=validate_400_part(source, split, bytes, data_start, lengths[part]);
            if (result) goto done;
        }
        close(source); source=-1;
    }
    if (version==400)
    {
        result=check_400_companions(directory, path, &legacy_stat, part_stat, parts);
        if (result) goto done;
    }
    uint64_t outputs=(roots-1)/part_slots+1;
    if (outputs > (uint64_t)(DYN_MAX_PARTS-parts)) outputs=DYN_MAX_PARTS-parts;
    result=prepare_conversion(directory, path, header, parts, (int)outputs, &legacy_stat, part_stat);
    if (result) goto done;
    result=map_init(&map, NULL,
                    (uint64_t)(parts-1)*part_slots+(lengths[parts-1]+4095)/4096);
    if (result) goto done;
    for (int part=0; part < parts; part++)
        // Reserve the historical gap only when it physically exists.
        // An unwritten legacy part ends at data_start; a fictitious reservation
        // past EOF would make the new format fail its own extent validation.
        map_reserve(&map, (uint64_t)part*part_slots,
                    data_start/DYN_BLOCK_SIZE+
                    (version==400 && lengths[part]>data_start ? 1 : 0));

    for (int part=0; part < parts; part++)
    {
        char suffix[32];
        snprintf(suffix, sizeof(suffix), ".%d", part);
        source=open_suffix(directory, path, suffix, source_flags);
        if (source < 0) { result=source; goto done; }
        if (version==400)
        {
            struct stat current;
            if (fstat(source, &current)) { result=-errno; goto done; }
            if (!same_file(&part_stat[part], &current)) { result=-ESTALE; goto done; }
        }
        uint64_t bytes=size-(uint64_t)part*split;
        if (bytes > split) bytes=split;
        for (uint64_t block=0; block < bytes/DYN_BLOCK_SIZE; block+=DYN_LEAF_ENTRIES)
        {
            uint64_t offsets[DYN_LEAF_ENTRIES], leaf[DYN_LEAF_ENTRIES]={0};
            size_t count=(size_t)(bytes/DYN_BLOCK_SIZE-block);
            if (count > DYN_LEAF_ENTRIES) count=DYN_LEAF_ENTRIES;
            result=read_at(source, offsets, count*8, (off_t)(DYN_BLOCK_SIZE+block*8));
            if (result) goto done;
            int present=0;
            for (size_t i=0; i < count; i++)
            {
                uint64_t offset=le64toh(offsets[i]);
                if (!offset) continue;
                if (offset < data_start+(version==400 ? DYN_BLOCK_SIZE : 0) ||
                    offset >= lengths[part] || offset%DYN_BLOCK_SIZE)
                { result=-EIO; goto done; }
                uint64_t slot=(uint64_t)part*part_slots+offset/DYN_BLOCK_SIZE;
                if (map_test(map.used, slot)) { result=-EIO; goto done; }
                map_reserve(&map, slot, 1);
                leaf[i]=htole64(slot+1);
                present=1;
            }
            if (!present) continue;
            if (output < 0 || output_position==snapshot.part_size)
            {
                if (output >= 0)
                {
                    if (fsync(output)) { result=-errno; goto done; }
                    if (close(output)) { output=-1; result=-errno; goto done; }
                    output=-1;
                }
                if (parts+created >= DYN_MAX_PARTS || (uint64_t)(parts+created+1) > UINT64_MAX/part_slots)
                { result=-EOVERFLOW; goto done; }
                snprintf(suffix, sizeof(suffix), ".%d", parts+created);
                output=open_suffix(directory, path, suffix, O_RDWR|O_CREAT|O_EXCL);
                if (output < 0) { result=output; goto done; }
                created++;
                output_position=0;
            }
            uint64_t slot=(uint64_t)(parts+created-1)*part_slots+output_position/DYN_BLOCK_SIZE;
            if (slot==UINT64_MAX) { result=-EOVERFLOW; goto done; }
            result=map_grow(&map, slot+1);
            if (!result) result=write_at(output, leaf, sizeof(leaf), (off_t)output_position);
            // Catch silent corruption before the only irreversible operation:
            // publishing the format-600 canonical root in place of format 400.
            if (!result && version==400)
            {
                uint64_t readback[DYN_LEAF_ENTRIES];
                result=read_at(output, readback, sizeof(readback), (off_t)output_position);
                if (!result && memcmp(leaf, readback, sizeof(leaf))) result=-EIO;
            }
            if (result) goto done;
            map_reserve(&map, slot, 1);
            snapshot.root[((uint64_t)part*split/DYN_BLOCK_SIZE+block)/DYN_LEAF_ENTRIES]=slot+1;
            output_position+=DYN_BLOCK_SIZE;
        }
        close(source); source=-1;
    }
    if (output >= 0 && fsync(output)) { result=-errno; goto done; }
    result=sync_directory(directory, path);
    if (result) goto done;
    if (version==400)
    {
        result=check_400_part_names(directory, path, &legacy_stat, part_stat, parts, created);
        if (result) goto done;
        struct stat current;
        if (fstatat(directory, path, &current, AT_SYMLINK_NOFOLLOW))
        { result=-errno; goto done; }
        if (!same_file(&legacy_stat, &current))
        { result=-ESTALE; goto done; }
        for (int part=0; part<parts; part++)
        {
            char suffix[32], name[PATH_MAX];
            snprintf(suffix, sizeof(suffix), ".%d", part);
            result=storage_name(name, path, suffix);
            if (result) goto done;
            if (fstatat(directory, name, &current, AT_SYMLINK_NOFOLLOW))
            { result=-errno; goto done; }
            if (!same_file(&part_stat[part], &current)) { result=-ESTALE; goto done; }
        }
    }
    snapshot.slots=map.slots;
    snapshot.bits=map.used;
    // A possibly published root must keep every referenced part even when its flush failed.
    publishing=1;
    result=snapshot_publish(directory, path, &snapshot);

done:
    if (source >= 0) close(source);
    if (output >= 0) close(output);
    if (result && !publishing)
        for (int part=0; part < created; part++)
        {
            char suffix[32], name[PATH_MAX];
            snprintf(suffix, sizeof(suffix), ".%d", parts+part);
            if (!storage_name(name, path, suffix)) durable_reset(directory, path, name);
        }
    if (legacy_main >= 0) close(legacy_main);
    snapshot.bits=NULL;
    snapshot_free(&snapshot);
    map_destroy(&map);
    free(lengths);
    free(part_stat);
    return result;
}
