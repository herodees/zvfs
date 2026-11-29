#define _POSIX_C_SOURCE 200809L
#include "vfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#include <sys/stat.h>
#endif
#define CHECK(x) do {if(!(x)){fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x);return 1;}}while(0)
#define OK(x) CHECK((x)==VFS_OK)
static int is(vfs_t *f,const char *p,const char *s){vfs_view_t v;if(vfs_view(f,p,&v))return 0;int ok=v.size==strlen(s)&&!memcmp(v.data,s,v.size);vfs_view_release(&v);return ok;}
static int count(const char *k,void *ud){(void)k;(*(int*)ud)++;return 0;}
static void rmdb(const char *p){char lock[256];snprintf(lock,sizeof lock,"%s-lock",p);remove(p);remove(lock);}
int main(void){
    rmdb("core.mdb");rmdb("mod.mdb");rmdb("save.mdb");rmdb("new.mdb");
    vfs_t *f=vfs_create_mode(VFS_MODE_EDITOR);CHECK(f);vfs_mount_t core,mod,save,tmp;
    OK(vfs_mount_mdb(f,"assets","core.mdb",100,1,16777216,&core));
    OK(vfs_put(f,"assets:/dir/Tree.png","core",4));OK(vfs_put(f,"assets:/dir/only","x",1));
    OK(vfs_unmount(f,core));OK(vfs_mount_mdb(f,"assets","core.mdb",100,0,0,&core));
    OK(vfs_mount_mdb(f,"assets","mod.mdb",100,1,16777216,&mod));OK(vfs_put(f,"assets:/dir/Tree.png","mod",3));OK(vfs_unmount(f,mod));
    OK(vfs_mount_mdb(f,"assets","mod.mdb",100,0,0,&mod));CHECK(is(f,"assets:/dir/Tree.png","mod"));
    CHECK(vfs_exists(f,"assets:/dir/tree.png")==VFS_NOT_FOUND);CHECK(vfs_exists(f,"Assets:/dir/Tree.png")==VFS_NOT_FOUND);
    CHECK(vfs_mount_mdb(f,"alias","./core.mdb",1,0,0,&tmp)==VFS_BUSY);
    vfs_t *other=vfs_create();CHECK(other);CHECK(vfs_mount_mdb(other,"alias","core.mdb",1,0,0,&tmp)==VFS_BUSY);vfs_destroy(other);
    OK(vfs_mount_mdb(f,"assets","save.mdb",-100,1,16777216,&save));OK(vfs_put(f,"assets:/dir/Tree.png","save",4));CHECK(is(f,"assets:/dir/Tree.png","save"));
    CHECK(vfs_mount_mdb(f,"assets","new.mdb",0,1,0,&tmp)==VFS_BUSY);
    OK(vfs_delete(f,"assets:/dir/Tree.png"));CHECK(is(f,"assets:/dir/Tree.png","mod"));
    vfs_txn_t *t;OK(vfs_txn_begin(f,"assets",&t));OK(vfs_txn_put(t,"dir/a","a",1));OK(vfs_txn_put(t,"dir/b","b",1));OK(vfs_txn_commit(t));
    OK(vfs_txn_begin(f,"assets",&t));OK(vfs_txn_put(t,"abort","x",1));vfs_txn_abort(t);CHECK(vfs_exists(f,"assets:/abort")==VFS_NOT_FOUND);
    OK(vfs_txn_begin(f,"assets",&t));OK(vfs_txn_put(t,"abort","x",1));CHECK(vfs_txn_put(t,"../bad","x",1)==VFS_INVALID);CHECK(vfs_txn_commit(t)==VFS_INVALID);CHECK(vfs_exists(f,"assets:/abort")==VFS_NOT_FOUND);
    vfs_view_t a,b;OK(vfs_view(f,"assets:/dir/a",&a));OK(vfs_view(f,"assets:/dir/b",&b));CHECK(a.internal&&b.internal&&!a.owned);CHECK(a.size==1&&*(const char*)a.data=='a');vfs_view_release(&b);vfs_view_release(&a);
    int n=0;OK(vfs_list(f,"assets:/dir/",count,&n));CHECK(n==4);n=0;OK(vfs_list(f,"assets:/",count,&n));CHECK(n==4);
    OK(vfs_put(f,"assets:/empty",NULL,0));vfs_blob_t blob;OK(vfs_get(f,"assets:/empty",&blob));CHECK(blob.size==0);vfs_blob_free(&blob);
    CHECK(vfs_replace(f,save,"missing-directory/new.mdb",0)!=VFS_OK);CHECK(is(f,"assets:/dir/a","a"));OK(vfs_replace(f,save,"new.mdb",16777216));CHECK(vfs_exists(f,"assets:/dir/a")==VFS_NOT_FOUND);OK(vfs_put(f,"assets:/new","new",3));OK(vfs_replace(f,save,"save.mdb",16777216));CHECK(is(f,"assets:/dir/a","a"));
    const char *bad[]={"assets:/","assets:/a//b","assets:/a/../b","assets:/a/./b","assets:/a/","assets:/a\\b","bad ns:/x","assets:/\xc0\x80"};for(size_t i=0;i<sizeof bad/sizeof *bad;i++)CHECK(vfs_path_validate(bad[i])==VFS_INVALID);
#ifndef _WIN32
    mkdir("dev",0700);FILE *fp=fopen("dev/Tree.png","wb");CHECK(fp);fputs("live",fp);fclose(fp);OK(vfs_mount_dir(f,"dev","dev",0,&tmp));CHECK(is(f,"dev:/Tree.png","live"));CHECK(vfs_exists(f,"dev:/tree.png")==VFS_NOT_FOUND);fp=fopen("dev/Tree.png","wb");CHECK(fp);fputs("changed",fp);fclose(fp);CHECK(is(f,"dev:/Tree.png","changed"));symlink("../core.mdb","dev/link");CHECK(vfs_exists(f,"dev:/link")==VFS_NOT_FOUND);n=0;OK(vfs_list(f,"dev:/",count,&n));CHECK(n==1);OK(vfs_unmount(f,tmp));unlink("dev/link");remove("dev/Tree.png");rmdir("dev");
#endif
    vfs_destroy(f);f=vfs_create();CHECK(f);CHECK(vfs_mount_dir(f,"assets",".",0,&tmp)==VFS_READ_ONLY);vfs_destroy(f);rmdb("core.mdb");rmdb("mod.mdb");rmdb("save.mdb");rmdb("new.mdb");puts("PASS");return 0;
}
