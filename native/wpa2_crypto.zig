// WPA2-Personal station primitives (IEEE 802.11 RSN, RFC 3394 and RFC 3610).
const std = @import("std");
const crypto = std.crypto;
const Sha1Hmac = crypto.auth.hmac.HmacSha1;
const Aes128 = crypto.core.aes.Aes128;
const Encryptor = @TypeOf(Aes128.initEnc(undefined));

export fn zos_wpa2_psk(pmk: *[32]u8, pass: [*]const u8, pass_len: usize, ssid: [*]const u8, ssid_len: usize) bool {
    @memset(pmk, 0);
    if (ssid_len == 0 or ssid_len > 32) return false;
    if (pass_len == 64) {
        _ = std.fmt.hexToBytes(pmk, pass[0..64]) catch {
            crypto.secureZero(u8, pmk);
            return false;
        };
        return true;
    }
    if (pass_len < 8 or pass_len > 63) return false;
    for (pass[0..pass_len]) |ch| {
        if (ch < 32 or ch > 126) return false;
    }
    crypto.pwhash.pbkdf2(pmk, pass[0..pass_len], ssid[0..ssid_len], 4096, Sha1Hmac) catch unreachable;
    return true;
}

fn orderedFields(ctx: *Sha1Hmac, a: []const u8, b: []const u8) void {
    const a_first = std.mem.order(u8, a, b) == .lt;
    ctx.update(if (a_first) a else b);
    ctx.update(if (a_first) b else a);
}

export fn zos_wpa2_ptk(ptk: *[64]u8, pmk: *const [32]u8, aa: *const [6]u8, spa: *const [6]u8, anonce: *const [32]u8, snonce: *const [32]u8) void {
    var prefix = Sha1Hmac.init(pmk);
    defer crypto.secureZero(u8, std.mem.asBytes(&prefix));
    prefix.update("Pairwise key expansion\x00");
    orderedFields(&prefix, aa, spa);
    orderedFields(&prefix, anonce, snonce);
    var digest: [20]u8 = undefined;
    defer crypto.secureZero(u8, &digest);
    var offset: usize = 0;
    var counter: u8 = 0;
    while (offset < ptk.len) : (counter += 1) {
        var ctx = prefix;
        defer crypto.secureZero(u8, std.mem.asBytes(&ctx));
        ctx.update(&.{counter});
        ctx.final(&digest);
        const n = @min(digest.len, ptk.len - offset);
        @memcpy(ptk[offset..][0..n], digest[0..n]);
        offset += n;
    }
}

export fn zos_wpa2_mic(out: *[16]u8, kck: *const [16]u8, eapol: [*]const u8, len: usize) void {
    var ctx = Sha1Hmac.init(kck);
    defer crypto.secureZero(u8, std.mem.asBytes(&ctx));
    var digest: [20]u8 = undefined;
    defer crypto.secureZero(u8, &digest);
    ctx.update(eapol[0..len]);
    ctx.final(&digest);
    out.* = digest[0..16].*;
}

export fn zos_wpa2_unwrap(out: [*]u8, kek: *const [16]u8, data: [*]const u8, len: usize) bool {
    if (len < 24 or len > 65535 or len % 8 != 0) return false;
    var aes = Aes128.initDec(kek.*);
    defer crypto.secureZero(u8, std.mem.asBytes(&aes));
    var block: [16]u8 = undefined;
    defer crypto.secureZero(u8, &block);
    block[0..8].* = data[0..8].*;
    const plain = out[0 .. len - 8];
    @memmove(plain, data[8..len]);
    const words = plain.len / 8;
    var round: usize = 6;
    while (round != 0) {
        round -= 1;
        var index = words;
        while (index != 0) : (index -= 1) {
            const t: u64 = round * words + index;
            const value = std.mem.readInt(u64, block[0..8], .big) ^ t;
            std.mem.writeInt(u64, block[0..8], value, .big);
            const word = plain[(index - 1) * 8 ..][0..8];
            block[8..16].* = word.*;
            aes.decrypt(&block, &block);
            word.* = block[8..16].*;
        }
    }
    if (!crypto.timing_safe.eql([8]u8, block[0..8].*, .{0xa6} ** 8)) {
        crypto.secureZero(u8, plain);
        return false;
    }
    return true;
}

fn macBlock(aes: *const Encryptor, state: *[16]u8, input: []const u8) void {
    for (input, 0..) |byte, i| state[i] ^= byte;
    aes.encrypt(state, state);
}

fn ccmpTag(aes: *const Encryptor, nonce: *const [13]u8, aad: []const u8, plain: []const u8) [8]u8 {
    // B0 has M=8, L=2. AAD uses its short two-byte length encoding.
    var state: [16]u8 = undefined;
    defer crypto.secureZero(u8, &state);
    state[0] = if (aad.len != 0) 0x59 else 0x19;
    state[1..14].* = nonce.*;
    std.mem.writeInt(u16, state[14..16], @intCast(plain.len), .big);
    aes.encrypt(&state, &state);
    if (aad.len != 0) {
        var encoded = [_]u8{0} ** 32;
        std.mem.writeInt(u16, encoded[0..2], @intCast(aad.len), .big);
        @memcpy(encoded[2..][0..aad.len], aad);
        macBlock(aes, &state, encoded[0..16]);
        if (aad.len > 14) macBlock(aes, &state, encoded[16..32]);
    }
    var offset: usize = 0;
    while (offset < plain.len) {
        const n = @min(16, plain.len - offset);
        macBlock(aes, &state, plain[offset..][0..n]);
        offset += n;
    }
    var ctr: [16]u8 = undefined;
    defer crypto.secureZero(u8, &ctr);
    ctr[0] = 1;
    ctr[1..14].* = nonce.*;
    ctr[14..16].* = .{ 0, 0 };
    aes.encrypt(&ctr, &ctr);
    var tag: [8]u8 = undefined;
    for (&tag, 0..) |*byte, i| byte.* = ctr[i] ^ state[i];
    return tag;
}

fn ccmpCrypt(aes: *const Encryptor, nonce: *const [13]u8, data: []u8) void {
    var counter: [16]u8 = undefined;
    counter[0] = 1;
    counter[1..14].* = nonce.*;
    var mask: [16]u8 = undefined;
    defer crypto.secureZero(u8, &mask);
    var offset: usize = 0;
    var sequence: u16 = 1;
    while (offset < data.len) : (sequence += 1) {
        std.mem.writeInt(u16, counter[14..16], sequence, .big);
        aes.encrypt(&mask, &counter);
        const n = @min(16, data.len - offset);
        for (data[offset..][0..n], mask[0..n]) |*byte, key| byte.* ^= key;
        offset += n;
    }
}

export fn zos_wpa2_seal(data: [*]u8, len: usize, tag: *[8]u8, tk: *const [16]u8, nonce: *const [13]u8, aad: [*]const u8, aad_len: usize) bool {
    if (len > 65535 or aad_len > 30) return false;
    var aes = Aes128.initEnc(tk.*);
    defer crypto.secureZero(u8, std.mem.asBytes(&aes));
    tag.* = ccmpTag(&aes, nonce, aad[0..aad_len], data[0..len]);
    ccmpCrypt(&aes, nonce, data[0..len]);
    return true;
}

export fn zos_wpa2_unseal(data: [*]u8, len: usize, tag: *const [8]u8, tk: *const [16]u8, nonce: *const [13]u8, aad: [*]const u8, aad_len: usize) bool {
    if (len > 65535 or aad_len > 30) return false;
    var aes = Aes128.initEnc(tk.*);
    defer crypto.secureZero(u8, std.mem.asBytes(&aes));
    ccmpCrypt(&aes, nonce, data[0..len]);
    const expected = ccmpTag(&aes, nonce, aad[0..aad_len], data[0..len]);
    if (!crypto.timing_safe.eql([8]u8, expected, tag.*)) {
        crypto.secureZero(u8, data[0..len]);
        return false;
    }
    return true;
}

fn hex(comptime digits: []const u8) [digits.len / 2]u8 {
    var bytes: [digits.len / 2]u8 = undefined;
    _ = std.fmt.hexToBytes(&bytes, digits) catch unreachable;
    return bytes;
}

test "IEEE 802.11-2012 Annex M.4.3 passphrase and raw PMK" {
    const expected = hex("f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e");
    var pmk: [32]u8 = undefined;
    try std.testing.expect(zos_wpa2_psk(&pmk, "password", 8, "IEEE", 4));
    try std.testing.expectEqual(expected, pmk);
    try std.testing.expect(zos_wpa2_psk(&pmk, "F42C6FC52DF0EBEF9EBB4B90B38A5F902E83FE1B135A70E23AED762E9710A12E", 64, "IEEE", 4));
    try std.testing.expectEqual(expected, pmk);
    try std.testing.expect(!zos_wpa2_psk(&pmk, "0" ** 62 ++ "zz", 64, "IEEE", 4));
    try std.testing.expectEqual([_]u8{0} ** 32, pmk);
    try std.testing.expect(!zos_wpa2_psk(&pmk, "invalid", 7, "IEEE", 4));
    try std.testing.expect(!zos_wpa2_psk(&pmk, "password", 8, "", 0));
}

test "IEEE 802.11-2012 tables M-13 through M-15 pairwise key hierarchy" {
    const pmk = hex("0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af");
    const aa = hex("a0a1a1a3a4a5");
    const sta = hex("b0b1b2b3b4b5");
    const anonce = hex("e0e1e2e3e4e5e6e7e8e9f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff000102030405");
    const snonce = hex("c0c1c2c3c4c5c6c7c8c9d0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5");
    const expected = hex("379f9852d0199236b94e407ce4c00ec8" ++ "47c9edc01c2c6e5b4910caddfb3e51a7" ++
        "b2360c79e9710fdd58bea93deaf06599" ++ "db980afbc29c152855740a6ce5ae3827");
    var ptk: [64]u8 = undefined;
    zos_wpa2_ptk(&ptk, &pmk, &aa, &sta, &anonce, &snonce);
    try std.testing.expectEqual(expected, ptk);
    zos_wpa2_ptk(&ptk, &pmk, &sta, &aa, &snonce, &anonce);
    try std.testing.expectEqual(expected, ptk);
}

test "RFC 2202 section 3 HMAC-SHA1 case 2 truncated to the EAPOL MIC length" {
    const key = "Jefe".* ++ ([_]u8{0} ** 12);
    const message = "what do ya want for nothing?";
    var mic: [16]u8 = undefined;
    zos_wpa2_mic(&mic, &key, message, message.len);
    try std.testing.expectEqual(hex("effcdf6ae5eb2fa2d27416d5f184df9c"), mic);
}

test "RFC 3394 section 4.1 key unwrap and rejection" {
    const key = hex("000102030405060708090a0b0c0d0e0f");
    const wrapped = hex("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5");
    var buf = wrapped;
    try std.testing.expect(zos_wpa2_unwrap(&buf, &key, &buf, buf.len));
    try std.testing.expectEqual(hex("00112233445566778899aabbccddeeff"), buf[0..16].*);
    buf = wrapped;
    buf[1] ^= 1;
    try std.testing.expect(!zos_wpa2_unwrap(&buf, &key, &buf, buf.len));
    try std.testing.expectEqual([_]u8{0} ** 16, buf[0..16].*);
    try std.testing.expect(!zos_wpa2_unwrap(&buf, &key, &buf, 16));
}

test "RFC 3610 packet vector 1 both directions and failed authentication" {
    const key = hex("c0c1c2c3c4c5c6c7c8c9cacbcccdcecf");
    const nonce = hex("00000003020100a0a1a2a3a4a5");
    const aad = hex("0001020304050607");
    const plain = hex("08090a0b0c0d0e0f101112131415161718191a1b1c1d1e");
    const cipher = hex("588c979a61c663d2f066d0c2c0f989806d5f6b61dac384");
    const expected_tag = hex("17e8d12cfdf926e0");
    var buf = plain;
    var tag: [8]u8 = undefined;
    try std.testing.expect(zos_wpa2_seal(&buf, buf.len, &tag, &key, &nonce, &aad, aad.len));
    try std.testing.expectEqual(cipher, buf);
    try std.testing.expectEqual(expected_tag, tag);
    try std.testing.expect(zos_wpa2_unseal(&buf, buf.len, &tag, &key, &nonce, &aad, aad.len));
    try std.testing.expectEqual(plain, buf);
    buf = cipher;
    tag[7] ^= 0x40;
    try std.testing.expect(!zos_wpa2_unseal(&buf, buf.len, &tag, &key, &nonce, &aad, aad.len));
    try std.testing.expectEqual([_]u8{0} ** plain.len, buf);
}
