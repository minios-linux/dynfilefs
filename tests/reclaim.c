#define _GNU_SOURCE
#include "../storage.h"
#include "../reclaim.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MIB (1024*1024)
#define SIZE (8*MIB)
static int punch_error, truncate_error, sync_error, punch_calls, sync_calls, write_calls;
static ssize_t budget=-1;
ssize_t __real_pwrite(int, const void *, size_t, off_t);
ssize_t __real_pwrite64(int, const void *, size_t, off_t);
int __real_fsync(int);
int __real_fallocate(int, int, off_t, off_t);
int __real_fallocate64(int, int, off_t, off_t);
int __real_ftruncate(int, off_t);
int __real_ftruncate64(int, off_t);

static ssize_t write_fault(int fd, const void *buf, size_t size, off_t offset,
                           ssize_t (*real)(int, const void *, size_t, off_t))
{
    write_calls++;
    if (!budget) { errno=ENOSPC; return -1; }
    if (budget>0 && size>(size_t)budget) size=budget;
    ssize_t result=real(fd, buf, size, offset);
    if (budget>0 && result>0) budget-=result;
    return result;
}
ssize_t __wrap_pwrite(int fd, const void *buf, size_t size, off_t offset)
{ return write_fault(fd, buf, size, offset, __real_pwrite); }
ssize_t __wrap_pwrite64(int fd, const void *buf, size_t size, off_t offset)
{ return write_fault(fd, buf, size, offset, __real_pwrite64); }
int __wrap_fsync(int fd)
{
    sync_calls++;
    if (sync_error) { errno=sync_error; return -1; }
    return __real_fsync(fd);
}
int __wrap_fallocate(int fd, int mode, off_t offset, off_t length)
{
    punch_calls++;
    if (punch_error) { errno=punch_error; return -1; }
    return __real_fallocate(fd, mode, offset, length);
}
int __wrap_fallocate64(int fd, int mode, off_t offset, off_t length)
{
    punch_calls++;
    if (punch_error) { errno=punch_error; return -1; }
    return __real_fallocate64(fd, mode, offset, length);
}
static int part_descriptor(int fd)
{
    char name[64], path[PATH_MAX];
    snprintf(name,sizeof(name),"/proc/self/fd/%d",fd);
    ssize_t count=readlink(name,path,sizeof(path)-1);
    if (count<0) return 0;
    path[count]=0;
    char *suffix=strrchr(path,'.');
    if (!suffix || !suffix[1]) return 0;
    for (suffix++;*suffix;suffix++) if (*suffix<'0' || *suffix>'9') return 0;
    return 1;
}
int __wrap_ftruncate(int fd, off_t size)
{
    if (truncate_error && part_descriptor(fd)) { errno=truncate_error; return -1; }
    return __real_ftruncate(fd, size);
}
int __wrap_ftruncate64(int fd, off_t size)
{
    if (truncate_error && part_descriptor(fd)) { errno=truncate_error; return -1; }
    return __real_ftruncate64(fd, size);
}

static struct storage *open_image(const char *path, int continuing)
{
    struct storage *s=NULL;
    assert(!storage_open(&s, path, SIZE, 0, MIB, NULL, NULL, 0, 0));
    return s;
}
static void finish(struct storage *s)
{ assert(!storage_finish(s)); storage_close(s); }
static void compare(struct storage *s, const unsigned char *wanted)
{
    unsigned char *got=malloc(SIZE);
    assert(got && storage_read(s, got, SIZE, 0)==SIZE);
    assert(!memcmp(got, wanted, SIZE));
    free(got);
}
static uint64_t reclaim(struct storage *s, unsigned flags)
{
    struct reclaim_request request={.flags=flags};
    uint64_t moved=0;
    int calls=0;
    do
    {
        uint64_t old=request.cursor;
        assert(!storage_reclaim(s, &request));
        assert(request.done || request.cursor!=old);
        assert(++calls<10000);
        moved+=request.moved_bytes;
    } while (!request.done);
    return moved;
}
static off_t physical_size(const char *path)
{
    off_t result=0;
    for (int i=0; i<64; i++)
    {
        char name[PATH_MAX]; struct stat st;
        snprintf(name, sizeof(name), "%s.%d", path, i);
        if (!stat(name, &st)) result+=st.st_size;
        else assert(errno==ENOENT);
    }
    return result;
}

static void check_discard(const char *path)
{
    struct storage *s=open_image(path, 0);
    unsigned char *wanted=calloc(1, SIZE);
    assert(wanted);
    memset(wanted, 0x5a, 4*MIB);
    assert(storage_write(s, wanted, 4*MIB, 0)==4*MIB);
    struct reclaim_request probe={.cursor=SIZE};
    int writes=write_calls, syncs=sync_calls, punches=punch_calls;
    assert(!storage_reclaim(s, &probe) && probe.done);
    assert(write_calls==writes && sync_calls==syncs && punch_calls==punches);
    probe=(struct reclaim_request){.flags=4}; assert(storage_reclaim(s,&probe)==-EINVAL);
    probe=(struct reclaim_request){.cursor=1}; assert(storage_reclaim(s,&probe)==-EINVAL);
    assert(storage_discard(s,-1,1)==-EINVAL);
    assert(storage_discard(s,0,0)==-EINVAL);
    assert(storage_discard(s,SIZE-1,2)==-EINVAL);
    assert(!storage_sync(s));
    assert(!storage_discard(s,17,2*MIB+79));
    memset(wanted+17,0,2*MIB+79);
    compare(s,wanted);
    off_t before=physical_size(path);
    assert(!reclaim(s,0));
    uint64_t moved=reclaim(s,RECLAIM_COMPACT);
    off_t after=physical_size(path);
    assert(moved>0 && after<before);
    compare(s,wanted); finish(s);
    s=open_image(path,0); compare(s,wanted); finish(s);
    printf("PASS: partial/cross-part discard, ABI probe, compact: %lld -> %lld bytes, moved %llu\n",
           (long long)before,(long long)after,(unsigned long long)moved);
    free(wanted);
}

// A saved snapshot is immutable across all discard/compaction operations.
// Automatic creation is disabled in the fixture to test an explicitly named
// point independently of the release's mount-session snapshot policy.
static void check_snapshots(const char *path)
{
    unsigned char *base=calloc(1,SIZE), *current=malloc(SIZE), *actual=malloc(SIZE);
    assert(base && current && actual); memset(base,0x37,3*MIB);
    struct storage *s=open_image(path,0);
    assert(storage_write(s,base,3*MIB,0)==3*MIB);
    assert(!storage_snapshot_create(s,"baseline"));
    char *list=NULL;
    assert(storage_snapshot_list(s,1,&list)>0);
    uint64_t id=strtoull(list,NULL,16); free(list); assert(id);
    struct storage_snapshot *view=NULL;
    assert(!storage_snapshot_open(s,id,&view));
    assert(storage_snapshot_read(s,view,actual,SIZE,0)==SIZE && !memcmp(actual,base,SIZE));
    int descriptor; off_t position;
    assert(storage_read_extent(s,0,4096,&descriptor,&position)==1);
    assert(!storage_discard(s,23,2*MIB));
    memcpy(current,base,SIZE);memset(current+23,0,2*MIB);
    reclaim(s,RECLAIM_COMPACT|RECLAIM_ZEROES);compare(s,current);
    assert(storage_snapshot_read(s,view,actual,SIZE,0)==SIZE && !memcmp(actual,base,SIZE));
    unsigned char pinned[4096];
    assert(pread(descriptor,pinned,4096,position)==4096 && !memcmp(pinned,base,4096));
    assert(storage_snapshot_delete(s,"baseline")==-EBUSY);
    storage_snapshot_close(s,view);
    assert(!storage_snapshot_delete(s,"baseline"));
    finish(s);
    s=open_image(path,0); compare(s,current);finish(s);
    free(base);free(current);free(actual);
    puts("PASS: saved snapshots and descriptor reads stay immutable through discard, compact and deletion");
}

static void check_zero_scan(const char *path)
{
    struct storage *s=open_image(path,0);
    unsigned char block[4096]; memset(block,0x76,sizeof(block));
    for (int i=0;i<32;i++) assert(storage_write(s,block,sizeof(block),i*4096)==sizeof(block));
    assert(!storage_sync(s)); memset(block,0,sizeof(block));
    for (int i=0;i<32;i++) assert(storage_write(s,block,sizeof(block),i*4096)==sizeof(block));
    assert(!storage_sync(s)); reclaim(s,0);
    off_t before=physical_size(path);
    assert(!reclaim(s,RECLAIM_ZEROES));
    assert(physical_size(path)<before);
    unsigned char *zero=calloc(1,SIZE); assert(zero); compare(s,zero); free(zero); finish(s);
    puts("PASS: zero scan is explicit and does not relocate live data");
}

static void check_unsupported(const char *path)
{
    struct storage *s=open_image(path,0);
    unsigned char *data=malloc(2*MIB); assert(data); memset(data,0x71,2*MIB);
    assert(storage_write(s,data,2*MIB,0)==2*MIB); assert(!storage_sync(s));
    punch_error=EOPNOTSUPP;
    assert(!storage_discard(s,0,MIB/2));
    int writes=write_calls;
    assert(!reclaim(s,0));
    assert(write_calls==writes); // Free metadata tails may shrink, but no data moves.
    off_t before=physical_size(path);
    assert(reclaim(s,RECLAIM_COMPACT)>0);
    assert(physical_size(path)<before);
    assert(storage_write(s,data,4096,3*MIB)==4096);
    punch_error=0; finish(s); free(data);
    puts("PASS: unsupported hole punching uses tail trim only; compact remains opt-in");
}

static void check_sync_failure(const char *path)
{
    struct storage *s=open_image(path,0);
    unsigned char block[4096],got[4096]; memset(block,0x42,sizeof(block));
    assert(storage_write(s,block,sizeof(block),0)==sizeof(block)); assert(!storage_sync(s));
    int punches=punch_calls; sync_error=EIO;
    assert(storage_discard(s,0,sizeof(block))==-EIO);
    assert(punch_calls==punches); sync_error=0;
    storage_close(s); s=open_image(path,0);
    assert(storage_read(s,got,sizeof(got),0)==sizeof(got) && !memcmp(got,block,sizeof(got)));
    assert(!storage_discard(s,0,sizeof(block))); finish(s);
    puts("PASS: failed discard checkpoint never punches recoverable blocks");
}

static void check_destructive_failure(const char *path,int truncation)
{
    struct storage *s=open_image(path,0);
    unsigned char block[4096],got[4096]; memset(block,0x53,sizeof(block));
    assert(storage_write(s,block,sizeof(block),2*MIB)==sizeof(block));
    assert(!storage_snapshot_create(s,"saved"));
    char *list=NULL;
    assert(storage_snapshot_list(s,1,&list)>0);
    uint64_t id=strtoull(list,NULL,16); free(list); assert(id);
    assert(storage_write(s,block,sizeof(block),0)==sizeof(block)); assert(!storage_sync(s));
    off_t offset=0;
    if (truncation)
    {
        assert(storage_write(s,block,sizeof(block),4096)==sizeof(block));
        assert(!storage_sync(s));
        assert(!storage_discard(s,0,4096));
        offset=4096; punch_error=EOPNOTSUPP; truncate_error=EIO;
    }
    else punch_error=EIO;
    assert(storage_discard(s,offset,4096)==-EIO);
    punch_error=truncate_error=0;
    assert(storage_write(s,block,sizeof(block),0)==-EROFS);
    assert(storage_discard(s,0,4096)==-EROFS);
    struct reclaim_request request={0}; assert(storage_reclaim(s,&request)==-EROFS);
    assert(storage_sync(s)==-EROFS && storage_finish(s)==-EROFS);
    int writes=write_calls, syncs=sync_calls;
    assert(storage_snapshot_rename(s,id,"renamed")==-EROFS);
    assert(storage_snapshot_rename(s,id,"saved")==-EROFS);
    assert(storage_snapshot_delete(s,"saved")==-EROFS);
    assert(write_calls==writes && sync_calls==syncs);
    assert(storage_snapshot_list(s,0,&list)==6 && !strcmp(list,"saved\n"));
    free(list);
    storage_close(s); s=open_image(path,0);
    memset(block,0,sizeof(block));
    assert(storage_read(s,got,sizeof(got),0)==sizeof(got) && !memcmp(got,block,sizeof(got)));
    assert(storage_snapshot_list(s,0,&list)==6 && !strcmp(list,"saved\n"));
    free(list);
    assert(!storage_snapshot_rename(s,id,"renamed"));
    assert(!storage_snapshot_delete(s,"renamed"));
    finish(s);
    puts(truncation ? "PASS: truncate errors stop mutation and preserve checkpoint" :
                      "PASS: punch errors stop mutation and preserve checkpoint");
}

static void check_inplace_failure(const char *path)
{
    struct storage *s=open_image(path,0);
    unsigned char block[4096],got[4096]; memset(block,'A',sizeof(block));
    assert(storage_write(s,block,sizeof(block),0)==sizeof(block)); assert(!storage_sync(s));
    memset(block,'B',sizeof(block)); assert(storage_write(s,block,sizeof(block),0)==sizeof(block));
    memset(block,'C',sizeof(block)); budget=17;
    assert(storage_write(s,block,sizeof(block),0)==-ENOSPC); budget=-1;
    assert(storage_write(s,block,sizeof(block),0)==-EROFS);
    assert(storage_sync(s)==-EROFS && storage_finish(s)==-EROFS);
    storage_close(s); s=open_image(path,0); memset(block,'A',sizeof(block));
    assert(storage_read(s,got,sizeof(got),0)==sizeof(got) && !memcmp(got,block,sizeof(got)));
    finish(s); puts("PASS: partial in-place write cannot publish corrupt working state");
}

static void check_compact_faults(const char *path)
{
    for (int fault=0;fault<2;fault++)
    {
        char *name=NULL;
        assert(asprintf(&name,"%s-%d",path,fault)>0);
        unsigned char *wanted=calloc(1,SIZE); assert(wanted); memset(wanted,0x69,2*MIB);
        struct storage *s=open_image(name,0);
        assert(storage_write(s,wanted,2*MIB,0)==2*MIB); assert(!storage_sync(s));
        assert(!storage_discard(s,0,MIB/2)); memset(wanted,0,MIB/2);
        struct reclaim_request request={.cursor=MIB,.flags=RECLAIM_COMPACT};
        if (fault) sync_error=EIO; else budget=17;
        assert(storage_reclaim(s,&request)==(fault ? -EIO : -ENOSPC));
        budget=-1; sync_error=0;
        storage_close(s); s=open_image(name,0); compare(s,wanted); finish(s); free(wanted); free(name);
    }
    puts("PASS: failed compaction data writes and checkpoint barriers preserve recoverable contents");
}

static void check_compact_targets(const char *path)
{
    struct storage *s=open_image(path,0);
    unsigned char *wanted=calloc(1,SIZE); assert(wanted);
    memset(wanted,0x61,2*4096);
    memset(wanted+MIB,0x62,4096);
    assert(storage_write(s,wanted,2*4096,0)==2*4096);
    assert(storage_write(s,wanted+MIB,4096,MIB)==4096);
    assert(!storage_sync(s));
    assert(!storage_discard(s,4096,4096));
    memset(wanted+4096,0,4096);

    // Start at the end of the leaf, with no payload there. Its root moves
    // into the first slot freed by the discard's checkpoint.
    struct reclaim_request request={.cursor=2*MIB-4096,.flags=RECLAIM_COMPACT};
    assert(!storage_reclaim(s,&request) && request.moved_bytes==4096);

    // The hole left in the first word is now above the only live data in
    // this batch. It must not trigger a metadata copy-on-write.
    request=(struct reclaim_request){.flags=RECLAIM_COMPACT};
    int writes=write_calls, syncs=sync_calls;
    assert(!storage_reclaim(s,&request) && request.cursor==64*4096 && !request.moved_bytes);
    assert(write_calls==writes && sync_calls==syncs);

    compare(s,wanted); finish(s);
    s=open_image(path,0); compare(s,wanted); finish(s);
    free(wanted);
    puts("PASS: compaction relocates leaf metadata and skips holes above the source in the same bitmap word");
}

int main(int argc,char **argv)
{
    assert(argc==2); setvbuf(stdout,NULL,_IOLBF,0); char path[PATH_MAX];
#define RUN(name) do { snprintf(path,sizeof(path),"%s/" #name,argv[1]); name(path); } while (0)
    RUN(check_discard); RUN(check_snapshots); RUN(check_zero_scan); RUN(check_unsupported);
    RUN(check_sync_failure); RUN(check_inplace_failure); RUN(check_compact_faults); RUN(check_compact_targets);
    for (int i=0;i<2;i++)
    { snprintf(path,sizeof(path),"%s/destructive-%d",argv[1],i); check_destructive_failure(path,i); }
    return 0;
}
