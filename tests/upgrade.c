#define _GNU_SOURCE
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
#include <unistd.h>

#define MIB (1024*1024)
#define BLOCK 4096
#define SIZE (7*MIB)
#define SPLIT (4*MIB)

enum fault { NO_FAULT, WRITE_ENOSPC, SYNC_EIO, CORRUPT_WRITE };
static enum fault fault;
static int injected;
ssize_t __real_pwrite(int, const void *, size_t, off_t);
ssize_t __real_pwrite64(int, const void *, size_t, off_t);
int __real_fsync(int);

static int new_leaf_part(int fd)
{
    char proc[64], path[4096];
    snprintf(proc,sizeof(proc),"/proc/self/fd/%d",fd);
    ssize_t n=readlink(proc,path,sizeof(path)-1);
    if (n<2) return 0;
    path[n]=0;
    return strstr(path,"/fault-400-") && !strcmp(path+n-2,".2");
}

static ssize_t write_fault(int fd, const void *buf, size_t n, off_t off,
                          ssize_t (*write_fn)(int,const void *,size_t,off_t))
{
    if (fault==WRITE_ENOSPC && new_leaf_part(fd))
    { injected=1; errno=ENOSPC; return -1; }
    if (fault==CORRUPT_WRITE && new_leaf_part(fd) && !injected && n==BLOCK)
    {
        unsigned char bad[BLOCK];
        memcpy(bad,buf,n); bad[17]^=1;
        injected=1;
        return write_fn(fd,bad,n,off);
    }
    return write_fn(fd,buf,n,off);
}

ssize_t __wrap_pwrite(int fd,const void *buf,size_t n,off_t off)
{ return write_fault(fd,buf,n,off,__real_pwrite); }
ssize_t __wrap_pwrite64(int fd,const void *buf,size_t n,off_t off)
{ return write_fault(fd,buf,n,off,__real_pwrite64); }
int __wrap_fsync(int fd)
{
    if (fault==SYNC_EIO && new_leaf_part(fd))
    { injected=1; errno=EIO; return -1; }
    return __real_fsync(fd);
}

static void name(char out[4096], const char *base, const char *suffix)
{ assert(snprintf(out,4096,"%s%s",base,suffix)<4096); }

static void part_name(char out[4096], const char *base, int part)
{
    char suffix[32];
    snprintf(suffix,sizeof(suffix),".%d",part);
    name(out,base,suffix);
}

static void write_new(const char *path, const void *bytes, size_t count)
{
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0600);
    assert(fd>=0 && write(fd,bytes,count)==(ssize_t)count);
    assert(!close(fd));
}

// Independently encode format 400. The first physical slot after the index
// is skipped; a partial physical block is read with an implicit zero tail.
static unsigned char *fixture(const char *path, uint64_t split, int sparse)
{
    unsigned char *expected=calloc(1,SIZE), header[BLOCK]={0};
    assert(expected);
    uint64_t meta[]={htole64(400),htole64(split),htole64(SIZE)};
    memcpy(header+2048,meta,sizeof(meta));
    write_new(path,header,sizeof(header));
    for (int part=0;(uint64_t)part*split<SIZE;part++)
    {
        char file[4096];
        part_name(file,path,part);
        write_new(file,header,sizeof(header));
        int fd=open(file,O_RDWR);
        uint64_t base=BLOCK+split/BLOCK*8, length=SIZE-(uint64_t)part*split;
        if (length>split) length=split;
        assert(fd>=0 && !ftruncate(fd,base));
        uint64_t logical[]={0,BLOCK,length-BLOCK};
        for (size_t i=0;!sparse && i<3;i++)
        {
            uint64_t physical=base+(i+1)*BLOCK;
            if (part>0 && i==2) physical=base+split; // Maximum physical offset.
            uint64_t entry=htole64(physical);
            unsigned char block[BLOCK];
            memset(block,0x21+part*3+i,sizeof(block));
            size_t bytes=i==2 && part==0 ? 137 : sizeof(block);
            assert(pwrite(fd,&entry,8,BLOCK+logical[i]/BLOCK*8)==8);
            assert(pwrite(fd,block,bytes,physical)==(ssize_t)bytes);
            memcpy(expected+(uint64_t)part*split+logical[i],block,bytes);
        }
        assert(!close(fd));
    }
    return expected;
}

static uint64_t hash_file(const char *path)
{
    unsigned char buf[8192];
    uint64_t hash=UINT64_C(14695981039346656037);
    int fd=open(path,O_RDONLY);
    assert(fd>=0);
    ssize_t n;
    while ((n=read(fd,buf,sizeof(buf)))>0)
        for (ssize_t i=0;i<n;i++) hash=(hash^buf[i])*UINT64_C(1099511628211);
    assert(!n && !close(fd));
    return hash;
}

static void hashes(const char *base, uint64_t split, uint64_t *values)
{
    *values++=hash_file(base);
    for (int i=0;(uint64_t)i*split<SIZE;i++)
    {
        char part[4096];
        part_name(part,base,i);
        *values++=hash_file(part);
    }
}

static void absent(const char *base, const char *suffix)
{
    char path[4096];
    name(path,base,suffix);
    assert(access(path,F_OK) && errno==ENOENT);
}

static void check_image(const char *base, const unsigned char *expected)
{
    struct storage *disk=NULL;
    assert(!storage_open(&disk,base,0,0,0,NULL,NULL,0,0));
    unsigned char *actual=malloc(SIZE);
    assert(actual);
    assert(storage_size(disk)==SIZE && storage_read(disk,actual,SIZE,0)==SIZE);
    assert(!memcmp(actual,expected,SIZE));
    free(actual);
    assert(!storage_finish(disk));
    storage_close(disk);
}

static void check_refusal(const char *base, int error)
{
    struct storage *disk=NULL;
    assert(storage_open(&disk,base,0,0,0,NULL,NULL,0,0)==error);
    assert(!disk);
}

static void check_success(const char *base, uint64_t split, int sparse)
{
    unsigned char *expected=fixture(base,split,sparse);
    uint64_t before[5]={0}, after[5]={0};
    hashes(base,split,before);
    check_image(base,expected);
    hashes(base,split,after);
    assert(!memcmp(before+1,after+1,sizeof(before)-sizeof(*before)));
    char magic[8];
    int fd=open(base,O_RDONLY);
    assert(fd>=0 && read(fd,magic,sizeof(magic))==sizeof(magic) && !close(fd));
    assert(!memcmp(magic,"DYNFS600",sizeof(magic)));
    absent(base,".migrate");
    check_image(base,expected);
    free(expected);
}

static void check_invalid(const char *root)
{
    char base[4096], part[4096], saved[4096];
    name(base,root,"/bad-index-400");
    free(fixture(base,SPLIT,0));
    part_name(part,base,1);
    int fd=open(part,O_RDWR);
    uint64_t first, second;
    assert(fd>=0 && pread(fd,&first,8,BLOCK)==8 && pread(fd,&second,8,BLOCK+8)==8);
    uint64_t gap=htole64(BLOCK+SPLIT/BLOCK*8);
    off_t unused=BLOCK+(SIZE-SPLIT)/BLOCK*8;
    const struct { off_t at; uint64_t value, previous; } invalid[]={
        {BLOCK+8,first,second},      // Duplicate physical mapping.
        {BLOCK,gap,first},          // Reserved slot in the first physical block.
        {unused,first,0},           // Live mapping beyond the logical end of the final part.
    };
    for (size_t i=0;i<sizeof(invalid)/sizeof(*invalid);i++)
    {
        assert(pwrite(fd,&invalid[i].value,8,invalid[i].at)==8);
        check_refusal(base,-EIO);
        absent(base,".migrate");
        assert(pwrite(fd,&invalid[i].previous,8,invalid[i].at)==8);
    }
    assert(!close(fd));
    name(saved,part,".saved");
    assert(!rename(part,saved));
    check_refusal(base,-ENOENT);
    assert(!symlink(saved,part));
    check_refusal(base,-ELOOP);
    assert(!unlink(part) && !rename(saved,part));
    absent(base,".migrate");
    puts("PASS: format 400 rejects duplicate mappings, reserved slots, out-of-range entries, missing parts and symlinks");
}

static void check_aliases(const char *root)
{
    char base[4096], part[4096], alias[4096];
    const char *suffixes[]={"",".1",".txn"};
    for (size_t i=0;i<sizeof(suffixes)/sizeof(*suffixes);i++)
    {
        char case_name[32];
        snprintf(case_name,sizeof(case_name),"/alias-400-%zu",i);
        name(base,root,case_name);
        // Both .0 and .1 are full-sized logical parts and can share an
        // identical valid index, so malformed lengths cannot mask an alias.
        free(fixture(base,2*MIB,0));
        part_name(part,base,0);
        name(alias,base,suffixes[i]);
        if (i<2) assert(!unlink(alias));
        assert(!link(part,alias));
        uint64_t before[5], after[5];
        hashes(base,2*MIB,before);
        check_refusal(base,-EIO);
        hashes(base,2*MIB,after);
        assert(!memcmp(before,after,sizeof(before)));
        absent(base,".migrate");
    }
    puts("PASS: main, part and transaction-journal inode aliases are refused before the retry marker");
}

static void check_unexpected_part(const char *root)
{
    char base[4096], first[4096], extra[4096], output[4096], marker[4096];
    name(base,root,"/extra-part-400");
    unsigned char *expected=fixture(base,SPLIT,0);
    part_name(first,base,0);
    part_name(extra,base,9); // Outside both the old parts and the new leaf range.
    part_name(output,base,2);
    assert(!link(first,extra));
    uint64_t before[3], after[3];
    hashes(base,SPLIT,before);
    check_refusal(base,-EEXIST);
    absent(base,".migrate");
    absent(base,".2");
    hashes(base,SPLIT,after);
    assert(!memcmp(before,after,sizeof(before)) && hash_file(extra)==before[1]);

    // A matching marker permits retry cleanup only for the reserved outputs.
    char header[BLOCK];
    int fd=open(base,O_RDONLY);
    assert(fd>=0 && read(fd,header,sizeof(header))==sizeof(header) && !close(fd));
    name(marker,base,".migrate");
    write_new(marker,header,sizeof(header));
    write_new(output,"leftover",8);
    uint64_t marker_hash=hash_file(marker), output_hash=hash_file(output);
    check_refusal(base,-EEXIST);
    hashes(base,SPLIT,after);
    assert(!memcmp(before,after,sizeof(before)) && hash_file(extra)==before[1]);
    assert(hash_file(marker)==marker_hash && hash_file(output)==output_hash);

    // Even an owned output name must not alias a legacy inode.
    assert(!unlink(extra) && !unlink(output) && !link(first,output));
    check_refusal(base,-EIO);
    hashes(base,SPLIT,after);
    assert(!memcmp(before,after,sizeof(before)) && hash_file(output)==before[1]);
    assert(hash_file(marker)==marker_hash);

    assert(!unlink(output));
    write_new(output,"leftover",8);
    check_image(base,expected);
    hashes(base,SPLIT,after);
    assert(!memcmp(before+1,after+1,sizeof(before)-sizeof(*before)));
    free(expected);
    absent(base,".migrate");
    puts("PASS: unexpected canonical part names are refused before marker or retry changes");
}

int main(int argc,char **argv)
{
    assert(argc==2);
    char base[4096], path[4096];

    name(base,argv[1],"/odd-400");
    free(fixture(base,3*MIB,0));
    uint64_t odd_before[4], odd_after[4];
    hashes(base,3*MIB,odd_before);
    check_refusal(base,-EINVAL);
    hashes(base,3*MIB,odd_after);
    assert(!memcmp(odd_before,odd_after,sizeof(odd_before)));
    absent(base,".migrate");
    absent(base,".3");
    puts("PASS: odd split is refused without changing format 400");

    name(base,argv[1],"/aligned-400");
    check_success(base,SPLIT,0);
    name(base,argv[1],"/more-parts-400");
    check_success(base,2*MIB,0);
    name(base,argv[1],"/sparse-400");
    check_success(base,SPLIT,1);
    puts("PASS: even split converts in place, preserving sparse holes, partial tails and all original parts across remounts");

    name(base,argv[1],"/locked-400");
    unsigned char *expected=fixture(base,SPLIT,0);
    int held=open(base,O_RDONLY);
    assert(held>=0 && !flock(held,LOCK_EX|LOCK_NB));
    check_refusal(base,-EWOULDBLOCK);
    absent(base,".migrate");
    assert(!close(held));
    check_image(base,expected);
    free(expected);
    puts("PASS: a legacy main-inode lock blocks conversion");

    name(base,argv[1],"/retry-400");
    expected=fixture(base,SPLIT,0);
    part_name(path,base,2);
    write_new(path,"leftover",8);
    uint64_t leftover=hash_file(path);
    check_refusal(base,-EEXIST);
    assert(hash_file(path)==leftover);
    absent(base,".migrate");
    char header[BLOCK], marker[4096];
    int fd=open(base,O_RDONLY);
    assert(fd>=0 && read(fd,header,sizeof(header))==sizeof(header) && !close(fd));
    name(marker,base,".migrate");
    write_new(marker,header,sizeof(header));
    check_image(base,expected);
    free(expected);
    absent(base,".migrate");
    puts("PASS: an interrupted conversion only replaces its own extra parts on retry");

    check_invalid(argv[1]);
    check_aliases(argv[1]);
    check_unexpected_part(argv[1]);

    for (enum fault failure=WRITE_ENOSPC;failure<=CORRUPT_WRITE;failure++)
    {
        char suffix[32];
        snprintf(suffix,sizeof(suffix),"/fault-400-%d",failure);
        name(base,argv[1],suffix);
        expected=fixture(base,SPLIT,0);
        uint64_t before[3], after[3];
        hashes(base,SPLIT,before);
        fault=failure; injected=0;
        check_refusal(base,failure==WRITE_ENOSPC ? -ENOSPC : -EIO);
        assert(injected);
        fault=NO_FAULT;
        hashes(base,SPLIT,after);
        assert(!memcmp(before,after,sizeof(before)));
        absent(base,".2");
        check_image(base,expected);
        free(expected);
        absent(base,".migrate");
    }
    puts("PASS: ENOSPC, fsync failure and silent leaf corruption preserve format 400 until retry");
    return 0;
}
