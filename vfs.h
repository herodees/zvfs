#ifndef VFS_H
#define VFS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * zvfs - Blob-oriented virtual file system.
 *
 * Virtual paths have the form "namespace:/relative/key". Namespaces and
 * keys are case-sensitive. Keys use UTF-8 and forward slashes, with no
 * empty, dot or parent-directory segments. Backslashes, colons within
 * keys and ASCII control characters below 32 are rejected. The current
 * maximum key length is 511 bytes, excluding the namespace.
 *
 * Concurrency:
 *   Concurrent I/O is permitted while the mount registry is unchanged.
 *   The caller must serialize lifecycle and mount operations across all
 *   VFS instances and drain active I/O, views and transactions first.
 *   The same handle must not be used concurrently by multiple threads.
 *   Write transactions must be used and completed on their creating thread.
 *   LMDB provides database-level synchronization; zvfs adds no mutexes.
 *
 * Ownership:
 *   VFS instances, transactions, views and blobs are owning handles.
 *   Do not copy them or overwrite an active handle without releasing it.
 */

/* -------------------------------------------------------------------------
 * Public types
 * ------------------------------------------------------------------------- */

/** Opaque VFS instance and mount registry. */
typedef struct vfs vfs_t;

/** Opaque write transaction bound to one writable MDB. */
typedef struct vfs_txn vfs_txn_t;

/** Mount identifier, valid only within its originating VFS instance. */
typedef uint64_t vfs_mount_t;

typedef struct { const char *ptr; size_t len; } vfs_str_t;
static inline vfs_str_t vfs_str(const char *ptr, size_t len) {
    vfs_str_t s = {ptr, len}; return s;
}
#define VFS_STR(s) vfs_str((s), sizeof(s)-1)

/** Owned binary data. Release with vfs_blob_free(). */
typedef struct {
    void *data;
    size_t size;
} vfs_blob_t;

/**
 * Read-only resource view. Release with vfs_view_release().
 * MDB views borrow mapped memory; directory views own a temporary buffer.
 * The internal and owned fields are private implementation state.
 */
typedef struct {
    const void *data;
    size_t size;
    void *internal;
    int owned;
} vfs_view_t;

/** Result codes returned by VFS operations. */
typedef enum {
    VFS_OK,          /**< Operation succeeded. */
    VFS_NOT_FOUND,   /**< Resource, namespace, mount or source not found. */
    VFS_INVALID,     /**< Invalid argument or virtual path. */
    VFS_READ_ONLY,   /**< No writable target or operation not allowed in mode. */
    VFS_IO,          /**< Storage or operating system error. */
    VFS_NOMEM,       /**< Memory allocation failed. */
    VFS_BUSY,        /**< Conflicting mount or exhausted mount identifiers. */
    VFS_MAP_FULL     /**< LMDB map capacity exhausted. */
} vfs_result_t;

/** Controls whether live directory mounts are permitted. */
typedef enum {
    VFS_MODE_GAME,
    VFS_MODE_EDITOR
} vfs_mode_t;

/**
 * Enumeration callback. Receives a relative key, valid only for the call.
 * Return zero to continue or nonzero to stop successfully.
 * Do not reenter VFS operations from the callback.
 */
typedef int (*vfs_list_fn)(vfs_str_t key, void *userdata);

/* -------------------------------------------------------------------------
 * Instance lifecycle
 * ------------------------------------------------------------------------- */

/** Create a VFS in game mode. Returns NULL on allocation failure. */
vfs_t *vfs_create(void);

/** Create a VFS in the specified mode. Returns NULL on failure. */
vfs_t *vfs_create_mode(vfs_mode_t mode);

/** Close all mounts and free the instance. NULL is accepted. */
void vfs_destroy(vfs_t *fs);

/* -------------------------------------------------------------------------
 * Mount management
 * ------------------------------------------------------------------------- */

/**
 * Register a single-file LMDB environment using its unnamed database.
 *
 * namespace_name: ASCII letters, digits, underscore and hyphen only.
 * source: Native host filesystem path to the MDB file.
 * priority: Higher values win; newest mount wins ties.
 * writable: Nonzero enables writes and creation of a missing MDB.
 * map_size: Requested map capacity in bytes; zero uses the LMDB default.
 * out_mount: Receives the new identifier on success.
 *
 * Only one writable mount per namespace is allowed. It always has read
 * precedence. The caller must ensure that the same physical MDB is not
 * opened by multiple independent LMDB environments in one process,
 * including across VFS instances and path aliases. This is not checked.
 * LMDB may create a companion lock file.
 */
vfs_result_t vfs_mount_mdb(
    vfs_t *fs,
    vfs_str_t namespace_name,
    vfs_str_t source,
    int priority,
    int writable,
    size_t map_size,
    vfs_mount_t *out_mount
);

/**
 * Mount an indexed, read-only directory in editor mode.
 * Exact-case lookup uses a mount-time index. Refresh after name changes. Trusted assets only;
 * symlink rejection is best effort, not a security boundary. Keep the
 * working directory unchanged when using relative mount paths.
 */
vfs_result_t vfs_mount_dir(
    vfs_t *fs,
    vfs_str_t namespace_name,
    vfs_str_t source,
    int priority,
    vfs_mount_t *out_mount
);

/** Rebuild directory index. On failure the previous index remains active. */
vfs_result_t vfs_refresh(vfs_t *fs, vfs_mount_t mount);

/** Remove a mount. All active I/O and borrowed handles must be drained. */
vfs_result_t vfs_unmount(vfs_t *fs, vfs_mount_t mount);

/**
 * Replace an MDB while preserving its namespace, ID, access and ordering.
 * On failure, the original mount remains registered. Directory mounts
 * cannot be replaced with this function. The replacement must be a
 * different physical MDB that is not already open in this process.
 */
vfs_result_t vfs_replace(
    vfs_t *fs,
    vfs_mount_t mount,
    vfs_str_t source,
    size_t map_size
);

/* -------------------------------------------------------------------------
 * Path validation and resource discovery
 * ------------------------------------------------------------------------- */

/** Validate a complete virtual blob path without accessing storage. */
vfs_result_t vfs_path_validate(vfs_str_t path);

/** Return VFS_OK if a resource resolves, or VFS_NOT_FOUND if absent.
 * Directory results reflect the last successful index refresh. */
vfs_result_t vfs_exists(vfs_t *fs, vfs_str_t path);

/**
 * Enumerate unique relative keys matching a virtual byte prefix.
 * Examples: "assets:/" lists all keys; "world:/chunks/" lists that subtree.
 * Results are sorted by bytewise key order. Prefixes may be empty or end
 * in a slash. The implementation uses temporary memory to merge overlays.
 * Enumeration is not an atomic snapshot across multiple mounts.
 */
vfs_result_t vfs_list(
    vfs_t *fs,
    vfs_str_t prefix,
    vfs_list_fn callback,
    void *userdata
);

/* -------------------------------------------------------------------------
 * Resource reads
 * ------------------------------------------------------------------------- */

/**
 * Resolve a resource and return a read-only view. MDB reads are zero-copy.
 * Only a missing key triggers fallback to a lower-priority mount.
 * Release the view before changing mounts or destroying the instance.
 * Keep views short-lived, especially on writable databases: their read
 * transactions can prevent LMDB from reclaiming old pages.
 * The output must not already own an active view.
 */
vfs_result_t vfs_view(
    vfs_t *fs,
    vfs_str_t path,
    vfs_view_t *out_view
);

/** Release a view and clear its fields. NULL is accepted. */
void vfs_view_release(vfs_view_t *view);

/**
 * Read a resource into independently owned memory, valid after unmount.
 * The output must not already own an active blob.
 */
vfs_result_t vfs_get(
    vfs_t *fs,
    vfs_str_t path,
    vfs_blob_t *out_blob
);

/** Free an owned blob and clear its fields. NULL is accepted. */
void vfs_blob_free(vfs_blob_t *blob);

/* -------------------------------------------------------------------------
 * Single-resource writes
 * ------------------------------------------------------------------------- */

/**
 * Insert or replace a blob in the namespace's writable MDB.
 * Data is copied by LMDB during the operation. NULL is valid for size zero.
 * Each successful call commits its own transaction.
 */
vfs_result_t vfs_put(
    vfs_t *fs,
    vfs_str_t path,
    const void *data,
    size_t size
);

/**
 * Physically delete a key from the writable MDB. No tombstones are stored;
 * a matching key in a lower-priority mount becomes visible again.
 */
vfs_result_t vfs_delete(vfs_t *fs, vfs_str_t path);

/* -------------------------------------------------------------------------
 * Batch write transactions
 * ------------------------------------------------------------------------- */

/**
 * Begin a write transaction on the namespace's writable MDB.
 * Pass a namespace name, not a complete virtual path. LMDB serializes
 * writers; do not start a second write transaction on the same database
 * from the thread holding the first one.
 */
vfs_result_t vfs_txn_begin(
    vfs_t *fs,
    vfs_str_t namespace_name,
    vfs_txn_t **out_txn
);

/**
 * Insert or replace a blob within a transaction using a relative key.
 * Errors other than VFS_NOT_FOUND prevent subsequent commit.
 */
vfs_result_t vfs_txn_put(
    vfs_txn_t *txn,
    vfs_str_t key,
    const void *data,
    size_t size
);

/** Delete a relative key. VFS_NOT_FOUND does not poison the transaction. */
vfs_result_t vfs_txn_delete(vfs_txn_t *txn, vfs_str_t key);

/** Commit atomically. Consumes the transaction even on failure. */
vfs_result_t vfs_txn_commit(vfs_txn_t *txn);

/** Discard pending changes and consume the transaction. NULL is accepted. */
void vfs_txn_abort(vfs_txn_t *txn);

#ifdef __cplusplus
}
#endif

#endif /* VFS_H */
