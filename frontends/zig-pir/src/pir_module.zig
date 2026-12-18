// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

//! Module-level PIR v1.0.0 HIR state: type classification, C-ABI aggregate type
//! definitions, indirect call signatures, deterministic symbol naming, worklists,
//! structured debug info, and target-exact constant data serialization with pointer relocations.

const std = @import("std");
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const build_options = @import("build_options");
const zc = @import("zig_compiler");
const pw = @import("pir_writer.zig");

const InternPool = zc.InternPool;
const Type = zc.Type;
const Value = zc.Value;
const Zcu = zc.Zcu;
const codegen = zc.codegen;
const ScalarTy = pw.ScalarTy;
const Buf = pw.Buf;

pub const PirRep = union(enum) {
    none,
    scalar: ScalarTy,
    aggregate,
};

pub const OptionalRepr = enum {
    ptr_like,
    error_set,
    slice_like,
    opv_payload,
    @"struct",
};

pub const PackedCAbiBacking = struct {
    backing_ty: Type,
    sc: ScalarTy,
};

pub const SymDeclInfo = struct {
    sig_def: []const u8,
    is_c: bool,
};

pub const DataItem = union(enum) {
    bytes: []const u8,
    zero: u64,
    reloc: struct {
        sym: []const u8,
        offset: u64,
    },
};

pub const DataBuilder = struct {
    gpa: Allocator,
    items: std.ArrayList(DataItem) = .empty,
    cur_bytes: std.ArrayList(u8) = .empty,
    byte_pos: u64 = 0,

    pub fn init(gpa: Allocator) DataBuilder {
        return .{ .gpa = gpa };
    }

    pub fn deinit(self: *DataBuilder) void {
        for (self.items.items) |it| {
            switch (it) {
                .bytes => |b| self.gpa.free(b),
                else => {},
            }
        }
        self.items.deinit(self.gpa);
        self.cur_bytes.deinit(self.gpa);
    }

    fn flushBytes(self: *DataBuilder) !void {
        if (self.cur_bytes.items.len == 0) return;
        const owned = try self.gpa.dupe(u8, self.cur_bytes.items);
        self.cur_bytes.clearRetainingCapacity();
        try self.items.append(self.gpa, .{ .bytes = owned });
    }

    pub fn writeBytes(self: *DataBuilder, data: []const u8) !void {
        if (data.len == 0) return;
        try self.cur_bytes.appendSlice(self.gpa, data);
        self.byte_pos += data.len;
    }

    pub fn writeByte(self: *DataBuilder, b: u8) !void {
        try self.cur_bytes.append(self.gpa, b);
        self.byte_pos += 1;
    }

    pub fn writeZeros(self: *DataBuilder, count: u64) !void {
        if (count == 0) return;
        if (count <= 16) {
            var i: u64 = 0;
            while (i < count) : (i += 1) {
                try self.cur_bytes.append(self.gpa, 0);
            }
            self.byte_pos += count;
            return;
        }
        try self.flushBytes();
        if (self.items.items.len > 0) {
            if (self.items.items[self.items.items.len - 1] == .zero) {
                self.items.items[self.items.items.len - 1].zero += count;
                self.byte_pos += count;
                return;
            }
        }
        try self.items.append(self.gpa, .{ .zero = count });
        self.byte_pos += count;
    }

    pub fn writeSplat(self: *DataBuilder, b: u8, count: u64) !void {
        if (count == 0) return;
        if (b == 0) return self.writeZeros(count);
        var i: u64 = 0;
        while (i < count) : (i += 1) {
            try self.cur_bytes.append(self.gpa, b);
        }
        self.byte_pos += count;
    }

    pub fn writeInt(self: *DataBuilder, comptime T: type, val: T, endian: std.builtin.Endian) !void {
        var bytes: [@divExact(@typeInfo(T).int.bits, 8)]u8 = undefined;
        std.mem.writeInt(T, &bytes, val, endian);
        try self.writeBytes(&bytes);
    }

    pub fn writeReloc(self: *DataBuilder, sym: []const u8, offset: u64, ptr_bytes: u64) !void {
        try self.flushBytes();
        try self.items.append(self.gpa, .{ .reloc = .{ .sym = sym, .offset = offset } });
        self.byte_pos += ptr_bytes;
    }

    pub fn isAllZero(self: *DataBuilder) bool {
        for (self.items.items) |it| {
            switch (it) {
                .zero => {},
                .reloc => return false,
                .bytes => |bs| {
                    for (bs) |b| if (b != 0) return false;
                },
            }
        }
        for (self.cur_bytes.items) |b| if (b != 0) return false;
        return true;
    }

    pub fn finishToBuf(self: *DataBuilder, out: *Buf) !void {
        try self.flushBytes();
        for (self.items.items) |it| {
            switch (it) {
                .bytes => |bs| {
                    try out.writeAll("    .bytes ");
                    try out.writeEscapedString(bs);
                    try out.writeByte('\n');
                },
                .zero => |n| try out.print("    .zero {d}\n", .{n}),
                .reloc => |r| {
                    try out.writeAll("    .ptr ");
                    try out.writeGlobalSym(r.sym);
                    if (r.offset != 0) {
                        try out.print(" + {d}", .{r.offset});
                    }
                    try out.writeByte('\n');
                },
            }
        }
    }
};

pub const UavKey = struct {
    val: InternPool.Index,
    orig_ty: InternPool.Index,
};

pub const UavExportInfo = struct {
    name: []const u8,
    linkage: std.lang.GlobalLinkage,
    section: ?[]const u8,
};

pub const UnionOffsets = struct {
    tag_off: u64,
    payload_off: u64,
    tag_size: u64,
    payload_size: u64,
};

pub const PirModule = struct {
    gpa: Allocator,
    arena: Allocator,
    pt: Zcu.PerThread,
    zcu: *Zcu,
    ip: *InternPool,
    target_triple: []const u8,
    target: *const std.Target,
    ptr_bits: u16,
    ptr_bytes: u64,
    ptr_int_ty: ScalarTy,
    endian: std.builtin.Endian,

    // Export map: Nav.Index -> exported symbol name (primary export).
    nav_export_name: std.AutoHashMapUnmanaged(InternPool.Nav.Index, []const u8) = .empty,
    nav_export_linkage: std.AutoHashMapUnmanaged(InternPool.Nav.Index, std.lang.GlobalLinkage) = .empty,
    nav_export_section: std.AutoHashMapUnmanaged(InternPool.Nav.Index, []const u8) = .empty,
    extra_nav_exports: std.ArrayList(struct {
        nav_idx: InternPool.Nav.Index,
        name: []const u8,
        linkage: std.lang.GlobalLinkage,
    }) = .empty,

    // Export map for UAVs (comptime values exported via @export).
    uav_exports: std.AutoHashMapUnmanaged(InternPool.Index, UavExportInfo) = .empty,
    extra_uav_exports: std.ArrayList(struct { val_ip: InternPool.Index, info: UavExportInfo }) = .empty,

    // Deterministic symbol names for Navs and UAVs.
    nav_sym_names: std.AutoHashMapUnmanaged(InternPool.Nav.Index, []const u8) = .empty,
    uav_sym_names: std.AutoHashMapUnmanaged(InternPool.Index, []const u8) = .empty,
    next_uav_id: u32 = 0,

    // Worklists (order-preserving ArrayHashMap).
    func_queue: std.AutoArrayHashMapUnmanaged(InternPool.Index, void) = .empty,
    global_nav_queue: std.AutoArrayHashMapUnmanaged(InternPool.Nav.Index, void) = .empty,
    extern_func_queue: std.AutoArrayHashMapUnmanaged(InternPool.Nav.Index, void) = .empty,
    extern_global_queue: std.AutoArrayHashMapUnmanaged(InternPool.Nav.Index, void) = .empty,
    uav_queue: std.AutoArrayHashMapUnmanaged(InternPool.Index, u32) = .empty, // val -> min align
    emitted_global_navs: usize = 0,
    emitted_uavs: usize = 0,

    // C-ABI aggregate type definitions (`.type @T_N, ...`).
    agg_type_by_def: std.StringHashMapUnmanaged([]const u8) = .empty,
    agg_type_defs: std.ArrayList(struct { name: []const u8, def: []const u8 }) = .empty,
    agg_type_by_zig: std.AutoHashMapUnmanaged(InternPool.Index, []const u8) = .empty,

    // Indirect call signature definitions (`.sig @S_N ...`).
    sig_by_def: std.StringHashMapUnmanaged([]const u8) = .empty,
    sig_defs: std.ArrayList(struct { name: []const u8, def: []const u8 }) = .empty,

    // Canonical declared signature per function symbol (for `: @Sig` call-site overrides
    // when multiple `extern` declarations share a symbol name with differing signatures).
    sym_declared_sig: std.StringHashMapUnmanaged(SymDeclInfo) = .empty,

    // Runtime helper externs declared on demand (e.g. libm, compiler_rt).
    helper_externs: std.StringArrayHashMapUnmanaged([]const u8) = .empty,

    // Deduplicated auxiliary `.rodata` definitions emitted on demand (e.g. `@__zig_tagstr_*`).
    aux_rodata: std.StringArrayHashMapUnmanaged([]const u8) = .empty,

    // Debug source files registered (`.file <id>, "<path>"`).
    file_ids: std.AutoHashMapUnmanaged(Zcu.File.Index, u32) = .empty,
    file_paths: std.ArrayList([]const u8) = .empty,

    // Structured PIR v1.0.0 debug metadata (`.dbg_cu`, `.dbg_base`, `.dbg_proc`, `.dbg_var`, ...).
    emit_debug_info: bool = false,
    dbg_dir: []const u8 = ".",
    dbg_opt_level: u32 = 0,
    dbg_cu_emitted: bool = false,
    dbg_defs: Buf,
    dbg_type_by_key: std.StringHashMapUnmanaged([]const u8) = .empty,
    next_dbg_id: u32 = 0,

    // Error name table emitted on demand (`@errorName`).
    need_error_name_table: bool = false,

    // Output section buffers.
    globals_buf: Buf,
    funcs_buf: Buf,

    pub fn init(
        gpa: Allocator,
        arena: Allocator,
        pt: Zcu.PerThread,
        target_triple: []const u8,
        emit_debug_info: bool,
        dbg_dir: []const u8,
        dbg_opt_level: u32,
    ) PirModule {
        const zcu = pt.zcu;
        const target = zcu.getTarget();
        const ptr_bits = target.ptrBitWidth();
        const ptr_bytes: u64 = @divExact(ptr_bits, 8);
        return .{
            .gpa = gpa,
            .arena = arena,
            .pt = pt,
            .zcu = zcu,
            .ip = &zcu.intern_pool,
            .target_triple = target_triple,
            .target = target,
            .ptr_bits = ptr_bits,
            .ptr_bytes = ptr_bytes,
            .ptr_int_ty = if (ptr_bits <= 16) .i16 else if (ptr_bits <= 32) .i32 else .i64,
            .endian = target.cpu.arch.endian(),
            .emit_debug_info = emit_debug_info,
            .dbg_dir = dbg_dir,
            .dbg_opt_level = dbg_opt_level,
            .dbg_defs = Buf.init(gpa),
            .globals_buf = Buf.init(gpa),
            .funcs_buf = Buf.init(gpa),
        };
    }

    pub fn deinit(self: *PirModule) void {
        self.nav_export_name.deinit(self.gpa);
        self.nav_export_linkage.deinit(self.gpa);
        self.nav_export_section.deinit(self.gpa);
        self.extra_nav_exports.deinit(self.gpa);
        self.uav_exports.deinit(self.gpa);
        self.extra_uav_exports.deinit(self.gpa);
        self.nav_sym_names.deinit(self.gpa);
        self.uav_sym_names.deinit(self.gpa);
        self.func_queue.deinit(self.gpa);
        self.global_nav_queue.deinit(self.gpa);
        self.extern_func_queue.deinit(self.gpa);
        self.extern_global_queue.deinit(self.gpa);
        self.uav_queue.deinit(self.gpa);
        self.agg_type_by_def.deinit(self.gpa);
        self.agg_type_defs.deinit(self.gpa);
        self.agg_type_by_zig.deinit(self.gpa);
        self.sig_by_def.deinit(self.gpa);
        self.sig_defs.deinit(self.gpa);
        self.sym_declared_sig.deinit(self.gpa);
        self.helper_externs.deinit(self.gpa);
        self.aux_rodata.deinit(self.gpa);
        self.file_ids.deinit(self.gpa);
        self.file_paths.deinit(self.gpa);
        self.dbg_type_by_key.deinit(self.gpa);
        self.dbg_defs.deinit();
        self.globals_buf.deinit();
        self.funcs_buf.deinit();
    }

    pub fn classifyLegalVec(self: *const PirModule, ty: Type) ?ScalarTy {
        if (ty.zigTypeTag(self.zcu) != .vector) return null;
        const len = ty.vectorLen(self.zcu);
        const elem = ty.childType(self.zcu);
        const elem_sc: ScalarTy = switch (elem.zigTypeTag(self.zcu)) {
            .int => blk: {
                const info = elem.intInfo(self.zcu);
                break :blk switch (info.bits) {
                    8 => .i8,
                    16 => .i16,
                    32 => .i32,
                    64 => .i64,
                    else => return null,
                };
            },
            .float => blk: {
                const bits = elem.floatBits(self.target);
                break :blk switch (bits) {
                    32 => .f32,
                    64 => .f64,
                    else => return null,
                };
            },
            else => return null,
        };
        return ScalarTy.vecFor(elem_sc, len);
    }

    pub fn classifyOptional(self: *const PirModule, opt_ty: Type) OptionalRepr {
        // C pointers `[*c]T` can appear in `is_null` / `is_non_null`.
        if (opt_ty.zigTypeTag(self.zcu) == .pointer) return .ptr_like;
        const payload_ty = opt_ty.optionalChild(self.zcu);
        if (opt_ty.optionalReprIsPayload(self.zcu)) {
            return switch (payload_ty.zigTypeTag(self.zcu)) {
                .error_set => .error_set,
                .pointer => if (payload_ty.isSlice(self.zcu)) .slice_like else .ptr_like,
                else => unreachable,
            };
        }
        if (!payload_ty.hasRuntimeBits(self.zcu)) return .opv_payload;
        return .@"struct";
    }

    /// If `ty` is a `packed struct` or `packed union` whose backing integer fits in a PIR
    /// scalar (`<= 128` bits), returns the backing integer Zig type and PIR scalar type for
    /// C ABI lowering.
    pub fn packedCAbiBacking(self: *const PirModule, ty: Type) ?PackedCAbiBacking {
        if (!ty.hasRuntimeBits(self.zcu)) return null;
        const tag = ty.zigTypeTag(self.zcu);
        if (tag != .@"struct" and tag != .@"union") return null;
        if (ty.containerLayout(self.zcu) != .@"packed") return null;
        const backing_ty = ty.backingIntType(self.zcu);
        return switch (self.classifyType(backing_ty)) {
            .scalar => |sc| .{ .backing_ty = backing_ty, .sc = sc },
            else => null,
        };
    }

    /// Returns true if `ty` is or recursively contains a bitpacked storage type
    /// (`@Vector(N, bool)`, `packed struct`, or `packed union`), whose field stores
    /// lower to read-modify-write sequences that would otherwise read uninit stack bytes.
    pub fn typeContainsBitpacked(self: *const PirModule, ty: Type) bool {
        if (!ty.hasRuntimeBits(self.zcu)) return false;
        return switch (ty.zigTypeTag(self.zcu)) {
            .vector => ty.childType(self.zcu).zigTypeTag(self.zcu) == .bool,
            .@"struct" => blk: {
                if (ty.isTuple(self.zcu)) {
                    const tup = self.ip.indexToKey(ty.toIntern()).tuple_type;
                    for (tup.types.get(self.ip), tup.values.get(self.ip)) |fty_ip, fval_ip| {
                        if (fval_ip != .none) continue;
                        if (self.typeContainsBitpacked(Type.fromInterned(fty_ip))) break :blk true;
                    }
                    break :blk false;
                }
                const st = self.ip.loadStructType(ty.toIntern());
                if (st.layout == .@"packed") break :blk true;
                const field_types = st.field_types.get(self.ip);
                var it = st.iterateRuntimeOrder(self.ip);
                while (it.next()) |fi| {
                    if (self.typeContainsBitpacked(Type.fromInterned(field_types[fi]))) break :blk true;
                }
                break :blk false;
            },
            .@"union" => blk: {
                const un = self.zcu.typeToUnion(ty).?;
                if (un.layout == .@"packed") break :blk true;
                for (un.field_types.get(self.ip)) |fty_ip| {
                    if (self.typeContainsBitpacked(Type.fromInterned(fty_ip))) break :blk true;
                }
                break :blk false;
            },
            .array => self.typeContainsBitpacked(ty.childType(self.zcu)),
            .optional => self.typeContainsBitpacked(ty.optionalChild(self.zcu)),
            .error_union => self.typeContainsBitpacked(ty.errorUnionPayload(self.zcu)),
            else => false,
        };
    }

    pub fn classifyType(self: *const PirModule, ty: Type) PirRep {
        if (!ty.hasRuntimeBits(self.zcu)) return .none;
        return switch (ty.zigTypeTag(self.zcu)) {
            .bool => .{ .scalar = .i8 },
            .int => blk: {
                const info = ty.intInfo(self.zcu);
                if (info.bits == 0) break :blk .none;
                if (info.bits <= 128) break :blk .{ .scalar = ScalarTy.intForBits(info.bits) };
                break :blk .aggregate;
            },
            .@"enum" => blk: {
                const tag_ty = ty.backingIntType(self.zcu);
                break :blk self.classifyType(tag_ty);
            },
            .error_set => .{ .scalar = ScalarTy.intForBits(self.zcu.errorSetBits()) },
            .float => blk: {
                const bits = ty.floatBits(self.target);
                break :blk switch (bits) {
                    16 => .{ .scalar = .f16 },
                    32 => .{ .scalar = .f32 },
                    64 => .{ .scalar = .f64 },
                    else => .aggregate,
                };
            },
            .pointer => blk: {
                if (ty.isSlice(self.zcu)) break :blk .aggregate;
                break :blk .{ .scalar = .ptr };
            },
            .optional => switch (self.classifyOptional(ty)) {
                .ptr_like => .{ .scalar = .ptr },
                .error_set => .{ .scalar = ScalarTy.intForBits(self.zcu.errorSetBits()) },
                .slice_like, .opv_payload, .@"struct" => .aggregate,
            },
            .vector => blk: {
                if (self.classifyLegalVec(ty)) |vt| break :blk .{ .scalar = vt };
                break :blk .aggregate;
            },
            .@"struct", .@"union", .array, .error_union => .aggregate,
            .@"fn" => .{ .scalar = .ptr },
            else => .none,
        };
    }

    pub fn isSignedInt(self: *const PirModule, ty: Type) bool {
        return switch (ty.zigTypeTag(self.zcu)) {
            .int => ty.intInfo(self.zcu).signedness == .signed,
            .@"enum" => ty.backingIntType(self.zcu).intInfo(self.zcu).signedness == .signed,
            .vector => self.isSignedInt(ty.childType(self.zcu)),
            else => false,
        };
    }

    pub fn unionOffsets(self: *const PirModule, union_ty: Type) UnionOffsets {
        const layout = union_ty.unionGetLayout(self.zcu);
        if (layout.tag_size == 0) {
            return .{
                .tag_off = 0,
                .payload_off = 0,
                .tag_size = 0,
                .payload_size = layout.payload_size,
            };
        }
        if (layout.tag_align.compare(.gte, layout.payload_align)) {
            return .{
                .tag_off = 0,
                .payload_off = layout.payload_align.forward(layout.tag_size),
                .tag_size = layout.tag_size,
                .payload_size = layout.payload_size,
            };
        }
        return .{
            .tag_off = layout.tag_align.forward(layout.payload_size),
            .payload_off = 0,
            .tag_size = layout.tag_size,
            .payload_size = layout.payload_size,
        };
    }

    pub fn constValToMaskedU128(self: *const PirModule, val: Value, sc: ScalarTy) u128 {
        var space: Value.BigIntSpace = undefined;
        const big = val.toBigInt(&space, self.zcu);
        var bytes: [16]u8 = @splat(0);
        const byte_len: usize = @intCast(sc.byteSize(self.ptr_bytes));
        big.writeTwosComplement(bytes[0..byte_len], .little);
        const raw_u128: u128 = std.mem.readInt(u128, &bytes, .little);
        const container_bits = sc.bitWidth(self.ptr_bits);
        const mask: u128 = if (container_bits >= 128) std.math.maxInt(u128) else (@as(u128, 1) << @intCast(container_bits)) - 1;
        return raw_u128 & mask;
    }

    pub fn intBitWidth(self: *const PirModule, ty: Type) u16 {
        return switch (ty.zigTypeTag(self.zcu)) {
            .bool => 1,
            .int => ty.intInfo(self.zcu).bits,
            .@"enum" => ty.backingIntType(self.zcu).intInfo(self.zcu).bits,
            .error_set => self.zcu.errorSetBits(),
            .optional => if (self.classifyOptional(ty) == .error_set) self.zcu.errorSetBits() else 0,
            .vector => self.intBitWidth(ty.childType(self.zcu)),
            else => 0,
        };
    }

    pub fn getAlignBytes(self: *const PirModule, ty: Type) u32 {
        const a = ty.abiAlignment(self.zcu).toByteUnits() orelse 1;
        return @intCast(@max(a, 1));
    }

    pub fn ptrAlignBytes(self: *const PirModule, ptr_ty: Type) u32 {
        const a = ptr_ty.ptrAlignment(self.zcu).toByteUnits() orelse 1;
        return @intCast(@max(a, 1));
    }

    /// Largest power-of-two alignment (capped at `base_align`) dividing `byte_offset`.
    pub fn alignForOffset(base_align: u32, byte_offset: u64) u32 {
        const ba = @max(base_align, 1);
        if (byte_offset == 0) return ba;
        const lsb = byte_offset & (~byte_offset +% 1);
        const off_al: u32 = @intCast(@min(lsb, @as(u64, ba)));
        return @max(off_al, 1);
    }

    /// Effective alignment of field `field_index` inside container `agg_ty` at `byte_offset`,
    /// bounded by container base alignment, explicit field alignment (`align(1)`), and offset alignment.
    pub fn fieldAlignBytes(
        self: *const PirModule,
        agg_ty: Type,
        field_index: usize,
        field_ty: Type,
        base_align: u32,
        byte_offset: u64,
    ) u32 {
        const off_al = alignForOffset(base_align, byte_offset);
        const field_decl_al: u32 = blk: {
            switch (agg_ty.zigTypeTag(self.zcu)) {
                .@"struct", .@"union" => {
                    if (agg_ty.containerLayout(self.zcu) != .@"packed") {
                        const exp = agg_ty.explicitFieldAlignment(field_index, self.zcu);
                        if (exp.toByteUnits()) |bu| break :blk @intCast(@max(bu, 1));
                    }
                },
                else => {},
            }
            break :blk self.getAlignBytes(field_ty);
        };
        return @max(@min(off_al, field_decl_al), 1);
    }

    /// Byte offset of field `field_index` inside the struct/tuple/union pointed to by `ptr_agg_ty`
    /// yielding a field pointer of type `ptr_field_ty`. Handles packed containers via `codegen.fieldOffset`.
    pub fn fieldByteOffset(self: *const PirModule, ptr_agg_ty: Type, ptr_field_ty: Type, field_index: u32) u64 {
        const agg_ty = ptr_agg_ty.childType(self.zcu);
        return switch (agg_ty.zigTypeTag(self.zcu)) {
            .@"union" => self.unionOffsets(agg_ty).payload_off,
            else => codegen.fieldOffset(ptr_agg_ty, ptr_field_ty, field_index, self.zcu),
        };
    }

    pub fn registerDebugFile(self: *PirModule, file_idx: Zcu.File.Index) !u32 {
        if (self.file_ids.get(file_idx)) |id| return id;
        const id: u32 = @intCast(self.file_paths.items.len);
        const file = self.zcu.fileByIndex(file_idx);
        const path = try self.arena.dupe(u8, file.sub_file_path);
        try self.file_paths.append(self.gpa, path);
        try self.file_ids.put(self.gpa, file_idx, id);
        return id;
    }

    pub fn recordDeclaredFuncSig(self: *PirModule, sym: []const u8, sig_def: []const u8, is_c: bool) !bool {
        if (self.sym_declared_sig.contains(sym)) return false;
        const sym_copy = try self.arena.dupe(u8, sym);
        const sig_copy = try self.arena.dupe(u8, sig_def);
        try self.sym_declared_sig.put(self.gpa, sym_copy, .{ .sig_def = sig_copy, .is_c = is_c });
        return true;
    }

    pub fn registerHelperExtern(self: *PirModule, name: []const u8, decl_line: []const u8, sig_def: []const u8, is_c: bool) !void {
        if (self.helper_externs.contains(name)) return;
        const claimed = try self.recordDeclaredFuncSig(name, sig_def, is_c);
        if (!claimed) return;
        const name_copy = try self.arena.dupe(u8, name);
        const decl_copy = try self.arena.dupe(u8, decl_line);
        try self.helper_externs.put(self.gpa, name_copy, decl_copy);
    }

    pub fn registerRodataBytesZ(self: *PirModule, sym: []const u8, bytes: []const u8) !void {
        const gop = try self.aux_rodata.getOrPut(self.gpa, sym);
        if (gop.found_existing) return;
        var sb = Buf.init(self.gpa);
        defer sb.deinit();
        try sb.writeAll(".rodata ");
        try sb.writeGlobalSym(sym);
        try sb.writeAll(", align 1\n    .bytes ");
        try sb.writeEscapedString(bytes);
        try sb.writeAll(", 0\n.enddata\n");
        gop.key_ptr.* = try self.arena.dupe(u8, sym);
        gop.value_ptr.* = try self.arena.dupe(u8, sb.items());
    }

    // =========================================================================
    // Structured Debug Information (PIR v1.0.0 §5.12)
    // =========================================================================

    fn freshDbgId(self: *PirModule, prefix: []const u8) ![]const u8 {
        const id = self.next_dbg_id;
        self.next_dbg_id += 1;
        return try std.fmt.allocPrint(self.arena, "!{s}_{d}", .{ prefix, id });
    }

    pub fn ensureDbgCu(self: *PirModule) !void {
        if (self.dbg_cu_emitted) return;
        self.dbg_cu_emitted = true;
        try self.dbg_defs.print(".dbg_cu !cu0, producer=\"zig-pir {s}\", lang=\"zig\", dir=", .{build_options.version});
        try self.dbg_defs.writeEscapedString(self.dbg_dir);
        try self.dbg_defs.print(", opt={d}\n", .{self.dbg_opt_level});
    }

    fn getOrRegisterDbgBase(self: *PirModule, key: []const u8, name: []const u8, bits: u32, enc: []const u8) ![]const u8 {
        if (self.dbg_type_by_key.get(key)) |existing| return existing;
        try self.ensureDbgCu();
        const id = try self.freshDbgId("dt");
        const key_copy = try self.arena.dupe(u8, key);
        try self.dbg_type_by_key.put(self.gpa, key_copy, id);
        try self.dbg_defs.print(".dbg_base {s}, name=", .{id});
        try self.dbg_defs.writeEscapedString(name);
        try self.dbg_defs.print(", bits={d}, enc={s}\n", .{ bits, enc });
        return id;
    }

    fn getOrRegisterDbgVoidPtr(self: *PirModule) ![]const u8 {
        const key = "ptr:void";
        if (self.dbg_type_by_key.get(key)) |existing| return existing;
        try self.ensureDbgCu();
        const id = try self.freshDbgId("dt");
        try self.dbg_type_by_key.put(self.gpa, key, id);
        try self.dbg_defs.print(".dbg_derived {s}, kind=ptr, base=void, bits={d}\n", .{ id, self.ptr_bits });
        return id;
    }

    pub fn getOrRegisterDbgType(self: *PirModule, ty: Type) anyerror!?[]const u8 {
        if (!ty.hasRuntimeBits(self.zcu)) return null;
        return switch (ty.zigTypeTag(self.zcu)) {
            .bool => try self.getOrRegisterDbgBase("bool", "bool", 8, "bool"),
            .int => blk: {
                const info = ty.intInfo(self.zcu);
                if (info.bits == 0) break :blk null;
                const signed = info.signedness == .signed;
                const name = try std.fmt.allocPrint(self.arena, "{s}{d}", .{ if (signed) "i" else "u", info.bits });
                break :blk try self.getOrRegisterDbgBase(name, name, info.bits, if (signed) "signed" else "unsigned");
            },
            .@"enum" => try self.getOrRegisterDbgType(ty.backingIntType(self.zcu)),
            .error_set => blk: {
                const bits: u32 = self.zcu.errorSetBits();
                const key = try std.fmt.allocPrint(self.arena, "err:{d}", .{bits});
                break :blk try self.getOrRegisterDbgBase(key, "anyerror", bits, "unsigned");
            },
            .float => blk: {
                const bits = ty.floatBits(self.target);
                const name = try std.fmt.allocPrint(self.arena, "f{d}", .{bits});
                break :blk try self.getOrRegisterDbgBase(name, name, bits, "float");
            },
            .pointer => blk: {
                if (ty.isSlice(self.zcu)) {
                    const bits: u32 = @as(u32, self.ptr_bits) * 2;
                    const key = try std.fmt.allocPrint(self.arena, "slice:{d}", .{bits});
                    break :blk try self.getOrRegisterDbgBase(key, "slice", bits, "unsigned");
                }
                const child = ty.childType(self.zcu);
                const child_tag = child.zigTypeTag(self.zcu);
                if (child_tag == .bool or child_tag == .int or child_tag == .float) {
                    if (try self.getOrRegisterDbgType(child)) |base_id| {
                        const key = try std.fmt.allocPrint(self.arena, "ptr:{s}", .{base_id});
                        if (self.dbg_type_by_key.get(key)) |existing| break :blk existing;
                        try self.ensureDbgCu();
                        const id = try self.freshDbgId("dt");
                        try self.dbg_type_by_key.put(self.gpa, key, id);
                        try self.dbg_defs.print(".dbg_derived {s}, kind=ptr, base={s}, bits={d}\n", .{ id, base_id, self.ptr_bits });
                        break :blk id;
                    }
                }
                break :blk try self.getOrRegisterDbgVoidPtr();
            },
            .optional => switch (self.classifyOptional(ty)) {
                .ptr_like => try self.getOrRegisterDbgVoidPtr(),
                .error_set => blk: {
                    const bits: u32 = self.zcu.errorSetBits();
                    const key = try std.fmt.allocPrint(self.arena, "err:{d}", .{bits});
                    break :blk try self.getOrRegisterDbgBase(key, "anyerror", bits, "unsigned");
                },
                .slice_like, .opv_payload, .@"struct" => blk: {
                    const bits: u32 = @intCast(@min(@max(ty.abiSize(self.zcu) * 8, 8), 65536));
                    const key = try std.fmt.allocPrint(self.arena, "opt:{d}", .{bits});
                    break :blk try self.getOrRegisterDbgBase(key, "optional", bits, "unsigned");
                },
            },
            .@"fn" => try self.getOrRegisterDbgVoidPtr(),
            .array, .vector => blk: {
                const elem = ty.childType(self.zcu);
                const len: u64 = if (ty.zigTypeTag(self.zcu) == .vector) ty.vectorLen(self.zcu) else ty.arrayLen(self.zcu);
                const etag = elem.zigTypeTag(self.zcu);
                if (etag == .bool or etag == .int or etag == .float) {
                    if (try self.getOrRegisterDbgType(elem)) |elem_id| {
                        const key = try std.fmt.allocPrint(self.arena, "arr:{s}:{d}", .{ elem_id, len });
                        if (self.dbg_type_by_key.get(key)) |existing| break :blk existing;
                        try self.ensureDbgCu();
                        const id = try self.freshDbgId("dt");
                        try self.dbg_type_by_key.put(self.gpa, key, id);
                        try self.dbg_defs.print(".dbg_array {s}, elem={s}, len={d}\n", .{ id, elem_id, len });
                        break :blk id;
                    }
                }
                const bits: u32 = @intCast(@min(@max(ty.abiSize(self.zcu) * 8, 8), 65536));
                const key = try std.fmt.allocPrint(self.arena, "agg:{d}", .{bits});
                break :blk try self.getOrRegisterDbgBase(key, "aggregate", bits, "unsigned");
            },
            else => blk: {
                const bits: u32 = @intCast(@min(@max(ty.abiSize(self.zcu) * 8, 8), 65536));
                const key = try std.fmt.allocPrint(self.arena, "agg:{d}", .{bits});
                break :blk try self.getOrRegisterDbgBase(key, "aggregate", bits, "unsigned");
            },
        };
    }

    pub fn registerDbgProc(
        self: *PirModule,
        name: []const u8,
        link: []const u8,
        file_id: u32,
        line: u32,
        fn_ty: Type,
    ) ![]const u8 {
        try self.ensureDbgCu();
        const fn_info = self.zcu.typeToFunc(fn_ty).?;
        const ret_ty = Type.fromInterned(fn_info.return_type);
        const ret_dbg = try self.getOrRegisterDbgType(ret_ty);

        var param_ids: std.ArrayList([]const u8) = .empty;
        defer param_ids.deinit(self.gpa);
        for (fn_info.param_types.get(self.ip)) |pty_ip| {
            const pty = Type.fromInterned(pty_ip);
            if (try self.getOrRegisterDbgType(pty)) |pid| {
                try param_ids.append(self.gpa, pid);
            }
        }

        const ft_id = try self.freshDbgId("ft");
        try self.dbg_defs.print(".dbg_proc_type {s}, ret={s}, params=(", .{ ft_id, ret_dbg orelse "void" });
        for (param_ids.items, 0..) |pid, idx| {
            if (idx > 0) try self.dbg_defs.writeAll(", ");
            try self.dbg_defs.writeAll(pid);
        }
        try self.dbg_defs.writeAll(")\n");

        const sp_id = try self.freshDbgId("sp");
        try self.dbg_defs.print(".dbg_proc {s}, name=", .{sp_id});
        try self.dbg_defs.writeEscapedString(name);
        try self.dbg_defs.writeAll(", link=");
        try self.dbg_defs.writeEscapedString(link);
        try self.dbg_defs.print(", file={d}, line={d}, type={s}, scope=!cu0\n", .{ file_id, @max(line, 1), ft_id });
        return sp_id;
    }

    pub fn registerDbgVar(
        self: *PirModule,
        name: []const u8,
        ty: Type,
        file_id: u32,
        line: u32,
        scope_id: []const u8,
        arg_1based: ?u32,
    ) ![]const u8 {
        const ty_id = (try self.getOrRegisterDbgType(ty)) orelse try self.getOrRegisterDbgBase("u8", "u8", 8, "unsigned");
        const v_id = try self.freshDbgId("v");
        try self.dbg_defs.print(".dbg_var {s}, name=", .{v_id});
        try self.dbg_defs.writeEscapedString(name);
        try self.dbg_defs.print(", type={s}, file={d}, line={d}, scope={s}", .{ ty_id, file_id, @max(line, 1), scope_id });
        if (arg_1based) |a| {
            try self.dbg_defs.print(", arg={d}", .{a});
        }
        try self.dbg_defs.writeByte('\n');
        return v_id;
    }

    /// Register a PIR structural type (`.type @T_N, ...`) for C ABI `byval`/`retbuf`.
    pub fn getOrRegisterCAbiType(self: *PirModule, ty: Type) ![]const u8 {
        if (self.agg_type_by_zig.get(ty.toIntern())) |existing| return existing;

        var def = Buf.init(self.gpa);
        defer def.deinit();

        const abi_size = ty.abiSize(self.zcu);
        const abi_align = self.getAlignBytes(ty);

        switch (ty.zigTypeTag(self.zcu)) {
            .@"struct" => {
                if (ty.isTuple(self.zcu)) {
                    const tup = self.ip.indexToKey(ty.toIntern()).tuple_type;
                    const eff_size = @max(abi_size, 1);
                    const eff_align = @min(abi_align, 4096);
                    try def.print("layout, size {d}, align {d}\n", .{ eff_size, eff_align });
                    var any_field = false;
                    for (tup.types.get(self.ip), tup.values.get(self.ip), 0..) |fty_ip, fval_ip, fi| {
                        if (fval_ip != .none) continue;
                        const fty = Type.fromInterned(fty_ip);
                        if (!fty.hasRuntimeBits(self.zcu)) continue;
                        any_field = true;
                        try def.print("    .at {d}, ", .{ty.structFieldOffset(fi, self.zcu)});
                        try self.writeCAbiFieldType(&def, fty);
                        try def.writeByte('\n');
                    }
                    if (!any_field) try def.writeAll("    .at 0, i8\n");
                    try def.writeAll(".endtype");
                } else {
                    const st = self.ip.loadStructType(ty.toIntern());
                    if (st.layout == .@"packed") {
                        // Packed struct in C ABI: treat as byte array with explicit alignment.
                        try def.print("array, {d}, i8", .{@max(abi_size, 1)});
                        if (abi_align > 1) try def.print(", align {d}", .{@min(abi_align, 4096)});
                    } else {
                        const eff_size = @max(abi_size, 1);
                        const eff_align = @min(abi_align, 4096);
                        try def.print("layout, size {d}, align {d}\n", .{ eff_size, eff_align });
                        const field_types = st.field_types.get(self.ip);
                        const offsets = st.field_offsets.get(self.ip);
                        var any_field = false;
                        var it = st.iterateRuntimeOrder(self.ip);
                        while (it.next()) |fi| {
                            const fty = Type.fromInterned(field_types[fi]);
                            if (!fty.hasRuntimeBits(self.zcu)) continue;
                            any_field = true;
                            try def.print("    .at {d}, ", .{offsets[fi]});
                            try self.writeCAbiFieldType(&def, fty);
                            try def.writeByte('\n');
                        }
                        if (!any_field) {
                            try def.writeAll("    .at 0, i8\n");
                        }
                        try def.writeAll(".endtype");
                    }
                }
            },
            .@"union" => {
                const un = self.zcu.typeToUnion(ty).?;
                const layout = ty.unionGetLayout(self.zcu);
                if (layout.tag_size == 0) {
                    try def.writeAll("union");
                    if (abi_align > 1) try def.print(", align {d}", .{@min(abi_align, 4096)});
                    try def.writeByte('\n');
                    var any_field = false;
                    for (un.field_types.get(self.ip)) |ft_ip| {
                        const fty = Type.fromInterned(ft_ip);
                        if (!fty.hasRuntimeBits(self.zcu)) continue;
                        any_field = true;
                        try def.writeAll("    .field ");
                        try self.writeCAbiFieldType(&def, fty);
                        try def.writeByte('\n');
                    }
                    if (!any_field) try def.writeAll("    .field i8\n");
                    try def.writeAll(".endtype");
                } else {
                    try def.print("array, {d}, i8", .{@max(abi_size, 1)});
                    if (abi_align > 1) try def.print(", align {d}", .{@min(abi_align, 4096)});
                }
            },
            .array => {
                const elem_ty = ty.childType(self.zcu);
                const len = ty.arrayLenIncludingSentinel(self.zcu);
                try def.print("array, {d}, ", .{@max(len, 1)});
                try self.writeCAbiFieldType(&def, elem_ty);
            },
            else => {
                try def.print("array, {d}, i8", .{@max(abi_size, 1)});
                if (abi_align > 1) try def.print(", align {d}", .{@min(abi_align, 4096)});
            },
        }

        const def_str = try self.arena.dupe(u8, def.items());
        if (self.agg_type_by_def.get(def_str)) |existing_name| {
            try self.agg_type_by_zig.put(self.gpa, ty.toIntern(), existing_name);
            return existing_name;
        }
        const name = try std.fmt.allocPrint(self.arena, "T_{d}", .{self.agg_type_defs.items.len});
        try self.agg_type_defs.append(self.gpa, .{ .name = name, .def = def_str });
        try self.agg_type_by_def.put(self.gpa, def_str, name);
        try self.agg_type_by_zig.put(self.gpa, ty.toIntern(), name);
        return name;
    }

    fn writeCAbiFieldType(self: *PirModule, out: *Buf, ty: Type) anyerror!void {
        if (self.packedCAbiBacking(ty)) |pb| {
            try out.writeAll(pb.sc.name());
            return;
        }
        switch (self.classifyType(ty)) {
            .none => try out.writeAll("i8"),
            .scalar => |s| try out.writeAll(s.name()),
            .aggregate => {
                const tname = try self.getOrRegisterCAbiType(ty);
                try out.writeGlobalSym(tname);
            },
        }
    }

    pub fn isCCallConv(cc: std.lang.CallingConvention) bool {
        return switch (cc) {
            .auto, .@"inline" => false,
            else => true,
        };
    }

    /// PIR v1.0.0 §4.3: target-agnostic unconditional `signext`/`zeroext` on `i8`/`i16`/`i32`
    /// C-ABI parameters (`%p: i32 signext`).
    pub fn writeSmallIntExtParamAttr(self: *const PirModule, out: *Buf, ty: Type, sc: ScalarTy) !void {
        const needs_ext = switch (sc) {
            .i8, .i16, .i32 => true,
            else => false,
        };
        if (!needs_ext) return;
        if (self.isSignedInt(ty)) {
            try out.writeAll(" signext");
        } else {
            try out.writeAll(" zeroext");
        }
    }

    /// PIR v1.0.0 §4.3: target-agnostic unconditional `signext`/`zeroext` on `i8`/`i16`/`i32`
    /// C-ABI procedure/signature returns (`: i32, cc "c", signext`).
    pub fn writeSmallIntExtRetAttr(self: *const PirModule, out: *Buf, ty: Type, sc: ScalarTy) !void {
        const needs_ext = switch (sc) {
            .i8, .i16, .i32 => true,
            else => false,
        };
        if (!needs_ext) return;
        if (self.isSignedInt(ty)) {
            try out.writeAll(", signext");
        } else {
            try out.writeAll(", zeroext");
        }
    }

    /// Format `(<params>) : <ret>, cc "..."[, signext|zeroext]` shared by `getOrRegisterSig`
    /// and `writeFuncHeader`.
    fn writeFuncSigBody(self: *PirModule, out: *Buf, fn_ty: Type, named_params: bool) !void {
        const fn_info = self.zcu.typeToFunc(fn_ty).?;
        const is_c = isCCallConv(fn_info.cc);
        const ret_ty = Type.fromInterned(fn_info.return_type);
        const ret_rep = self.classifyType(ret_ty);
        const ret_packed = if (is_c) self.packedCAbiBacking(ret_ty) else null;

        try out.writeByte('(');
        var first = true;
        if (ret_rep == .aggregate and ret_packed == null) {
            if (named_params) try out.writeAll("%ret_out: ");
            if (is_c) {
                const tname = try self.getOrRegisterCAbiType(ret_ty);
                try out.writeAll("retbuf(");
                try out.writeGlobalSym(tname);
                try out.writeAll(") noalias");
            } else {
                try out.writeAll("ptr noalias");
            }
            first = false;
        }
        for (fn_info.param_types.get(self.ip), 0..) |pty_ip, p_idx| {
            const pty = Type.fromInterned(pty_ip);
            const prep = self.classifyType(pty);
            if (prep == .none) continue;
            if (!first) try out.writeAll(", ");
            first = false;
            if (named_params) try out.print("%p{d}: ", .{p_idx});
            switch (prep) {
                .none => unreachable,
                .scalar => |s| {
                    try out.writeAll(s.name());
                    if (s == .ptr) {
                        if (std.math.cast(u5, p_idx)) |idx_u5| {
                            if (fn_info.paramIsNoalias(idx_u5)) {
                                try out.writeAll(" noalias");
                            }
                        }
                    }
                    if (is_c) try self.writeSmallIntExtParamAttr(out, pty, s);
                },
                .aggregate => {
                    if (is_c) {
                        if (self.packedCAbiBacking(pty)) |pb| {
                            try out.writeAll(pb.sc.name());
                            try self.writeSmallIntExtParamAttr(out, pb.backing_ty, pb.sc);
                        } else {
                            const tname = try self.getOrRegisterCAbiType(pty);
                            try out.writeAll("byval(");
                            try out.writeGlobalSym(tname);
                            try out.writeAll(") noalias");
                        }
                    } else {
                        try out.writeAll("ptr noalias");
                    }
                },
            }
        }
        if (fn_info.is_var_args) {
            if (!first) try out.writeAll(", ");
            try out.writeAll("...");
        }
        try out.writeAll(") : ");
        if (ret_packed) |pb| {
            try out.writeAll(pb.sc.name());
        } else {
            switch (ret_rep) {
                .none, .aggregate => try out.writeAll("void"),
                .scalar => |s| try out.writeAll(s.name()),
            }
        }
        try out.writeAll(if (is_c) ", cc \"c\"" else ", cc \"internal\"");
        if (is_c) {
            if (ret_packed) |pb| {
                try self.writeSmallIntExtRetAttr(out, pb.backing_ty, pb.sc);
            } else if (ret_rep == .scalar) {
                try self.writeSmallIntExtRetAttr(out, ret_ty, ret_rep.scalar);
            }
        }
    }

    pub fn formatFuncSig(self: *PirModule, fn_ty: Type) ![]const u8 {
        var def = Buf.init(self.gpa);
        defer def.deinit();
        try self.writeFuncSigBody(&def, fn_ty, false);
        return try self.arena.dupe(u8, def.items());
    }

    pub fn getOrRegisterSigRaw(self: *PirModule, def_str: []const u8) ![]const u8 {
        if (self.sig_by_def.get(def_str)) |existing| return existing;
        const owned_def = try self.arena.dupe(u8, def_str);
        const name = try std.fmt.allocPrint(self.arena, "S_{d}", .{self.sig_defs.items.len});
        try self.sig_defs.append(self.gpa, .{ .name = name, .def = owned_def });
        try self.sig_by_def.put(self.gpa, owned_def, name);
        return name;
    }

    /// Format the PIR parameter & return signature of a Zig function type.
    /// Returns the `sig @S_N` symbol name for `call_indirect` or `: @Sig` overrides.
    pub fn getOrRegisterSig(self: *PirModule, fn_ty: Type) ![]const u8 {
        const def_str = try self.formatFuncSig(fn_ty);
        return self.getOrRegisterSigRaw(def_str);
    }

    pub fn collectExports(self: *PirModule) !void {
        for (self.zcu.single_exports.values()) |exp_idx| {
            try self.recordExport(exp_idx.ptr(self.zcu));
        }
        for (self.zcu.multi_exports.values()) |range| {
            const slice = self.zcu.all_exports.items[range.index..][0..range.len];
            for (slice) |*exp| {
                try self.recordExport(exp);
            }
        }
    }

    fn recordExport(self: *PirModule, exp: *const Zcu.Export) !void {
        const exp_name = try self.arena.dupe(u8, exp.opts.name.toSlice(self.ip));
        switch (exp.exported) {
            .nav => |nav_idx| {
                if (!self.nav_export_name.contains(nav_idx)) {
                    try self.nav_export_name.put(self.gpa, nav_idx, exp_name);
                    try self.nav_export_linkage.put(self.gpa, nav_idx, exp.opts.linkage);
                    if (exp.opts.section.toSlice(self.ip)) |sec| {
                        try self.nav_export_section.put(self.gpa, nav_idx, try self.arena.dupe(u8, sec));
                    }
                } else {
                    const primary = self.nav_export_name.get(nav_idx).?;
                    if (!std.mem.eql(u8, primary, exp_name)) {
                        try self.extra_nav_exports.append(self.gpa, .{
                            .nav_idx = nav_idx,
                            .name = exp_name,
                            .linkage = exp.opts.linkage,
                        });
                    }
                }
                try self.enqueueNav(nav_idx);
            },
            .uav => |uav_val| {
                const sec_opt: ?[]const u8 = if (exp.opts.section.toSlice(self.ip)) |sec|
                    try self.arena.dupe(u8, sec)
                else
                    null;
                const info = UavExportInfo{
                    .name = exp_name,
                    .linkage = exp.opts.linkage,
                    .section = sec_opt,
                };
                if (!self.uav_exports.contains(uav_val)) {
                    try self.uav_exports.put(self.gpa, uav_val, info);
                    try self.uav_sym_names.put(self.gpa, uav_val, exp_name);
                } else {
                    try self.extra_uav_exports.append(self.gpa, .{ .val_ip = uav_val, .info = info });
                }
                _ = try self.enqueueUav(uav_val, 1);
            },
        }
    }

    pub fn getNavSymbol(self: *PirModule, nav_idx: InternPool.Nav.Index) ![]const u8 {
        if (self.nav_sym_names.get(nav_idx)) |existing| return existing;

        const nav = self.ip.getNav(nav_idx);
        const sym_name: []const u8 = blk: {
            if (self.nav_export_name.get(nav_idx)) |ename| break :blk ename;
            if (nav.resolved) |res| {
                if (res.value != .none) {
                    if (self.ip.indexToKey(res.value) == .@"extern") {
                        const ext = self.ip.indexToKey(res.value).@"extern";
                        break :blk try self.arena.dupe(u8, ext.name.toSlice(self.ip));
                    }
                }
            }
            const fqn_san = try pw.sanitizeIdent(self.arena, nav.fqn.toSlice(self.ip));
            break :blk try std.fmt.allocPrint(self.arena, "__zig_n{d}_{s}", .{ @backingInt(nav_idx), fqn_san });
        };

        try self.nav_sym_names.put(self.gpa, nav_idx, sym_name);
        return sym_name;
    }

    pub fn enqueueNav(self: *PirModule, nav_idx: InternPool.Nav.Index) !void {
        const sym = try self.getNavSymbol(nav_idx);
        const nav = self.ip.getNav(nav_idx);
        const res = nav.resolved orelse return;
        if (res.value == .none) return;
        switch (self.ip.indexToKey(res.value)) {
            .func => {
                if (!self.func_queue.contains(res.value)) {
                    try self.func_queue.put(self.gpa, res.value, {});
                    const fn_ty = Type.fromInterned(self.zcu.funcInfo(res.value).ty);
                    const fn_info = self.zcu.typeToFunc(fn_ty).?;
                    const sig_def = try self.formatFuncSig(fn_ty);
                    _ = try self.recordDeclaredFuncSig(sym, sig_def, isCCallConv(fn_info.cc));
                }
            },
            .@"extern" => |ext| {
                const ext_ty = Type.fromInterned(ext.ty);
                if (ext_ty.zigTypeTag(self.zcu) == .@"fn") {
                    const fn_info = self.zcu.typeToFunc(ext_ty).?;
                    const sig_def = try self.formatFuncSig(ext_ty);
                    const claimed = try self.recordDeclaredFuncSig(sym, sig_def, isCCallConv(fn_info.cc));
                    if (claimed and !self.extern_func_queue.contains(nav_idx)) {
                        try self.extern_func_queue.put(self.gpa, nav_idx, {});
                    }
                } else {
                    if (!self.extern_global_queue.contains(nav_idx)) {
                        try self.extern_global_queue.put(self.gpa, nav_idx, {});
                    }
                }
            },
            else => {
                if (!self.global_nav_queue.contains(nav_idx)) {
                    try self.global_nav_queue.put(self.gpa, nav_idx, {});
                }
            },
        }
    }

    pub fn enqueueFunc(self: *PirModule, func_ip: InternPool.Index) ![]const u8 {
        const func = self.zcu.funcInfo(func_ip);
        const sym = try self.getNavSymbol(func.owner_nav);
        if (!self.func_queue.contains(func_ip)) {
            try self.func_queue.put(self.gpa, func_ip, {});
            const fn_ty = Type.fromInterned(func.ty);
            const fn_info = self.zcu.typeToFunc(fn_ty).?;
            const sig_def = try self.formatFuncSig(fn_ty);
            _ = try self.recordDeclaredFuncSig(sym, sig_def, isCCallConv(fn_info.cc));
        }
        return sym;
    }

    pub fn enqueueUav(self: *PirModule, val_ip: InternPool.Index, min_align: u32) ![]const u8 {
        const gop = try self.uav_sym_names.getOrPut(self.gpa, val_ip);
        if (!gop.found_existing) {
            const id = self.next_uav_id;
            self.next_uav_id += 1;
            gop.value_ptr.* = try std.fmt.allocPrint(self.arena, "__zig_uav_{d}", .{id});
        }
        const qgop = try self.uav_queue.getOrPut(self.gpa, val_ip);
        if (!qgop.found_existing) {
            qgop.value_ptr.* = min_align;
        } else {
            qgop.value_ptr.* = @max(qgop.value_ptr.*, min_align);
        }
        return gop.value_ptr.*;
    }

    /// Resolve a constant Zig `ptr` InternPool value into either a symbol + byte offset
    /// or a fixed integer address.
    pub const ResolvedPtr = union(enum) {
        sym: struct { name: []const u8, offset: u64 },
        int: u64,
    };

    pub fn resolveConstPtr(self: *PirModule, ptr_ip: InternPool.Index, extra_offset: u64) anyerror!ResolvedPtr {
        const ptr = self.ip.indexToKey(ptr_ip).ptr;
        const offset = extra_offset + ptr.byte_offset;
        return switch (ptr.base_addr) {
            .nav => |nav_idx| {
                try self.enqueueNav(nav_idx);
                const sym = try self.getNavSymbol(nav_idx);
                return .{ .sym = .{ .name = sym, .offset = offset } };
            },
            .uav => |uav| {
                const uav_ty = Type.fromInterned(self.ip.typeOf(uav.val));
                if (uav_ty.zigTypeTag(self.zcu) == .@"fn") {
                    const sym = try self.enqueueFunc(uav.val);
                    return .{ .sym = .{ .name = sym, .offset = offset } };
                }
                const orig_ptr_ty = Type.fromInterned(uav.orig_ty);
                const req_align: u32 = @intCast(@max(orig_ptr_ty.ptrAlignment(self.zcu).toByteUnits() orelse 1, self.getAlignBytes(uav_ty)));
                const sym = try self.enqueueUav(uav.val, req_align);
                return .{ .sym = .{ .name = sym, .offset = offset } };
            },
            .int => .{ .int = offset },
            .eu_payload => |eu_ptr| {
                const payload_ty = Value.fromInterned(eu_ptr).typeOf(self.zcu).childType(self.zcu).errorUnionPayload(self.zcu);
                const po = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
                return self.resolveConstPtr(eu_ptr, offset + po);
            },
            .opt_payload => |opt_ptr| self.resolveConstPtr(opt_ptr, offset),
            .field => |field| {
                const base_ptr = Value.fromInterned(field.base);
                const base_ptr_ty = base_ptr.typeOf(self.zcu);
                const base_ty = base_ptr_ty.childType(self.zcu);
                const field_off: u64 = switch (base_ty.zigTypeTag(self.zcu)) {
                    .pointer => switch (field.index) {
                        Value.slice_ptr_index => 0,
                        Value.slice_len_index => self.ptr_bytes,
                        else => unreachable,
                    },
                    .@"struct" => if (base_ty.containerLayout(self.zcu) == .@"packed") blk: {
                        const dst_ptr_ty = Type.fromInterned(ptr.ty);
                        const base_bit: u64 = base_ptr_ty.ptrInfo(self.zcu).packed_offset.bit_offset;
                        const field_bit: u64 = if (self.zcu.typeToPackedStruct(base_ty)) |ls|
                            self.zcu.structPackedFieldBitOffset(ls, @intCast(field.index))
                        else
                            0;
                        const dst_bit: u64 = if (dst_ptr_ty.zigTypeTag(self.zcu) == .pointer)
                            dst_ptr_ty.ptrInfo(self.zcu).packed_offset.bit_offset
                        else
                            0;
                        if (base_bit + field_bit >= dst_bit and (base_bit + field_bit - dst_bit) % 8 == 0) {
                            break :blk codegen.fieldOffset(base_ptr_ty, dst_ptr_ty, @intCast(field.index), self.zcu);
                        }
                        break :blk (base_bit + field_bit) / 8;
                    } else base_ty.structFieldOffset(@intCast(field.index), self.zcu),
                    .@"union" => self.unionOffsets(base_ty).payload_off,
                    else => 0,
                };
                return self.resolveConstPtr(field.base, offset + field_off);
            },
            .arr_elem => |ae| {
                const base_ptr_ty = Value.fromInterned(ae.base).typeOf(self.zcu);
                const pointee_ty = base_ptr_ty.childType(self.zcu);
                const elem_ty = if (base_ptr_ty.ptrSize(self.zcu) == .one) switch (pointee_ty.zigTypeTag(self.zcu)) {
                    .array, .vector => pointee_ty.childType(self.zcu),
                    else => pointee_ty,
                } else pointee_ty;
                const elem_size = elem_ty.abiSize(self.zcu);
                return self.resolveConstPtr(ae.base, offset + elem_size * ae.index);
            },
            .comptime_alloc, .comptime_field => .{ .int = offset },
        };
    }

    fn writeErrorCode(self: *const PirModule, db: *DataBuilder, code: u32) !void {
        const sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        switch (sc) {
            .i8 => try db.writeInt(u8, @intCast(code), self.endian),
            .i16 => try db.writeInt(u16, @intCast(code), self.endian),
            .i32 => try db.writeInt(u32, code, self.endian),
            .i64 => try db.writeInt(u64, code, self.endian),
            else => try db.writeInt(u16, @intCast(code), self.endian),
        }
    }

    /// Serialize any Zig `Value` into a `DataBuilder` matching Zig's exact target ABI layout.
    pub fn serializeValue(self: *PirModule, val: Value, db: *DataBuilder) anyerror!void {
        const ty = val.typeOf(self.zcu);
        if (!ty.hasRuntimeBits(self.zcu)) return;
        const abi_size = ty.abiSize(self.zcu);

        if (val.isUndef(self.zcu)) {
            try db.writeZeros(abi_size);
            return;
        }

        switch (self.ip.indexToKey(val.toIntern())) {
            .undef => try db.writeZeros(abi_size),
            .simple_value => |sv| switch (sv) {
                .false => try db.writeByte(0),
                .true => try db.writeByte(1),
                else => try db.writeZeros(abi_size),
            },
            .int => {
                var space: Value.BigIntSpace = undefined;
                const big = val.toBigInt(&space, self.zcu);
                const buf = try self.gpa.alloc(u8, @intCast(abi_size));
                defer self.gpa.free(buf);
                big.writeTwosComplement(buf, self.endian);
                try db.writeBytes(buf);
            },
            .err => |err| {
                const code = try self.pt.getErrorValue(err.name);
                try self.writeErrorCode(db, code);
            },
            .error_union => |eu| {
                const payload_ty = ty.errorUnionPayload(self.zcu);
                const err_val: u32 = switch (eu.val) {
                    .err_name => |en| try self.pt.getErrorValue(en),
                    .payload => 0,
                };
                if (!payload_ty.hasRuntimeBits(self.zcu)) {
                    try self.writeErrorCode(db, err_val);
                    return;
                }
                const start = db.byte_pos;
                const err_off = codegen.errUnionErrorOffset(payload_ty, self.zcu);
                const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
                if (err_off < pay_off) {
                    if (err_off > 0) try db.writeZeros(err_off);
                    try self.writeErrorCode(db, err_val);
                    const cur = db.byte_pos - start;
                    if (pay_off > cur) try db.writeZeros(pay_off - cur);
                    switch (eu.val) {
                        .err_name => try db.writeZeros(payload_ty.abiSize(self.zcu)),
                        .payload => |p| try self.serializeValue(Value.fromInterned(p), db),
                    }
                } else {
                    if (pay_off > 0) try db.writeZeros(pay_off);
                    switch (eu.val) {
                        .err_name => try db.writeZeros(payload_ty.abiSize(self.zcu)),
                        .payload => |p| try self.serializeValue(Value.fromInterned(p), db),
                    }
                    const cur = db.byte_pos - start;
                    if (err_off > cur) try db.writeZeros(err_off - cur);
                    try self.writeErrorCode(db, err_val);
                }
                const written = db.byte_pos - start;
                if (abi_size > written) try db.writeZeros(abi_size - written);
            },
            .enum_tag => |et| {
                const int_tag_ty = ty.backingIntType(self.zcu);
                const coerced = try self.pt.getCoerced(Value.fromInterned(et.int), int_tag_ty);
                try self.serializeValue(coerced, db);
            },
            .float => |fl| storage: switch (fl.storage) {
                .f16 => |v| try db.writeInt(u16, @bitCast(v), self.endian),
                .f32 => |v| try db.writeInt(u32, @bitCast(v), self.endian),
                .f64 => |v| try db.writeInt(u64, @bitCast(v), self.endian),
                .f80 => |v| {
                    try db.writeInt(u80, @bitCast(v), self.endian);
                    if (abi_size > 10) try db.writeZeros(abi_size - 10);
                },
                .f128 => |v| switch (Type.fromInterned(fl.ty).floatBits(self.target)) {
                    16 => continue :storage .{ .f16 = @floatCast(v) },
                    32 => continue :storage .{ .f32 = @floatCast(v) },
                    64 => continue :storage .{ .f64 = @floatCast(v) },
                    80 => continue :storage .{ .f80 = @floatCast(v) },
                    128 => try db.writeInt(u128, @bitCast(v), self.endian),
                    else => try db.writeZeros(abi_size),
                },
            },
            .ptr => {
                const resolved = try self.resolveConstPtr(val.toIntern(), 0);
                switch (resolved) {
                    .sym => |s| try db.writeReloc(s.name, s.offset, self.ptr_bytes),
                    .int => |addr| {
                        if (self.ptr_bytes == 2) {
                            try db.writeInt(u16, @truncate(addr), self.endian);
                        } else if (self.ptr_bytes == 4) {
                            try db.writeInt(u32, @truncate(addr), self.endian);
                        } else {
                            try db.writeInt(u64, addr, self.endian);
                        }
                    },
                }
            },
            .slice => |sl| {
                try self.serializeValue(Value.fromInterned(sl.ptr), db);
                try self.serializeValue(Value.fromInterned(sl.len), db);
            },
            .opt => {
                const payload_ty = ty.optionalChild(self.zcu);
                const payload_val = val.optionalValue(self.zcu);
                if (ty.optionalReprIsPayload(self.zcu)) {
                    if (payload_val) |pv| {
                        try self.serializeValue(pv, db);
                    } else {
                        try db.writeZeros(abi_size);
                    }
                } else {
                    const start = db.byte_pos;
                    if (payload_ty.hasRuntimeBits(self.zcu)) {
                        if (payload_val) |pv| {
                            try self.serializeValue(pv, db);
                        } else {
                            try db.writeZeros(payload_ty.abiSize(self.zcu));
                        }
                    }
                    try db.writeByte(@intFromBool(payload_val != null));
                    const written = db.byte_pos - start;
                    if (abi_size > written) try db.writeZeros(abi_size - written);
                }
            },
            .aggregate => |agg| switch (self.ip.indexToKey(ty.toIntern())) {
                .array_type => |at| switch (agg.storage) {
                    .bytes => |bs| try db.writeBytes(bs.toSlice(at.lenIncludingSentinel(), self.ip)),
                    .elems, .repeated_elem => {
                        const total_len = at.lenIncludingSentinel();
                        var idx: u64 = 0;
                        while (idx < total_len) : (idx += 1) {
                            const elem_ip = switch (agg.storage) {
                                .bytes => unreachable,
                                .elems => |elems| elems[@intCast(idx)],
                                .repeated_elem => |elem| if (idx < at.len) elem else at.sentinel,
                            };
                            try self.serializeValue(Value.fromInterned(elem_ip), db);
                        }
                    },
                },
                .vector_type => |vt| {
                    const start = db.byte_pos;
                    if (vt.child == .bool_type) {
                        const bytes = try self.gpa.alloc(u8, @intCast(abi_size));
                        defer self.gpa.free(bytes);
                        @memset(bytes, 0);
                        const len: usize = @intCast(vt.len);
                        const num_bytes: usize = (len + 7) / 8;
                        for (0..len) |idx| {
                            const elem_ip = switch (agg.storage) {
                                .bytes => unreachable,
                                .elems => |elems| elems[idx],
                                .repeated_elem => |elem| elem,
                            };
                            if (elem_ip == .bool_true) {
                                const byte_idx: usize = if (self.endian == .big and num_bytes > 0)
                                    (num_bytes - 1) - (idx / 8)
                                else
                                    idx / 8;
                                bytes[byte_idx] |= @as(u8, 1) << @truncate(idx);
                            }
                        }
                        try db.writeBytes(bytes);
                    } else {
                        switch (agg.storage) {
                            .bytes => |bs| try db.writeBytes(bs.toSlice(vt.len, self.ip)),
                            .elems, .repeated_elem => {
                                var idx: u64 = 0;
                                while (idx < vt.len) : (idx += 1) {
                                    const elem_ip = switch (agg.storage) {
                                        .bytes => unreachable,
                                        .elems => |elems| elems[@intCast(idx)],
                                        .repeated_elem => |elem| elem,
                                    };
                                    try self.serializeValue(Value.fromInterned(elem_ip), db);
                                }
                            },
                        }
                        const written = db.byte_pos - start;
                        if (abi_size > written) try db.writeZeros(abi_size - written);
                    }
                },
                .tuple_type => |tup| {
                    const start = db.byte_pos;
                    for (tup.types.get(self.ip), tup.values.get(self.ip), 0..) |fty_ip, fval_ip, fi| {
                        if (fval_ip != .none) continue;
                        const fty = Type.fromInterned(fty_ip);
                        if (!fty.hasRuntimeBits(self.zcu)) continue;
                        const cur = db.byte_pos - start;
                        const aligned = fty.abiAlignment(self.zcu).forward(cur);
                        if (aligned > cur) try db.writeZeros(aligned - cur);
                        const elem_ip = switch (agg.storage) {
                            .bytes => |bs| try self.pt.intern(.{ .int = .{
                                .ty = fty_ip,
                                .storage = .{ .u64 = bs.at(fi, self.ip) },
                            } }),
                            .elems => |elems| elems[fi],
                            .repeated_elem => |elem| elem,
                        };
                        try self.serializeValue(Value.fromInterned(elem_ip), db);
                    }
                    const written = db.byte_pos - start;
                    if (abi_size > written) try db.writeZeros(abi_size - written);
                },
                .struct_type => {
                    const st = self.ip.loadStructType(ty.toIntern());
                    const start = db.byte_pos;
                    const field_types = st.field_types.get(self.ip);
                    const offsets = st.field_offsets.get(self.ip);
                    var it = st.iterateRuntimeOrder(self.ip);
                    while (it.next()) |fi| {
                        const fty_ip = field_types[fi];
                        const fty = Type.fromInterned(fty_ip);
                        if (!fty.hasRuntimeBits(self.zcu)) continue;
                        const cur = db.byte_pos - start;
                        if (offsets[fi] > cur) try db.writeZeros(offsets[fi] - cur);
                        const fval_ip = switch (self.ip.indexToKey(val.toIntern()).aggregate.storage) {
                            .bytes => |bs| try self.pt.intern(.{ .int = .{
                                .ty = fty_ip,
                                .storage = .{ .u64 = bs.at(fi, self.ip) },
                            } }),
                            .elems => |elems| elems[fi],
                            .repeated_elem => |elem| elem,
                        };
                        try self.serializeValue(Value.fromInterned(fval_ip), db);
                    }
                    const written = db.byte_pos - start;
                    if (abi_size > written) try db.writeZeros(abi_size - written);
                },
                else => try db.writeZeros(abi_size),
            },
            .un => |un| {
                const start = db.byte_pos;
                const offs = self.unionOffsets(ty);
                if (offs.payload_size == 0) {
                    if (un.tag != .none) try self.serializeValue(Value.fromInterned(un.tag), db);
                } else {
                    const tag_first = offs.tag_size > 0 and offs.tag_off == 0;
                    if (tag_first) {
                        try self.serializeValue(Value.fromInterned(un.tag), db);
                        const cur = db.byte_pos - start;
                        if (offs.payload_off > cur) try db.writeZeros(offs.payload_off - cur);
                    }
                    const union_obj = self.zcu.typeToUnion(ty).?;
                    if (un.tag != .none) {
                        const fi = ty.unionTagFieldIndex(Value.fromInterned(un.tag), self.zcu).?;
                        const fty = Type.fromInterned(union_obj.field_types.get(self.ip)[fi]);
                        if (fty.hasRuntimeBits(self.zcu)) {
                            try self.serializeValue(Value.fromInterned(un.val), db);
                        }
                    } else {
                        try self.serializeValue(Value.fromInterned(un.val), db);
                    }
                    if (offs.tag_size > 0 and !tag_first) {
                        const cur = db.byte_pos - start;
                        if (offs.tag_off > cur) try db.writeZeros(offs.tag_off - cur);
                        try self.serializeValue(Value.fromInterned(un.tag), db);
                    }
                }
                const written = db.byte_pos - start;
                if (abi_size > written) try db.writeZeros(abi_size - written);
            },
            .bitpack => |bp| try self.serializeValue(Value.fromInterned(bp.backing_int_val), db),
            else => try db.writeZeros(abi_size),
        }
    }

    pub fn emitPendingGlobalsAndUavs(self: *PirModule) !void {
        // Iterate until fixed point because serializing a global/UAV may enqueue new Navs/UAVs.
        while (self.emitted_global_navs < self.global_nav_queue.count() or self.emitted_uavs < self.uav_queue.count()) {
            while (self.emitted_global_navs < self.global_nav_queue.count()) : (self.emitted_global_navs += 1) {
                const nav_id = self.global_nav_queue.keys()[self.emitted_global_navs];
                try self.emitGlobalNav(nav_id);
            }
            while (self.emitted_uavs < self.uav_queue.count()) : (self.emitted_uavs += 1) {
                const val_ip = self.uav_queue.keys()[self.emitted_uavs];
                const min_align = self.uav_queue.values()[self.emitted_uavs];
                try self.emitUav(val_ip, min_align);
            }
        }
    }

    fn emitGlobalNav(self: *PirModule, nav_idx: InternPool.Nav.Index) !void {
        const nav = self.ip.getNav(nav_idx);
        const res = nav.resolved orelse return;
        const ty = Type.fromInterned(res.type);
        const sym = try self.getNavSymbol(nav_idx);
        const abi_size = @max(ty.abiSize(self.zcu), 1);
        const align_bytes: u32 = @intCast(@max(res.@"align".toByteUnits() orelse 1, self.getAlignBytes(ty)));

        var db = DataBuilder.init(self.gpa);
        defer db.deinit();
        if (ty.hasRuntimeBits(self.zcu) and res.value != .none) {
            try self.serializeValue(Value.fromInterned(res.value), &db);
        }
        if (db.byte_pos < abi_size) {
            try db.writeZeros(abi_size - db.byte_pos);
        }

        if (res.@"threadlocal") {
            try self.globals_buf.writeAll(".tls ");
        } else if (res.@"const") {
            try self.globals_buf.writeAll(".rodata ");
        } else {
            try self.globals_buf.writeAll(".data ");
        }

        const is_exported = self.nav_export_name.contains(nav_idx);
        if (is_exported) {
            const lnk = self.nav_export_linkage.get(nav_idx) orelse .strong;
            switch (lnk) {
                .weak => try self.globals_buf.writeAll("weak "),
                else => try self.globals_buf.writeAll("export "),
            }
        }
        try self.globals_buf.writeGlobalSym(sym);
        try self.globals_buf.print(", align {d}", .{align_bytes});

        if (self.nav_export_section.get(nav_idx)) |sec| {
            try self.globals_buf.writeAll(", section ");
            try self.globals_buf.writeEscapedString(sec);
        } else if (res.@"linksection".toSlice(self.ip)) |sec| {
            try self.globals_buf.writeAll(", section ");
            try self.globals_buf.writeEscapedString(sec);
        }
        try self.globals_buf.writeByte('\n');

        if (db.isAllZero()) {
            try self.globals_buf.print("    .zero {d}\n", .{abi_size});
        } else {
            try db.finishToBuf(&self.globals_buf);
        }
        try self.globals_buf.writeAll(".enddata\n");
    }

    fn writeUavDecl(self: *PirModule, sym: []const u8, exp_opt: ?UavExportInfo, align_bytes: u32, abi_size: u64, db: *DataBuilder) !void {
        try self.globals_buf.writeAll(".rodata ");
        if (exp_opt) |exp_info| {
            switch (exp_info.linkage) {
                .weak => try self.globals_buf.writeAll("weak "),
                else => try self.globals_buf.writeAll("export "),
            }
        }
        try self.globals_buf.writeGlobalSym(sym);
        try self.globals_buf.print(", align {d}", .{align_bytes});
        if (exp_opt) |exp_info| {
            if (exp_info.section) |sec| {
                try self.globals_buf.writeAll(", section ");
                try self.globals_buf.writeEscapedString(sec);
            }
        }
        try self.globals_buf.writeByte('\n');
        if (db.isAllZero()) {
            try self.globals_buf.print("    .zero {d}\n", .{abi_size});
        } else {
            try db.finishToBuf(&self.globals_buf);
        }
        try self.globals_buf.writeAll(".enddata\n");
    }

    fn emitUav(self: *PirModule, val_ip: InternPool.Index, min_align: u32) !void {
        const sym = self.uav_sym_names.get(val_ip).?;
        const val = Value.fromInterned(val_ip);
        const ty = val.typeOf(self.zcu);
        const abi_size = @max(ty.abiSize(self.zcu), 1);
        const align_bytes = @max(min_align, self.getAlignBytes(ty));

        var db = DataBuilder.init(self.gpa);
        defer db.deinit();
        if (ty.hasRuntimeBits(self.zcu)) {
            try self.serializeValue(val, &db);
        }
        if (db.byte_pos < abi_size) {
            try db.writeZeros(abi_size - db.byte_pos);
        }

        try self.writeUavDecl(sym, self.uav_exports.get(val_ip), align_bytes, abi_size, &db);
        for (self.extra_uav_exports.items) |extra| {
            if (extra.val_ip == val_ip and !std.mem.eql(u8, extra.info.name, sym)) {
                const lnk = switch (extra.info.linkage) {
                    .weak => "weak ",
                    else => "export ",
                };
                try self.globals_buf.print(".alias {s}", .{lnk});
                try self.globals_buf.writeGlobalSym(extra.info.name);
                try self.globals_buf.writeAll(", ");
                try self.globals_buf.writeGlobalSym(sym);
                try self.globals_buf.writeByte('\n');
            }
        }
    }

    pub fn emitExternDecls(self: *PirModule, out: *Buf) !void {
        var defined_syms: std.StringHashMapUnmanaged(void) = .empty;
        defer defined_syms.deinit(self.gpa);

        for (self.func_queue.keys()) |func_ip| {
            const func = self.zcu.funcInfo(func_ip);
            const sym = try self.getNavSymbol(func.owner_nav);
            try defined_syms.put(self.gpa, sym, {});
        }
        for (self.global_nav_queue.keys()) |nav_idx| {
            const sym = try self.getNavSymbol(nav_idx);
            try defined_syms.put(self.gpa, sym, {});
        }
        var uav_it = self.uav_sym_names.valueIterator();
        while (uav_it.next()) |sym_ptr| {
            try defined_syms.put(self.gpa, sym_ptr.*, {});
        }
        for (self.extra_uav_exports.items) |extra| {
            try defined_syms.put(self.gpa, extra.info.name, {});
        }
        for (self.extra_nav_exports.items) |extra| {
            try defined_syms.put(self.gpa, extra.name, {});
        }

        var emitted_externs: std.StringHashMapUnmanaged(void) = .empty;
        defer emitted_externs.deinit(self.gpa);

        for (self.extern_global_queue.keys()) |nav_idx| {
            const sym = try self.getNavSymbol(nav_idx);
            if (defined_syms.contains(sym) or emitted_externs.contains(sym)) continue;
            try emitted_externs.put(self.gpa, sym, {});
            const nav = self.ip.getNav(nav_idx);
            const res = nav.resolved.?;
            const ext = self.ip.indexToKey(res.value).@"extern";
            const ext_ty = Type.fromInterned(ext.ty);
            const sz: u64 = if (ext_ty.zigTypeTag(self.zcu) == .@"opaque" or !ext_ty.hasRuntimeBits(self.zcu)) 1 else @max(ext_ty.abiSize(self.zcu), 1);
            const al: u32 = @intCast(@max(ext.alignment.toByteUnits() orelse 1, if (ext_ty.zigTypeTag(self.zcu) == .@"opaque") @as(u32, 1) else self.getAlignBytes(ext_ty)));
            try out.writeAll(if (ext.is_threadlocal) ".tls extern " else ".data extern ");
            try out.writeGlobalSym(sym);
            try out.print(", array({d}, i8), align {d}\n", .{ sz, al });
        }

        for (self.extern_func_queue.keys()) |nav_idx| {
            const sym = try self.getNavSymbol(nav_idx);
            if (defined_syms.contains(sym) or emitted_externs.contains(sym)) continue;
            try emitted_externs.put(self.gpa, sym, {});
            const nav = self.ip.getNav(nav_idx);
            const res = nav.resolved.?;
            const ext = self.ip.indexToKey(res.value).@"extern";
            const fn_ty = Type.fromInterned(ext.ty);
            try self.writeFuncHeader(out, "extern ", sym, fn_ty, null, true, null);
            try out.writeByte('\n');
        }

        for (self.helper_externs.keys(), self.helper_externs.values()) |sym, decl_line| {
            if (defined_syms.contains(sym) or emitted_externs.contains(sym)) continue;
            try emitted_externs.put(self.gpa, sym, {});
            try out.writeAll(decl_line);
            try out.writeByte('\n');
        }
    }

    pub fn emitErrorAndTagTables(self: *PirModule, out: *Buf) !void {
        if (self.need_error_name_table) {
            const err_names = self.ip.global_error_set.getNamesFromMainThread();
            // Emit string literals for each error name (index 0 = "", index 1..N = error names).
            for (err_names, 0..) |ename, idx| {
                const s = ename.toSlice(self.ip);
                try out.print(".rodata @__zig_errstr_{d}, align 1\n    .bytes ", .{idx + 1});
                try out.writeEscapedString(s);
                try out.writeAll(", 0\n.enddata\n");
            }
            // Emit slice table: [ { ptr, len } ] indexed by error code (0..N).
            try out.print(".rodata @__zig_errname_table, align {d}\n", .{self.ptr_bytes});
            // Slot 0: null, 0
            try out.print("    .zero {d}\n", .{self.ptr_bytes * 2});
            for (err_names, 0..) |ename, idx| {
                const s = ename.toSlice(self.ip);
                try out.print("    .ptr @__zig_errstr_{d}\n", .{idx + 1});
                try out.print("    .iptr {d}\n", .{s.len});
            }
            try out.writeAll(".enddata\n");
        }
        for (self.aux_rodata.values()) |decl_text| {
            try out.writeAll(decl_text);
        }
    }

    pub fn writeFuncHeader(
        self: *PirModule,
        out: *Buf,
        linkage_prefix: []const u8,
        sym: []const u8,
        fn_ty: Type,
        section: ?[]const u8,
        is_extern: bool,
        dbg_proc_id: ?[]const u8,
    ) !void {
        const fn_info = self.zcu.typeToFunc(fn_ty).?;
        const ret_ty = Type.fromInterned(fn_info.return_type);

        try out.writeAll(".proc ");
        try out.writeAll(linkage_prefix);
        try out.writeGlobalSym(sym);
        try out.writeByte(' ');
        try self.writeFuncSigBody(out, fn_ty, true);
        if (!is_extern) {
            if (ret_ty.zigTypeTag(self.zcu) == .noreturn) {
                try out.writeAll(", noreturn");
            }
            try out.writeAll(", nounwind");
        }
        if (section) |sec| {
            try out.writeAll(", section ");
            try out.writeEscapedString(sec);
        }
        if (dbg_proc_id) |sp_id| {
            try out.print(", !dbg {s}", .{sp_id});
        }
    }

    /// Assemble the complete PIR v1.0.0 module text
    /// (`.target`, `.file`, `.type`, `.sig`, `.dbg_*`, externs, `.rodata`/`.data`/`.tls`, `.proc`).
    pub fn assembleModule(self: *PirModule) ![]u8 {
        var out = Buf.init(self.gpa);
        errdefer out.deinit();

        try out.writeAll(".target ");
        try out.writeEscapedString(self.target_triple);
        try out.writeByte('\n');

        for (self.file_paths.items, 0..) |fp, fid| {
            try out.print(".file {d}, ", .{fid});
            try out.writeEscapedString(fp);
            try out.writeByte('\n');
        }
        try out.writeByte('\n');

        // Emit extern declarations into a temporary buffer BEFORE writing
        // `agg_type_defs` and `sig_defs`, so any C-ABI `.type @T_N` registered
        // by extern declarations is emitted before its first use.
        var externs_buf = Buf.init(self.gpa);
        defer externs_buf.deinit();
        try self.emitExternDecls(&externs_buf);

        for (self.agg_type_defs.items) |td| {
            try out.writeAll(".type ");
            try out.writeGlobalSym(td.name);
            try out.writeAll(", ");
            try out.writeAll(td.def);
            try out.writeByte('\n');
        }
        if (self.agg_type_defs.items.len > 0) try out.writeByte('\n');

        for (self.sig_defs.items) |sd| {
            try out.writeAll(".sig ");
            try out.writeGlobalSym(sd.name);
            try out.writeByte(' ');
            try out.writeAll(sd.def);
            try out.writeByte('\n');
        }
        if (self.sig_defs.items.len > 0) try out.writeByte('\n');

        if (self.dbg_defs.items().len > 0) {
            try out.writeAll(self.dbg_defs.items());
            try out.writeByte('\n');
        }

        try out.writeAll(externs_buf.items());
        try self.emitErrorAndTagTables(&out);
        if (self.globals_buf.items().len > 0) {
            try out.writeByte('\n');
            try out.writeAll(self.globals_buf.items());
        }
        if (self.funcs_buf.items().len > 0) {
            try out.writeByte('\n');
            try out.writeAll(self.funcs_buf.items());
        }
        if (self.extra_nav_exports.items.len > 0) {
            var emitted_aliases: std.StringHashMapUnmanaged(void) = .empty;
            defer emitted_aliases.deinit(self.gpa);
            try out.writeByte('\n');
            for (self.extra_nav_exports.items) |extra| {
                if (emitted_aliases.contains(extra.name)) continue;
                try emitted_aliases.put(self.gpa, extra.name, {});
                const target_sym = try self.getNavSymbol(extra.nav_idx);
                if (std.mem.eql(u8, extra.name, target_sym)) continue;
                const lnk = switch (extra.linkage) {
                    .weak => "weak ",
                    else => "export ",
                };
                try out.print(".alias {s}", .{lnk});
                try out.writeGlobalSym(extra.name);
                try out.writeAll(", ");
                try out.writeGlobalSym(target_sym);
                try out.writeByte('\n');
            }
        }

        return try out.list.toOwnedSlice(self.gpa);
    }
};
