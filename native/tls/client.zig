const std = @import("std");
const Client = @import("upstream_client.zig");
const trust = @import("roots.zig");
const status = @cImport(@cInclude("app_stream.h"));
const Reader = std.Io.Reader;
const Writer = std.Io.Writer;

extern fn zos_tcp_read(out: [*]u8, len: usize, timeout_ms: u32) c_int;
extern fn zos_tcp_write(data: [*]const u8, len: usize, timeout_ms: u32) c_int;
extern fn zos_tls_time() i64;
extern fn zos_tls_entropy(out: [*]u8, len: usize) c_int;
extern fn zos_tls_policy_origin(bundle: c_int) void;
extern fn zos_tls_policy_host(host: [*]const u8, len: usize) c_int;
extern fn zos_tls_abort() noreturn;

// Zig's scalar blinding also uses std.crypto.random, independently of the
// handshake seed. Its synchronous fill callback consumes this session's CSPRNG.
var blinding: std.Random.DefaultCsprng = undefined;
pub const std_options: std.Options = .{
    .crypto_always_getrandom = true,
    .cryptoRandomSeed = fillRandom,
};
fn fillRandom(buf: []u8) void {
    blinding.fill(buf);
}
pub const panic = std.debug.FullPanic(struct {
    fn fail(_: []const u8, _: ?usize) noreturn {
        zos_tls_abort();
    }
}.fail);

const n = Client.min_buffer_len;
const timeout_ms = 10000;
var wire_in: [n]u8 = undefined;
var wire_out: [n]u8 = undefined;
var plain_in: [n]u8 = undefined;
var plain_out: [16384]u8 = undefined;
const ca_bytes = total: {
    var size: usize = 0;
    for (trust.application) |root| size += root.len;
    break :total size;
};
// The application set includes both system sets. Reserve certificate bytes
// once, leaving workspace for the subject-name index on this single TLS slot.
var ca_storage: [ca_bytes + 4096]u8 = undefined;
var connected = false;
var client: Client = undefined;
var input: Reader = undefined;
var output: Writer = undefined;

fn stream(_: *Reader, w: *Writer, limit: std.Io.Limit) Reader.StreamError!usize {
    const buffer = try w.writableSliceGreedy(1);
    const len = limit.minInt(buffer.len);
    if (len == 0) return 0;
    const got = zos_tcp_read(buffer.ptr, len, timeout_ms);
    if (got < 0 or @as(usize, @intCast(got)) > len) return error.ReadFailed;
    if (got == 0) return error.EndOfStream;
    w.advance(@intCast(got));
    return @intCast(got);
}

fn send(buf: []const u8) Writer.Error!void {
    var offset: usize = 0;
    while (offset < buf.len) {
        const part = buf[offset..];
        const count = zos_tcp_write(part.ptr, part.len, timeout_ms);
        if (count <= 0 or @as(usize, @intCast(count)) > part.len) return error.WriteFailed;
        offset += @intCast(count);
    }
}

fn drain(w: *Writer, data: []const []const u8, splat: usize) Writer.Error!usize {
    try send(w.buffer[0..w.end]);
    w.end = 0;
    var amount: usize = 0;
    for (data, 0..) |part, i| {
        for (0..if (i == data.len - 1) splat else 1) |_| {
            try send(part);
            amount += part.len;
        }
    }
    return amount;
}

export fn zos_tls_wipe_impl() void {
    connected = false;
    std.crypto.secureZero(u8, std.mem.asBytes(&blinding));
    std.crypto.secureZero(u8, &wire_in);
    std.crypto.secureZero(u8, &wire_out);
    std.crypto.secureZero(u8, &plain_in);
    std.crypto.secureZero(u8, &plain_out);
    std.crypto.secureZero(u8, std.mem.asBytes(&client));
}

export fn zos_tls_open_impl() c_int {
    zos_tls_policy_origin(0);
    return @intFromBool(openFor("identitytoolkit.googleapis.com", &trust.identity, false) == status.ZOS_STREAM_READY);
}

export fn zos_tls_open_bundle_impl() c_int {
    zos_tls_policy_origin(1);
    return @intFromBool(openFor("www.zombieos.com", &trust.website, false) == status.ZOS_STREAM_READY);
}

export fn zos_tls_open_host_impl(p: [*]const u8, len: usize) c_int {
    if (len == 0 or len > 253) return 0;
    const identity_kind = zos_tls_policy_host(p, len);
    if (identity_kind != 1 and identity_kind != 2) return 0;
    return openFor(p[0..len], &trust.application, identity_kind == 2);
}

fn handshakeError(err: anyerror) c_int {
    return switch (err) {
        error.CertificateTimeInvalid => status.ZOS_STREAM_TLS_CLOCK,
        error.InsufficientEntropy => status.ZOS_STREAM_TLS_ENTROPY,
        error.CertificateNotYetValid, error.CertificateExpired => status.ZOS_STREAM_TLS_CERT_TIME,
        error.CertificateHostMismatch => status.ZOS_STREAM_TLS_HOSTNAME,
        error.TlsCertificateNotVerified => status.ZOS_STREAM_TLS_ISSUER,
        error.CertificatePolicyRejected, error.CertificateIssuerMismatch,
        error.CertificateFieldHasInvalidLength, error.CertificateFieldHasWrongDataType,
        error.CertificatePublicKeyInvalid, error.CertificateSignatureAlgorithmMismatch,
        error.CertificateSignatureAlgorithmUnsupported, error.CertificateSignatureInvalid,
        error.CertificateSignatureInvalidLength, error.CertificateSignatureNamedCurveUnsupported,
        error.CertificateSignatureUnsupportedBitCount, error.UnsupportedCertificateVersion,
        error.CertificateHasUnrecognizedObjectId, error.CertificateHasInvalidBitString,
        error.SignatureVerificationFailed, error.InvalidSignature, error.WeakPublicKey,
        => status.ZOS_STREAM_TLS_CERTIFICATE,
        error.TlsConnectionTruncated, error.ReadFailed, error.WriteFailed => status.ZOS_STREAM_TLS_IO,
        else => status.ZOS_STREAM_TLS_NEGOTIATION,
    };
}

fn openFor(host: []const u8, roots: []const []const u8, ipv4: bool) c_int {
    zos_tls_wipe_impl();
    var seed: [std.Random.DefaultCsprng.secret_seed_length]u8 = undefined;
    if (zos_tls_entropy(&seed, seed.len) != 1) return status.ZOS_STREAM_TLS_ENTROPY;
    blinding = std.Random.DefaultCsprng.init(seed);
    var opened = false;
    defer if (!opened) zos_tls_wipe_impl();
    std.crypto.secureZero(u8, &seed);
    const now = zos_tls_time();
    if (now <= 0) return status.ZOS_STREAM_TLS_CLOCK;
    var allocator = std.heap.FixedBufferAllocator.init(&ca_storage);
    const gpa = allocator.allocator();
    var bundle: std.crypto.Certificate.Bundle = .{};
    bundle.bytes.ensureTotalCapacityPrecise(gpa, ca_bytes) catch return 0;
    for (roots) |root| {
        const index: u32 = @intCast(bundle.bytes.items.len);
        const parsed = (std.crypto.Certificate{ .buffer = root, .index = 0 }).parse() catch return 0;
        if (now < parsed.validity.not_before or now > parsed.validity.not_after) continue;
        bundle.bytes.appendSlice(gpa, root) catch return 0;
        bundle.parseCert(gpa, index, now) catch return 0;
    }
    if (bundle.map.count() == 0) return status.ZOS_STREAM_TLS_CERT_TIME;
    input = .{ .vtable = &.{ .stream = stream }, .buffer = &wire_in, .end = 0, .seek = 0 };
    output = .{ .vtable = &.{ .drain = drain }, .buffer = &wire_out };
    client = Client.init(&input, &output, .{
        .host = if (ipv4) .ipv4_san else .{ .explicit = host }, .ca = .{ .bundle = bundle },
        .read_buffer = &plain_in, .write_buffer = &plain_out,
    }) catch |err| return handshakeError(err);
    connected = true;
    opened = true;
    return status.ZOS_STREAM_READY;
}

export fn zos_tls_write_impl(p: [*]const u8, len: usize) c_int {
    if (!connected or len > 32768) return -1;
    client.writer.writeAll(p[0..len]) catch { zos_tls_wipe_impl(); return -1; };
    client.writer.flush() catch { zos_tls_wipe_impl(); return -1; };
    output.flush() catch { zos_tls_wipe_impl(); return -1; };
    return @intCast(len);
}

export fn zos_tls_read_impl(p: [*]u8, len: usize) c_int {
    if (!connected or len > 32768) return -1;
    if (len == 0) return 0;
    // Peek one byte to block for one record, then drain only available plaintext.
    _ = client.reader.peek(1) catch |err| switch (err) {
        error.EndOfStream => return if (client.received_close_notify) 0 else -1,
        error.ReadFailed => { zos_tls_wipe_impl(); return -1; },
    };
    const bytes = client.reader.buffered();
    const size = @min(bytes.len, len);
    @memcpy(p[0..size], bytes[0..size]);
    client.reader.toss(size);
    return @intCast(size);
}

export fn zos_tls_close_impl() void {
    if (connected) {
        client.end() catch {};
        output.flush() catch {};
    }
    zos_tls_wipe_impl();
}
