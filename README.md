# zwfs 0.2.1

Compact C11 blob VFS with a Zig wrapper.

## Build (Linux verified)

```
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Zig build module (`build.zig`) provisionally targets Zig 0.16. In the parent build, use a local dependency or call the module build logic directly; Zig has not been available for testing. Windows MDB code is untested; directory mounts currently return VFS_IO on Windows. POSIX directory mounts are supported and tested on Linux.

## Add to a Zig engine

After publishing the repository and creating the `v0.2.1` tag, run from the engine root (replace OWNER):

```sh
zig fetch --save=zwfs https://github.com/OWNER/zwfs/archive/refs/tags/v0.2.1.tar.gz
```

In the engine's `build.zig`, after creating the executable:

```zig
const zwfs = b.dependency("zwfs", .{
    .target = target,
    .optimize = optimize,
});
exe.root_module.addImport("zwfs", zwfs.module("zwfs"));
```

For local development, use `.zwfs = .{ .path = "libs/zwfs" }` in the engine manifest's dependencies instead. No external LMDB package is needed. The package manifest and Zig integration have not been compiler-verified; run `zig build` in the engine before publishing a release. If Zig rejects the new fingerprint, follow its suggested replacement before publishing and keep it stable thereafter.

## Zig example

```zig
const vfs = @import("zwfs");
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
