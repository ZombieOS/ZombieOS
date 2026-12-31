//! Ask firmware display drivers for independent scanouts and supported shared
//! monitor groups before the bootloader collects their framebuffers.
const std = @import("std");
const uefi = std.os.uefi;
const BootServices = uefi.tables.BootServices;
const Path = uefi.protocol.DevicePath;
const Gop = uefi.protocol.GraphicsOutput;
const Edid = uefi.protocol.edid.Discovered;

const PciIo = extern struct {
    poll: [2]*const anyopaque,
    mem: [2]*const anyopaque,
    io: [2]*const anyopaque,
    pci_read: *const fn (*PciIo, u32, u32, usize, *u8) callconv(uefi.cc) uefi.Status,
    pci_write: *const anyopaque,
    copy_mem: *const anyopaque,
    map: *const anyopaque,
    unmap: *const anyopaque,
    allocate_buffer: *const anyopaque,
    free_buffer: *const anyopaque,
    flush: *const anyopaque,
    get_location: *const fn (*PciIo, *usize, *usize, *usize, *usize) callconv(uefi.cc) uefi.Status,
    attributes: *const anyopaque,
    get_bar_attributes: *const fn (*PciIo, u8, ?*u64, *?[*]align(8) u8) callconv(uefi.cc) uefi.Status,

    pub const guid align(8) = uefi.Guid{
        .time_low = 0x4cf5b200,
        .time_mid = 0x68b8,
        .time_high_and_version = 0x4ca5,
        .clock_seq_high_and_reserved = 0x9e,
        .clock_seq_low = 0xec,
        .node = .{ 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a },
    };
};

const XhciBar = extern struct {
    config: u32 = 0,
    id: u32 = 0,
    base: u64 = 0,
    length: u64 = 0,
};
const Report = extern struct {
    version: u32 = 2,
    edids: u32 = 0,
    gops: u32 = 0,
    largest_group: u32 = 0,
    bytes: u32 = @sizeOf(Report),
    xhci_count: u32 = 0,
    xhci: [4]XhciBar = @splat(.{}),
};
comptime {
    if (@offsetOf(PciIo, "get_location") != 14 * @sizeOf(usize) or
        @offsetOf(PciIo, "get_bar_attributes") != 16 * @sizeOf(usize) or
        @offsetOf(Report, "xhci") != 24 or @sizeOf(Report) != 120)
        @compileError("Unexpected UEFI PCI I/O or handoff layout");
}

fn resourceLength(desc: []const u8, base: u64) ?u64 {
    // EFI_PCI_IO_PROTOCOL.GetBarAttributes returns a QWORD ACPI resource
    // and an End Tag. AddrRangeMin is a host address. This x86 PCI backend
    // accesses MMIO at the BAR's bus address, so require identity translation.
    if (desc.len < 48 or desc[0] != 0x8a or std.mem.readInt(u16, desc[1..3], .little) != 43 or
        desc[3] != 0 or desc[46] != 0x79 or std.mem.readInt(u64, desc[30..38], .little) != 0 or
        std.mem.readInt(u64, desc[14..22], .little) != base) return null;
    const len = std.mem.readInt(u64, desc[38..46], .little);
    if (base == 0 or len < 4096 or !std.math.isPowerOfTwo(len) or base & (len - 1) != 0 or
        len - 1 > std.math.maxInt(u64) - base) return null;
    return len;
}

fn collectXhci(bs: *BootServices, report: *Report) void {
    const handles = (bs.locateHandleBuffer(.{ .by_protocol = &PciIo.guid }) catch return) orelse return;
    defer bs.freePool(@ptrCast(handles.ptr)) catch {};
    for (handles) |h| {
        if (report.xhci_count == report.xhci.len) break;
        const io = (bs.handleProtocol(PciIo, h) catch continue) orelse continue;
        var header: [24]u8 = undefined;
        if (io.pci_read(io, 0, 0, header.len, &header[0]) != .success or
            !std.mem.eql(u8, header[9..12], &.{ 0x30, 3, 0x0c }) or header[14] & 0x7f != 0) continue;
        const id = std.mem.readInt(u32, header[0..4], .little);
        const low = std.mem.readInt(u32, header[16..20], .little);
        if (@as(u16, @truncate(id)) == 0xffff or (low & 7 != 0 and low & 7 != 4)) continue;
        var base: u64 = low & 0xfffffff0;
        if (low & 7 == 4) base |= @as(u64, std.mem.readInt(u32, header[20..24], .little)) << 32;
        var segment: usize = 0;
        var bus: usize = 0;
        var dev: usize = 0;
        var function: usize = 0;
        if (io.get_location(io, &segment, &bus, &dev, &function) != .success or
            segment != 0 or bus > 255 or dev > 31 or function > 7) continue;
        var resources: ?[*]align(8) u8 = null;
        if (io.get_bar_attributes(io, 0, null, &resources) != .success) continue;
        const desc = resources orelse continue;
        defer bs.freePool(desc) catch {};
        // Check the descriptor tag/length before reading any trailing fields.
        if (desc[0] != 0x8a or std.mem.readInt(u16, desc[1..3], .little) != 43) continue;
        const length = resourceLength(desc[0..48], base) orelse continue;
        report.xhci[report.xhci_count] = .{ .config = @intCast(0x80000000 | (bus << 16) | (dev << 11) | (function << 8)),
            .id = id, .base = base, .length = length };
        report.xhci_count += 1;
    }
}

const max_sinks = 8;
const OutputPath = struct {
    pci: uefi.Handle,
    remaining: *const Path,
    framebuffer: ?u32,
    addresses: []align(1) const u32,

    fn sameBuffer(a: OutputPath, b: OutputPath) bool {
        return a.pci == b.pci and a.framebuffer == b.framebuffer;
    }
};

fn next(node: *const Path) *const Path {
    return @ptrFromInt(@intFromPtr(node) + node.length);
}

const Owner = struct { pci: uefi.Handle, remaining: *const Path };

fn pciOwner(bs: *BootServices, h: uefi.Handle) ?Owner {
    const path = (bs.handleProtocol(Path, h) catch return null) orelse return null;
    const remaining, const pci = (bs.locateDevicePath(path, PciIo) catch return null) orelse return null;
    return .{ .pci = pci, .remaining = remaining };
}

fn parseOutput(owner: Owner) ?OutputPath {
    // UEFI 2.10 §12.9. For multiple independently scanned buffers the
    // controller node identifies the framebuffer; the ACPI ADR names the sink.
    var node = owner.remaining;
    var framebuffer: ?u32 = null;
    if (node.type == .hardware and node.subtype == 5 and node.length == 8) {
        const bytes: [*]const u8 = @ptrCast(node);
        framebuffer = std.mem.readInt(u32, bytes[4..8], .little);
        node = next(node);
    }
    // A GOP directly on the PCI device owns its default framebuffer too.
    var addresses: []align(1) const u32 = &.{};
    if (node.type == .acpi and node.subtype == 3) {
        if (node.length < 8 or node.length % 4 != 0) return null;
        const bytes: [*]const u8 = @ptrCast(node);
        addresses = @as([*]align(1) const u32, @ptrCast(bytes + 4))[0 .. (node.length - 4) / 4];
        node = next(node);
    }
    if (node.type != .end or node.subtype != 0xff or node.length != 4) return null;
    return .{ .pci = owner.pci, .remaining = owner.remaining, .framebuffer = framebuffer, .addresses = addresses };
}

fn outputPath(bs: *BootServices, h: uefi.Handle) ?OutputPath {
    return parseOutput(pciOwner(bs, h) orelse return null);
}

// An unknown vendor path still belongs to its PCI adapter. Only distinct,
// explicitly numbered framebuffer controllers prove two outputs are disjoint.
fn blocksConnection(bs: *BootServices, head: uefi.Handle, pci: uefi.Handle, framebuffer: ?u32, whole_card: bool) bool {
    if (head == pci) return true;
    const owner = pciOwner(bs, head) orelse return false;
    if (owner.pci != pci) return false;
    if (whole_card) return true;
    const active = parseOutput(owner) orelse return true;
    return active.framebuffer == null or framebuffer == null or active.framebuffer == framebuffer;
}

fn alreadyActive(bs: *BootServices, pci: uefi.Handle, framebuffer: ?u32, whole_card: bool) bool {
    const list = (bs.locateHandleBuffer(.{ .by_protocol = &Gop.guid }) catch return true) orelse return false;
    defer bs.freePool(@ptrCast(list.ptr)) catch {};
    for (list) |h| {
        if (blocksConnection(bs, h, pci, framebuffer, whole_card)) return true;
    }
    return false;
}

fn unambiguousOutput(bs: *BootServices, head: uefi.Handle, heads: []const uefi.Handle, output: OutputPath) bool {
    for (heads) |other| {
        if (other != head and blocksConnection(bs, other, output.pci, output.framebuffer, false)) return false;
    }
    return true;
}

fn hasEdid(bs: *BootServices, handle: uefi.Handle) bool {
    const monitor = (bs.handleProtocol(Edid, handle) catch return false) orelse return false;
    const data = monitor.edid orelse return false;
    if (monitor.size_of_edid < 128 or !std.mem.eql(u8, data[0..8], &.{ 0, 255, 255, 255, 255, 255, 255, 0 })) return false;
    var sum: u8 = 0;
    for (data[0..128]) |b| sum +%= b;
    return sum == 0;
}

fn includes(list: []align(1) const u32, address: u32) bool {
    for (list) |n| if (n == address) return true;
    return false;
}

fn expands(active: []align(1) const u32, candidate: []align(1) const u32, connected: []const u32) bool {
    if (active.len == 0 or candidate.len <= active.len) return false;
    for (active) |n| if (!includes(candidate, n)) return false;
    for (candidate, 0..) |n, i| {
        if (includes(candidate[0..i], n)) return false;
        if (!includes(active, n) and !includes(connected, n)) return false;
    }
    return true;
}

// Some adapters expose only one framebuffer, with separate device paths for
// supported combinations of sinks. Request the largest advertised combination
// containing the entire current output set and only known connected monitors.
fn extendSharedOutputs(bs: *BootServices) void {
    const sinks = (bs.locateHandleBuffer(.{ .by_protocol = &Edid.guid }) catch return) orelse return;
    defer bs.freePool(@ptrCast(sinks.ptr)) catch {};
    const heads = (bs.locateHandleBuffer(.{ .by_protocol = &Gop.guid }) catch return) orelse return;
    defer bs.freePool(@ptrCast(heads.ptr)) catch {};
    const paths = (bs.locateHandleBuffer(.{ .by_protocol = &Path.guid }) catch return) orelse return;
    defer bs.freePool(@ptrCast(paths.ptr)) catch {};
    for (heads) |h| {
        const active = outputPath(bs, h) orelse continue;
        if (active.addresses.len == 0 or active.addresses.len >= max_sinks or !unambiguousOutput(bs, h, heads, active)) continue;
        var connected: [max_sinks]u32 = undefined;
        var count: usize = 0;
        for (sinks) |sink| {
            if (!hasEdid(bs, sink)) continue;
            const physical = outputPath(bs, sink) orelse continue;
            if (!active.sameBuffer(physical) or physical.addresses.len != 1) continue;
            const n = physical.addresses[0];
            if (count < max_sinks and !includes(connected[0..count], n)) {
                connected[count] = n;
                count += 1;
            }
        }
        if (count == 0) continue;
        var best: [8 + 4 + 4 * max_sinks + 4]u8 = undefined;
        var best_count = active.addresses.len;
        for (paths) |handle| {
            const option = outputPath(bs, handle) orelse continue;
            if (!active.sameBuffer(option) or option.addresses.len <= best_count or option.addresses.len > max_sinks or
                !expands(active.addresses, option.addresses, connected[0..count])) continue;
            // Copy before ConnectController, which may replace child handles.
            const size = (if (option.framebuffer != null) @as(usize, 8) else 0) + 8 + 4 * option.addresses.len;
            @memcpy(best[0..size], @as([*]const u8, @ptrCast(option.remaining))[0..size]);
            best_count = option.addresses.len;
        }
        if (best_count > active.addresses.len) bs.connectController(active.pci, null, @ptrCast(&best), false) catch {};
    }
}

// The non-persistent configuration table survives ExitBootServices. It records
// what the firmware exposed, even when Limine can hand off fewer framebuffers.
fn reportOutputs(bs: *BootServices) void {
    const guid align(8) = uefi.Guid{ .time_low = 0x4277c21e, .time_mid = 0x39c1, .time_high_and_version = 0x4466, .clock_seq_high_and_reserved = 0xa2, .clock_seq_low = 0xb4, .node = .{ 0x1c, 0x99, 0xd7, 0x73, 0x6e, 0x52 } };
    var report: Report = .{};
    collectXhci(bs, &report);
    if ((bs.locateHandleBuffer(.{ .by_protocol = &Edid.guid }) catch null)) |sinks| {
        defer bs.freePool(@ptrCast(sinks.ptr)) catch {};
        for (sinks) |h| if (hasEdid(bs, h)) {
            report.edids += 1;
        };
    }
    if ((bs.locateHandleBuffer(.{ .by_protocol = &Gop.guid }) catch null)) |heads| {
        defer bs.freePool(@ptrCast(heads.ptr)) catch {};
        for (heads) |h| {
            // Exclude virtual console splitters without a hardware device path.
            _ = (bs.handleProtocol(Path, h) catch continue) orelse continue;
            report.gops += 1;
            if (outputPath(bs, h)) |p| report.largest_group = @max(report.largest_group, @as(u32, @intCast(p.addresses.len)));
        }
    }
    const buf = bs.allocatePool(.acpi_reclaim_memory, @sizeOf(Report)) catch return;
    const result: *Report = @ptrCast(buf.ptr);
    result.* = report;
    bs.installConfigurationTable(&guid, result) catch {
        bs.freePool(buf.ptr) catch {};
    };
}

fn activateOutputs(bs: *BootServices) void {
    // Some firmware initializes only the display adapter selected for its console.
    if ((bs.locateHandleBuffer(.{ .by_protocol = &PciIo.guid }) catch null)) |cards| {
        defer bs.freePool(@ptrCast(cards.ptr)) catch {};
        for (cards) |h| {
            const io = (bs.handleProtocol(PciIo, h) catch continue) orelse continue;
            var class: u8 = 0;
            if (io.pci_read(io, 0, 11, 1, &class) == .success and class == 3 and
                !alreadyActive(bs, h, null, true)) bs.connectController(h, null, null, false) catch {};
        }
    }
    if ((bs.locateHandleBuffer(.{ .by_protocol = &Edid.guid }) catch null)) |sinks| {
        defer bs.freePool(@ptrCast(sinks.ptr)) catch {};
        for (sinks) |h| {
            if (!hasEdid(bs, h)) continue;
            const output = outputPath(bs, h) orelse continue;
            if (output.remaining.type == .end or alreadyActive(bs, output.pci, output.framebuffer, false)) continue;
            bs.connectController(output.pci, null, output.remaining, false) catch {};
        }
    }
    extendSharedOutputs(bs);
    // Some drivers create GOP before programming a video mode. Preserve every
    // running mode and start only outputs explicitly reported as dormant.
    const heads = (bs.locateHandleBuffer(.{ .by_protocol = &Gop.guid }) catch return) orelse return;
    defer bs.freePool(@ptrCast(heads.ptr)) catch {};
    for (heads) |h| {
        const gop = (bs.handleProtocol(Gop, h) catch continue) orelse continue;
        var bytes: usize = 0;
        var info: *Gop.Mode.Info = undefined;
        switch (gop._query_mode(gop, 0, &bytes, &info)) {
            .not_started => {
                const output = outputPath(bs, h) orelse continue;
                if (unambiguousOutput(bs, h, heads, output)) gop.setMode(0) catch {};
            },
            .success => bs.freePool(@ptrCast(@alignCast(info))) catch {},
            else => {},
        }
    }
}

fn startLoader(bs: *BootServices) !uefi.Status {
    const loaded = (try bs.handleProtocol(uefi.protocol.LoadedImage, uefi.handle)) orelse return error.MissingVolume;
    const device = loaded.device_handle orelse return error.MissingVolume;
    const parent = (try bs.handleProtocol(Path, device)) orelse return error.MissingVolume;
    const filename = std.unicode.utf8ToUtf16LeStringLiteral("\\EFI\\BOOT\\LIMINE.EFI");
    // Copy the nodes through the volume, then append a FILEPATH and END node.
    // A UEFI node can start at an unaligned address.
    var end: *const Path = parent;
    while (end.type != .end) : (end = next(end)) {
        if (end.length < 4 or @intFromPtr(end) - @intFromPtr(parent) + end.length > 65535) return error.BadDevicePath;
    }
    if (end.subtype != 0xff or end.length != 4) return error.BadDevicePath;
    const prefix = @intFromPtr(end) - @intFromPtr(parent);
    const file_size = 4 + (filename.len + 1) * 2;
    const path = try uefi.pool_allocator.alloc(u8, prefix + file_size + 4);
    defer uefi.pool_allocator.free(path);
    @memcpy(path[0..prefix], @as([*]const u8, @ptrCast(parent))[0..prefix]);
    const file = path[prefix..];
    file[0..2].* = .{ 4, 4 };
    std.mem.writeInt(u16, file[2..4], file_size, .little);
    @memcpy(file[4..file_size], std.mem.sliceAsBytes(filename[0 .. filename.len + 1]));
    file[file_size..][0..4].* = .{ 0x7f, 0xff, 4, 0 };
    const child = try bs.loadImage(false, uefi.handle, .{ .device_path = @ptrCast(path.ptr) });
    return (try bs.startImage(child)).code;
}

pub fn main() uefi.Status {
    const bs = uefi.system_table.boot_services orelse return .unsupported;
    activateOutputs(bs);
    reportOutputs(bs);
    return startLoader(bs) catch {
        if (uefi.system_table.con_out) |out| _ = out.outputString(std.unicode.utf8ToUtf16LeStringLiteral("ZombieOS: could not start EFI/BOOT/LIMINE.EFI\r\n")) catch false;
        return .load_error;
    };
}

test "only add identified monitors to an advertised set preserving all active addresses" {
    try std.testing.expect(expands(&.{1}, &.{ 1, 2, 3 }, &.{ 2, 3 }));
    try std.testing.expect(expands(&.{ 2, 1 }, &.{ 3, 1, 2 }, &.{3}));
    try std.testing.expect(!expands(&.{1}, &.{ 2, 3 }, &.{ 2, 3 }));
    try std.testing.expect(!expands(&.{1}, &.{ 1, 2, 4 }, &.{ 2, 3 }));
    try std.testing.expect(!expands(&.{1}, &.{ 1, 1 }, &.{ 1, 2 }));
    try std.testing.expect(!expands(&.{}, &.{ 1, 2 }, &.{ 1, 2 }));
}

test "firmware-advertised combinations reach ConnectController" {
    try @import("display_test.zig").exercise(extendSharedOutputs, alreadyActive);
}

test "only a complete identity-mapped memory BAR matches PCI" {
    var descriptor = [_]u8{0} ** 48;
    descriptor[0] = 0x8a;
    descriptor[1] = 43;
    descriptor[46] = 0x79;
    const base: u64 = 0x120000000;
    std.mem.writeInt(u64, descriptor[14..22], base, .little);
    std.mem.writeInt(u64, descriptor[38..46], 16384, .little);
    try std.testing.expectEqual(@as(?u64, 16384), resourceLength(&descriptor, base));
    try std.testing.expect(resourceLength(descriptor[0..46], base) == null);
    try std.testing.expect(resourceLength(&descriptor, base + 4096) == null);
    descriptor[3] = 1;
    try std.testing.expect(resourceLength(&descriptor, base) == null);
    descriptor[3] = 0;
    descriptor[30] = 1;
    try std.testing.expect(resourceLength(&descriptor, base) == null);
    descriptor[30] = 0;
    descriptor[38] = 1;
    try std.testing.expect(resourceLength(&descriptor, base) == null);
}
