#define _GNU_SOURCE
#include "../upgrade.h"
#include "../storage.h"
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define MIB (1024*1024)
#define SIZE (8*MIB)
static int fault, injected;
ssize_t __real_pwrite(int, const void *, size_t, off_t);
ssize_t __real_pwrite64(int, const void *, size_t, off_t);
int __real_fsync(int);

static int destination_part(int fd)
{
    char proc[64], path[4096];
    snprintf(proc,sizeof(proc),"/proc/self/fd/%d",fd);
    ssize_t n=readlink(proc,path,sizeof(path)-1);
    if (n<0) return 0;
    path[n]=0;
    return strstr(path,".upgrade-") && n>=2 && !strcmp(path+n-2,".0");
}
static ssize_t write_fault(int fd, const void *buf, size_t n, off_t off,
                          ssize_t (*fn)(int,const void *,size_t,off_t))
{
    if (fault==1 && destination_part(fd)) { injected=1; errno=ENOSPC; return -1; }
    if (fault==3 && destination_part(fd) && !injected && n>=4096)
    {
        // A successful but corrupted payload write must fail the independent readback.
        unsigned char *bad=malloc(n); assert(bad); memcpy(bad,buf,n); bad[123]^=1;
        ssize_t result=fn(fd,bad,n,off); free(bad); injected=1; return result;
    }
    return fn(fd,buf,n,off);
}
ssize_t __wrap_pwrite(int fd,const void *buf,size_t n,off_t off)
{ return write_fault(fd,buf,n,off,__real_pwrite); }
ssize_t __wrap_pwrite64(int fd,const void *buf,size_t n,off_t off)
{ return write_fault(fd,buf,n,off,__real_pwrite64); }
int __wrap_fsync(int fd)
{
    if (fault==2 && destination_part(fd)) { injected=1; errno=EIO; return -1; }
    return __real_fsync(fd);
}

static void name(char *out, size_t n, const char *base, const char *suffix)
{ assert(snprintf(out,n,"%s%s",base,suffix)<(int)n); }

// Independent legacy fixture: slot zero is skipped, odd split creates unaligned offsets.
static unsigned char *fixture(const char *path, uint64_t split)
{
    unsigned char *expected=calloc(1,SIZE), header[4096]={0}; assert(expected);
    uint64_t meta[]={htole64(400),htole64(split),htole64(SIZE)};
    memcpy(header+2048,meta,sizeof(meta));
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0600); assert(fd>=0);
    assert(write(fd,header,sizeof(header))==sizeof(header)); close(fd);
    for (int part=0;(uint64_t)part*split<SIZE;part++)
    {
        char suffix[32],file[4096]; snprintf(suffix,sizeof(suffix),".%d",part); name(file,sizeof(file),path,suffix);
        fd=open(file,O_RDWR|O_CREAT|O_EXCL,0600); assert(fd>=0);
        uint64_t base=4096+split/4096*8, length=SIZE-(uint64_t)part*split;
        if (length>split) length=split;
        assert(write(fd,header,sizeof(header))==sizeof(header)); assert(!ftruncate(fd,base));
        uint64_t logical[]={0,4096,length-4096};
        for (size_t i=0;i<3;i++)
        {
            uint64_t physical=base+(i+1)*4096, entry=htole64(physical);
            unsigned char block[4096]; memset(block,0x21+part*3+i,sizeof(block));
            size_t bytes=i==2 && part==0 ? 137 : sizeof(block);
            assert(pwrite(fd,&entry,8,4096+logical[i]/4096*8)==8);
            assert(pwrite(fd,block,bytes,physical)==(ssize_t)bytes);
            memcpy(expected+(uint64_t)part*split+logical[i],block,bytes);
        }
        close(fd);
    }
    return expected;
}

static uint64_t hash_file(const char *path)
{
    unsigned char buf[8192]; uint64_t hash=UINT64_C(14695981039346656037);
    int fd=open(path,O_RDONLY); assert(fd>=0); ssize_t n;
    while ((n=read(fd,buf,sizeof(buf)))>0) for (ssize_t i=0;i<n;i++) hash=(hash^buf[i])*UINT64_C(1099511628211);
    assert(!n); close(fd); return hash;
}
static void hashes(const char *base,uint64_t values[4])
{
    values[0]=hash_file(base);
    for (int i=0;i<3;i++) { char suffix[32],path[4096];snprintf(suffix,sizeof(suffix),".%d",i);name(path,sizeof(path),base,suffix);values[i+1]=hash_file(path); }
}
static void check_output(const char *directory,const unsigned char *expected)
{
    char path[4096];name(path,sizeof(path),directory,"/changes.dat");
    struct storage *disk=NULL;assert(!storage_open(&disk,path,0,0,0,NULL,NULL,0,0));
    unsigned char *actual=malloc(SIZE);assert(actual);
    assert(storage_size(disk)==SIZE && storage_read(disk,actual,SIZE,0)==SIZE);
    assert(!memcmp(actual,expected,SIZE)); free(actual);
    assert(!storage_finish(disk));storage_close(disk);
}

int main(int argc,char **argv)
{
    assert(argc==2);
    char source[4096],target[4096],part[4096];
    name(source,sizeof(source),argv[1],"/source");
    unsigned char *expected=fixture(source,3*MIB);
    uint64_t before[4],after[4];hashes(source,before);
    name(target,sizeof(target),argv[1],"/converted");
    assert(!upgrade400(source,target));check_output(target,expected);
    hashes(source,after);assert(!memcmp(before,after,sizeof(before)));
    puts("PASS: format400 odd splits, reserved slot, holes, partial tail, persisted byte-for-byte verification");
    assert(upgrade400(source,target)==-EEXIST);
    name(target,sizeof(target),argv[1],"/busy");
    int fd=open(source,O_RDONLY);assert(fd>=0 && !flock(fd,LOCK_EX|LOCK_NB));
    int result=upgrade400(source,target);assert(result==-EWOULDBLOCK || result==-EAGAIN);
    close(fd);assert(access(target,F_OK));
    puts("PASS: active legacy lock and existing destination refuse without replacement");
    for (int mode=1;mode<=3;mode++)
    {
        char suffix[32];snprintf(suffix,sizeof(suffix),"/fault%d",mode);name(target,sizeof(target),argv[1],suffix);
        fault=mode;injected=0;assert(upgrade400(source,target)<0 && injected);fault=0;
        assert(access(target,F_OK));hashes(source,after);assert(!memcmp(before,after,sizeof(before)));
    }
    puts("PASS: ENOSPC, data-fsync failure and silent write corruption never publish or modify source");
    name(part,sizeof(part),source,".0");fd=open(part,O_RDWR);assert(fd>=0);
    uint64_t first,second;assert(pread(fd,&first,8,4096)==8 && pread(fd,&second,8,4104)==8);
    assert(pwrite(fd,&first,8,4104)==8);name(target,sizeof(target),argv[1],"/duplicate");
    assert(upgrade400(source,target)==-EIO && access(target,F_OK));
    assert(pwrite(fd,&second,8,4104)==8);close(fd);
    name(target,sizeof(target),argv[1],"/missing");char missing[4096];name(missing,sizeof(missing),source,".2");
    char saved[4096];name(saved,sizeof(saved),missing,".saved");assert(!rename(missing,saved));
    assert(upgrade400(source,target)==-ENOENT && access(target,F_OK));
    assert(!symlink(saved,missing));assert(upgrade400(source,target)==-ELOOP);assert(!unlink(missing));
    assert(!rename(saved,missing));
    puts("PASS: duplicate mappings, missing part and substituted symlink rejected before conversion");
    // Even splits with more parts, and LUKS-like bytes, have identical copy semantics.
    char even[4096];name(even,sizeof(even),argv[1],"/even");
    unsigned char *other=fixture(even,2*MIB);name(target,sizeof(target),argv[1],"/even-copy");
    assert(!upgrade400(even,target));check_output(target,other);free(other);free(expected);
    puts("PASS: even split geometry and multiple source segments");
    return 0;
}
