// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause

//! Low-level PIR v0.3.0 HIR text formatting utilities.

const std = @import("std");
const Allocator = std.mem.Allocator;

pub const ScalarTy = enum {
    i8,
    i16,
    i32,
    i64,
    i128,
    f16,
    f32,
    f64,
    ptr,
    void,

    pub fn name(self: ScalarTy) []const u8 {
        return switch (self) {
            .i8 => "i8",
            .i16 => "i16",
            .i32 => "i32",
            .i64 => "i64",
            .i128 => "i128",
            .f16 => "f16",
            .f32 => "f32",
            .f64 => "f64",
            .ptr => "ptr",
            .void => "void",
        };
    }

    pub fn isInt(self: ScalarTy) bool {
        return switch (self) {
            .i8, .i16, .i32, .i64, .i128 => true,
            else => false,
        };
    }

    pub fn isFloat(self: ScalarTy) bool {
        return self == .f16 or self == .f32 or self == .f64;
    }

    pub fn bitWidth(self: ScalarTy, ptr_bits: u16) u16 {
        return switch (self) {
            .i8 => 8,
            .i16, .f16 => 16,
            .i32, .f32 => 32,
            .i64, .f64 => 64,
            .i128 => 128,
            .ptr => ptr_bits,
            .void => 0,
        };
    }

    pub fn byteSize(self: ScalarTy, ptr_bytes: u64) u64 {
        return switch (self) {
            .i8 => 1,
            .i16, .f16 => 2,
            .i32, .f32 => 4,
            .i64, .f64 => 8,
            .i128 => 16,
            .ptr => ptr_bytes,
            .void => 0,
        };
    }

    pub fn intForBits(bits: u64) ScalarTy {
        if (bits <= 8) return .i8;
        if (bits <= 16) return .i16;
        if (bits <= 32) return .i32;
        if (bits <= 64) return .i64;
        return .i128;
    }
};

pub const Buf = struct {
    list: std.ArrayList(u8) = .empty,
    gpa: Allocator,

    pub fn init(gpa: Allocator) Buf {
        return .{ .list = .empty, .gpa = gpa };
    }

    pub fn deinit(self: *Buf) void {
        self.list.deinit(self.gpa);
    }

    pub fn items(self: *const Buf) []const u8 {
        return self.list.items;
    }

    pub fn writeAll(self: *Buf, s: []const u8) !void {
        try self.list.appendSlice(self.gpa, s);
    }

    pub fn writeByte(self: *Buf, b: u8) !void {
        try self.list.append(self.gpa, b);
    }

    pub fn print(self: *Buf, comptime fmt: []const u8, args: anytype) !void {
        try self.list.print(self.gpa, fmt, args);
    }

    pub fn writeGlobalSym(self: *Buf, raw_name: []const u8) !void {
        try self.writeByte('@');
        if (isBareSym(raw_name)) {
            try self.writeAll(raw_name);
        } else {
            try self.writeEscapedString(raw_name);
        }
    }

    pub fn writeEscapedString(self: *Buf, bytes: []const u8) !void {
        try self.writeByte('"');
        for (bytes) |b| {
            switch (b) {
                '\n' => try self.writeAll("\\n"),
                '\r' => try self.writeAll("\\r"),
                '\t' => try self.writeAll("\\t"),
                '\\' => try self.writeAll("\\\\"),
                '"' => try self.writeAll("\\\""),
                0 => try self.writeAll("\\0"),
                else => if (b >= 0x20 and b <= 0x7E)
                    try self.writeByte(b)
                else
                    try self.print("\\x{x:0>2}", .{b}),
            }
        }
        try self.writeByte('"');
    }

    pub fn writeU128Lit(self: *Buf, val: u128) !void {
        const hi: u64 = @intCast(val >> 64);
        const lo: u64 = @truncate(val);
        if (hi == 0) {
            try self.print("{d}", .{lo});
        } else {
            try self.print("0x{x}{x:0>16}", .{ hi, lo });
        }
    }

    pub fn writeFloat16Lit(self: *Buf, h: f16) !void {
        const bits: u16 = @bitCast(h);
        try self.print("f16:0x{x:0>4}", .{bits});
    }

    pub fn writeFloat32Lit(self: *Buf, f: f32) !void {
        if (std.math.isNan(f)) {
            const bits: u32 = @bitCast(f);
            try self.writeAll(if ((bits & 0x8000_0000) != 0) "-nan" else "nan");
            return;
        }
        if (std.math.isInf(f)) {
            try self.writeAll(if (f < 0) "-inf" else "inf");
            return;
        }
        // Emit exact hex float literal (supported by PIR §2.4) for bit-exact round-tripping.
        const bits: u32 = @bitCast(f);
        if (bits == 0) {
            try self.writeAll("0.0");
            return;
        }
        if (bits == 0x8000_0000) {
            try self.writeAll("-0.0");
            return;
        }
        const d: f64 = @floatCast(f);
        try self.print("{x}", .{d});
    }

    pub fn writeFloat64Lit(self: *Buf, d: f64) !void {
        if (std.math.isNan(d)) {
            const bits: u64 = @bitCast(d);
            try self.writeAll(if ((bits >> 63) != 0) "-nan" else "nan");
            return;
        }
        if (std.math.isInf(d)) {
            try self.writeAll(if (d < 0) "-inf" else "inf");
            return;
        }
        const bits: u64 = @bitCast(d);
        if (bits == 0) {
            try self.writeAll("0.0");
            return;
        }
        if (bits == 0x8000_0000_0000_0000) {
            try self.writeAll("-0.0");
            return;
        }
        try self.print("{x}", .{d});
    }
};

pub fn isBareSym(s: []const u8) bool {
    if (s.len == 0) return false;
    const c0 = s[0];
    if (!((c0 >= 'A' and c0 <= 'Z') or (c0 >= 'a' and c0 <= 'z') or c0 == '_')) return false;
    for (s[1..]) |c| {
        if (!((c >= 'A' and c <= 'Z') or (c >= 'a' and c <= 'z') or (c >= '0' and c <= '9') or c == '_')) {
            return false;
        }
    }
    return true;
}

pub fn sanitizeIdent(arena: Allocator, s: []const u8) ![]const u8 {
    var out = try arena.alloc(u8, s.len);
    for (s, 0..) |c, idx| {
        out[idx] = if ((c >= 'A' and c <= 'Z') or (c >= 'a' and c <= 'z') or (c >= '0' and c <= '9') or c == '_')
            c
        else
            '_';
    }
    return out;
}
