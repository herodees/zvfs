# zvfs 0.3.2

Compact C11 blob VFS with a Zig wrapper.

## Build and test

```
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

On Windows with Visual Studio, run `cmake --build build --config Debug` and `ctest --test-dir build -C Debug --output-on-failure`.

Zig build module (`build.zig`) provisionally targets Zig 0.16. In the parent build, use a local dependency or call the module build logic directly; Zig has not been available for testing. Windows compilation passed on 0.3.0; this revision has been tested on Linux only.

## Add to a Zig engine

After publishing the repository and creating the `v0.3.2` tag, run from the engine root (replace OWNER):

```sh
zig fetch --save=zvfs https://github.com/OWNER/zvfs/archive/refs/tags/v0.3.2.tar.gz
```

In the engine's `build.zig`, after creating the executable:

```zig
const zvfs = b.dependency("zvfs", .{
    .target = target,
    .optimize = optimize,
});
exe.root_module.addImport("zvfs", zvfs.module("zvfs"));
```

For local development, use `.zvfs = .{ .path = "libs/zvfs" }` in the engine manifest's dependencies instead. No external LMDB package is needed. The package manifest and Zig integration have not been compiler-verified; run `zig build` in the engine before publishing a release. If Zig rejects the new fingerprint, follow its suggested replacement before publishing and keep it stable thereafter.

## Zig example

```zig
const vfs = @import("zvfs");
var fs = try vfs.init();
defer fs.deinit();
_ = try fs.mountMdb("assets", "core.mdb", .{});
const save = try fs.mountMdb("save", "save01.mdb", .{
    .writable = true, .map_size = 64 * 1024 * 1024,
});
{
    var view = try fs.view("assets:/textures/Tree.png");
    defer view.deinit();
    _ = view.bytes();
}
{
    var txn = try fs.begin("save");
    defer txn.deinit();
    try txn.put("chunks/0/0.rlm", "data");
    try txn.commit();
}
try fs.replace(save, "save02.mdb", 64 * 1024 * 1024);
```

## Performance and API changes

- All public paths, namespaces and enumeration keys are `vfs_str_t` (pointer + length). C literals use `VFS_STR("assets:/key")`; arbitrary buffers use `vfs_str(ptr, len)`. Zig accepts ordinary slices. This is a breaking API change.
- Directory mounts build a sorted, compact name arena and entry array. Exact-case lookup is O(log N), with no filesystem enumeration on the read path. Refresh explicitly using `vfs_refresh` / `fs.refresh` after adding, deleting or renaming files. Existing file contents are read fresh. Existence and listing reflect the index until refresh.
- Namespaces are partitioned into 64 hash buckets, preserving mount precedence. Enumeration merges ordered LMDB cursors and directory indexes, with temporary storage proportional to the number of mounts, not the number of assets. LMDB views remain zero-copy; existence does not read payloads.
- Directory reads allocate the payload once using its measured size. A stack path buffer covers typical paths. Standard C fseek/ftell are used; individual directory-backed assets are limited by LONG_MAX (about 2 GiB on Windows). Assets must not change size during a read.
- Both platforms share the dirent/stdio backend. Windows uses vendored dirent 1.26; POSIX uses native dirent. Use trusted assets, stable working directories, and portable filenames. This is not a filesystem sandbox. Windows CRT encoding and path length limits still apply.
- LMDB mount identity is not checked. Never open the same physical database through multiple independent LMDB environments in one process, including across VFS instances or via path aliases. Replace mounts only with a different, unopened database.
- Lifecycle operations including refresh must be serialized and active views/transactions drained. No custom allocator or pooled read transactions are introduced.

C example:

```c
vfs_t *fs = vfs_create_mode(VFS_MODE_EDITOR);
vfs_mount_t id;
if (vfs_mount_dir(fs, VFS_STR("assets"), VFS_STR("data"), 0, &id) == VFS_OK) {
    vfs_view_t view;
    if (vfs_view(fs, VFS_STR("assets:/texture.png"), &view) == VFS_OK)
        vfs_view_release(&view);
}
vfs_destroy(fs);
```
