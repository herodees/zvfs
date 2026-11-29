#define _POSIX_C_SOURCE 200809L
#include "vfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do {if(!(x)){fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x);return 1;}}while(0)
#define OK(x) CHECK((x)==VFS_OK)
static int is(vfs_t *f,const char *p,const char *s){vfs_view_t v;if(vfs_view(f,vfs_str(p,strlen(p)),&v))return 0;int ok=v.size==strlen(s)&&!memcmp(v.data,s,v.size);vfs_view_release(&v);return ok;}
static int count(vfs_str_t k,void *ud){(void)k;(*(int*)ud)++;return 0;}
static void rmdb(const char *p){char lock[256];snprintf(lock,sizeof lock,"%s-lock",p);remove(p);remove(lock);}
int main(void){
    rmdb("core.mdb");rmdb("mod.mdb");rmdb("save.mdb");rmdb("new.mdb");
    vfs_t *f=vfs_create_mode(VFS_MODE_EDITOR);CHECK(f);vfs_mount_t core,mod,save,tmp;
    CHECK(vfs_mount_mdb(f,VFS_STR("missing"),VFS_STR("core.mdb"),0,0,0,&tmp)==VFS_NOT_FOUND);
    OK(vfs_mount_mdb(f,VFS_STR("assets"),VFS_STR("core.mdb"),100,1,16777216,&core));
    OK(vfs_put(f,VFS_STR("assets:/dir/Tree.png"),"core",4));OK(vfs_put(f,VFS_STR("assets:/dir/only"),"x",1));
    OK(vfs_unmount(f,core));OK(vfs_mount_mdb(f,VFS_STR("assets"),VFS_STR("core.mdb"),100,0,0,&core));
    OK(vfs_mount_mdb(f,VFS_STR("assets"),VFS_STR("mod.mdb"),100,1,16777216,&mod));OK(vfs_put(f,VFS_STR("assets:/dir/Tree.png"),"mod",3));OK(vfs_unmount(f,mod));
    OK(vfs_mount_mdb(f,VFS_STR("assets"),VFS_STR("mod.mdb"),100,0,0,&mod));CHECK(is(f,"assets:/dir/Tree.png","mod"));
    CHECK(vfs_exists(f,VFS_STR("assets:/dir/tree.png"))==VFS_NOT_FOUND);CHECK(vfs_exists(f,VFS_STR("Assets:/dir/Tree.png"))==VFS_NOT_FOUND);
    OK(vfs_mount_mdb(f,VFS_STR("assets"),VFS_STR("save.mdb"),-100,1,16777216,&save));OK(vfs_put(f,VFS_STR("assets:/dir/Tree.png"),"save",4));CHECK(is(f,"assets:/dir/Tree.png","save"));
    CHECK(vfs_mount_mdb(f,VFS_STR("assets"),VFS_STR("new.mdb"),0,1,0,&tmp)==VFS_BUSY);
    OK(vfs_delete(f,VFS_STR("assets:/dir/Tree.png")));CHECK(is(f,"assets:/dir/Tree.png","mod"));
    vfs_txn_t *t;OK(vfs_txn_begin(f,VFS_STR("assets"),&t));OK(vfs_txn_put(t,VFS_STR("dir/a"),"a",1));OK(vfs_txn_put(t,VFS_STR("dir/b"),"b",1));OK(vfs_txn_commit(t));
    OK(vfs_txn_begin(f,VFS_STR("assets"),&t));OK(vfs_txn_put(t,VFS_STR("abort"),"x",1));vfs_txn_abort(t);CHECK(vfs_exists(f,VFS_STR("assets:/abort"))==VFS_NOT_FOUND);
    OK(vfs_txn_begin(f,VFS_STR("assets"),&t));OK(vfs_txn_put(t,VFS_STR("abort"),"x",1));CHECK(vfs_txn_put(t,VFS_STR("../bad"),"x",1)==VFS_INVALID);CHECK(vfs_txn_commit(t)==VFS_INVALID);CHECK(vfs_exists(f,VFS_STR("assets:/abort"))==VFS_NOT_FOUND);
    vfs_view_t a,b;OK(vfs_view(f,VFS_STR("assets:/dir/a"),&a));OK(vfs_view(f,VFS_STR("assets:/dir/b"),&b));CHECK(a.internal&&b.internal&&!a.owned);CHECK(a.size==1&&*(const char*)a.data=='a');vfs_view_release(&b);vfs_view_release(&a);
    int n=0;OK(vfs_list(f,VFS_STR("assets:/dir/"),count,&n));CHECK(n==4);n=0;OK(vfs_list(f,VFS_STR("assets:/"),count,&n));CHECK(n==4);
    OK(vfs_put(f,VFS_STR("assets:/empty"),NULL,0));vfs_blob_t blob;OK(vfs_get(f,VFS_STR("assets:/empty"),&blob));CHECK(blob.size==0);vfs_blob_free(&blob);
    CHECK(vfs_replace(f,save,VFS_STR("missing-directory/new.mdb"),0)!=VFS_OK);CHECK(is(f,"assets:/dir/a","a"));OK(vfs_replace(f,save,VFS_STR("new.mdb"),16777216));CHECK(vfs_exists(f,VFS_STR("assets:/dir/a"))==VFS_NOT_FOUND);OK(vfs_put(f,VFS_STR("assets:/new"),"new",3));OK(vfs_replace(f,save,VFS_STR("save.mdb"),16777216));CHECK(is(f,"assets:/dir/a","a"));
    const char *bad[]={"assets:/","assets:/a//b","assets:/a/../b","assets:/a/./b","assets:/a/","assets:/a\\b","bad ns:/x","assets:/\xc0\x80"};for(size_t i=0;i<sizeof bad/sizeof *bad;i++)CHECK(vfs_path_validate(vfs_str(bad[i],strlen(bad[i])))==VFS_INVALID);
    FILE *fp=fopen("dev/Tree.png","wb");CHECK(fp);fputs("live",fp);fclose(fp);
    fp=fopen("dev/nested/empty","wb");CHECK(fp);fclose(fp);
    fp=fopen("dev/nested/binary","wb");CHECK(fp);CHECK(fwrite("a\r\n\0b",1,5,fp)==5);fclose(fp);
    OK(vfs_mount_dir(f,VFS_STR("dev"),VFS_STR("dev"),0,&tmp));CHECK(is(f,"dev:/Tree.png","live"));
    CHECK(vfs_exists(f,VFS_STR("dev:/tree.png"))==VFS_NOT_FOUND);
    CHECK(vfs_exists(f,VFS_STR("dev:/Nested/empty"))==VFS_NOT_FOUND);
    CHECK(vfs_exists(f,VFS_STR("dev:/nested"))==VFS_NOT_FOUND);
    CHECK(vfs_exists(f,VFS_STR("dev:/missing"))==VFS_NOT_FOUND);
    CHECK(vfs_mount_dir(f,VFS_STR("bad"),VFS_STR("missing-directory"),0,&core)==VFS_NOT_FOUND);
    CHECK(vfs_mount_dir(f,VFS_STR("bad"),VFS_STR("dev/Tree.png"),0,&core)==VFS_NOT_FOUND);
    OK(vfs_get(f,VFS_STR("dev:/nested/empty"),&blob));CHECK(blob.size==0);vfs_blob_free(&blob);
    OK(vfs_get(f,VFS_STR("dev:/nested/binary"),&blob));CHECK(blob.size==5&&!memcmp(blob.data,"a\r\n\0b",5));vfs_blob_free(&blob);
    fp=fopen("dev/Tree.png","wb");CHECK(fp);fputs("changed",fp);fclose(fp);CHECK(is(f,"dev:/Tree.png","changed"));
    n=0;OK(vfs_list(f,VFS_STR("dev:/"),count,&n));CHECK(n==3);
    n=0;OK(vfs_list(f,VFS_STR("dev:/nested/"),count,&n));CHECK(n==2);
    n=0;OK(vfs_list(f,VFS_STR("dev:/Nested/"),count,&n));CHECK(n==0);
    /* A slice deliberately excludes the following byte. */
    const char raw[]={'d','e','v',':','/','T','r','e','e','.','p','n','g','X'};
    OK(vfs_exists(f,vfs_str(raw,sizeof raw-1)));
    CHECK(vfs_path_validate(vfs_str("dev:/\xe2",6))==VFS_INVALID);
    CHECK(vfs_path_validate(vfs_str("dev:/a\0b",8))==VFS_INVALID);
    fp=fopen("dev/new","wb");CHECK(fp);fputs("new",fp);fclose(fp);
    CHECK(vfs_exists(f,VFS_STR("dev:/new"))==VFS_NOT_FOUND);
    OK(vfs_refresh(f,tmp));CHECK(is(f,"dev:/new","new"));
    remove("dev/new");OK(vfs_refresh(f,tmp));CHECK(vfs_exists(f,VFS_STR("dev:/new"))==VFS_NOT_FOUND);
    OK(vfs_unmount(f,tmp));remove("dev/Tree.png");remove("dev/nested/empty");remove("dev/nested/binary");

    vfs_destroy(f);f=vfs_create();CHECK(f);CHECK(vfs_mount_dir(f,VFS_STR("assets"),VFS_STR("."),0,&tmp)==VFS_READ_ONLY);vfs_destroy(f);rmdb("core.mdb");rmdb("mod.mdb");rmdb("save.mdb");rmdb("new.mdb");puts("PASS");return 0;
}
