#ifndef ZVFS_DIRECTORY_H
#define ZVFS_DIRECTORY_H
/* Sorted compact index: one byte arena and one contiguous entry array. */
static int str_cmp(vfs_str_t a,vfs_str_t b) {
    size_t n=a.len<b.len?a.len:b.len; int c=n?memcmp(a.ptr,b.ptr,n):0;
    return c?c:(a.len>b.len)-(a.len<b.len);
}
static vfs_str_t index_key(const index_t *i,size_t p) { return vfs_str(i->names+i->items[p].off,i->items[p].len); }
static size_t index_lower(const index_t *i,vfs_str_t k) {
    size_t lo=0,hi=i->n; while(lo<hi) { size_t mid=lo+(hi-lo)/2; if(str_cmp(index_key(i,mid),k)<0) lo=mid+1; else hi=mid; } return lo;
}
static int index_has(const index_t *i,vfs_str_t k) { size_t p=index_lower(i,k); return p<i->n && !str_cmp(index_key(i,p),k); }
static void *reserve(void *p,size_t *cap,size_t need,size_t unit) {
    if(need<=*cap) return p;
    size_t n=*cap?*cap:32;
    while(n<need) { if(n>SIZE_MAX/2) {n=need;break;} n*=2; }
    if(n>SIZE_MAX/unit) return NULL;
    void *q=realloc(p,n*unit); if(!q) return NULL; *cap=n; return q;
}
static vfs_result_t index_add(index_t *i,vfs_str_t k) {
    if(i->used>SIZE_MAX-k.len-1 || i->n==SIZE_MAX) return VFS_NOMEM;
    entry *items=reserve(i->items,&i->cap,i->n+1,sizeof(entry));
    if(!items) return VFS_NOMEM; i->items=items;
    char *names=reserve(i->names,&i->space,i->used+k.len+1,1);
    if(!names) return VFS_NOMEM; i->names=names;
    i->items[i->n++]=(entry){i->used,k.len}; memcpy(i->names+i->used,k.ptr,k.len); i->used+=k.len; i->names[i->used++]=0; return VFS_OK;
}
/* Lifecycle calls are externally serialized. Sort context is only used here. */
static const index_t *sort_index;
static int entry_cmp(const void *a,const void *b) {
    const entry *x=a,*y=b; return str_cmp(vfs_str(sort_index->names+x->off,x->len),vfs_str(sort_index->names+y->off,y->len));
}
static int entry_type(const struct dirent *e,const char *path) {
    if(e->d_type!=DT_UNKNOWN) return e->d_type;
    struct stat st; if(stat(path,&st)) return DT_UNKNOWN;
    return S_ISDIR(st.st_mode)?DT_DIR:S_ISREG(st.st_mode)?DT_REG:DT_UNKNOWN;
}
static vfs_result_t walk(index_t *idx,char *path,size_t root,size_t len) {
    errno=0;
    DIR *d=opendir(path);
    if(!d) return errno==ENOTDIR?VFS_NOT_FOUND:errno?err(errno):VFS_IO;
    vfs_result_t r=VFS_OK;
    for(;;) {
        errno=0; struct dirent *e=readdir(d); if(!e) { if(errno) r=err(errno); break; }
        size_t n=strlen(e->d_name), off=len+(len!=root);
        if(off-root+n>KEY_MAX) continue;
        if(len!=root) path[len]='/';
        memcpy(path+off,e->d_name,n+1);
        vfs_str_t k=vfs_str(path+root,off+n-root);
        if(keyok(k,0)) { int type=entry_type(e,path); if(type==DT_REG) r=index_add(idx,k); else if(type==DT_DIR) r=walk(idx,path,root,off+n); }
        path[len]=0;
        if(r) break;
    }
    closedir(d); return r;
}
static vfs_result_t build_index(mount *m,index_t *out) {
    if(m->srclen>SIZE_MAX-KEY_MAX-2) return VFS_NOMEM;
    char *p=malloc(m->srclen+KEY_MAX+2); if(!p) return VFS_NOMEM;
    memcpy(p,m->source,m->srclen);
    p[m->srclen]='/'; p[m->srclen+1]=0;
    vfs_result_t r=walk(out,p,m->srclen+1,m->srclen+1);
    free(p);
    if(!r && out->n>1) { sort_index=out; qsort(out->items,out->n,sizeof(entry),entry_cmp); sort_index=NULL; }
    if(r) index_free(out); return r;
}
vfs_result_t vfs_refresh(vfs_t *f,vfs_mount_t id) {
    if(!f) return VFS_INVALID; mount *m=*find(f,id); if(!m) return VFS_NOT_FOUND; if(!m->dir) return VFS_INVALID;
    index_t next={0}; vfs_result_t r=build_index(m,&next); if(!r) { index_free(&m->index); m->index=next; } return r;
}
static vfs_result_t dirget(mount *m,vfs_str_t key,vfs_view_t *v) {
    if(!index_has(&m->index,key)) return VFS_NOT_FOUND;
    char local[2048]; size_t n=m->srclen+key.len+2; char *p=n<=sizeof local?local:malloc(n); if(!p) return VFS_NOMEM;
    memcpy(p,m->source,m->srclen); p[m->srclen]='/'; memcpy(p+m->srclen+1,key.ptr,key.len); p[n-1]=0;
    FILE *fp=fopen(p,"rb"); int e=errno; if(p!=local) free(p); if(!fp) return err(e);
    if(fseek(fp,0,SEEK_END)) { fclose(fp); return VFS_IO; }
    long end=ftell(fp);
    if(end<0 || (uintmax_t)end>SIZE_MAX || fseek(fp,0,SEEK_SET)) { fclose(fp); return VFS_IO; }
    size_t size=(size_t)end;
    void *data=malloc(size?size:1); if(!data) { fclose(fp); return VFS_NOMEM; }
    size_t got=fread(data,1,size,fp); int bad=got!=size || ferror(fp); fclose(fp);
    if(bad) { free(data); return VFS_IO; } v->data=data; v->size=size; v->owned=1; return VFS_OK;
}
#endif
