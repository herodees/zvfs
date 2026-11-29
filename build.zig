const std = @import("std");
pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const translate = b.addTranslateC(.{ .root_source_file = b.path("vfs.h"), .target = target, .optimize = optimize });
    const mod = b.addModule("zvfs", .{ .root_source_file = b.path("vfs.zig"), .target = target, .optimize = optimize, .link_libc = true });
    mod.addImport("vfs_c", translate.createModule());
    mod.addIncludePath(b.path("deps/lmdb"));
    mod.addCSourceFiles(.{ .files = &.{ "vfs.c", "deps/lmdb/mdb.c", "deps/lmdb/midl.c" }, .flags = &.{"-std=gnu11"} });
    if (target.result.os.tag == .windows) {
        mod.addIncludePath(b.path("deps/dirent"));
        mod.linkSystemLibrary("ntdll", .{});
    }
}
