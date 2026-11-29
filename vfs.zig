const c = @import("vfs_c");
pub const Mount = c.vfs_mount_t;
pub const Error = error{ NotFound, Invalid, ReadOnly, Io, OutOfMemory, Busy, MapFull };
fn check(r: c.vfs_result_t) Error!void {
    return switch (r) {
        c.VFS_OK => {},
        c.VFS_NOT_FOUND => error.NotFound,
        c.VFS_INVALID => error.Invalid,
        c.VFS_READ_ONLY => error.ReadOnly,
        c.VFS_NOMEM => error.OutOfMemory,
        c.VFS_BUSY => error.Busy,
        c.VFS_MAP_FULL => error.MapFull,
        else => error.Io,
    };
}
pub const Blob = struct {
    raw: c.vfs_blob_t,
    pub fn bytes(self: *const Blob) []const u8 {
        if (self.raw.size == 0) return &.{};
        const ptr: [*]const u8 = @ptrCast(self.raw.data.?);
        return ptr[0..self.raw.size];
    }
    pub fn deinit(self: *Blob) void { c.vfs_blob_free(&self.raw); }
};
pub const View = struct {
    raw: c.vfs_view_t,
    pub fn bytes(self: *const View) []const u8 {
        if (self.raw.size == 0) return &.{};
        const ptr: [*]const u8 = @ptrCast(self.raw.data.?);
        return ptr[0..self.raw.size];
    }
    pub fn deinit(self: *View) void { c.vfs_view_release(&self.raw); }
};
pub const Transaction = struct {
    raw: ?*c.vfs_txn_t,
    pub fn put(self: *Transaction, key: [:0]const u8, data: []const u8) Error!void {
        try check(c.vfs_txn_put(self.raw orelse return error.Invalid, key.ptr, data.ptr, data.len));
    }
    pub fn delete(self: *Transaction, key: [:0]const u8) Error!void {
        try check(c.vfs_txn_delete(self.raw orelse return error.Invalid, key.ptr));
    }
    pub fn commit(self: *Transaction) Error!void {
        const raw = self.raw orelse return error.Invalid;
        self.raw = null;
        try check(c.vfs_txn_commit(raw));
    }
    pub fn deinit(self: *Transaction) void {
        if (self.raw) |raw| c.vfs_txn_abort(raw);
        self.raw = null;
    }
};
pub const Mode = enum { game, editor };
pub const ListFn = c.vfs_list_fn;
pub const Options = struct { priority: c_int = 0, writable: bool = false, map_size: usize = 0 };
pub const Vfs = struct {
    raw: *c.vfs_t,
    pub fn init() Error!Vfs { return .{ .raw = c.vfs_create() orelse return error.OutOfMemory }; }
    pub fn initMode(mode: Mode) Error!Vfs {
        return .{ .raw = c.vfs_create_mode(if (mode == .editor) c.VFS_MODE_EDITOR else c.VFS_MODE_GAME) orelse return error.OutOfMemory };
    }
    pub fn replace(self: *Vfs, id: Mount, source: [:0]const u8, map_size: usize) Error!void {
        try check(c.vfs_replace(self.raw, id, source.ptr, map_size));
    }
    pub fn view(self: *Vfs, path: [:0]const u8) Error!View {
        var result: View = undefined;
        try check(c.vfs_view(self.raw, path.ptr, &result.raw));
        return result;
    }
    pub fn exists(self: *Vfs, path: [:0]const u8) Error!bool {
        const r = c.vfs_exists(self.raw, path.ptr);
        if (r == c.VFS_NOT_FOUND) return false;
        try check(r);
        return true;
    }
    pub fn begin(self: *Vfs, ns: [:0]const u8) Error!Transaction {
        var raw: ?*c.vfs_txn_t = null;
        try check(c.vfs_txn_begin(self.raw, ns.ptr, &raw));
        return .{ .raw = raw };
    }
    pub fn list(self: *Vfs, prefix: [:0]const u8, cb: ListFn, userdata: ?*anyopaque) Error!void {
        try check(c.vfs_list(self.raw, prefix.ptr, cb, userdata));
    }
    pub fn deinit(self: *Vfs) void { c.vfs_destroy(self.raw); self.* = undefined; }
    pub fn mountMdb(self: *Vfs, ns: [:0]const u8, source: [:0]const u8, opt: Options) Error!Mount {
        var id: Mount = 0;
        try check(c.vfs_mount_mdb(self.raw, ns.ptr, source.ptr, opt.priority, @intFromBool(opt.writable), opt.map_size, &id));
        return id;
    }
    pub fn mountDir(self: *Vfs, ns: [:0]const u8, source: [:0]const u8, priority: c_int) Error!Mount {
        var id: Mount = 0;
        try check(c.vfs_mount_dir(self.raw, ns.ptr, source.ptr, priority, &id));
        return id;
    }
    pub fn unmount(self: *Vfs, id: Mount) Error!void { try check(c.vfs_unmount(self.raw, id)); }
    pub fn get(self: *Vfs, path: [:0]const u8) Error!Blob {
        var blob: Blob = undefined;
        try check(c.vfs_get(self.raw, path.ptr, &blob.raw));
        return blob;
    }
    pub fn put(self: *Vfs, path: [:0]const u8, data: []const u8) Error!void {
        try check(c.vfs_put(self.raw, path.ptr, data.ptr, data.len));
    }
    pub fn delete(self: *Vfs, path: [:0]const u8) Error!void { try check(c.vfs_delete(self.raw, path.ptr)); }
};
pub const init = Vfs.init;

pub const initMode = Vfs.initMode;
