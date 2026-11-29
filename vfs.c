#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "vfs.h"
#include "lmdb.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include <dirent.h>
#define KEY_MAX 511
typedef struct { size_t off, len; } entry;
typedef struct { entry *items; size_t n, cap; char *names; size_t used, space; } index_t;
static void index_free(index_t *i) { free(i->items); free(i->names); memset(i,0,sizeof *i); }
typedef struct mount {
    struct mount *next, *bucket_next;
    char *ns, * source;
    size_t nslen, srclen;
    index_t index;
    int priority, writable, dir;
    vfs_mount_t id;
    MDB_env *env;
    MDB_dbi db;
} mount;
struct vfs {
    mount *head;
    mount *buckets[64];
    uint64_t next;
    vfs_mode_t mode;
};
struct vfs_txn {
    MDB_txn *raw;
    mount *m;
    vfs_result_t failed;
};
/* Path validation */
static char *copystr(vfs_str_t s) {
    if (s.len == SIZE_MAX) return NULL;
    char *p = malloc(s.len + 1);
    if (p) { memcpy(p,s.ptr,s.len); p[s.len]=0; }
    return p;
}
static int sourceok(vfs_str_t s) { return s.ptr && s.len && s.len < SIZE_MAX && !memchr(s.ptr,0,s.len); }

static int nameok(const char *s, size_t n) {
    if (!s || !n) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static int utf8(const unsigned char *s, size_t len) {
    const unsigned char *end = s + len;
    while (s < end) {
        unsigned c = * s++, n = 0, min = 0;
        if (c < 128) continue;
        if (c >= 194 && c <= 223) {
            n = 1;
            min = 128;
            c &= 31;
        } else if (c >= 224 && c <= 239) {
            n = 2;
            min = 2048;
            c &= 15;
        } else if (c >= 240 && c <= 244) {
            n = 3;
            min = 65536;
            c &= 7;
        } else return 0;
        while (n--) {
            if (s == end || ( * s & 192) != 128) return 0;
            c = (c << 6) | ( * s++ & 63);
        }
        if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return 0;
    }
    return 1;
}

static int keyok(vfs_str_t k, int prefix) {
    if (!k.len) return prefix;
    if (!k.ptr || k.len > KEY_MAX || !utf8((const unsigned char *)k.ptr,k.len)) return 0;
    size_t start=0;
    for (size_t i=0;i<=k.len;i++) {
        if (i<k.len && k.ptr[i]!='/') {
            unsigned char c=k.ptr[i]; if(c<32 || c=='\\' || c==':') return 0;
            continue;
        }
        size_t n=i-start;
        if (!n) return prefix && i==k.len;
        if ((n==1 && k.ptr[start]=='.') || (n==2 && k.ptr[start]=='.' && k.ptr[start+1]=='.')) return 0;
        start=i+1;
    }
    return 1;
}
static int parse(vfs_str_t p, size_t *n, vfs_str_t *k, int prefix) {
    if (!p.ptr || p.len<3) return 0;
    const char *c=memchr(p.ptr,':',p.len);
    if (!c) return 0;
    *n=(size_t)(c-p.ptr);
    if (p.len-*n<2 || c[1]!='/' || !nameok(p.ptr,*n)) return 0;
    *k=vfs_str(c+2,p.len-*n-2);
    return keyok(*k,prefix);
}
vfs_result_t vfs_path_validate(vfs_str_t p) { size_t n; vfs_str_t k; return parse(p,&n,&k,0)?VFS_OK:VFS_INVALID; }

/* Registry and lifecycle */
static int matches(mount *m, const char * s, size_t n) {
    return m->nslen == n && !memcmp(m->ns, s, n);
}

/* Small namespace hash table; rebuild only on mount mutations. */
static size_t bucket(const char *s,size_t n) {
    uint64_t h=UINT64_C(14695981039346656037);
    for(size_t i=0;i<n;i++) h=(h^(unsigned char)s[i])*UINT64_C(1099511628211);
    return (size_t)(h & 63);
}
static void rebuild(vfs_t *f) {
    mount **tails[64];
    for(size_t i=0;i<64;i++) { f->buckets[i]=NULL; tails[i]=&f->buckets[i]; }
    for(mount *m=f->head;m;m=m->next) {
        size_t b=bucket(m->ns,m->nslen); *tails[b]=m; tails[b]=&m->bucket_next; m->bucket_next=NULL;
    }
}
static vfs_result_t err(int e) {
    if (!e) return VFS_OK;
    if (e == MDB_NOTFOUND || e == ENOENT) return VFS_NOT_FOUND;
    if (e == MDB_MAP_FULL) return VFS_MAP_FULL;
    if (e == ENOMEM) return VFS_NOMEM;
    if (e == MDB_BAD_VALSIZE || e == EINVAL) return VFS_INVALID;
    return VFS_IO;
}

static void closemount(mount *m) {
    if (m->env) mdb_env_close(m->env);
    index_free(&m->index);
    free(m->ns);
    free(m->source);
    free(m);
}

vfs_t *vfs_create_mode(vfs_mode_t mode) {
    if (mode != VFS_MODE_GAME && mode != VFS_MODE_EDITOR) return NULL;
    vfs_t *f = calloc(1, sizeof * f);
    if (f) {
        f->next = 1;
        f->mode = mode;
    }
    return f;
}

vfs_t *vfs_create(void) {
    return vfs_create_mode(VFS_MODE_GAME);
}

void vfs_destroy(vfs_t *f) {
    if (f) {
        while (f->head) {
            mount *m = f->head;
            f->head = m->next;
            closemount(m);
        }
        free(f);
    }
}
/* Mount management */
static vfs_result_t build_index(mount *m, index_t *out);
static vfs_result_t make(vfs_str_t ns, vfs_str_t src, int pr, int wr, int dir, size_t map, mount * * out) {
    mount *m = calloc(1, sizeof * m);
    if (!m) return VFS_NOMEM;
    m->ns = copystr(ns);
    m->nslen=ns.len; m->srclen=src.len;
    m->source = copystr(src);
    m->priority = pr;
    m->writable = wr;
    m->dir = dir;
    if (!m->ns || !m->source) {
        closemount(m);
        return VFS_NOMEM;
    }
    if (dir) {
        vfs_result_t r = build_index(m, &m->index);
        if (r) {
            closemount(m);
            return r;
        }
    } else {
        int e = mdb_env_create( & m->env);
        if (!e && map) e = mdb_env_set_mapsize(m->env, map);
        if (!e) e = mdb_env_open(m->env, m->source, MDB_NOSUBDIR | MDB_NOTLS | (wr ? 0 : MDB_RDONLY), 0644);
        MDB_txn *t = NULL;
        if (!e) e = mdb_txn_begin(m->env, NULL, MDB_RDONLY, & t);
        if (!e) e = mdb_dbi_open(t, NULL, 0, & m->db);
        if (!e) {
            e = mdb_txn_commit(t);
            t = NULL;
        }
        if (t) mdb_txn_abort(t);
        if (e) {
            closemount(m);
            return err(e);
        }

    }
    * out = m;
    return VFS_OK;
}

static vfs_result_t add(vfs_t *f, vfs_str_t ns, vfs_str_t src, int pr, int wr, int dir, size_t map, vfs_mount_t * id) {
    if (!f || !sourceok(src) || !id || !nameok(ns.ptr, ns.len)) return VFS_INVALID;
    if (dir && f->mode != VFS_MODE_EDITOR) return VFS_READ_ONLY;
    if (wr) for (mount *m = f->head; m; m = m->next) if (m->writable && matches(m,ns.ptr,ns.len)) return VFS_BUSY;
    if (!f->next) return VFS_BUSY;
    mount *m;
    vfs_result_t r = make(ns, src, pr, wr, dir, map, & m);
    if (r) return r;
    m->id = f->next++;
    mount * * at = & f->head;
    while ( * at && (( * at)->writable > wr || (( * at)->writable == wr && ( * at)->priority > pr))) at = & ( * at)->next;
    m->next = * at;
    * at = m;
    rebuild(f);
    * id = m->id;
    return VFS_OK;
}

vfs_result_t vfs_mount_mdb(vfs_t *f, vfs_str_t n, vfs_str_t s, int p, int w, size_t map, vfs_mount_t * id) {
    return add(f, n, s, p, !!w, 0, map, id);
}

vfs_result_t vfs_mount_dir(vfs_t *f, vfs_str_t n, vfs_str_t s, int p, vfs_mount_t * id) {
    return add(f, n, s, p, 0, 1, 0, id);
}

static mount * * find(vfs_t *f, vfs_mount_t id) {
    mount * * p = & f->head;
    while ( * p && ( * p)->id != id) p = & ( * p)->next;
    return p;
}

vfs_result_t vfs_unmount(vfs_t *f, vfs_mount_t id) {
    if (!f) return VFS_INVALID;
    mount * * p = find(f, id);
    if (! * p) return VFS_NOT_FOUND;
    mount *m = * p;
    * p = m->next;
    rebuild(f);
    closemount(m);
    return VFS_OK;
}

vfs_result_t vfs_replace(vfs_t *f, vfs_mount_t id, vfs_str_t src, size_t map) {
    if (!f || !sourceok(src)) return VFS_INVALID;
    mount * * p = find(f, id), * old = * p, * m;
    if (!old) return VFS_NOT_FOUND;
    if (old->dir) return VFS_INVALID;
    vfs_result_t r = make(vfs_str(old->ns,old->nslen), src, old->priority, old->writable, 0, map, & m);
    if (r) return r;
    m->id = id;
    m->next = old->next;
    * p = m;
    rebuild(f);
    closemount(old);
    return VFS_OK;
}

static vfs_result_t dirget(mount *m, vfs_str_t key, vfs_view_t *v);

/* Blob reads and ownership */
vfs_result_t vfs_view(vfs_t *f, vfs_str_t p, vfs_view_t * v) {
    size_t n;
    vfs_str_t k;
    if (!v) return VFS_INVALID;
    memset(v, 0, sizeof * v);
    if (!f || !parse(p, & n, & k, 0)) return VFS_INVALID;
    for (mount *m = f->buckets[bucket(p.ptr,n)]; m; m = m->bucket_next) if (matches(m, p.ptr, n)) {
        if (m->dir) {
            vfs_result_t r = dirget(m, k, v);
            if (r != VFS_NOT_FOUND) return r;
            continue;
        }
        MDB_txn *t = NULL;
        MDB_val key = { k.len, (void *) k.ptr }, val;
        int e = mdb_txn_begin(m->env, NULL, MDB_RDONLY, & t);
        if (!e) e = mdb_get(t, m->db, & key, & val);
        if (!e) {
            v->data = val.mv_data;
            v->size = val.mv_size;
            v->internal = t;
            return VFS_OK;
        }
        if (t) mdb_txn_abort(t);
        if (e != MDB_NOTFOUND) return err(e);
    }
    return VFS_NOT_FOUND;
}

void vfs_view_release(vfs_view_t * v) {
    if (v) {
        if (v->owned) free((void * ) v->data);
        else if (v->internal) mdb_txn_abort(v->internal);
        memset(v, 0, sizeof * v);
    }
}

void vfs_blob_free(vfs_blob_t * b) {
    if (b) {
        free(b->data);
        memset(b, 0, sizeof * b);
    }
}

vfs_result_t vfs_get(vfs_t *f, vfs_str_t p, vfs_blob_t * b) {
    if (!b) return VFS_INVALID;
    memset(b, 0, sizeof * b);
    vfs_view_t v;
    vfs_result_t r = vfs_view(f, p, & v);
    if (r) return r;
    if (v.owned) {
        b->data = (void * ) v.data;
        b->size = v.size;
        return VFS_OK;
    }
    b->data = malloc(v.size ? v.size : 1);
    if (!b->data) r = VFS_NOMEM;
    else {
        b->size = v.size;
        if (v.size) memcpy(b->data, v.data, v.size);
    }
    vfs_view_release( & v);
    return r;
}

static int index_has(const index_t *i, vfs_str_t k);
vfs_result_t vfs_exists(vfs_t *f, vfs_str_t p) {
    size_t n; vfs_str_t k;
    if (!f || !parse(p,&n,&k,0)) return VFS_INVALID;
    for (mount *m=f->head;m;m=m->next) if(matches(m,p.ptr,n)) {
        if(m->dir) { if(index_has(&m->index,k)) return VFS_OK; continue; }
        MDB_txn *t=NULL; MDB_val key={k.len,(void *)k.ptr}, val;
        int e=mdb_txn_begin(m->env,NULL,MDB_RDONLY,&t);
        if(!e) e=mdb_get(t,m->db,&key,&val);
        if(t) mdb_txn_abort(t);
        if(e!=MDB_NOTFOUND) return err(e);
    }
    return VFS_NOT_FOUND;
}

/* Write transactions */
static vfs_result_t begin(vfs_t *f, const char * ns, size_t n, vfs_txn_t * * out) {
    if (!out) return VFS_INVALID;
    * out = NULL;
    if (!f || !ns || !nameok(ns, n)) return VFS_INVALID;
    int found = 0;
    for (mount *m = f->buckets[bucket(ns,n)]; m; m = m->bucket_next) if (matches(m, ns, n)) {
        found = 1;
        if (!m->writable) continue;
        vfs_txn_t *t = calloc(1, sizeof * t);
        if (!t) return VFS_NOMEM;
        t->m = m;
        int e = mdb_txn_begin(m->env, NULL, 0, & t->raw);
        if (e) {
            free(t);
            return err(e);
        }
        * out = t;
        return VFS_OK;
    }
    return found ? VFS_READ_ONLY : VFS_NOT_FOUND;
}

vfs_result_t vfs_txn_begin(vfs_t *f, vfs_str_t ns, vfs_txn_t * * out) {
    return begin(f, ns.ptr, ns.len, out);
}

static vfs_result_t txnop(vfs_txn_t *t, vfs_str_t k, const void * data, size_t size, int del) {
    if (!t) return VFS_INVALID;
    if (t->failed) return t->failed;
    if (!keyok(k, 0) || (!data && size)) return t->failed = VFS_INVALID;
    MDB_val key = { k.len, (void *) k.ptr }, val = { size, (void * )(data ? data : "") };
    vfs_result_t r = err(del ? mdb_del(t->raw, t->m->db, & key, NULL) : mdb_put(t->raw, t->m->db, & key, & val, 0));
    if (r && r != VFS_NOT_FOUND) t->failed = r;
    return r;
}

vfs_result_t vfs_txn_put(vfs_txn_t *t, vfs_str_t k, const void * d, size_t n) {
    return txnop(t, k, d, n, 0);
}

vfs_result_t vfs_txn_delete(vfs_txn_t *t, vfs_str_t k) {
    return txnop(t, k, NULL, 0, 1);
}

void vfs_txn_abort(vfs_txn_t *t) {
    if (t) {
        mdb_txn_abort(t->raw);
        free(t);
    }
}

vfs_result_t vfs_txn_commit(vfs_txn_t *t) {
    if (!t) return VFS_INVALID;
    vfs_result_t r = t->failed;
    if (r) mdb_txn_abort(t->raw);
    else r = err(mdb_txn_commit(t->raw));
    free(t);
    return r;
}

static vfs_result_t writeop(vfs_t *f, vfs_str_t p, const void * d, size_t s, int del) {
    size_t n;
    vfs_str_t k;
    if (!parse(p, & n, & k, 0) || (!d && s)) return VFS_INVALID;
    vfs_txn_t *t;
    vfs_result_t r = begin(f, p.ptr, n, & t);
    if (r) return r;
    r = txnop(t, k, d, s, del);
    if (r) {
        vfs_txn_abort(t);
        return r;
    }
    return vfs_txn_commit(t);
}

vfs_result_t vfs_put(vfs_t *f, vfs_str_t p, const void * d, size_t s) {
    return writeop(f, p, d, s, 0);
}

vfs_result_t vfs_delete(vfs_t *f, vfs_str_t p) {
    return writeop(f, p, NULL, 0, 1);
}
#include "vfs_directory.h"

/* Merge sorted cursors without copying keys or allocating per asset. */
typedef struct { mount *m; MDB_txn *t; MDB_cursor *c; size_t pos; vfs_str_t key; int active; } iter;
static vfs_result_t advance(iter *it, vfs_str_t prefix, int first) {
    it->active=0;
    for (;;) {
        if (it->m->dir) {
            index_t *idx=&it->m->index;
            if(first) it->pos=index_lower(idx,prefix); else it->pos++;
            if(it->pos>=idx->n) return VFS_OK;
            it->key=index_key(idx,it->pos);
        } else {
            MDB_val k={prefix.len,(void *)prefix.ptr}, val;
            int e=mdb_cursor_get(it->c,&k,&val,first?(prefix.len?MDB_SET_RANGE:MDB_FIRST):MDB_NEXT);
            if(e==MDB_NOTFOUND) return VFS_OK;
            if(e) return err(e);
            it->key=vfs_str(k.mv_data,k.mv_size);
        }
        if(it->key.len<prefix.len || (prefix.len && memcmp(it->key.ptr,prefix.ptr,prefix.len))) return VFS_OK;
        if(it->m->dir || keyok(it->key,0)) { it->active=1; return VFS_OK; }
        first=0;
    }
}
vfs_result_t vfs_list(vfs_t *f,vfs_str_t p,vfs_list_fn cb,void *ud) {
    size_t n,count=0; vfs_str_t k;
    if(!f || !cb || !parse(p,&n,&k,1)) return VFS_INVALID;
    for(mount *m=f->buckets[bucket(p.ptr,n)];m;m=m->bucket_next) if(matches(m,p.ptr,n)) count++;
    if(!count) return VFS_NOT_FOUND;
    iter *a=calloc(count,sizeof *a); if(!a) return VFS_NOMEM;
    size_t j=0; vfs_result_t r=VFS_OK;
    for(mount *m=f->buckets[bucket(p.ptr,n)];m && !r;m=m->bucket_next) if(matches(m,p.ptr,n)) {
        iter *it=&a[j++]; it->m=m;
        if(!m->dir) { int e=mdb_txn_begin(m->env,NULL,MDB_RDONLY,&it->t); if(!e) e=mdb_cursor_open(it->t,m->db,&it->c); r=err(e); }
        if(!r) r=advance(it,k,1);
    }
    while(!r) {
        size_t best=count;
        for(size_t i=0;i<count;i++) if(a[i].active && (best==count || str_cmp(a[i].key,a[best].key)<0)) best=i;
        if(best==count) break;
        char prev[KEY_MAX]; size_t len=a[best].key.len; memcpy(prev,a[best].key.ptr,len);
        vfs_str_t key=vfs_str(prev,len);
        if(cb(key,ud)) break;
        for(size_t i=0;i<count && !r;i++) if(a[i].active && !str_cmp(a[i].key,key)) r=advance(&a[i],k,0);
    }
    for(size_t i=0;i<j;i++) { if(a[i].c) mdb_cursor_close(a[i].c); if(a[i].t) mdb_txn_abort(a[i].t); }
    free(a); return r;
}
