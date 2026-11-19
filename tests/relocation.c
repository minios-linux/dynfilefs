#define _GNU_SOURCE
#include "../storage.h"
#include "../reclaim.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MIB (1024*1024)
static void path(char *out, size_t size, const char *root, const char *suffix)
{ assert(snprintf(out,size,"%s/%s",root,suffix)<(int)size); }
static struct storage *open_store(const char *name)
{
    struct storage *s=NULL;
    assert(!storage_open(&s,name,8*MIB,0,64*1024,NULL,NULL,0,0));
    return s;
}
static void write_block(struct storage *s,char value,off_t offset)
{
    char block[4096];memset(block,value,sizeof(block));
    assert(storage_write(s,block,sizeof(block),offset)==sizeof(block));
}
static void check_block(struct storage *s,char value,off_t offset)
{
    char block[4096],expected[4096];memset(expected,value,sizeof(expected));
    assert(storage_read(s,block,sizeof(block),offset)==sizeof(block));
    assert(!memcmp(block,expected,sizeof(block)));
}
static void compact(struct storage *s)
{
    struct reclaim_request r={.flags=RECLAIM_COMPACT};
    do { assert(!storage_reclaim(s,&r)); } while (!r.done);
}
static void check_rename(const char *root)
{
    char old[4096],moved[4096],image[4096],destination[4096],companion[4096];
    path(old,sizeof(old),root,"old");path(moved,sizeof(moved),root,"moved");assert(!mkdir(old,0700));
    path(image,sizeof(image),old,"disk");path(destination,sizeof(destination),moved,"disk");
    struct storage *s=open_store(image);write_block(s,'A',0);assert(!storage_finish(s));storage_close(s);
    s=open_store(image);
    assert(!rename(old,moved));assert(!mkdir(old,0700));
    // A replacement at the previous pathname must not receive any new store files.
    for(int i=0;i<48;i++) write_block(s,'B',MIB+i*4096);
    assert(!storage_sync(s));assert(!storage_snapshot_create(s,"saved"));
    assert(!storage_discard(s,MIB,16*4096));compact(s);
    assert(!storage_finish(s));storage_close(s);
    path(companion,sizeof(companion),old,"disk.log");assert(access(companion,F_OK));
    path(companion,sizeof(companion),old,"disk.0");assert(access(companion,F_OK));
    s=open_store(destination);check_block(s,'A',0);check_block(s,0,MIB);
    assert(!storage_finish(s));storage_close(s);
    path(companion,sizeof(companion),moved,"disk.lock");assert(access(companion,F_OK));
    puts("PASS: renamed storage directory stays pinned through lazy parts, journal, rollback, discard, compact and clean close");
}
static void check_chroot(const char *root)
{
    if(geteuid()) { puts("SKIP: root-change regression requires root (no /proc inside new root)");return; }
    char directory[4096],empty[4096],image[4096];
    path(directory,sizeof(directory),root,"rooted-store");path(empty,sizeof(empty),root,"empty-root");
    assert(!mkdir(directory,0700) && !mkdir(empty,0700));path(image,sizeof(image),directory,"disk");
    struct storage *s=open_store(image);write_block(s,'A',0);assert(!storage_finish(s));storage_close(s);
    pid_t pid=fork();assert(pid>=0);
    if(!pid)
    {
        s=open_store(image);assert(!chroot(empty) && !chdir("/"));
        assert(access("/proc",F_OK) && access(image,F_OK));
        for(int i=0;i<48;i++)write_block(s,'C',MIB+i*4096);
        assert(!storage_sync(s));assert(!storage_snapshot_create(s,"saved"));
        assert(!storage_snapshot_delete(s,"saved"));assert(!storage_discard(s,MIB,4096));compact(s);
        assert(!storage_finish(s));storage_close(s);_exit(0);
    }
    int status;assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    s=open_store(image);check_block(s,'A',0);check_block(s,0,MIB);check_block(s,'C',MIB+4096);
    assert(!storage_finish(s));storage_close(s);
    puts("PASS: changed process root without /proc retains checkpoint, new parts, rollback controls and clean publication");
}
int main(int argc,char **argv)
{
    assert(argc==2);check_rename(argv[1]);check_chroot(argv[1]);return 0;
}
