#define _POSIX_C_SOURCE 200809L
#include "vfs.h"
#include "lmdb.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#endif
#define KEY_MAX 511
/* Process-wide identity registry; lifecycle synchronization is caller-owned. */
typedef struct mount {
    struct mount *next, * global;
    char *ns, * source;
    int priority, writable, dir;
    vfs_mount_t id;
    MDB_env *env;
    MDB_dbi db;
#ifdef _WIN32
    DWORD volume, hi, lo;
#else
    dev_t dev;
    ino_t ino;
    int root;
#endif
} mount;
static mount *opened;
struct vfs {
    mount *head;
    uint64_t next;
    vfs_mode_t mode;
};
struct vfs_txn {
    MDB_txn *raw;
    mount *m;
    vfs_result_t failed;
};
/* Path validation */
static char *copystr(const char * s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static int nameok(const char *s, size_t n) {
    if (!n) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static int utf8(const unsigned char *s) {
    while ( * s) {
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
            if (( * s & 192) != 128) return 0;
            c = (c << 6) | ( * s++ & 63);
        }
        if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return 0;
    }
    return 1;
}

static int keyok(const char *s, int prefix) {
    if (!s || strlen(s) > KEY_MAX || !utf8((const unsigned char * ) s)) return 0;
    if (! * s) return prefix;
    for (;;) {
        const char *e = s;
        while ( * e && * e != '/') {
            if ((unsigned char) * e < 32 || * e == '\\' || * e == ':') return 0;
            e++;
        }
        size_t n = (size_t)(e - s);
        if (!n || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) return 0;
        if (! * e) return 1;
        s = e + 1;
        if (! * s) return prefix;
    }
}

static int parse(const char *p, size_t * n, const char * * k, int prefix) {
    if (!p) return 0;
    const char *c = strchr(p, ':');
    if (!c || c[1] != '/' || !nameok(p, (size_t)(c - p))) return 0;
    * n = (size_t)(c - p);
    * k = c + 2;
    return keyok( * k, prefix);
}

vfs_result_t vfs_path_validate(const char *p) {
    size_t n;
    const char *k;
    return parse(p, & n, & k, 0) ? VFS_OK : VFS_INVALID;
}

/* Registry and lifecycle */
static int matches(mount *m, const char * s, size_t n) {
    return strlen(m->ns) == n && !memcmp(m->ns, s, n);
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
    if (m->env) {
        mount * * p = & opened;
        while ( * p && * p != m) p = & ( * p)->global;
        if ( * p) * p = m->global;
        mdb_env_close(m->env);
    }
#ifndef _WIN32
    if (m->root >= 0) close(m->root);
#endif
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
/* Return file identity before LMDB opens it (aliases/hard links). */
/* Database identity */
static int identity(mount *m, const char * src) {
#ifdef _WIN32
    HANDLE h = CreateFileA(src, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? 0 : - 1;
    BY_HANDLE_FILE_INFORMATION i;
    int ok = GetFileInformationByHandle(h, & i);
    CloseHandle(h);
    if (!ok) return - 1;
    m->volume = i.dwVolumeSerialNumber;
    m->hi = i.nFileIndexHigh;
    m->lo = i.nFileIndexLow;
#else
    struct stat s;
    if (stat(src, & s)) return errno == ENOENT ? 0 : - 1;
    if (!S_ISREG(s.st_mode)) return - 1;
    m->dev = s.st_dev;
    m->ino = s.st_ino;
#endif
    return 1;
}

static int same(mount *a, mount * b) {
#ifdef _WIN32
    return a->volume == b->volume && a->hi == b->hi && a->lo == b->lo;
#else
    return a->dev == b->dev && a->ino == b->ino;
#endif
}

/* Mount management */
static vfs_result_t make(const char *ns, const char * src, int pr, int wr, int dir, size_t map, mount * * out) {
    mount *m = calloc(1, sizeof * m);
    if (!m) return VFS_NOMEM;
#ifndef _WIN32
    m->root = - 1;
#endif
    m->ns = copystr(ns);
    m->source = copystr(src);
    m->priority = pr;
    m->writable = wr;
    m->dir = dir;
    if (!m->ns || !m->source) {
        closemount(m);
        return VFS_NOMEM;
    }
    if (dir) {
#ifdef _WIN32
        /* Windows directory backend deliberately disabled until exact-case UTF-8 walking is implemented. */
        closemount(m);
        return VFS_IO;
#else
        m->root = open(src, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (m->root < 0) {
            vfs_result_t r = err(errno);
            closemount(m);
            return r;
        }
#endif
    } else {
        int exists = identity(m, src);
        if (exists < 0) {
            closemount(m);
            return VFS_IO;
        }
        if (exists) for (mount *p = opened; p; p = p->global) if (same(m, p)) {
            closemount(m);
            return VFS_BUSY;
        }
        if (!exists && !wr) {
            closemount(m);
            return VFS_NOT_FOUND;
        }
        int e = mdb_env_create( & m->env);
        if (!e && map) e = mdb_env_set_mapsize(m->env, map);
        if (!e) e = mdb_env_open(m->env, src, MDB_NOSUBDIR | MDB_NOTLS | (wr ? 0 : MDB_RDONLY), 0644);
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
        if (identity(m, src) != 1) {
            closemount(m);
            return VFS_IO;
        }
        m->global = opened;
        opened = m;
    }
    * out = m;
    return VFS_OK;
}

static vfs_result_t add(vfs_t *f, const char * ns, const char * src, int pr, int wr, int dir, size_t map, vfs_mount_t * id) {
    if (!f || !ns || !src || ! * src || !id || !nameok(ns, strlen(ns))) return VFS_INVALID;
    if (dir && f->mode != VFS_MODE_EDITOR) return VFS_READ_ONLY;
    if (wr) for (mount *m = f->head; m; m = m->next) if (m->writable && !strcmp(ns, m->ns)) return VFS_BUSY;
    if (!f->next) return VFS_BUSY;
    mount *m;
    vfs_result_t r = make(ns, src, pr, wr, dir, map, & m);
    if (r) return r;
    m->id = f->next++;
    mount * * at = & f->head;
    while ( * at && (( * at)->writable > wr || (( * at)->writable == wr && ( * at)->priority > pr))) at = & ( * at)->next;
    m->next = * at;
    * at = m;
    * id = m->id;
    return VFS_OK;
}

vfs_result_t vfs_mount_mdb(vfs_t *f, const char * n, const char * s, int p, int w, size_t map, vfs_mount_t * id) {
    return add(f, n, s, p, !!w, 0, map, id);
}

vfs_result_t vfs_mount_dir(vfs_t *f, const char * n, const char * s, int p, vfs_mount_t * id) {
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
    closemount(m);
    return VFS_OK;
}

vfs_result_t vfs_replace(vfs_t *f, vfs_mount_t id, const char * src, size_t map) {
    if (!f || !src || ! * src) return VFS_INVALID;
    mount * * p = find(f, id), * old = * p, * m;
    if (!old) return VFS_NOT_FOUND;
    if (old->dir) return VFS_INVALID;
    vfs_result_t r = make(old->ns, src, old->priority, old->writable, 0, map, & m);
    if (r) return r;
    m->id = id;
    m->next = old->next;
    * p = m;
    closemount(old);
    return VFS_OK;
}

#ifndef _WIN32
/* Exact byte spelling even on case-insensitive filesystems. No symlink traversal. */
/* Directory backend */
static int exact(int fd, const char *name) {
    int d = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (d < 0) return - 1;
    DIR * dir = fdopendir(d);
    if (!dir) {
        close(d);
        return - 1;
    }
    int found = 0;
    struct dirent * e;
    errno = 0;
    while ((e = readdir(dir))) if (!strcmp(e->d_name, name)) {
        found = 1;
        break;
    }
    if (!found && errno) found = - 1;
    closedir(dir);
    return found;
}

static vfs_result_t dirget(mount *m, const char * key, vfs_view_t * v) {
    char k[KEY_MAX + 1];
    strcpy(k, key);
    int fd = dup(m->root);
    if (fd < 0) return VFS_IO;
    char *s = k;
    for (;;) {
        char *slash = strchr(s, '/');
        if (slash) * slash = 0;
        int found = exact(fd, s);
        if (found != 1) {
            close(fd);
            return found ? VFS_IO : VFS_NOT_FOUND;
        }
        int next = openat(fd, s, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (slash ? O_DIRECTORY : 0));
        int e = errno;
        close(fd);
        if (next < 0) return e == ENOENT || e == ENOTDIR || e == ELOOP ? VFS_NOT_FOUND : VFS_IO;
        fd = next;
        if (!slash) break;
        s = slash + 1;
    }
    struct stat st;
    if (fstat(fd, & st) || !S_ISREG(st.st_mode)) {
        close(fd);
        return VFS_NOT_FOUND;
    }
    size_t cap = 4096, n = 0;
    unsigned char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return VFS_NOMEM;
    }
    for (;;) {
        if (n == cap) {
            if (cap > SIZE_MAX / 2) {
                free(buf);
                close(fd);
                return VFS_NOMEM;
            }
            cap *= 2;
            void *p = realloc(buf, cap);
            if (!p) {
                free(buf);
                close(fd);
                return VFS_NOMEM;
            }
            buf = p;
        }
        ssize_t got = read(fd, buf + n, cap - n);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) {
            free(buf);
            close(fd);
            return VFS_IO;
        }
        if (!got) break;
        n += (size_t) got;
    }
    close(fd);
    v->data = buf;
    v->size = n;
    v->owned = 1;
    return VFS_OK;
}

#else
static vfs_result_t dirget(mount *m, const char * k, vfs_view_t * v) {
    (void) m;
    (void) k;
    (void) v;
    return VFS_IO;
}

#endif
/* Blob reads and ownership */
vfs_result_t vfs_view(vfs_t *f, const char * p, vfs_view_t * v) {
    size_t n;
    const char *k;
    if (!v) return VFS_INVALID;
    memset(v, 0, sizeof * v);
    if (!f || !parse(p, & n, & k, 0)) return VFS_INVALID;
    for (mount *m = f->head; m; m = m->next) if (matches(m, p, n)) {
        if (m->dir) {
            vfs_result_t r = dirget(m, k, v);
            if (r != VFS_NOT_FOUND) return r;
            continue;
        }
        MDB_txn *t = NULL;
        MDB_val key = { strlen(k), (void * ) k }, val;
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

vfs_result_t vfs_get(vfs_t *f, const char * p, vfs_blob_t * b) {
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

vfs_result_t vfs_exists(vfs_t *f, const char * p) {
    vfs_view_t v;
    vfs_result_t r = vfs_view(f, p, & v);
    if (!r) vfs_view_release( & v);
    return r;
}

/* Write transactions */
static vfs_result_t begin(vfs_t *f, const char * ns, size_t n, vfs_txn_t * * out) {
    if (!out) return VFS_INVALID;
    * out = NULL;
    if (!f || !ns || !nameok(ns, n)) return VFS_INVALID;
    int found = 0;
    for (mount *m = f->head; m; m = m->next) if (matches(m, ns, n)) {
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

vfs_result_t vfs_txn_begin(vfs_t *f, const char * ns, vfs_txn_t * * out) {
    return begin(f, ns, ns ? strlen(ns) : 0, out);
}

static vfs_result_t txnop(vfs_txn_t *t, const char * k, const void * data, size_t size, int del) {
    if (!t) return VFS_INVALID;
    if (t->failed) return t->failed;
    if (!keyok(k, 0) || (!data && size)) return t->failed = VFS_INVALID;
    MDB_val key = { strlen(k), (void * ) k }, val = { size, (void * )(data ? data : "") };
    vfs_result_t r = err(del ? mdb_del(t->raw, t->m->db, & key, NULL) : mdb_put(t->raw, t->m->db, & key, & val, 0));
    if (r && r != VFS_NOT_FOUND) t->failed = r;
    return r;
}

vfs_result_t vfs_txn_put(vfs_txn_t *t, const char * k, const void * d, size_t n) {
    return txnop(t, k, d, n, 0);
}

vfs_result_t vfs_txn_delete(vfs_txn_t *t, const char * k) {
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

static vfs_result_t writeop(vfs_t *f, const char * p, const void * d, size_t s, int del) {
    size_t n;
    const char *k;
    if (!parse(p, & n, & k, 0) || (!d && s)) return VFS_INVALID;
    vfs_txn_t *t;
    vfs_result_t r = begin(f, p, n, & t);
    if (r) return r;
    r = txnop(t, k, d, s, del);
    if (r) {
        vfs_txn_abort(t);
        return r;
    }
    return vfs_txn_commit(t);
}

vfs_result_t vfs_put(vfs_t *f, const char * p, const void * d, size_t s) {
    return writeop(f, p, d, s, 0);
}

vfs_result_t vfs_delete(vfs_t *f, const char * p) {
    return writeop(f, p, NULL, 0, 1);
}
/* Enumeration gathers keys, sorts and deduplicates. No returned arrays. */
/* Prefix enumeration */
typedef struct {
    char * * keys;
    size_t n, cap;
    const char *prefix;
    size_t len;
} listing;
static vfs_result_t collect(listing * l, const char *k) {
    if (strncmp(k, l->prefix, l->len)) return VFS_OK;
    if (l->n == l->cap) {
        if (l->cap > SIZE_MAX / 2 / sizeof (char * )) return VFS_NOMEM;
        size_t c = l->cap ? l->cap * 2 : 32;
        void *p = realloc(l->keys, c * sizeof (char * ));
        if (!p) return VFS_NOMEM;
        l->keys = p;
        l->cap = c;
    }
    char *p = copystr(k);
    if (!p) return VFS_NOMEM;
    l->keys[l->n++] = p;
    return VFS_OK;
}

#ifndef _WIN32
static vfs_result_t walk(int fd, const char *base, listing * l) {
    int d = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (d < 0) return VFS_IO;
    DIR * dir = fdopendir(d);
    if (!dir) {
        close(d);
        return VFS_IO;
    }
    vfs_result_t r = VFS_OK;
    for (;;) {
        errno = 0;
        struct dirent * e = readdir(dir);
        if (!e) {
            if (errno) r = VFS_IO;
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char k[KEY_MAX + 1];
        int n = snprintf(k, sizeof k, "%s%s%s", base, * base ? "/" : "", e->d_name);
        if (n < 0 || n > KEY_MAX || !keyok(k, 0)) continue;
        size_t common = (size_t) n < l->len ? (size_t) n : l->len;
        if (memcmp(k, l->prefix, common)) continue;
        struct stat st;
        if (fstatat(fd, e->d_name, & st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) continue;
            r = VFS_IO;
            break;
        }
        if (S_ISREG(st.st_mode)) r = collect(l, k);
        else if (S_ISDIR(st.st_mode)) {
            int child = openat(fd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0) {
                if (errno == ENOENT || errno == ELOOP || errno == ENOTDIR) continue;
                r = VFS_IO;
                break;
            }
            r = walk(child, k, l);
            close(child);
        }
        if (r) break;
    }
    closedir(dir);
    return r;
}

#endif
static int cmp(const void *a, const void * b) {
    return strcmp( * (char *const * ) a, * (char * const * ) b);
}

vfs_result_t vfs_list(vfs_t *f, const char * p, vfs_list_fn cb, void * ud) {
    size_t n;
    const char *k;
    if (!f || !cb || !parse(p, & n, & k, 1)) return VFS_INVALID;
    listing l = { 0 };
    l.prefix = k;
    l.len = strlen(k);
    vfs_result_t r = VFS_OK;
    int found = 0;
    for (mount *m = f->head; m && !r; m = m->next) if (matches(m, p, n)) {
        found = 1;
        if (m->dir) {
#ifndef _WIN32
            r = walk(m->root, "", & l);
#else
            r = VFS_IO;
#endif
            continue;
        }
        MDB_txn *t = NULL;
        MDB_cursor *c = NULL;
        MDB_val key = { l.len, (void * ) k }, val;
        int e = mdb_txn_begin(m->env, NULL, MDB_RDONLY, & t);
        if (!e) e = mdb_cursor_open(t, m->db, & c);
        if (!e) e = mdb_cursor_get(c, & key, & val, l.len ? MDB_SET_RANGE : MDB_FIRST);
        while (!e) {
            if (key.mv_size < l.len || memcmp(key.mv_data, k, l.len)) break;
            if (key.mv_size <= KEY_MAX && !memchr(key.mv_data, 0, key.mv_size)) {
                char s[KEY_MAX + 1];
                memcpy(s, key.mv_data, key.mv_size);
                s[key.mv_size] = 0;
                if (keyok(s, 0)) r = collect( & l, s);
            }
            if (r) break;
            e = mdb_cursor_get(c, & key, & val, MDB_NEXT);
        }
        if (!r && e != MDB_NOTFOUND) r = err(e);
        if (c) mdb_cursor_close(c);
        if (t) mdb_txn_abort(t);
    }
    if (!found) r = VFS_NOT_FOUND;
    if (!r && l.n) {
        qsort(l.keys, l.n, sizeof * l.keys, cmp);
        for (size_t i = 0; i < l.n; i++) if ((!i || strcmp(l.keys[i - 1], l.keys[i])) && cb(l.keys[i], ud)) break;
    }
    for (size_t i = 0; i < l.n; i++) free(l.keys[i]);
    free(l.keys);
    return r;
}
