// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

//! Low-level PIR v1.0.0 HIR text formatting utilities.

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
    // Fixed-width SIMD vector types (PIR v1.0.0 §3.3)
    v8i8,
    v4i16,
    v2i32,
    v2f32,
    v16i8,
    v8i16,
    v4i32,
    v2i64,
    v4f32,
    v2f64,
    v32i8,
    v16i16,
    v8i32,
    v4i64,
    v8f32,
    v4f64,
    v64i8,
    v32i16,
    v16i32,
    v8i64,
    v16f32,
    v8f64,

    pub fn name(self: ScalarTy) []const u8 {
        return @tagName(self);
    }

    pub fn isVec(self: ScalarTy) bool {
        return switch (self) {
            .v8i8,
            .v4i16,
            .v2i32,
            .v2f32,
            .v16i8,
            .v8i16,
            .v4i32,
            .v2i64,
            .v4f32,
            .v2f64,
            .v32i8,
            .v16i16,
            .v8i32,
            .v4i64,
            .v8f32,
            .v4f64,
            .v64i8,
            .v32i16,
            .v16i32,
            .v8i64,
            .v16f32,
            .v8f64,
            => true,
            else => false,
        };
    }

    pub fn vecElem(self: ScalarTy) ScalarTy {
        return switch (self) {
            .v8i8, .v16i8, .v32i8, .v64i8 => .i8,
            .v4i16, .v8i16, .v16i16, .v32i16 => .i16,
            .v2i32, .v4i32, .v8i32, .v16i32 => .i32,
            .v2i64, .v4i64, .v8i64 => .i64,
            .v2f32, .v4f32, .v8f32, .v16f32 => .f32,
            .v2f64, .v4f64, .v8f64 => .f64,
            else => self,
        };
    }

    pub fn vecLanes(self: ScalarTy) u32 {
        return switch (self) {
            .v2i32, .v2f32, .v2i64, .v2f64 => 2,
            .v4i16, .v4i32, .v4f32, .v4i64, .v4f64 => 4,
            .v8i8, .v8i16, .v8i32, .v8f32, .v8i64, .v8f64 => 8,
            .v16i8, .v16i16, .v16i32, .v16f32 => 16,
            .v32i8, .v32i16 => 32,
            .v64i8 => 64,
            else => 1,
        };
    }

    pub fn vecMaskTy(self: ScalarTy) ScalarTy {
        return switch (self) {
            .v2f32 => .v2i32,
            .v4f32 => .v4i32,
            .v8f32 => .v8i32,
            .v16f32 => .v16i32,
            .v2f64 => .v2i64,
            .v4f64 => .v4i64,
            .v8f64 => .v8i64,
            else => self,
        };
    }

    pub fn vecFor(elem: ScalarTy, lanes: u64) ?ScalarTy {
        return switch (elem) {
            .i8 => switch (lanes) {
                8 => .v8i8,
                16 => .v16i8,
                32 => .v32i8,
                64 => .v64i8,
                else => null,
            },
            .i16 => switch (lanes) {
                4 => .v4i16,
                8 => .v8i16,
                16 => .v16i16,
                32 => .v32i16,
                else => null,
            },
            .i32 => switch (lanes) {
                2 => .v2i32,
                4 => .v4i32,
                8 => .v8i32,
                16 => .v16i32,
                else => null,
            },
            .i64 => switch (lanes) {
                2 => .v2i64,
                4 => .v4i64,
                8 => .v8i64,
                else => null,
            },
            .f32 => switch (lanes) {
                2 => .v2f32,
                4 => .v4f32,
                8 => .v8f32,
                16 => .v16f32,
                else => null,
            },
            .f64 => switch (lanes) {
                2 => .v2f64,
                4 => .v4f64,
                8 => .v8f64,
                else => null,
            },
            else => null,
        };
    }

    pub fn isScalarInt(self: ScalarTy) bool {
        return switch (self) {
            .i8, .i16, .i32, .i64, .i128 => true,
            else => false,
        };
    }

    pub fn isInt(self: ScalarTy) bool {
        return switch (self) {
            .i8,
            .i16,
            .i32,
            .i64,
            .i128,
            .v8i8,
            .v4i16,
            .v2i32,
            .v16i8,
            .v8i16,
            .v4i32,
            .v2i64,
            .v32i8,
            .v16i16,
            .v8i32,
            .v4i64,
            .v64i8,
            .v32i16,
            .v16i32,
            .v8i64,
            => true,
            else => false,
        };
    }

    pub fn isFloat(self: ScalarTy) bool {
        return switch (self) {
            .f16,
            .f32,
            .f64,
            .v2f32,
            .v4f32,
            .v2f64,
            .v8f32,
            .v4f64,
            .v16f32,
            .v8f64,
            => true,
            else => false,
        };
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
            .v8i8, .v4i16, .v2i32, .v2f32 => 64,
            .v16i8, .v8i16, .v4i32, .v2i64, .v4f32, .v2f64 => 128,
            .v32i8, .v16i16, .v8i32, .v4i64, .v8f32, .v4f64 => 256,
            .v64i8, .v32i16, .v16i32, .v8i64, .v16f32, .v8f64 => 512,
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
            .v8i8, .v4i16, .v2i32, .v2f32 => 8,
            .v16i8, .v8i16, .v4i32, .v2i64, .v4f32, .v2f64 => 16,
            .v32i8, .v16i16, .v8i32, .v4i64, .v8f32, .v4f64 => 32,
            .v64i8, .v32i16, .v16i32, .v8i64, .v16f32, .v8f64 => 64,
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

    pub fn writeI128Lit(self: *Buf, val: i128) !void {
        if (val < 0) {
            try self.writeByte('-');
            try self.writeU128Lit(@abs(val));
        } else {
            try self.writeU128Lit(@intCast(val));
        }
    }

    pub fn writeFloat16Lit(self: *Buf, h: f16) !void {
        const bits: u16 = @bitCast(h);
        try self.print("f16:0x{x:0>4}", .{bits});
    }

    pub fn writeFloat32Lit(self: *Buf, f: f32) !void {
        const bits: u32 = @bitCast(f);
        if (std.math.isNan(f)) {
            try self.print("f32:0x{x:0>8}", .{bits});
            return;
        }
        if (std.math.isInf(f)) {
            try self.writeAll(if (f < 0) "-inf" else "inf");
            return;
        }
        // Emit exact hex float literal (supported by PIR §2.4) for bit-exact round-tripping.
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
        const bits: u64 = @bitCast(d);
        if (std.math.isNan(d)) {
            try self.print("f64:0x{x:0>16}", .{bits});
            return;
        }
        if (std.math.isInf(d)) {
            try self.writeAll(if (d < 0) "-inf" else "inf");
            return;
        }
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
