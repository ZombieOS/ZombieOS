//! Exercise the real GOP enumeration and ConnectController call on one PCI
//! adapter. OVMF's simulated VGA adapters do not publish shared output paths.
const std = @import("std");
const uefi = std.os.uefi;
const Boot = uefi.tables.BootServices;
const Path = uefi.protocol.DevicePath;
const Edid = uefi.protocol.edid.Discovered;
const Gop = uefi.protocol.GraphicsOutput;
const Handle = uefi.Handle;
const Status = uefi.Status;

fn handle(index: usize) Handle {
    return @ptrFromInt(index + 1);
}
var nodes: [9][32]u8 = undefined;
var all: [nodes.len]Handle align(8) = undefined;
var edids = [_]Handle{ handle(0), handle(1), handle(2), handle(3) };
var heads = [_]Handle{ handle(0), handle(1) };
var head_count: usize = 1;
var good: [128]u8 = .{ 0, 255, 255, 255, 255, 255, 255, 0 } ++ ([_]u8{0} ** 119) ++ .{6};
var bad: [128]u8 = .{ 0, 255, 255, 255, 255, 255, 255, 0 } ++ ([_]u8{0} ** 120);
var data = [_]Edid{ .{ .size_of_edid = 128, .edid = &good }, .{ .size_of_edid = 128, .edid = &bad } };
var requested: [32]u8 = undefined;
var calls: u32 = 0;

fn add(index: usize, ids: []const u32, controller: ?u32) void {
    var b: []u8 = &nodes[index];
    @memset(b, 0);
    if (controller) |c| {
        b[0..4].* = .{ 1, 5, 8, 0 };
        std.mem.writeInt(u32, b[4..8], c, .little);
        b = b[8..];
    }
    b[0..4].* = .{ 2, 3, @intCast(4 + 4 * ids.len), 0 };
    for (ids, 0..) |id, i| std.mem.writeInt(u32, b[4 + i * 4 ..][0..4], id, .little);
    b[4 + 4 * ids.len ..][0..4].* = .{ 127, 255, 4, 0 };
    all[index] = handle(index);
}

fn list(_: uefi.tables.LocateSearchType, proto: ?*const uefi.Guid, _: ?*const anyopaque, size: *usize, result: *[*]Handle) callconv(uefi.cc) Status {
    const guid = proto.?.*;
    const values: []Handle = if (guid.eql(Edid.guid)) &edids else if (guid.eql(Gop.guid)) heads[0..head_count] else if (guid.eql(Path.guid)) &all else return .not_found;
    result.* = values.ptr;
    size.* = values.len;
    return .success;
}

fn open(h: Handle, g: *const uefi.Guid, out: ?*?*anyopaque, _: ?Handle, _: ?Handle, _: uefi.tables.OpenProtocolAttributes) callconv(uefi.cc) Status {
    const i = @intFromPtr(h) - 1;
    if (g.eql(Path.guid) and i < nodes.len) out.?.* = @ptrCast(&nodes[i]) else if (g.eql(Edid.guid) and i < 4) out.?.* = @ptrCast(&data[@intFromBool(i == 3)]) else return .unsupported;
    return .success;
}

fn locate(_: *const uefi.Guid, _: **const Path, device: *?Handle) callconv(uefi.cc) Status {
    device.* = handle(10);
    return .success;
}
fn connect(h: Handle, _: ?[*:null]?Handle, path: ?*const Path, recursive: bool) callconv(uefi.cc) Status {
    std.debug.assert(h == handle(10) and !recursive);
    const p = path.?;
    std.debug.assert(p.type == .acpi);
    const len = p.length + 4;
    @memset(&requested, 0);
    @memcpy(requested[0..len], @as([*]const u8, @ptrCast(p))[0..len]);
    calls += 1;
    return .success;
}
fn free(_: [*]align(8) u8) callconv(uefi.cc) Status {
    return .success;
}

pub fn exercise(extend: fn (*Boot) void, occupied: fn (*Boot, Handle, ?u32, bool) bool) !void {
    var bs: Boot = undefined;
    bs._locateHandleBuffer = list;
    bs._openProtocol = open;
    bs._freePool = free;
    bs._connectController = connect;
    bs._locateDevicePath = locate;
    uefi.handle = handle(12);
    const displayport1 = 0x80013300;
    const displayport2 = 0x80013200;
    const hdmi = 0x80013100;
    const unplugged = 0x80013400;
    add(0, &.{displayport1}, null);
    add(1, &.{displayport2}, null);
    add(2, &.{hdmi}, null);
    add(3, &.{unplugged}, null);
    add(4, &.{ displayport1, hdmi }, null);
    add(5, &.{ displayport1, displayport2, hdmi, unplugged }, null);
    add(6, &.{ displayport2, hdmi }, null);
    add(7, &.{ displayport1, displayport2, hdmi }, null);
    add(8, &.{ displayport1, displayport2, hdmi }, 1);
    head_count = 1;
    calls = 0;
    extend(&bs);
    try std.testing.expectEqual(@as(u32, 1), calls);
    try std.testing.expectEqualSlices(u8, &nodes[7], &requested);
    // Some non-standard firmware puts two independent GOPs on the same group.
    // A grouping request here could replace a working independent framebuffer.
    head_count = 2;
    calls = 0;
    extend(&bs);
    try std.testing.expectEqual(@as(u32, 0), calls);
    // A vendor path has an identifiable PCI parent but an unknown scanout.
    // It must protect card defaults, individual EDID requests and mirroring.
    nodes[1][0..4].* = .{ 1, 4, 20, 0 };
    try std.testing.expect(occupied(&bs, handle(10), null, true));
    try std.testing.expect(occupied(&bs, handle(10), 7, false));
    try std.testing.expect(!occupied(&bs, handle(11), 7, false));
    extend(&bs);
    try std.testing.expectEqual(@as(u32, 0), calls);
    // Even with this vendor path as the *only* GOP the PCI adapter is owned.
    heads[0] = handle(1);
    head_count = 1;
    try std.testing.expect(occupied(&bs, handle(10), null, true));
    try std.testing.expect(occupied(&bs, handle(10), 7, false));
    // A GOP on the bare PCI path cannot be assumed independent from a
    // numbered controller, whereas two explicitly distinct IDs can be.
    nodes[1][0..4].* = .{ 127, 255, 4, 0 };
    try std.testing.expect(occupied(&bs, handle(10), 7, false));
    add(1, &.{displayport2}, 6);
    try std.testing.expect(occupied(&bs, handle(10), 6, false));
    try std.testing.expect(occupied(&bs, handle(10), null, false));
    try std.testing.expect(!occupied(&bs, handle(10), 7, false));
}
