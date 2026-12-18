// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

//! Zig AIR -> PIR v1.0.0 HIR function code generator.

const std = @import("std");
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const zc = @import("zig_compiler");
const pw = @import("pir_writer.zig");
const pm = @import("pir_module.zig");

const Air = zc.Air;
const InternPool = zc.InternPool;
const Type = zc.Type;
const Value = zc.Value;
const Zcu = zc.Zcu;
const codegen = zc.codegen;
const ScalarTy = pw.ScalarTy;
const Buf = pw.Buf;
const PirModule = pm.PirModule;
const PirRep = pm.PirRep;

pub const Val = union(enum) {
    none,
    reg: []const u8,

    pub fn expectReg(self: Val) []const u8 {
        return switch (self) {
            .reg => |r| r,
            .none => unreachable,
        };
    }
};

const BlockTarget = struct {
    label: []const u8,
    result_rep: PirRep,
    result_ty: Type,
    /// For aggregate block results, points to the entry-block merge alloca.
    agg_slot: ?[]const u8 = null,
    /// For scalar block results, the block parameter name at `.label(%v: T):`.
    scalar_param: ?[]const u8 = null,
    has_incoming: bool = false,
};

const LoopSwitchTarget = struct {
    hdr_label: []const u8,
    slot_ptr: []const u8,
    op_ty: Type,
    op_scalar: ScalarTy,
};

const VecMaskVal = struct {
    reg: []const u8,
    vec_ty: ScalarTy,
    lanes: u32,
    def_block_id: u32,
};

pub const FuncGen = struct {
    mod: *PirModule,
    gpa: Allocator,
    arena: Allocator,
    zcu: *Zcu,
    ip: *InternPool,
    pt: Zcu.PerThread,
    air: *const Air,
    func_index: InternPool.Index,
    fn_ty: Type,
    fn_info: InternPool.Key.FuncType,
    ret_ty: Type,
    ret_rep: PirRep,
    ret_cabi_packed: ?pm.PackedCAbiBacking = null,
    is_c_cc: bool,
    debug_file_id: ?u32 = null,
    dbg_proc_id: ?[]const u8 = null,
    base_line: u32 = 0,
    cur_dbg_line: u32 = 1,

    entry_allocas: Buf,
    body: Buf,
    next_tmp: u32 = 0,
    next_blk: u32 = 0,
    cur_block_id: u32 = 0,
    terminated: bool = false,

    /// Map from AIR instruction index to its produced PIR Val.
    inst_vals: std.AutoHashMapUnmanaged(Air.Inst.Index, Val) = .empty,
    /// Side-table for `cmp_vector` results: maps AIR inst -> native PIR vector mask register.
    vec_mask_vals: std.AutoHashMapUnmanaged(Air.Inst.Index, VecMaskVal) = .empty,
    /// Map from `.arg` AIR instruction index -> 1-based parameter ordinal for `.dbg_var`.
    arg_ordinals: std.AutoHashMapUnmanaged(Air.Inst.Index, u32) = .empty,
    /// Map from `block` AIR instruction to its PIR merge target.
    block_targets: std.AutoHashMapUnmanaged(Air.Inst.Index, BlockTarget) = .empty,
    /// Map from `loop` AIR instruction to its PIR header label.
    loop_targets: std.AutoHashMapUnmanaged(Air.Inst.Index, []const u8) = .empty,
    /// Map from `loop_switch_br` AIR instruction to its dispatch target.
    loop_switch_targets: std.AutoHashMapUnmanaged(Air.Inst.Index, LoopSwitchTarget) = .empty,

    /// Parameter counter matching AIR `.arg` instructions.
    next_arg_idx: usize = 0,
    /// 1-based ordinal for emitted `.arg` instructions.
    next_arg_ord: u32 = 1,
    /// Entry-block slot for `ret_ptr` if used.
    ret_ptr_val: ?[]const u8 = null,

    pub fn emitFunction(
        mod: *PirModule,
        func_index: InternPool.Index,
        air: *const Air,
    ) !void {
        var fn_arena = std.heap.ArenaAllocator.init(mod.gpa);
        defer fn_arena.deinit();
        const arena = fn_arena.allocator();

        const zcu = mod.zcu;
        const ip = mod.ip;
        const func = zcu.funcInfo(func_index);
        const fn_ty = Type.fromInterned(func.ty);
        const fn_info = zcu.typeToFunc(fn_ty).?;
        const ret_ty = Type.fromInterned(fn_info.return_type);
        const ret_rep = mod.classifyType(ret_ty);
        const is_c_cc = PirModule.isCCallConv(fn_info.cc);

        const nav_idx = func.owner_nav;
        const sym = try mod.getNavSymbol(nav_idx);

        // Register source file for debug `.loc` and `.dbg_proc` directives.
        const decl_analysis = if (func.generic_owner == .none)
            ip.getNav(nav_idx).analysis
        else
            ip.getNav(zcu.funcInfo(func.generic_owner).owner_nav).analysis;
        var debug_file_id: ?u32 = null;
        var base_line: u32 = 1;
        if (decl_analysis) |da| {
            const file_idx = da.zir_index.resolveFile(ip);
            debug_file_id = try mod.registerDebugFile(file_idx);
            base_line = func.lbrace_line + 1;
        }

        var dbg_proc_id: ?[]const u8 = null;
        if (mod.emit_debug_info) {
            if (debug_file_id) |fid| {
                const fn_name = ip.getNav(nav_idx).name.toSlice(ip);
                dbg_proc_id = try mod.registerDbgProc(fn_name, sym, fid, base_line, fn_ty);
            }
        }

        var fg: FuncGen = .{
            .mod = mod,
            .gpa = mod.gpa,
            .arena = arena,
            .zcu = zcu,
            .ip = ip,
            .pt = mod.pt,
            .air = air,
            .func_index = func_index,
            .fn_ty = fn_ty,
            .fn_info = fn_info,
            .ret_ty = ret_ty,
            .ret_rep = ret_rep,
            .ret_cabi_packed = if (is_c_cc) mod.packedCAbiBacking(ret_ty) else null,
            .is_c_cc = is_c_cc,
            .debug_file_id = debug_file_id,
            .dbg_proc_id = dbg_proc_id,
            .base_line = base_line,
            .cur_dbg_line = base_line,
            .entry_allocas = Buf.init(mod.gpa),
            .body = Buf.init(mod.gpa),
        };
        defer fg.deinit();

        const main_body = air.getMainBody();
        try fg.emitBody(main_body);
        if (!fg.terminated) {
            if ((fg.ret_rep == .none or fg.ret_rep == .aggregate) and fg.ret_cabi_packed == null) {
                try fg.body.writeAll("    ret\n");
            } else {
                try fg.body.writeAll("    unreachable\n");
            }
        }

        // Write `.proc` header + `entry:` with hoisted allocas + body + `.endproc` to `mod.funcs_buf`.
        const linkage_prefix: []const u8 = blk: {
            if (mod.nav_export_name.contains(nav_idx)) {
                const lnk = mod.nav_export_linkage.get(nav_idx) orelse .strong;
                break :blk switch (lnk) {
                    .weak => "weak ",
                    else => "export ",
                };
            }
            break :blk "";
        };
        const section: ?[]const u8 = mod.nav_export_section.get(nav_idx) orelse blk: {
            if (ip.getNav(nav_idx).resolved) |res| {
                break :blk res.@"linksection".toSlice(ip);
            }
            break :blk null;
        };

        try mod.writeFuncHeader(&mod.funcs_buf, linkage_prefix, sym, fn_ty, section, false, dbg_proc_id);
        try mod.funcs_buf.writeAll("\nentry:\n");
        try mod.funcs_buf.writeAll(fg.entry_allocas.items());
        try mod.funcs_buf.writeAll(fg.body.items());
        try mod.funcs_buf.writeAll(".endproc\n\n");
    }

    fn deinit(self: *FuncGen) void {
        self.entry_allocas.deinit();
        self.body.deinit();
        self.inst_vals.deinit(self.gpa);
        self.vec_mask_vals.deinit(self.gpa);
        self.arg_ordinals.deinit(self.gpa);
        self.block_targets.deinit(self.gpa);
        self.loop_targets.deinit(self.gpa);
        self.loop_switch_targets.deinit(self.gpa);
    }

    fn freshReg(self: *FuncGen) ![]const u8 {
        const id = self.next_tmp;
        self.next_tmp += 1;
        return try std.fmt.allocPrint(self.arena, "%t{d}", .{id});
    }

    fn freshBlock(self: *FuncGen, prefix: []const u8) ![]const u8 {
        const id = self.next_blk;
        self.next_blk += 1;
        return try std.fmt.allocPrint(self.arena, "{s}_{d}", .{ prefix, id });
    }

    fn startBlock(self: *FuncGen, label: []const u8) !void {
        try self.body.print("\n{s}:\n", .{label});
        self.cur_block_id += 1;
        self.terminated = false;
    }

    fn startBlockWithParam(self: *FuncGen, label: []const u8, param: []const u8, ty: ScalarTy) !void {
        try self.body.print("\n{s} ({s}: {s}):\n", .{ label, param, ty.name() });
        self.cur_block_id += 1;
        self.terminated = false;
    }

    fn emitEntryAlloca(self: *FuncGen, size: u64, align_bytes: u32) ![]const u8 {
        const r = try self.freshReg();
        const sz = @max(size, 1);
        const al = @max(align_bytes, 1);
        try self.entry_allocas.print("    {s} = alloca.ptr {d}, align {d}\n", .{ r, sz, al });
        return r;
    }

    fn emitEntryVaListAlloca(self: *FuncGen) ![]const u8 {
        const r = try self.freshReg();
        try self.entry_allocas.print("    {s} = alloca va_list\n", .{r});
        return r;
    }

    fn emitPtrOffset(self: *FuncGen, base: []const u8, byte_offset: u64) ![]const u8 {
        if (byte_offset == 0) return base;
        const r = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {d}\n", .{
            r, self.mod.ptr_int_ty.name(), base, byte_offset,
        });
        return r;
    }

    fn emitMemcpy(self: *FuncGen, dst: []const u8, src: []const u8, size: u64, align_bytes: u32) !void {
        try self.emitMemcpyEx(dst, src, size, align_bytes, false);
    }

    fn emitMemcpyEx(self: *FuncGen, dst: []const u8, src: []const u8, size: u64, align_bytes: u32, is_volatile: bool) !void {
        if (size == 0) return;
        const vol = if (is_volatile) " [volatile]" else "";
        try self.body.print("    memcpy {s}, {s}, {d}, align {d}{s}\n", .{ dst, src, size, @max(align_bytes, 1), vol });
    }

    fn emitMemmove(self: *FuncGen, dst: []const u8, src: []const u8, size: u64, align_bytes: u32) !void {
        try self.emitMemmoveEx(dst, src, size, align_bytes, false);
    }

    fn emitMemmoveEx(self: *FuncGen, dst: []const u8, src: []const u8, size: u64, align_bytes: u32, is_volatile: bool) !void {
        if (size == 0 or (!is_volatile and std.mem.eql(u8, dst, src))) return;
        const vol = if (is_volatile) " [volatile]" else "";
        try self.body.print("    memmove {s}, {s}, {d}, align {d}{s}\n", .{ dst, src, size, @max(align_bytes, 1), vol });
    }

    fn expectScalar(self: *const FuncGen, ty: Type, comptime op: []const u8) ScalarTy {
        return switch (self.mod.classifyType(ty)) {
            .scalar => |sc| sc,
            else => {
                const tag = ty.zigTypeTag(self.zcu);
                const bits: u64 = ty.bitSize(self.zcu);
                std.process.fatal(
                    "zig-pir: unsupported scalar operation '{s}' on {s} ({d}-bit; f80/f128 and >128-bit integer scalar ops are not yet supported)",
                    .{ op, @tagName(tag), bits },
                );
            },
        };
    }

    fn requireVector(self: *const FuncGen, ty: Type, comptime op: []const u8) void {
        if (ty.zigTypeTag(self.zcu) != .vector) {
            const tag = ty.zigTypeTag(self.zcu);
            const bits: u64 = ty.bitSize(self.zcu);
            std.process.fatal(
                "zig-pir: unsupported scalar operation '{s}' on {s} ({d}-bit; f80/f128 and >128-bit integer scalar ops are not yet supported)",
                .{ op, @tagName(tag), bits },
            );
        }
    }

    fn emitZeroMem(self: *FuncGen, dst: []const u8, size: u64, align_bytes: u32) !void {
        if (size == 0) return;
        try self.body.print("    memset {s}, 0, {d}, align {d}\n", .{ dst, size, @max(align_bytes, 1) });
    }

    /// Mask unsigned or sign-extend signed non-power-of-two integer widths (`u1`, `u3`, `i5`, `u24`, ...).
    fn normalizeInt(self: *FuncGen, reg: []const u8, ty: Type) ![]const u8 {
        if (ty.zigTypeTag(self.zcu) == .vector) return reg;
        const bits = self.mod.intBitWidth(ty);
        if (bits == 0) return reg;
        const sc = ScalarTy.intForBits(bits);
        const container_bits = sc.bitWidth(self.mod.ptr_bits);
        if (bits >= container_bits) return reg;
        if (self.mod.isSignedInt(ty)) {
            const shift = container_bits - bits;
            const s1 = try self.freshReg();
            const s2 = try self.freshReg();
            try self.body.print("    {s} = shl.{s} {s}, {d}\n", .{ s1, sc.name(), reg, shift });
            try self.body.print("    {s} = sar.{s} {s}, {d}\n", .{ s2, sc.name(), s1, shift });
            return s2;
        } else {
            const mask: u128 = (@as(u128, 1) << @intCast(bits)) - 1;
            const r = try self.freshReg();
            try self.body.print("    {s} = and.{s} {s}, ", .{ r, sc.name(), reg });
            try self.body.writeU128Lit(mask);
            try self.body.writeByte('\n');
            return r;
        }
    }

    fn maskUnsigned(self: *FuncGen, reg: []const u8, sc: ScalarTy, bits: u16) ![]const u8 {
        const container_bits = sc.bitWidth(self.mod.ptr_bits);
        if (bits >= container_bits) return reg;
        const mask: u128 = (@as(u128, 1) << @intCast(bits)) - 1;
        const r = try self.freshReg();
        try self.body.print("    {s} = and.{s} {s}, ", .{ r, sc.name(), reg });
        try self.body.writeU128Lit(mask);
        try self.body.writeByte('\n');
        return r;
    }

    fn coerceIntWidth(self: *FuncGen, reg: []const u8, src_ty: Type, dst_sc: ScalarTy) ![]const u8 {
        const src_sc = switch (self.mod.classifyType(src_ty)) {
            .scalar => |sc| sc,
            else => ScalarTy.intForBits(@max(self.mod.intBitWidth(src_ty), 1)),
        };
        if (src_sc == dst_sc) return reg;
        const src_w = src_sc.vecElem().bitWidth(self.mod.ptr_bits);
        const dst_w = dst_sc.vecElem().bitWidth(self.mod.ptr_bits);
        const r = try self.freshReg();
        if (dst_w > src_w) {
            const op = if (self.mod.isSignedInt(src_ty)) "sext" else "zext";
            try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, op, dst_sc.name(), reg });
        } else {
            try self.body.print("    {s} = trunc.{s} {s}\n", .{ r, dst_sc.name(), reg });
        }
        return r;
    }

    fn coerceIntScalar(self: *FuncGen, reg: []const u8, src_sc: ScalarTy, dst_sc: ScalarTy, signed: bool) ![]const u8 {
        if (src_sc == dst_sc) return reg;
        const src_w = src_sc.bitWidth(self.mod.ptr_bits);
        const dst_w = dst_sc.bitWidth(self.mod.ptr_bits);
        const r = try self.freshReg();
        if (dst_w > src_w) {
            const op = if (signed) "sext" else "zext";
            try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, op, dst_sc.name(), reg });
        } else {
            try self.body.print("    {s} = trunc.{s} {s}\n", .{ r, dst_sc.name(), reg });
        }
        return r;
    }

    fn resolveRef(self: *FuncGen, ref: Air.Inst.Ref) anyerror!Val {
        if (ref.toIndex()) |idx| {
            if (self.inst_vals.get(idx)) |v| {
                if (v != .none) return v;
            }
            if (self.vec_mask_vals.get(idx)) |vm| {
                const bool_vec_ty = self.air.typeOfIndex(idx, self.ip);
                const slot = try self.materializeVecMaskToBoolSlot(vm, bool_vec_ty);
                const res: Val = .{ .reg = slot };
                if (self.cur_block_id == vm.def_block_id) {
                    try self.inst_vals.put(self.gpa, idx, res);
                }
                return res;
            }
            return .none;
        }
        const ip_idx = ref.toInterned() orelse return .none;
        return self.materializeConst(ip_idx);
    }

    /// Materialize a native PIR SIMD mask vector (`0` or `-1` per lane) into a Zig
    /// bitpacked `@Vector(N, bool)` memory slot on demand.
    fn materializeVecMaskToBoolSlot(self: *FuncGen, vm: VecMaskVal, bool_vec_ty: Type) ![]const u8 {
        const sz = bool_vec_ty.abiSize(self.zcu);
        const al = self.mod.getAlignBytes(bool_vec_ty);
        const slot = try self.emitEntryAlloca(sz, al);
        try self.emitZeroMem(slot, sz, al);
        const elem_sc = vm.vec_ty.vecElem();
        for (0..vm.lanes) |lane| {
            const lane_v = try self.freshReg();
            try self.body.print("    {s} = extract.{s} {s}, {d}\n", .{ lane_v, vm.vec_ty.name(), vm.reg, lane });
            const bit = try self.freshReg();
            try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ bit, elem_sc.name(), lane_v });
            try self.emitBoolVecStoreConstBit(slot, vm.lanes, lane, bit, true);
        }
        return slot;
    }

    fn materializeConst(self: *FuncGen, ip_idx: InternPool.Index) anyerror!Val {
        const val = Value.fromInterned(ip_idx);
        const ty = val.typeOf(self.zcu);
        const rep = self.mod.classifyType(ty);
        switch (rep) {
            .none => return .none,
            .aggregate => {
                const sym = try self.mod.enqueueUav(ip_idx, self.mod.getAlignBytes(ty));
                const r = try self.freshReg();
                try self.body.print("    {s} = addr ", .{r});
                try self.body.writeGlobalSym(sym);
                try self.body.writeByte('\n');
                return .{ .reg = r };
            },
            .scalar => |sc| {
                if (sc.isVec()) {
                    if (val.isUndef(self.zcu)) {
                        const r = try self.freshReg();
                        if (sc.isFloat()) {
                            try self.body.print("    {s} = splat.{s} 0.0\n", .{ r, sc.name() });
                        } else {
                            try self.body.print("    {s} = splat.{s} 0\n", .{ r, sc.name() });
                        }
                        return .{ .reg = r };
                    }
                    const agg = self.ip.indexToKey(ip_idx).aggregate;
                    switch (agg.storage) {
                        .repeated_elem => |elem_ip| {
                            const ev = (try self.materializeConst(elem_ip)).expectReg();
                            const r = try self.freshReg();
                            try self.body.print("    {s} = splat.{s} {s}\n", .{ r, sc.name(), ev });
                            return .{ .reg = r };
                        },
                        .elems => |elems| {
                            const lanes = sc.vecLanes();
                            if (lanes <= 8) {
                                const e0 = (try self.materializeConst(elems[0])).expectReg();
                                var cur = try self.freshReg();
                                try self.body.print("    {s} = splat.{s} {s}\n", .{ cur, sc.name(), e0 });
                                for (1..lanes) |k| {
                                    const ek = (try self.materializeConst(elems[k])).expectReg();
                                    const nxt = try self.freshReg();
                                    try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, sc.name(), cur, ek, k });
                                    cur = nxt;
                                }
                                return .{ .reg = cur };
                            }
                            const sym = try self.mod.enqueueUav(ip_idx, self.mod.getAlignBytes(ty));
                            const p = try self.freshReg();
                            const r = try self.freshReg();
                            try self.body.print("    {s} = addr ", .{p});
                            try self.body.writeGlobalSym(sym);
                            try self.body.writeByte('\n');
                            try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, sc.name(), p, self.mod.getAlignBytes(ty) });
                            return .{ .reg = r };
                        },
                        .bytes => {
                            const sym = try self.mod.enqueueUav(ip_idx, self.mod.getAlignBytes(ty));
                            const p = try self.freshReg();
                            const r = try self.freshReg();
                            try self.body.print("    {s} = addr ", .{p});
                            try self.body.writeGlobalSym(sym);
                            try self.body.writeByte('\n');
                            try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, sc.name(), p, self.mod.getAlignBytes(ty) });
                            return .{ .reg = r };
                        },
                    }
                }
                if (val.isUndef(self.zcu)) {
                    const r = try self.freshReg();
                    switch (sc) {
                        .f16 => try self.body.print("    {s} = const.f16 0.0\n", .{r}),
                        .f32 => try self.body.print("    {s} = const.f32 0.0\n", .{r}),
                        .f64 => try self.body.print("    {s} = const.f64 0.0\n", .{r}),
                        .ptr => try self.body.print("    {s} = const.ptr 0\n", .{r}),
                        else => try self.body.print("    {s} = const.{s} 0\n", .{ r, sc.name() }),
                    }
                    return .{ .reg = r };
                }

                switch (self.ip.indexToKey(ip_idx)) {
                    .simple_value => |sv| {
                        const r = try self.freshReg();
                        const lit: u8 = switch (sv) {
                            .true => 1,
                            else => 0,
                        };
                        try self.body.print("    {s} = const.{s} {d}\n", .{ r, sc.name(), lit });
                        return .{ .reg = r };
                    },
                    .int => {
                        return .{ .reg = try self.emitIntConst(val, ty, sc) };
                    },
                    .enum_tag => |et| {
                        const tag_ty = ty.backingIntType(self.zcu);
                        const coerced = try self.pt.getCoerced(Value.fromInterned(et.int), tag_ty);
                        return .{ .reg = try self.emitIntConst(coerced, tag_ty, sc) };
                    },
                    .err => |err| {
                        const code = try self.pt.getErrorValue(err.name);
                        const r = try self.freshReg();
                        try self.body.print("    {s} = const.{s} {d}\n", .{ r, sc.name(), code });
                        return .{ .reg = r };
                    },
                    .float => |fl| {
                        const r = try self.freshReg();
                        switch (sc) {
                            .f16 => {
                                const h: f16 = switch (fl.storage) {
                                    .f16 => |v| v,
                                    .f32 => |v| @floatCast(v),
                                    .f64 => |v| @floatCast(v),
                                    .f128 => |v| @floatCast(v),
                                    else => 0,
                                };
                                try self.body.print("    {s} = const.f16 ", .{r});
                                try self.body.writeFloat16Lit(h);
                                try self.body.writeByte('\n');
                            },
                            .f32 => {
                                const f: f32 = switch (fl.storage) {
                                    .f16 => |v| @floatCast(v),
                                    .f32 => |v| v,
                                    .f64 => |v| @floatCast(v),
                                    .f128 => |v| @floatCast(v),
                                    else => 0,
                                };
                                try self.body.print("    {s} = const.f32 ", .{r});
                                try self.body.writeFloat32Lit(f);
                                try self.body.writeByte('\n');
                            },
                            .f64 => {
                                const d: f64 = switch (fl.storage) {
                                    .f16 => |v| @floatCast(v),
                                    .f64 => |v| v,
                                    .f32 => |v| @floatCast(v),
                                    .f128 => |v| @floatCast(v),
                                    else => 0,
                                };
                                try self.body.print("    {s} = const.f64 ", .{r});
                                try self.body.writeFloat64Lit(d);
                                try self.body.writeByte('\n');
                            },
                            else => unreachable,
                        }
                        return .{ .reg = r };
                    },
                    .ptr => {
                        const resolved = try self.mod.resolveConstPtr(ip_idx, 0);
                        return .{ .reg = try self.emitResolvedPtr(resolved) };
                    },
                    .opt => {
                        // Scalar optional (pointer-like or error-set).
                        if (val.optionalValue(self.zcu)) |pv| {
                            return self.materializeConst(pv.toIntern());
                        }
                        const r = try self.freshReg();
                        try self.body.print("    {s} = const.{s} 0\n", .{ r, sc.name() });
                        return .{ .reg = r };
                    },
                    .func => {
                        const sym = try self.mod.enqueueFunc(ip_idx);
                        const r = try self.freshReg();
                        try self.body.print("    {s} = addr ", .{r});
                        try self.body.writeGlobalSym(sym);
                        try self.body.writeByte('\n');
                        return .{ .reg = r };
                    },
                    .@"extern" => |ext| {
                        try self.mod.enqueueNav(ext.owner_nav);
                        const sym = try self.mod.getNavSymbol(ext.owner_nav);
                        const r = try self.freshReg();
                        try self.body.print("    {s} = addr ", .{r});
                        try self.body.writeGlobalSym(sym);
                        try self.body.writeByte('\n');
                        return .{ .reg = r };
                    },
                    .bitpack => |bp| {
                        return self.materializeConst(bp.backing_int_val);
                    },
                    else => {
                        const r = try self.freshReg();
                        try self.body.print("    {s} = const.{s} 0\n", .{ r, sc.name() });
                        return .{ .reg = r };
                    },
                }
            },
        }
    }

    fn emitIntConst(self: *FuncGen, val: Value, ty: Type, sc: ScalarTy) ![]const u8 {
        const masked = self.mod.constValToMaskedU128(val, sc);
        const r = try self.freshReg();
        try self.body.print("    {s} = const.{s} ", .{ r, sc.name() });
        try self.body.writeU128Lit(masked);
        try self.body.writeByte('\n');
        // Normalize signed non-power-of-two if needed.
        const container_bits = sc.bitWidth(self.mod.ptr_bits);
        const bits = self.mod.intBitWidth(ty);
        if (bits > 0 and bits < container_bits and self.mod.isSignedInt(ty)) {
            return self.normalizeInt(r, ty);
        }
        return r;
    }

    fn boolVecConstBitIndex(self: *const FuncGen, len: u64, idx: u64) u64 {
        if (self.mod.endian == .big and len > idx) {
            const num_bytes = (len + 7) / 8;
            if (num_bytes > 0) {
                return ((num_bytes - 1) - (idx / 8)) * 8 + (idx % 8);
            }
        }
        return idx;
    }

    fn emitBoolVecLoadConstBit(self: *FuncGen, vec_ptr: []const u8, len: u64, idx: u64) ![]const u8 {
        const bit_idx = self.boolVecConstBitIndex(len, idx);
        const bp = try self.emitPtrOffset(vec_ptr, bit_idx / 8);
        const b = try self.freshReg();
        const sh = try self.freshReg();
        const bit = try self.freshReg();
        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ b, bp });
        try self.body.print("    {s} = shr.i8 {s}, {d}\n", .{ sh, b, bit_idx % 8 });
        try self.body.print("    {s} = and.i8 {s}, 1\n", .{ bit, sh });
        return bit;
    }

    fn emitBoolVecStoreConstBit(self: *FuncGen, vec_ptr: []const u8, len: u64, idx: u64, val: []const u8, is_zeroed: bool) !void {
        const bit_idx = self.boolVecConstBitIndex(len, idx);
        const bp = try self.emitPtrOffset(vec_ptr, bit_idx / 8);
        const bit_pos: u3 = @truncate(bit_idx % 8);
        const old_b = try self.freshReg();
        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ old_b, bp });
        const base_b = if (is_zeroed) old_b else blk: {
            const mask: u8 = @as(u8, 1) << bit_pos;
            const inv_mask: u8 = ~mask;
            const cleared = try self.freshReg();
            try self.body.print("    {s} = and.i8 {s}, {d}\n", .{ cleared, old_b, inv_mask });
            break :blk cleared;
        };
        const bit1 = try self.freshReg();
        const sh = try self.freshReg();
        const new_b = try self.freshReg();
        try self.body.print("    {s} = and.i8 {s}, 1\n", .{ bit1, val });
        try self.body.print("    {s} = shl.i8 {s}, {d}\n", .{ sh, bit1, bit_pos });
        try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ new_b, base_b, sh });
        try self.body.print("    store.i8 {s}, {s}, align 1\n", .{ new_b, bp });
    }

    fn emitBoolVecDynamicBitIndex(self: *FuncGen, len: u64, idx: []const u8) ![]const u8 {
        if (self.mod.endian != .big or len == 0) return idx;
        const num_bytes = (len + 7) / 8;
        if (num_bytes <= 1) return idx;
        const pi = self.mod.ptr_int_ty.name();
        const byte_i = try self.freshReg();
        const rev_byte = try self.freshReg();
        const byte_bits = try self.freshReg();
        const bit_i = try self.freshReg();
        const res = try self.freshReg();
        try self.body.print("    {s} = shr.{s} {s}, 3\n", .{ byte_i, pi, idx });
        try self.body.print("    {s} = sub.{s} {d}, {s}\n", .{ rev_byte, pi, num_bytes - 1, byte_i });
        try self.body.print("    {s} = shl.{s} {s}, 3\n", .{ byte_bits, pi, rev_byte });
        try self.body.print("    {s} = and.{s} {s}, 7\n", .{ bit_i, pi, idx });
        try self.body.print("    {s} = or.{s} {s}, {s}\n", .{ res, pi, byte_bits, bit_i });
        return res;
    }

    fn emitResolvedPtr(self: *FuncGen, resolved: PirModule.ResolvedPtr) ![]const u8 {
        switch (resolved) {
            .sym => |s| {
                const a = try self.freshReg();
                try self.body.print("    {s} = addr ", .{a});
                try self.body.writeGlobalSym(s.name);
                try self.body.writeByte('\n');
                return self.emitPtrOffset(a, s.offset);
            },
            .int => |addr| {
                if (addr == 0) {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = const.ptr 0\n", .{r});
                    return r;
                }
                const c = try self.freshReg();
                const r = try self.freshReg();
                try self.body.print("    {s} = const.{s} {d}\n", .{ c, self.mod.ptr_int_ty.name(), addr });
                try self.body.print("    {s} = inttoptr.ptr {s}\n", .{ r, c });
                return r;
            },
        }
    }

    fn emitBody(self: *FuncGen, body: []const Air.Inst.Index) anyerror!void {
        for (body) |inst| {
            if (self.terminated) break;
            const res = try self.emitInst(inst);
            try self.inst_vals.put(self.gpa, inst, res);
        }
    }

    fn emitInst(self: *FuncGen, inst: Air.Inst.Index) anyerror!Val {
        const tag = self.air.instructions.items(.tag)[@backingInt(inst)];
        const data = self.air.instructions.items(.data)[@backingInt(inst)];
        const inst_ty = self.air.typeOfIndex(inst, self.ip);

        switch (tag) {
            .arg => {
                // Find the matching runtime parameter index in `fn_info.param_types`.
                const param_types = self.fn_info.param_types.get(self.ip);
                while (self.next_arg_idx < param_types.len) {
                    const pty = Type.fromInterned(param_types[self.next_arg_idx]);
                    const p_idx = self.next_arg_idx;
                    self.next_arg_idx += 1;
                    const prep = self.mod.classifyType(pty);
                    if (prep == .none) continue;
                    const ord = self.next_arg_ord;
                    self.next_arg_ord += 1;
                    try self.arg_ordinals.put(self.gpa, inst, ord);
                    const pname = try std.fmt.allocPrint(self.arena, "%p{d}", .{p_idx});
                    // In C ABI, packed structs/unions <= 128 bits arrive as backing-int scalars;
                    // spill into a local slot so aggregate AIR ops see the expected pointer.
                    if (self.is_c_cc) {
                        if (self.mod.packedCAbiBacking(pty)) |pb| {
                            const slot = try self.emitEntryAlloca(pty.abiSize(self.zcu), self.mod.getAlignBytes(pty));
                            try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{
                                pb.sc.name(), pname, slot, self.mod.getAlignBytes(pty),
                            });
                            return .{ .reg = slot };
                        }
                    }
                    return .{ .reg = pname };
                }
                return .none;
            },

            .alloc => {
                const child_ty = inst_ty.childType(self.zcu);
                const sz = child_ty.abiSize(self.zcu);
                const al = @max(self.mod.getAlignBytes(child_ty), self.mod.ptrAlignBytes(inst_ty));
                const slot = try self.emitEntryAlloca(sz, al);
                // Zero-initialize slots containing bitpacked storage (packed structs/unions,
                // @Vector(N, bool)) so bit-level RMW stores never load uninit stack bytes.
                if (sz > 0 and self.mod.typeContainsBitpacked(child_ty)) {
                    try self.emitZeroMem(slot, sz, al);
                }
                return .{ .reg = slot };
            },

            .ret_ptr => {
                const child_ty = inst_ty.childType(self.zcu);
                if (self.ret_rep == .aggregate and self.ret_cabi_packed == null) {
                    self.ret_ptr_val = "%ret_out";
                    if (child_ty.abiSize(self.zcu) > 0 and self.mod.typeContainsBitpacked(child_ty)) {
                        try self.emitZeroMem("%ret_out", child_ty.abiSize(self.zcu), self.mod.getAlignBytes(child_ty));
                    }
                    return .{ .reg = "%ret_out" };
                }
                const sz = child_ty.abiSize(self.zcu);
                const al = self.mod.getAlignBytes(child_ty);
                const slot = try self.emitEntryAlloca(sz, al);
                if (sz > 0 and self.mod.typeContainsBitpacked(child_ty)) {
                    try self.emitZeroMem(slot, sz, al);
                }
                self.ret_ptr_val = slot;
                return .{ .reg = slot };
            },

            .ret, .ret_safe => {
                const operand = data.un_op;
                if (self.ret_rep == .none) {
                    try self.body.writeAll("    ret\n");
                } else if (self.ret_cabi_packed) |pb| {
                    const src = (try self.resolveRef(operand)).expectReg();
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                        r, pb.sc.name(), src, self.mod.getAlignBytes(self.ret_ty),
                    });
                    const norm = try self.normalizeInt(r, pb.backing_ty);
                    try self.body.print("    ret {s}\n", .{norm});
                } else if (self.ret_rep == .aggregate) {
                    const src = (try self.resolveRef(operand)).expectReg();
                    if (!std.mem.eql(u8, src, "%ret_out")) {
                        try self.emitMemmove("%ret_out", src, self.ret_ty.abiSize(self.zcu), self.mod.getAlignBytes(self.ret_ty));
                    }
                    try self.body.writeAll("    ret\n");
                } else {
                    const v = (try self.resolveRef(operand)).expectReg();
                    try self.body.print("    ret {s}\n", .{v});
                }
                self.terminated = true;
                return .none;
            },

            .ret_load => {
                const ptr_ref = data.un_op;
                const ptr_ty = self.air.typeOf(ptr_ref, self.ip);
                const ptr_al = @min(self.mod.ptrAlignBytes(ptr_ty), self.mod.getAlignBytes(self.ret_ty));
                if (self.ret_rep == .none) {
                    try self.body.writeAll("    ret\n");
                } else if (self.ret_cabi_packed) |pb| {
                    const ptr = (try self.resolveRef(ptr_ref)).expectReg();
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                        r, pb.sc.name(), ptr, ptr_al,
                    });
                    const norm = try self.normalizeInt(r, pb.backing_ty);
                    try self.body.print("    ret {s}\n", .{norm});
                } else if (self.ret_rep == .aggregate) {
                    const src = (try self.resolveRef(ptr_ref)).expectReg();
                    if (!std.mem.eql(u8, src, "%ret_out")) {
                        try self.emitMemmove("%ret_out", src, self.ret_ty.abiSize(self.zcu), ptr_al);
                    }
                    try self.body.writeAll("    ret\n");
                } else {
                    const ptr = (try self.resolveRef(ptr_ref)).expectReg();
                    const sc = self.ret_rep.scalar;
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                        r, sc.name(), ptr, ptr_al,
                    });
                    const norm = try self.normalizeInt(r, self.ret_ty);
                    try self.body.print("    ret {s}\n", .{norm});
                }
                self.terminated = true;
                return .none;
            },

            .load => {
                const ptr_ref = data.ty_op.operand;
                const rep = self.mod.classifyType(inst_ty);
                if (rep == .none) return .none;
                const ptr_ty = self.air.typeOf(ptr_ref, self.ip);
                const ptr_info = ptr_ty.ptrInfo(self.zcu);
                const is_volatile = ptr_ty.isVolatilePtr(self.zcu);
                var ptr = (try self.resolveRef(ptr_ref)).expectReg();
                if (ptr_info.flags.vector_index != .none) {
                    const vidx: u64 = @backingInt(ptr_info.flags.vector_index);
                    if (inst_ty.zigTypeTag(self.zcu) == .bool) {
                        const vec_len: u64 = ptr_info.packed_offset.host_size;
                        return .{ .reg = try self.emitBoolVecLoadConstBit(ptr, vec_len, vidx) };
                    }
                    ptr = try self.emitPtrOffset(ptr, vidx * inst_ty.abiSize(self.zcu));
                }
                const al = self.mod.ptrAlignBytes(ptr_ty);
                switch (rep) {
                    .none => return .none,
                    .scalar => |sc| {
                        const r = try self.freshReg();
                        if (is_volatile) {
                            try self.body.print("    {s} = load.{s} {s}, align {d} [volatile]\n", .{ r, sc.name(), ptr, al });
                        } else {
                            try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, sc.name(), ptr, al });
                        }
                        return .{ .reg = try self.normalizeInt(r, inst_ty) };
                    },
                    .aggregate => {
                        const dst = try self.emitEntryAlloca(inst_ty.abiSize(self.zcu), self.mod.getAlignBytes(inst_ty));
                        try self.emitMemcpyEx(dst, ptr, inst_ty.abiSize(self.zcu), @min(al, self.mod.getAlignBytes(inst_ty)), is_volatile);
                        return .{ .reg = dst };
                    },
                }
            },

            .store, .store_safe => {
                const bin = data.bin_op;
                const ptr_ty = self.air.typeOf(bin.lhs, self.ip);
                const ptr_info = ptr_ty.ptrInfo(self.zcu);
                const val_ty = self.air.typeOf(bin.rhs, self.ip);
                const rep = self.mod.classifyType(val_ty);
                if (rep == .none) return .none;
                var ptr = (try self.resolveRef(bin.lhs)).expectReg();
                const val = (try self.resolveRef(bin.rhs)).expectReg();
                if (ptr_info.flags.vector_index != .none) {
                    const vidx: u64 = @backingInt(ptr_info.flags.vector_index);
                    if (val_ty.zigTypeTag(self.zcu) == .bool) {
                        const vec_len: u64 = ptr_info.packed_offset.host_size;
                        try self.emitBoolVecStoreConstBit(ptr, vec_len, vidx, val, false);
                        return .none;
                    }
                    ptr = try self.emitPtrOffset(ptr, vidx * val_ty.abiSize(self.zcu));
                }
                const is_volatile = ptr_ty.isVolatilePtr(self.zcu);
                const al = self.mod.ptrAlignBytes(ptr_ty);
                switch (rep) {
                    .none => {},
                    .scalar => |sc| {
                        if (is_volatile) {
                            try self.body.print("    store.{s} {s}, {s}, align {d} [volatile]\n", .{ sc.name(), val, ptr, al });
                        } else {
                            try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ sc.name(), val, ptr, al });
                        }
                    },
                    .aggregate => {
                        if (is_volatile or !std.mem.eql(u8, ptr, val)) {
                            try self.emitMemmoveEx(ptr, val, val_ty.abiSize(self.zcu), @min(al, self.mod.getAlignBytes(val_ty)), is_volatile);
                        }
                    },
                }
                return .none;
            },

            // ---- Arithmetic ----
            .add, .add_optimized, .add_wrap, .add_safe => return self.emitBinArith(data.bin_op, inst_ty, .add, tag == .add_optimized),
            .sub, .sub_optimized, .sub_wrap, .sub_safe => return self.emitBinArith(data.bin_op, inst_ty, .sub, tag == .sub_optimized),
            .mul, .mul_optimized, .mul_wrap, .mul_safe => return self.emitBinArith(data.bin_op, inst_ty, .mul, tag == .mul_optimized),
            .div_float, .div_float_optimized => return self.emitBinArith(data.bin_op, inst_ty, .div_float, tag == .div_float_optimized),
            .div_trunc, .div_trunc_optimized, .div_exact, .div_exact_optimized => return self.emitIntDivRem(data.bin_op, inst_ty, .div),
            .rem, .rem_optimized => return self.emitIntDivRem(data.bin_op, inst_ty, .rem),
            .div_floor, .div_floor_optimized => return self.emitDivFloor(data.bin_op, inst_ty),
            .mod, .mod_optimized => return self.emitMod(data.bin_op, inst_ty),
            .add_sat => return self.emitSatArith(data.bin_op, inst_ty, .add),
            .sub_sat => return self.emitSatArith(data.bin_op, inst_ty, .sub),
            .mul_sat => return self.emitSatArith(data.bin_op, inst_ty, .mul),
            .shl_sat => return self.emitShlSat(data.bin_op, inst_ty),

            .add_with_overflow => return self.emitOverflowOp(data.ty_pl, inst_ty, .add),
            .sub_with_overflow => return self.emitOverflowOp(data.ty_pl, inst_ty, .sub),
            .mul_with_overflow => return self.emitOverflowOp(data.ty_pl, inst_ty, .mul),
            .shl_with_overflow => return self.emitShlOverflow(data.ty_pl, inst_ty),

            .min => return self.emitMinMax(data.bin_op, inst_ty, true),
            .max => return self.emitMinMax(data.bin_op, inst_ty, false),
            .neg, .neg_optimized => return self.emitNeg(data.un_op, inst_ty),
            .abs => return self.emitAbs(data.ty_op.operand, inst_ty),
            .mul_add => return self.emitMulAdd(data.pl_op, inst_ty),

            // ---- Bitwise & Shifts & Bitops ----
            .bit_and => return self.emitBitwise(data.bin_op, inst_ty, "and"),
            .bit_or => return self.emitBitwise(data.bin_op, inst_ty, "or"),
            .xor => return self.emitBitwise(data.bin_op, inst_ty, "xor"),
            .not => return self.emitNot(data.ty_op.operand, inst_ty),
            .shl, .shl_exact => return self.emitShift(data.bin_op, inst_ty, .shl),
            .shr, .shr_exact => return self.emitShift(data.bin_op, inst_ty, .shr),
            .clz => return self.emitBitCount(data.ty_op.operand, inst_ty, .clz),
            .ctz => return self.emitBitCount(data.ty_op.operand, inst_ty, .ctz),
            .popcount => return self.emitBitCount(data.ty_op.operand, inst_ty, .popcnt),
            .byte_swap => return self.emitByteSwap(data.ty_op.operand, inst_ty),
            .bit_reverse => return self.emitBitReverse(data.ty_op.operand, inst_ty),

            // ---- Float Math Intrinsics ----
            .sqrt => return self.emitNativeFloatMath1(data.un_op, inst_ty, "fsqrt"),
            .sin => return self.emitFloatMath1(data.un_op, inst_ty, "sinf", "sin"),
            .cos => return self.emitFloatMath1(data.un_op, inst_ty, "cosf", "cos"),
            .tan => return self.emitFloatMath1(data.un_op, inst_ty, "tanf", "tan"),
            .exp => return self.emitFloatMath1(data.un_op, inst_ty, "expf", "exp"),
            .exp2 => return self.emitFloatMath1(data.un_op, inst_ty, "exp2f", "exp2"),
            .log => return self.emitFloatMath1(data.un_op, inst_ty, "logf", "log"),
            .log2 => return self.emitFloatMath1(data.un_op, inst_ty, "log2f", "log2"),
            .log10 => return self.emitFloatMath1(data.un_op, inst_ty, "log10f", "log10"),
            .floor => return self.emitNativeFloatMath1(data.un_op, inst_ty, "floor"),
            .ceil => return self.emitNativeFloatMath1(data.un_op, inst_ty, "ceil"),
            .round => return self.emitNativeFloatMath1(data.un_op, inst_ty, "round"),
            .trunc_float => return self.emitNativeFloatMath1(data.un_op, inst_ty, "ftrunc"),

            // ---- Comparisons, Select & SIMD ----
            .cmp_lt, .cmp_lt_optimized => return self.emitCmp(data.bin_op, .lt),
            .cmp_lte, .cmp_lte_optimized => return self.emitCmp(data.bin_op, .lte),
            .cmp_eq, .cmp_eq_optimized => return self.emitCmp(data.bin_op, .eq),
            .cmp_gte, .cmp_gte_optimized => return self.emitCmp(data.bin_op, .gte),
            .cmp_gt, .cmp_gt_optimized => return self.emitCmp(data.bin_op, .gt),
            .cmp_neq, .cmp_neq_optimized => return self.emitCmp(data.bin_op, .neq),
            .cmp_vector, .cmp_vector_optimized => return self.emitCmpVector(inst, data.ty_pl, inst_ty),
            .select => return self.emitSelect(data.pl_op, inst_ty),
            .shuffle_one => return self.emitShuffleOne(inst, inst_ty),
            .shuffle_two => return self.emitShuffleTwo(inst, inst_ty),
            .reduce, .reduce_optimized => return self.emitReduce(data.reduce, inst_ty),

            // ---- Casts & Conversions ----
            .bit_cast => return self.emitBitCast(data.ty_op.operand, inst_ty),
            .ptr_cast, .addrspace_cast => return self.resolveRef(data.ty_op.operand),
            .ptr_from_int => return self.emitPtrFromInt(data.ty_op.operand),
            .int_from_ptr => return self.emitIntFromPtr(data.ty_op.operand, inst_ty),
            .int_cast, .trunc => return self.emitIntCast(data.ty_op.operand, inst_ty),
            .fptrunc => return self.emitFpConv(data.ty_op.operand, inst_ty, "fptrunc"),
            .fpext => return self.emitFpConv(data.ty_op.operand, inst_ty, "fpext"),
            .int_from_float, .int_from_float_optimized => return self.emitIntFromFloat(data.ty_op.operand, inst_ty),
            .float_from_int => return self.emitFloatFromInt(data.ty_op.operand, inst_ty),
            .error_cast, .error_from_int, .int_from_error => return self.emitIntCast(data.ty_op.operand, inst_ty),

            // ---- Pointer Math & Memory Intrinsics ----
            .ptr_add => return self.emitPtrAddSub(data.ty_pl, false),
            .ptr_sub => return self.emitPtrAddSub(data.ty_pl, true),
            .ptr_elem_ptr => return self.emitPtrElemPtr(data.ty_pl),
            .slice_elem_ptr => return self.emitSliceElemPtr(data.ty_pl),
            .slice_elem_val => return self.emitSliceElemVal(data.bin_op, inst_ty),
            .array_elem_val => return self.emitArrayElemVal(data.bin_op, inst_ty),
            .memcpy => return self.emitMemCopyOrMove(data.bin_op, "memcpy"),
            .memmove => return self.emitMemCopyOrMove(data.bin_op, "memmove"),
            .memset, .memset_safe => return self.emitMemset(data.bin_op),
            .runtime_nav_ptr => {
                const nav_idx = data.ty_nav.nav;
                try self.mod.enqueueNav(nav_idx);
                const sym = try self.mod.getNavSymbol(nav_idx);
                const r = try self.freshReg();
                try self.body.print("    {s} = addr ", .{r});
                try self.body.writeGlobalSym(sym);
                try self.body.writeByte('\n');
                return .{ .reg = r };
            },
            .prefetch => return .none,

            // ---- Structs, Slices, Aggregates, Unions, Optionals, Errors ----
            .struct_field_ptr => {
                const extra = self.air.extraData(Air.StructField, data.ty_pl.payload).data;
                return self.emitStructFieldPtr(extra.struct_operand, extra.field_index, inst_ty);
            },
            .struct_field_ptr_index_0 => return self.emitStructFieldPtr(data.ty_op.operand, 0, inst_ty),
            .struct_field_ptr_index_1 => return self.emitStructFieldPtr(data.ty_op.operand, 1, inst_ty),
            .struct_field_ptr_index_2 => return self.emitStructFieldPtr(data.ty_op.operand, 2, inst_ty),
            .struct_field_ptr_index_3 => return self.emitStructFieldPtr(data.ty_op.operand, 3, inst_ty),
            .agg_field_val => return self.emitAggFieldVal(data.ty_pl, inst_ty),
            .field_parent_ptr => return self.emitFieldParentPtr(data.ty_pl, inst_ty),

            .slice => return self.emitSliceInit(data.ty_pl, inst_ty),
            .slice_ptr => {
                const sl = (try self.resolveRef(data.ty_op.operand)).expectReg();
                return .{ .reg = try self.loadSlicePtr(sl) };
            },
            .slice_len => {
                const sl = (try self.resolveRef(data.ty_op.operand)).expectReg();
                return .{ .reg = try self.loadSliceLen(sl) };
            },
            .ptr_slice_ptr_ptr => return self.resolveRef(data.ty_op.operand),
            .ptr_slice_len_ptr => {
                const p = (try self.resolveRef(data.ty_op.operand)).expectReg();
                return .{ .reg = try self.emitPtrOffset(p, self.mod.ptr_bytes) };
            },

            .aggregate_init => return self.emitAggregateInit(data.ty_pl, inst_ty),
            .splat => return self.emitSplat(data.ty_op.operand, inst_ty),
            .legalize_vec_elem_val => return self.emitVecElemVal(data.bin_op, inst_ty),
            .legalize_vec_store_elem => return self.emitVecStoreElem(data.pl_op),

            .union_init => return self.emitUnionInit(data.ty_pl, inst_ty),
            .get_union_tag => return self.emitGetUnionTag(data.ty_op.operand, inst_ty),
            .set_union_tag => return self.emitSetUnionTag(data.bin_op),
            .union_from_enum => return self.emitUnionFromEnum(data.ty_op.operand, inst_ty),

            .is_null => return self.emitIsNull(data.un_op, false, false),
            .is_non_null => return self.emitIsNull(data.un_op, true, false),
            .is_null_ptr => return self.emitIsNull(data.un_op, false, true),
            .is_non_null_ptr => return self.emitIsNull(data.un_op, true, true),
            .optional_payload => return self.emitOptionalPayload(data.ty_op.operand, inst_ty),
            .optional_payload_ptr => return self.resolveRef(data.ty_op.operand),
            .optional_payload_ptr_set => return self.emitOptionalPayloadPtrSet(data.ty_op.operand),
            .wrap_optional => return self.emitWrapOptional(data.ty_op.operand, inst_ty),

            .is_err => return self.emitIsErr(data.un_op, false, false),
            .is_non_err => return self.emitIsErr(data.un_op, true, false),
            .is_err_ptr => return self.emitIsErr(data.un_op, false, true),
            .is_non_err_ptr => return self.emitIsErr(data.un_op, true, true),
            .unwrap_errunion_payload => return self.emitUnwrapErrUnionPayload(data.ty_op.operand, inst_ty),
            .unwrap_errunion_err => return self.emitUnwrapErrUnionErr(data.ty_op.operand, inst_ty),
            .unwrap_errunion_payload_ptr => return self.emitUnwrapErrUnionPayloadPtr(data.ty_op.operand),
            .unwrap_errunion_err_ptr => return self.emitUnwrapErrUnionErrPtr(data.ty_op.operand),
            .errunion_payload_ptr_set => return self.emitErrUnionPayloadPtrSet(data.ty_op.operand),
            .wrap_errunion_payload => return self.emitWrapErrUnionPayload(data.ty_op.operand, inst_ty),
            .wrap_errunion_err => return self.emitWrapErrUnionErr(data.ty_op.operand, inst_ty),

            .@"try", .try_cold => return self.emitTry(inst, inst_ty),
            .try_ptr, .try_ptr_cold => return self.emitTryPtr(inst, inst_ty),

            .is_named_enum_value => return self.emitIsNamedEnumValue(data.un_op),
            .error_set_has_value => return self.emitErrorSetHasValue(data.ty_op),
            .error_name => return self.emitErrorName(data.un_op),
            .tag_name => return self.emitTagName(data.un_op),
            .cmp_lte_errors_len => {
                const v = (try self.resolveRef(data.un_op)).expectReg();
                const ty = self.air.typeOf(data.un_op, self.ip);
                const sc = self.mod.classifyType(ty).scalar;
                const r = try self.freshReg();
                try self.body.print("    {s} = cmp_le_u.{s} {s}, {d}\n", .{
                    r, sc.name(), v, self.ip.global_error_set.getNamesFromMainThread().len,
                });
                return .{ .reg = r };
            },

            // ---- Control Flow ----
            .block => return self.emitBlock(inst, inst_ty),
            .br => return self.emitBr(data.br),
            .loop => return self.emitLoop(inst),
            .repeat => {
                const hdr = self.loop_targets.get(data.repeat.loop_inst).?;
                try self.body.print("    jmp {s}\n", .{hdr});
                self.terminated = true;
                return .none;
            },
            .cond_br => return self.emitCondBr(inst),
            .switch_br => return self.emitSwitchBr(inst, false),
            .loop_switch_br => return self.emitSwitchBr(inst, true),
            .switch_dispatch => return self.emitSwitchDispatch(data.br),
            .trap, .breakpoint => {
                try self.body.writeAll("    trap\n");
                self.terminated = true;
                return .none;
            },
            .unreach => {
                try self.body.writeAll("    unreachable\n");
                self.terminated = true;
                return .none;
            },

            // ---- Calls ----
            .call, .call_always_tail, .call_never_tail, .call_never_inline => return self.emitCall(inst, inst_ty),
            .legalize_compiler_rt_call => return self.emitCompilerRtCall(inst, inst_ty),

            // ---- Atomics ----
            .atomic_load => return self.emitAtomicLoad(data.atomic_load, inst_ty),
            .atomic_store_unordered => return self.emitAtomicStore(data.bin_op, "relaxed"),
            .atomic_store_monotonic => return self.emitAtomicStore(data.bin_op, "relaxed"),
            .atomic_store_release => return self.emitAtomicStore(data.bin_op, "release"),
            .atomic_store_seq_cst => return self.emitAtomicStore(data.bin_op, "seq_cst"),
            .atomic_rmw => return self.emitAtomicRmw(data.pl_op, inst_ty),
            .cmpxchg_weak => return self.emitCmpxchg(data.ty_pl, inst_ty, true),
            .cmpxchg_strong => return self.emitCmpxchg(data.ty_pl, inst_ty, false),

            // ---- C Varargs ----
            .c_va_start => {
                const slot = try self.emitEntryVaListAlloca();
                try self.body.print("    va_start {s}\n", .{slot});
                if (self.mod.classifyType(inst_ty) == .scalar) {
                    const sc = self.mod.classifyType(inst_ty).scalar;
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                        r, sc.name(), slot, self.mod.getAlignBytes(inst_ty),
                    });
                    return .{ .reg = r };
                }
                return .{ .reg = slot };
            },
            .c_va_arg => return self.emitVaArg(data.ty_op.operand, inst_ty),
            .c_va_copy => {
                const src = (try self.resolveRef(data.ty_op.operand)).expectReg();
                const dst = try self.emitEntryVaListAlloca();
                try self.body.print("    va_copy {s}, {s}\n", .{ dst, src });
                if (self.mod.classifyType(inst_ty) == .scalar) {
                    const sc = self.mod.classifyType(inst_ty).scalar;
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                        r, sc.name(), dst, self.mod.getAlignBytes(inst_ty),
                    });
                    return .{ .reg = r };
                }
                return .{ .reg = dst };
            },
            .c_va_end => {
                const ap = (try self.resolveRef(data.un_op)).expectReg();
                try self.body.print("    va_end {s}\n", .{ap});
                return .none;
            },

            // ---- Debug & Error Trace ----
            .dbg_stmt => {
                self.cur_dbg_line = self.base_line + data.dbg_stmt.line;
                if (self.debug_file_id) |fid| {
                    if (self.dbg_proc_id) |sp| {
                        try self.body.print("    .loc {d}, {d}, {d}, scope {s}\n", .{
                            fid,
                            self.cur_dbg_line,
                            data.dbg_stmt.column + 1,
                            sp,
                        });
                    } else {
                        try self.body.print("    .loc {d}, {d}, {d}\n", .{
                            fid,
                            self.cur_dbg_line,
                            data.dbg_stmt.column + 1,
                        });
                    }
                }
                return .none;
            },
            .dbg_inline_block => {
                const unwrapped = self.air.unwrapDbgBlock(inst);
                return self.emitBlockCommon(inst, unwrapped.body, unwrapped.ty);
            },
            .dbg_var_ptr => {
                if (self.dbg_proc_id) |sp| {
                    if (self.debug_file_id) |fid| {
                        const pl_op = data.pl_op;
                        const op_ty = self.air.typeOf(pl_op.operand, self.ip);
                        const op_rep = self.mod.classifyType(op_ty);
                        if (op_rep == .scalar and op_rep.scalar == .ptr) {
                            const val = try self.resolveRef(pl_op.operand);
                            if (val == .reg) {
                                const name_nts: Air.NullTerminatedString = @fromBackingInt(@intCast(pl_op.payload));
                                const var_name = name_nts.toSlice(self.air.*);
                                const var_ty = op_ty.childType(self.zcu);
                                const vid = try self.mod.registerDbgVar(var_name, var_ty, fid, self.cur_dbg_line, sp, null);
                                try self.body.print("    .dbg_declare {s}, {s}\n", .{ vid, val.reg });
                            }
                        }
                    }
                }
                return .none;
            },
            .dbg_var_val, .dbg_arg_inline => {
                if (self.dbg_proc_id) |sp| {
                    if (self.debug_file_id) |fid| {
                        const pl_op = data.pl_op;
                        const op_ty = self.air.typeOf(pl_op.operand, self.ip);
                        const op_rep = self.mod.classifyType(op_ty);
                        if (op_rep != .none) {
                            const val = try self.resolveRef(pl_op.operand);
                            if (val == .reg) {
                                const name_nts: Air.NullTerminatedString = @fromBackingInt(@intCast(pl_op.payload));
                                const var_name = name_nts.toSlice(self.air.*);
                                const arg_ord: ?u32 = if (pl_op.operand.toIndex()) |oidx| self.arg_ordinals.get(oidx) else null;
                                const vid = try self.mod.registerDbgVar(var_name, op_ty, fid, self.cur_dbg_line, sp, arg_ord);
                                if (op_rep == .aggregate) {
                                    try self.body.print("    .dbg_declare {s}, {s}\n", .{ vid, val.reg });
                                } else {
                                    try self.body.print("    .dbg_value {s}, {s}\n", .{ vid, val.reg });
                                }
                            }
                        }
                    }
                }
                return .none;
            },
            .dbg_empty_stmt,
            .save_err_return_trace_index,
            .set_err_return_trace,
            => return .none,
            .err_return_trace => {
                const r = try self.freshReg();
                try self.body.print("    {s} = const.ptr 0\n", .{r});
                return .{ .reg = r };
            },
            .ret_addr, .frame_addr => {
                const r = try self.freshReg();
                try self.body.print("    {s} = const.{s} 0\n", .{ r, self.mod.ptr_int_ty.name() });
                return .{ .reg = r };
            },

            // Unsupported/target-specific AIR tags:
            .assembly => {
                std.process.fatal("zig-pir: inline assembly is outside PIR v1.0.0 core spec (docs/PIR.md §1.3)", .{});
            },
            else => {
                std.process.fatal("zig-pir: unhandled AIR instruction tag '.{s}'", .{@tagName(tag)});
            },
        }
    }

    // =========================================================================
    // Arithmetic, Bitwise, Comparisons & SIMD
    // =========================================================================

    fn loadVecLane(self: *FuncGen, vec_val: []const u8, vec_ty: Type, lane: u64) ![]const u8 {
        const vec_rep = self.mod.classifyType(vec_ty);
        if (vec_rep == .scalar and vec_rep.scalar.isVec()) {
            const r = try self.freshReg();
            try self.body.print("    {s} = extract.{s} {s}, {d}\n", .{ r, vec_rep.scalar.name(), vec_val, lane });
            return r;
        }
        const elem_ty = vec_ty.childType(self.zcu);
        if (elem_ty.zigTypeTag(self.zcu) == .bool) {
            return self.emitBoolVecLoadConstBit(vec_val, vec_ty.vectorLen(self.zcu), lane);
        }
        const ep = try self.emitPtrOffset(vec_val, elem_ty.abiSize(self.zcu) * lane);
        return (try self.loadValueFromPtr(ep, elem_ty, self.mod.getAlignBytes(elem_ty))).expectReg();
    }

    fn storeAggVecLane(self: *FuncGen, slot: []const u8, vec_ty: Type, lane: u64, elem_reg: []const u8, is_zeroed: bool) !void {
        const elem_ty = vec_ty.childType(self.zcu);
        if (elem_ty.zigTypeTag(self.zcu) == .bool) {
            try self.emitBoolVecStoreConstBit(slot, vec_ty.vectorLen(self.zcu), lane, elem_reg, is_zeroed);
            return;
        }
        const ep = try self.emitPtrOffset(slot, elem_ty.abiSize(self.zcu) * lane);
        try self.storeValueToPtr(ep, .{ .reg = elem_reg }, elem_ty, self.mod.getAlignBytes(elem_ty));
    }

    const VecBuilder = struct {
        dst_ty: Type,
        vec_sc: ?ScalarTy,
        acc_or_slot: []const u8,
        is_bool: bool,

        fn init(fg: *FuncGen, dst_ty: Type) !VecBuilder {
            const rep = fg.mod.classifyType(dst_ty);
            if (rep == .scalar and rep.scalar.isVec()) {
                return .{ .dst_ty = dst_ty, .vec_sc = rep.scalar, .acc_or_slot = "", .is_bool = false };
            }
            const elem_ty = dst_ty.childType(fg.zcu);
            const is_bool = elem_ty.zigTypeTag(fg.zcu) == .bool;
            const slot = try fg.emitEntryAlloca(dst_ty.abiSize(fg.zcu), fg.mod.getAlignBytes(dst_ty));
            if (is_bool) try fg.emitZeroMem(slot, dst_ty.abiSize(fg.zcu), fg.mod.getAlignBytes(dst_ty));
            return .{ .dst_ty = dst_ty, .vec_sc = null, .acc_or_slot = slot, .is_bool = is_bool };
        }

        fn setLane(self: *VecBuilder, fg: *FuncGen, lane: u64, elem_reg: []const u8) !void {
            if (self.vec_sc) |sc| {
                const next = try fg.freshReg();
                if (lane == 0) {
                    try fg.body.print("    {s} = splat.{s} {s}\n", .{ next, sc.name(), elem_reg });
                } else {
                    try fg.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ next, sc.name(), self.acc_or_slot, elem_reg, lane });
                }
                self.acc_or_slot = next;
            } else {
                try fg.storeAggVecLane(self.acc_or_slot, self.dst_ty, lane, elem_reg, self.is_bool);
            }
        }

        fn finish(self: *const VecBuilder) Val {
            return .{ .reg = self.acc_or_slot };
        }
    };

    const ArithKind = enum { add, sub, mul, div_float };

    fn emitBinArithReg(self: *FuncGen, lhs: []const u8, rhs: []const u8, ty: Type, sc: ScalarTy, kind: ArithKind, optimized: bool) ![]const u8 {
        const r = try self.freshReg();
        if (sc.isFloat()) {
            const op = switch (kind) {
                .add => "fadd",
                .sub => "fsub",
                .mul => "fmul",
                .div_float => "fdiv",
            };
            if (optimized) {
                try self.body.print("    {s} = {s}.{s} {s}, {s} [fast]\n", .{ r, op, sc.name(), lhs, rhs });
            } else {
                try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
            }
            return r;
        }
        const op = switch (kind) {
            .add => "add",
            .sub => "sub",
            .mul => "mul",
            .div_float => unreachable,
        };
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
        return try self.normalizeInt(r, ty);
    }

    fn emitBinArith(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type, kind: ArithKind, optimized: bool) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        if (rep == .scalar) {
            return .{ .reg = try self.emitBinArithReg(lhs, rhs, ty, rep.scalar, kind, optimized) };
        }
        // Fallback for non-legal PIR vector widths (e.g. @Vector(3, f32), @Vector(4, f16), non-pow2 int vectors).
        self.requireVector(ty, "bin_arith");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "bin_arith");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const l = try self.loadVecLane(lhs, ty, lane);
            const r = try self.loadVecLane(rhs, ty, lane);
            const res = try self.emitBinArithReg(l, r, elem_ty, elem_sc, kind, optimized);
            try self.storeAggVecLane(slot, ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    fn emitIntDivRem(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type, kind: enum { div, rem }) !Val {
        const sc = self.expectScalar(ty, "div_rem");
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        const r = try self.freshReg();
        if (sc.isFloat()) {
            if (kind == .div) {
                const q = try self.freshReg();
                try self.body.print("    {s} = fdiv.{s} {s}, {s}\n", .{ q, sc.name(), lhs, rhs });
                try self.body.print("    {s} = ftrunc.{s} {s}\n", .{ r, sc.name(), q });
                return .{ .reg = r };
            } else {
                return self.callFloatMath2Reg(lhs, rhs, sc, "fmodf", "fmod");
            }
        }
        const signed = self.mod.isSignedInt(ty);
        const op = switch (kind) {
            .div => if (signed) "div_s" else "div_u",
            .rem => if (signed) "rem_s" else "rem_u",
        };
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
        return .{ .reg = try self.normalizeInt(r, ty) };
    }

    fn emitDivFloorScalar(self: *FuncGen, lhs: []const u8, rhs: []const u8, ty: Type, sc: ScalarTy) ![]const u8 {
        if (sc.isFloat()) {
            const q = try self.freshReg();
            const r = try self.freshReg();
            try self.body.print("    {s} = fdiv.{s} {s}, {s}\n", .{ q, sc.name(), lhs, rhs });
            try self.body.print("    {s} = floor.{s} {s}\n", .{ r, sc.name(), q });
            return r;
        }
        if (!self.mod.isSignedInt(ty)) {
            const r = try self.freshReg();
            try self.body.print("    {s} = div_u.{s} {s}, {s}\n", .{ r, sc.name(), lhs, rhs });
            return try self.normalizeInt(r, ty);
        }
        // Signed floor division: q = lhs / rhs; r = lhs % rhs; if (r != 0 && (lhs ^ rhs) < 0) q - 1 else q
        const q = try self.freshReg();
        const rem = try self.freshReg();
        const rem_nz = try self.freshReg();
        const x = try self.freshReg();
        const neg_sign = try self.freshReg();
        const adj = try self.freshReg();
        const q_minus = try self.freshReg();
        const res = try self.freshReg();
        try self.body.print("    {s} = div_s.{s} {s}, {s}\n", .{ q, sc.name(), lhs, rhs });
        try self.body.print("    {s} = rem_s.{s} {s}, {s}\n", .{ rem, sc.name(), lhs, rhs });
        try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ rem_nz, sc.name(), rem });
        try self.body.print("    {s} = xor.{s} {s}, {s}\n", .{ x, sc.name(), lhs, rhs });
        try self.body.print("    {s} = cmp_lt_s.{s} {s}, 0\n", .{ neg_sign, sc.name(), x });
        try self.body.print("    {s} = and.i8 {s}, {s}\n", .{ adj, rem_nz, neg_sign });
        try self.body.print("    {s} = sub.{s} {s}, 1\n", .{ q_minus, sc.name(), q });
        try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ res, sc.name(), adj, q_minus, q });
        return try self.normalizeInt(res, ty);
    }

    fn emitDivFloor(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        if (ty.zigTypeTag(self.zcu) == .vector) {
            const len = ty.vectorLen(self.zcu);
            const elem_ty = ty.childType(self.zcu);
            const elem_sc = self.expectScalar(elem_ty, "div_floor");
            var vb = try VecBuilder.init(self, ty);
            for (0..len) |lane| {
                const l = try self.loadVecLane(lhs, ty, lane);
                const r = try self.loadVecLane(rhs, ty, lane);
                const res = try self.emitDivFloorScalar(l, r, elem_ty, elem_sc);
                try vb.setLane(self, lane, res);
            }
            return vb.finish();
        }
        const sc = self.expectScalar(ty, "div_floor");
        return .{ .reg = try self.emitDivFloorScalar(lhs, rhs, ty, sc) };
    }

    fn emitModScalar(self: *FuncGen, lhs: []const u8, rhs: []const u8, ty: Type, sc: ScalarTy) ![]const u8 {
        if (sc.isFloat()) {
            // mod(a, b) = rem(a, b); if (rem < 0) (if (rem + b >= b) 0.0 else rem + b) else rem
            // Matching upstream Zig 0.17.1 so tiny negative `a` wraps to 0.0 instead of `b`.
            const rval = (try self.callFloatMath2Reg(lhs, rhs, sc, "fmodf", "fmod")).expectReg();
            const is_neg = try self.freshReg();
            const sum = try self.freshReg();
            const wrapped = try self.freshReg();
            const adj = try self.freshReg();
            const res = try self.freshReg();
            try self.body.print("    {s} = fcmp_olt.{s} {s}, 0.0\n", .{ is_neg, sc.name(), rval });
            try self.body.print("    {s} = fadd.{s} {s}, {s}\n", .{ sum, sc.name(), rval, rhs });
            try self.body.print("    {s} = fcmp_oge.{s} {s}, {s}\n", .{ wrapped, sc.name(), sum, rhs });
            try self.body.print("    {s} = select.{s} {s}, 0.0, {s}\n", .{ adj, sc.name(), wrapped, sum });
            try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ res, sc.name(), is_neg, adj, rval });
            return res;
        }
        if (!self.mod.isSignedInt(ty)) {
            const r = try self.freshReg();
            try self.body.print("    {s} = rem_u.{s} {s}, {s}\n", .{ r, sc.name(), lhs, rhs });
            return try self.normalizeInt(r, ty);
        }
        // Signed Euclidean mod (rhs > 0): rem = lhs % rhs; if (rem < 0) rem + rhs else rem
        const rem = try self.freshReg();
        const is_neg = try self.freshReg();
        const sum = try self.freshReg();
        const res = try self.freshReg();
        try self.body.print("    {s} = rem_s.{s} {s}, {s}\n", .{ rem, sc.name(), lhs, rhs });
        try self.body.print("    {s} = cmp_lt_s.{s} {s}, 0\n", .{ is_neg, sc.name(), rem });
        try self.body.print("    {s} = add.{s} {s}, {s}\n", .{ sum, sc.name(), rem, rhs });
        try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ res, sc.name(), is_neg, sum, rem });
        return try self.normalizeInt(res, ty);
    }

    fn emitMod(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        if (ty.zigTypeTag(self.zcu) == .vector) {
            const len = ty.vectorLen(self.zcu);
            const elem_ty = ty.childType(self.zcu);
            const elem_sc = self.expectScalar(elem_ty, "mod");
            var vb = try VecBuilder.init(self, ty);
            for (0..len) |lane| {
                const l = try self.loadVecLane(lhs, ty, lane);
                const r = try self.loadVecLane(rhs, ty, lane);
                const res = try self.emitModScalar(l, r, elem_ty, elem_sc);
                try vb.setLane(self, lane, res);
            }
            return vb.finish();
        }
        const sc = self.expectScalar(ty, "mod");
        return .{ .reg = try self.emitModScalar(lhs, rhs, ty, sc) };
    }

    const SatKind = enum { add, sub, mul };

    fn emitSatArithScalar(self: *FuncGen, lhs: []const u8, rhs: []const u8, ty: Type, kind: SatKind) ![]const u8 {
        const sc = self.expectScalar(ty, "sat_arith");
        const bits = self.mod.intBitWidth(ty);
        const signed = self.mod.isSignedInt(ty);
        const container_bits = sc.bitWidth(self.mod.ptr_bits);

        // PIR v1.0.0 native saturating add/sub for power-of-two integers.
        if (bits == container_bits and (kind == .add or kind == .sub)) {
            const r = try self.freshReg();
            const op = switch (kind) {
                .add => if (signed) "add_sat_s" else "add_sat_u",
                .sub => if (signed) "sub_sat_s" else "sub_sat_u",
                .mul => unreachable,
            };
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
            return r;
        }

        const min_val: u128 = if (signed) (@as(u128, 1) << @intCast(bits - 1)) else 0;
        const max_val: u128 = if (signed)
            ((@as(u128, 1) << @intCast(bits - 1)) - 1)
        else if (bits >= 128)
            std.math.maxInt(u128)
        else
            ((@as(u128, 1) << @intCast(bits)) - 1);

        if (bits == container_bits) {
            // Power-of-two mul_sat via mul_ovf_{s|u} + clamp.
            const val_r = try self.freshReg();
            const ovf_r = try self.freshReg();
            const op = if (signed) "mul_ovf_s" else "mul_ovf_u";
            try self.body.print("    {s}, {s} = {s}.{s} {s}, {s}\n", .{ val_r, ovf_r, op, sc.name(), lhs, rhs });
            const sat_r = try self.freshReg();
            if (!signed) {
                const c = try self.freshReg();
                try self.body.print("    {s} = const.{s} ", .{ c, sc.name() });
                try self.body.writeU128Lit(max_val);
                try self.body.writeByte('\n');
                try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ sat_r, sc.name(), ovf_r, c, val_r });
                return sat_r;
            }
            const cmin = try self.freshReg();
            const cmax = try self.freshReg();
            try self.body.print("    {s} = const.{s} ", .{ cmin, sc.name() });
            try self.body.writeU128Lit(min_val);
            try self.body.writeByte('\n');
            try self.body.print("    {s} = const.{s} ", .{ cmax, sc.name() });
            try self.body.writeU128Lit(max_val);
            try self.body.writeByte('\n');

            const x = try self.freshReg();
            const is_neg_ovf = try self.freshReg();
            try self.body.print("    {s} = xor.{s} {s}, {s}\n", .{ x, sc.name(), lhs, rhs });
            try self.body.print("    {s} = cmp_lt_s.{s} {s}, 0\n", .{ is_neg_ovf, sc.name(), x });
            const clamped = try self.freshReg();
            try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ clamped, sc.name(), is_neg_ovf, cmin, cmax });
            try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ sat_r, sc.name(), ovf_r, clamped, val_r });
            return sat_r;
        }

        // Non-power-of-two unsigned sub_sat: check underflow directly before subtracting
        // (unsigned subtraction in container sc would wrap to a huge positive value).
        if (!signed and kind == .sub) {
            const underflow = try self.freshReg();
            const diff = try self.freshReg();
            const res = try self.freshReg();
            try self.body.print("    {s} = cmp_lt_u.{s} {s}, {s}\n", .{ underflow, sc.name(), lhs, rhs });
            try self.body.print("    {s} = sub.{s} {s}, {s}\n", .{ diff, sc.name(), lhs, rhs });
            try self.body.print("    {s} = select.{s} {s}, 0, {s}\n", .{ res, sc.name(), underflow, diff });
            return res;
        }

        // Non-power-of-two 65..127-bit mul_sat (container_bits == 128):
        // Cannot widen beyond i128, so use mul_ovf_{s|u}.i128 + range clamp.
        if (container_bits == 128 and kind == .mul) {
            const raw = try self.freshReg();
            const ovf128 = try self.freshReg();
            const ovf_op = if (signed) "mul_ovf_s" else "mul_ovf_u";
            try self.body.print("    {s}, {s} = {s}.i128 {s}, {s}\n", .{ raw, ovf128, ovf_op, lhs, rhs });
            const cmax = try self.freshReg();
            try self.body.print("    {s} = const.i128 ", .{cmax});
            try self.body.writeU128Lit(max_val);
            try self.body.writeByte('\n');
            if (!signed) {
                const too_hi = try self.freshReg();
                const any_ovf = try self.freshReg();
                const res = try self.freshReg();
                try self.body.print("    {s} = cmp_gt_u.i128 {s}, {s}\n", .{ too_hi, raw, cmax });
                try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ any_ovf, ovf128, too_hi });
                try self.body.print("    {s} = select.i128 {s}, {s}, {s}\n", .{ res, any_ovf, cmax, raw });
                return res;
            }
            const wide_min: u128 = @as(u128, std.math.maxInt(u128)) << @intCast(bits - 1);
            const cmin = try self.freshReg();
            try self.body.print("    {s} = const.i128 ", .{cmin});
            try self.body.writeU128Lit(wide_min);
            try self.body.writeByte('\n');
            const too_lo = try self.freshReg();
            const too_hi = try self.freshReg();
            const cl1 = try self.freshReg();
            const cl2 = try self.freshReg();
            try self.body.print("    {s} = cmp_lt_s.i128 {s}, {s}\n", .{ too_lo, raw, cmin });
            try self.body.print("    {s} = select.i128 {s}, {s}, {s}\n", .{ cl1, too_lo, cmin, raw });
            try self.body.print("    {s} = cmp_gt_s.i128 {s}, {s}\n", .{ too_hi, cl1, cmax });
            try self.body.print("    {s} = select.i128 {s}, {s}, {s}\n", .{ cl2, too_hi, cmax, cl1 });
            const x = try self.freshReg();
            const is_neg = try self.freshReg();
            const ovf_sat = try self.freshReg();
            const res = try self.freshReg();
            try self.body.print("    {s} = xor.i128 {s}, {s}\n", .{ x, lhs, rhs });
            try self.body.print("    {s} = cmp_lt_s.i128 {s}, 0\n", .{ is_neg, x });
            try self.body.print("    {s} = select.i128 {s}, {s}, {s}\n", .{ ovf_sat, is_neg, cmin, cmax });
            try self.body.print("    {s} = select.i128 {s}, {s}, {s}\n", .{ res, ovf128, ovf_sat, cl2 });
            return res;
        }

        // Non-power-of-two width (bits < container_bits): compute in wider container and clamp!
        const wide_sc: ScalarTy = if (container_bits < 128 and kind == .mul) ScalarTy.intForBits(@as(u64, bits) * 2) else sc;
        const wl = try self.coerceIntScalar(lhs, sc, wide_sc, signed);
        const wr = try self.coerceIntScalar(rhs, sc, wide_sc, signed);
        const raw = try self.freshReg();
        const op = switch (kind) {
            .add => "add",
            .sub => "sub",
            .mul => "mul",
        };
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ raw, op, wide_sc.name(), wl, wr });
        const cmin = try self.freshReg();
        const cmax = try self.freshReg();
        const wide_bits = wide_sc.bitWidth(self.mod.ptr_bits);
        const wide_mask: u128 = if (wide_bits >= 128) std.math.maxInt(u128) else ((@as(u128, 1) << @intCast(wide_bits)) - 1);
        const wide_min: u128 = if (signed) (@as(u128, std.math.maxInt(u128)) << @intCast(bits - 1)) & wide_mask else 0;
        try self.body.print("    {s} = const.{s} ", .{ cmin, wide_sc.name() });
        try self.body.writeU128Lit(wide_min);
        try self.body.writeByte('\n');
        try self.body.print("    {s} = const.{s} ", .{ cmax, wide_sc.name() });
        try self.body.writeU128Lit(max_val);
        try self.body.writeByte('\n');

        const cmp_lt = if (signed) "cmp_lt_s" else "cmp_lt_u";
        const cmp_gt = if (signed) "cmp_gt_s" else "cmp_gt_u";
        const too_lo = try self.freshReg();
        const too_hi = try self.freshReg();
        const cl1 = try self.freshReg();
        const cl2 = try self.freshReg();
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ too_lo, cmp_lt, wide_sc.name(), raw, cmin });
        try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ cl1, wide_sc.name(), too_lo, cmin, raw });
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ too_hi, cmp_gt, wide_sc.name(), cl1, cmax });
        try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ cl2, wide_sc.name(), too_hi, cmax, cl1 });
        const narrow = try self.coerceIntScalar(cl2, wide_sc, sc, signed);
        return try self.normalizeInt(narrow, ty);
    }

    fn emitSatArith(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type, kind: SatKind) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        if (rep == .scalar) {
            const sc = rep.scalar;
            if (!sc.isVec()) {
                return .{ .reg = try self.emitSatArithScalar(lhs, rhs, ty, kind) };
            }
            if (kind == .add or kind == .sub) {
                const signed = self.mod.isSignedInt(ty);
                const r = try self.freshReg();
                const op = switch (kind) {
                    .add => if (signed) "add_sat_s" else "add_sat_u",
                    .sub => if (signed) "sub_sat_s" else "sub_sat_u",
                    .mul => unreachable,
                };
                try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
                return .{ .reg = r };
            }
        }
        self.requireVector(ty, "sat_arith");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        var vb = try VecBuilder.init(self, ty);
        for (0..len) |lane| {
            const l = try self.loadVecLane(lhs, ty, lane);
            const r = try self.loadVecLane(rhs, ty, lane);
            const res = try self.emitSatArithScalar(l, r, elem_ty, kind);
            try vb.setLane(self, lane, res);
        }
        return vb.finish();
    }

    fn emitShlSatScalar(self: *FuncGen, lhs: []const u8, rhs_raw: []const u8, ty: Type, rhs_ty: Type) ![]const u8 {
        const sc = self.expectScalar(ty, "shl_sat");
        const bits = self.mod.intBitWidth(ty);
        const signed = self.mod.isSignedInt(ty);
        const rhs_sc = self.expectScalar(rhs_ty, "shl_sat");

        // Compare rhs_raw >= bits in a type at least as wide as rhs_sc (and >= i16 so bits <= 128 fits)
        // BEFORE coercing/truncating rhs to sc, so wide shift counts (e.g. u8 <<| u32) do not wrap!
        const rhs_w = rhs_sc.bitWidth(self.mod.ptr_bits);
        const lhs_w = sc.bitWidth(self.mod.ptr_bits);
        const cmp_sc: ScalarTy = ScalarTy.intForBits(@max(@max(rhs_w, lhs_w), 16));
        const rhs_cmp = try self.coerceIntScalar(rhs_raw, rhs_sc, cmp_sc, false);
        const ge_w = try self.freshReg();
        try self.body.print("    {s} = cmp_ge_u.{s} {s}, {d}\n", .{ ge_w, cmp_sc.name(), rhs_cmp, bits });

        const rhs_coerced = try self.coerceIntScalar(rhs_raw, rhs_sc, sc, false);
        const safe_rhs = try self.freshReg();
        try self.body.print("    {s} = select.{s} {s}, 0, {s}\n", .{ safe_rhs, sc.name(), ge_w, rhs_coerced });

        const shifted_raw = try self.freshReg();
        try self.body.print("    {s} = shl.{s} {s}, {s}\n", .{ shifted_raw, sc.name(), lhs, safe_rhs });
        const shifted = try self.normalizeInt(shifted_raw, ty);
        const back = try self.freshReg();
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ back, if (signed) "sar" else "shr", sc.name(), shifted, safe_rhs });
        const diff = try self.freshReg();
        try self.body.print("    {s} = cmp_ne.{s} {s}, {s}\n", .{ diff, sc.name(), back, lhs });
        const nz = try self.freshReg();
        try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ nz, sc.name(), lhs });
        const ovf1 = try self.freshReg();
        const ovf = try self.freshReg();
        try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ ovf1, ge_w, diff });
        try self.body.print("    {s} = and.i8 {s}, {s}\n", .{ ovf, ovf1, nz });

        const max_val: u128 = if (signed)
            ((@as(u128, 1) << @intCast(bits - 1)) - 1)
        else if (bits >= 128)
            std.math.maxInt(u128)
        else
            ((@as(u128, 1) << @intCast(bits)) - 1);
        const cmax = try self.freshReg();
        try self.body.print("    {s} = const.{s} ", .{ cmax, sc.name() });
        try self.body.writeU128Lit(max_val);
        try self.body.writeByte('\n');

        const sat_val = if (signed) blk: {
            const min_val: u128 = (@as(u128, 1) << @intCast(bits - 1));
            const cmin_raw = try self.freshReg();
            try self.body.print("    {s} = const.{s} ", .{ cmin_raw, sc.name() });
            try self.body.writeU128Lit(min_val);
            try self.body.writeByte('\n');
            const cmin = try self.normalizeInt(cmin_raw, ty);
            const is_neg = try self.freshReg();
            const sv = try self.freshReg();
            try self.body.print("    {s} = cmp_lt_s.{s} {s}, 0\n", .{ is_neg, sc.name(), lhs });
            try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ sv, sc.name(), is_neg, cmin, cmax });
            break :blk sv;
        } else cmax;

        const res = try self.freshReg();
        try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ res, sc.name(), ovf, sat_val, shifted });
        return res;
    }

    fn emitShlSat(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs_ty = self.air.typeOf(bin.rhs, self.ip);
        const rhs_raw = (try self.resolveRef(bin.rhs)).expectReg();
        if (ty.zigTypeTag(self.zcu) == .vector) {
            const len = ty.vectorLen(self.zcu);
            const elem_ty = ty.childType(self.zcu);
            const rhs_is_vec = rhs_ty.zigTypeTag(self.zcu) == .vector;
            const rhs_elem_ty = if (rhs_is_vec) rhs_ty.childType(self.zcu) else rhs_ty;
            var vb = try VecBuilder.init(self, ty);
            for (0..len) |lane| {
                const l = try self.loadVecLane(lhs, ty, lane);
                const r = if (rhs_is_vec) try self.loadVecLane(rhs_raw, rhs_ty, lane) else rhs_raw;
                const res = try self.emitShlSatScalar(l, r, elem_ty, rhs_elem_ty);
                try vb.setLane(self, lane, res);
            }
            return vb.finish();
        }
        return .{ .reg = try self.emitShlSatScalar(lhs, rhs_raw, ty, rhs_ty) };
    }

    fn emitOverflowOp(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), tuple_ty: Type, kind: enum { add, sub, mul }) !Val {
        const bin = self.air.extraData(Air.Bin, ty_pl.payload).data;
        const op_ty = self.air.typeOf(bin.lhs, self.ip);
        const sc = self.expectScalar(op_ty, "overflow_arith");
        const bits = self.mod.intBitWidth(op_ty);
        const signed = self.mod.isSignedInt(op_ty);
        const container_bits = sc.bitWidth(self.mod.ptr_bits);
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();

        var val_r: []const u8 = undefined;
        var ovf_r: []const u8 = undefined;

        if (bits == container_bits) {
            val_r = try self.freshReg();
            ovf_r = try self.freshReg();
            const op = switch (kind) {
                .add => if (signed) "add_ovf_s" else "add_ovf_u",
                .sub => if (signed) "sub_ovf_s" else "sub_ovf_u",
                .mul => if (signed) "mul_ovf_s" else "mul_ovf_u",
            };
            try self.body.print("    {s}, {s} = {s}.{s} {s}, {s}\n", .{ val_r, ovf_r, op, sc.name(), lhs, rhs });
        } else if (container_bits == 128 and kind == .mul) {
            // 65..127-bit mul_with_overflow: use mul_ovf_{s|u}.i128 + range check against normalized width.
            const full = try self.freshReg();
            const ovf128 = try self.freshReg();
            const ovf_op = if (signed) "mul_ovf_s" else "mul_ovf_u";
            try self.body.print("    {s}, {s} = {s}.i128 {s}, {s}\n", .{ full, ovf128, ovf_op, lhs, rhs });
            val_r = try self.normalizeInt(full, op_ty);
            const out_of_range = try self.freshReg();
            ovf_r = try self.freshReg();
            try self.body.print("    {s} = cmp_ne.i128 {s}, {s}\n", .{ out_of_range, full, val_r });
            try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ ovf_r, ovf128, out_of_range });
        } else {
            // Compute in wider width if mul, else container width; compare full result vs normalized.
            const wide_sc: ScalarTy = if (container_bits < 128 and kind == .mul) ScalarTy.intForBits(@as(u64, bits) * 2) else sc;
            const wl = try self.coerceIntScalar(lhs, sc, wide_sc, signed);
            const wr = try self.coerceIntScalar(rhs, sc, wide_sc, signed);
            const full = try self.freshReg();
            const op = switch (kind) {
                .add => "add",
                .sub => "sub",
                .mul => "mul",
            };
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ full, op, wide_sc.name(), wl, wr });
            const trunc_r = try self.coerceIntScalar(full, wide_sc, sc, signed);
            val_r = try self.normalizeInt(trunc_r, op_ty);
            const back_wide = try self.coerceIntScalar(val_r, sc, wide_sc, signed);
            ovf_r = try self.freshReg();
            try self.body.print("    {s} = cmp_ne.{s} {s}, {s}\n", .{ ovf_r, wide_sc.name(), full, back_wide });
        }

        // Pack into result tuple `{ T, u1 }` in memory.
        const slot = try self.emitEntryAlloca(tuple_ty.abiSize(self.zcu), self.mod.getAlignBytes(tuple_ty));
        const off0 = tuple_ty.structFieldOffset(0, self.zcu);
        const off1 = tuple_ty.structFieldOffset(1, self.zcu);
        const p0 = try self.emitPtrOffset(slot, off0);
        const p1 = try self.emitPtrOffset(slot, off1);
        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ sc.name(), val_r, p0, self.mod.getAlignBytes(op_ty) });
        try self.body.print("    store.i8 {s}, {s}, align 1\n", .{ ovf_r, p1 });
        return .{ .reg = slot };
    }

    fn emitShlOverflow(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), tuple_ty: Type) !Val {
        const bin = self.air.extraData(Air.Bin, ty_pl.payload).data;
        const op_ty = self.air.typeOf(bin.lhs, self.ip);
        const rhs_ty = self.air.typeOf(bin.rhs, self.ip);
        const sc = self.expectScalar(op_ty, "shl_overflow");
        const bits = self.mod.intBitWidth(op_ty);
        const signed = self.mod.isSignedInt(op_ty);
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const rhs = try self.coerceIntWidth(rhs_raw, rhs_ty, sc);

        const shifted_raw = try self.freshReg();
        try self.body.print("    {s} = shl.{s} {s}, {s}\n", .{ shifted_raw, sc.name(), lhs, rhs });
        const shifted = try self.normalizeInt(shifted_raw, op_ty);
        const back = try self.freshReg();
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ back, if (signed) "sar" else "shr", sc.name(), shifted, rhs });
        const ovf = try self.freshReg();
        try self.body.print("    {s} = cmp_ne.{s} {s}, {s}\n", .{ ovf, sc.name(), back, lhs });
        const ge_w = try self.freshReg();
        try self.body.print("    {s} = cmp_ge_u.{s} {s}, {d}\n", .{ ge_w, sc.name(), rhs, bits });
        const nz = try self.freshReg();
        try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ nz, sc.name(), lhs });
        const ovf_hi = try self.freshReg();
        const ovf_final = try self.freshReg();
        try self.body.print("    {s} = and.i8 {s}, {s}\n", .{ ovf_hi, ge_w, nz });
        try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ ovf_final, ovf, ovf_hi });

        const slot = try self.emitEntryAlloca(tuple_ty.abiSize(self.zcu), self.mod.getAlignBytes(tuple_ty));
        const off0 = tuple_ty.structFieldOffset(0, self.zcu);
        const off1 = tuple_ty.structFieldOffset(1, self.zcu);
        const p0 = try self.emitPtrOffset(slot, off0);
        const p1 = try self.emitPtrOffset(slot, off1);
        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ sc.name(), shifted, p0, self.mod.getAlignBytes(op_ty) });
        try self.body.print("    store.i8 {s}, {s}, align 1\n", .{ ovf_final, p1 });
        return .{ .reg = slot };
    }

    fn emitMinMaxReg(self: *FuncGen, lhs: []const u8, rhs: []const u8, ty: Type, sc: ScalarTy, is_min: bool) ![]const u8 {
        const r = try self.freshReg();
        if (sc.isFloat()) {
            const op = if (is_min) "fmin" else "fmax";
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
            return r;
        }
        const signed = self.mod.isSignedInt(ty);
        const op = if (is_min)
            (if (signed) "min_s" else "min_u")
        else
            (if (signed) "max_s" else "max_u");
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
        return r;
    }

    fn emitMinMax(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type, is_min: bool) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        if (rep == .scalar) {
            return .{ .reg = try self.emitMinMaxReg(lhs, rhs, ty, rep.scalar, is_min) };
        }
        self.requireVector(ty, "min_max");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "min_max");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const l = try self.loadVecLane(lhs, ty, lane);
            const r = try self.loadVecLane(rhs, ty, lane);
            const res = try self.emitMinMaxReg(l, r, elem_ty, elem_sc, is_min);
            try self.storeAggVecLane(slot, ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    fn emitNegReg(self: *FuncGen, v: []const u8, ty: Type, sc: ScalarTy) ![]const u8 {
        const r = try self.freshReg();
        if (sc.isFloat()) {
            try self.body.print("    {s} = fneg.{s} {s}\n", .{ r, sc.name(), v });
            return r;
        }
        try self.body.print("    {s} = neg.{s} {s}\n", .{ r, sc.name(), v });
        return try self.normalizeInt(r, ty);
    }

    fn emitNeg(self: *FuncGen, operand: Air.Inst.Ref, ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const v = (try self.resolveRef(operand)).expectReg();
        if (rep == .scalar) {
            return .{ .reg = try self.emitNegReg(v, ty, rep.scalar) };
        }
        self.requireVector(ty, "neg");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "neg");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const lv = try self.loadVecLane(v, ty, lane);
            const res = try self.emitNegReg(lv, elem_ty, elem_sc);
            try self.storeAggVecLane(slot, ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    fn emitAbsReg(self: *FuncGen, v: []const u8, src_sc: ScalarTy, dst_ty: Type, dst_sc: ScalarTy) ![]const u8 {
        if (src_sc.isFloat()) {
            const r = try self.freshReg();
            try self.body.print("    {s} = fabs.{s} {s}\n", .{ r, src_sc.name(), v });
            return r;
        }
        const r = try self.freshReg();
        try self.body.print("    {s} = abs.{s} {s}\n", .{ r, src_sc.name(), v });
        if (src_sc.isVec()) return r;
        const coerced = try self.coerceIntScalar(r, src_sc, dst_sc, false);
        return try self.normalizeInt(coerced, dst_ty);
    }

    fn emitAbs(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type) !Val {
        const src_ty = self.air.typeOf(operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const v = (try self.resolveRef(operand)).expectReg();
        if (src_rep == .scalar and dst_rep == .scalar) {
            return .{ .reg = try self.emitAbsReg(v, src_rep.scalar, dst_ty, dst_rep.scalar) };
        }
        self.requireVector(dst_ty, "abs");
        const len = dst_ty.vectorLen(self.zcu);
        const src_elem_ty = src_ty.childType(self.zcu);
        const dst_elem_ty = dst_ty.childType(self.zcu);
        const src_elem_sc = self.expectScalar(src_elem_ty, "abs");
        const dst_elem_sc = self.expectScalar(dst_elem_ty, "abs");
        const slot = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        for (0..len) |lane| {
            const lv = try self.loadVecLane(v, src_ty, lane);
            const res = try self.emitAbsReg(lv, src_elem_sc, dst_elem_ty, dst_elem_sc);
            try self.storeAggVecLane(slot, dst_ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    fn emitMulAdd(self: *FuncGen, pl_op: @FieldType(Air.Inst.Data, "pl_op"), ty: Type) !Val {
        const bin = self.air.extraData(Air.Bin, pl_op.payload).data;
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const a = (try self.resolveRef(bin.lhs)).expectReg();
        const b = (try self.resolveRef(bin.rhs)).expectReg();
        const c = (try self.resolveRef(pl_op.operand)).expectReg();
        if (rep == .scalar) {
            const sc = rep.scalar;
            const r = try self.freshReg();
            try self.body.print("    {s} = fma.{s} {s}, {s}, {s}\n", .{ r, sc.name(), a, b, c });
            return .{ .reg = r };
        }
        self.requireVector(ty, "mul_add");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "mul_add");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const la = try self.loadVecLane(a, ty, lane);
            const lb = try self.loadVecLane(b, ty, lane);
            const lc = try self.loadVecLane(c, ty, lane);
            const r = try self.freshReg();
            try self.body.print("    {s} = fma.{s} {s}, {s}, {s}\n", .{ r, elem_sc.name(), la, lb, lc });
            try self.storeAggVecLane(slot, ty, lane, r, false);
        }
        return .{ .reg = slot };
    }

    fn emitBitwise(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type, op: []const u8) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        if (rep == .scalar) {
            const sc = rep.scalar;
            const r = try self.freshReg();
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
            return .{ .reg = try self.normalizeInt(r, ty) };
        }
        self.requireVector(ty, "bitwise");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "bitwise");
        const is_bool = elem_ty.zigTypeTag(self.zcu) == .bool;
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        if (is_bool) try self.emitZeroMem(slot, ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const l = try self.loadVecLane(lhs, ty, lane);
            const r_in = try self.loadVecLane(rhs, ty, lane);
            const r = try self.freshReg();
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, elem_sc.name(), l, r_in });
            const norm = if (is_bool) r else try self.normalizeInt(r, elem_ty);
            try self.storeAggVecLane(slot, ty, lane, norm, is_bool);
        }
        return .{ .reg = slot };
    }

    fn emitNotReg(self: *FuncGen, v: []const u8, ty: Type, sc: ScalarTy) ![]const u8 {
        const r = try self.freshReg();
        if (ty.zigTypeTag(self.zcu) == .bool) {
            try self.body.print("    {s} = xor.i8 {s}, 1\n", .{ r, v });
            return r;
        }
        try self.body.print("    {s} = not.{s} {s}\n", .{ r, sc.name(), v });
        return try self.normalizeInt(r, ty);
    }

    fn emitNot(self: *FuncGen, operand: Air.Inst.Ref, ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const v = (try self.resolveRef(operand)).expectReg();
        if (rep == .scalar) {
            return .{ .reg = try self.emitNotReg(v, ty, rep.scalar) };
        }
        self.requireVector(ty, "not");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "not");
        const is_bool = elem_ty.zigTypeTag(self.zcu) == .bool;
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        if (is_bool) try self.emitZeroMem(slot, ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const lv = try self.loadVecLane(v, ty, lane);
            const res = try self.emitNotReg(lv, elem_ty, elem_sc);
            try self.storeAggVecLane(slot, ty, lane, res, is_bool);
        }
        return .{ .reg = slot };
    }

    fn emitShift(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ty: Type, dir: enum { shl, shr }) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs_ty = self.air.typeOf(bin.rhs, self.ip);
        const rhs_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const op = switch (dir) {
            .shl => "shl",
            .shr => if (self.mod.isSignedInt(ty)) "sar" else "shr",
        };
        if (rep == .scalar) {
            const sc = rep.scalar;
            if (!sc.isVec()) {
                const rhs = try self.coerceIntWidth(rhs_raw, rhs_ty, sc);
                const r = try self.freshReg();
                try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs });
                return .{ .reg = try self.normalizeInt(r, ty) };
            }
            // Legal PIR SIMD vector shift: coerce/splat RHS into matching vector type `sc`.
            const elem_sc = sc.vecElem();
            const lanes = sc.vecLanes();
            const rhs_vec: []const u8 = blk: {
                if (rhs_ty.zigTypeTag(self.zcu) != .vector) {
                    const s_elem = try self.coerceIntWidth(rhs_raw, rhs_ty, elem_sc);
                    const sp = try self.freshReg();
                    try self.body.print("    {s} = splat.{s} {s}\n", .{ sp, sc.name(), s_elem });
                    break :blk sp;
                }
                const rhs_rep = self.mod.classifyType(rhs_ty);
                if (rhs_rep == .scalar and rhs_rep.scalar == sc) break :blk rhs_raw;
                const rhs_elem_ty = rhs_ty.childType(self.zcu);
                const e0_raw = try self.loadVecLane(rhs_raw, rhs_ty, 0);
                const e0 = try self.coerceIntWidth(e0_raw, rhs_elem_ty, elem_sc);
                var cur = try self.freshReg();
                try self.body.print("    {s} = splat.{s} {s}\n", .{ cur, sc.name(), e0 });
                for (1..lanes) |lane| {
                    const ek_raw = try self.loadVecLane(rhs_raw, rhs_ty, lane);
                    const ek = try self.coerceIntWidth(ek_raw, rhs_elem_ty, elem_sc);
                    const nxt = try self.freshReg();
                    try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, sc.name(), cur, ek, lane });
                    cur = nxt;
                }
                break :blk cur;
            };
            const r = try self.freshReg();
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, op, sc.name(), lhs, rhs_vec });
            return .{ .reg = r };
        }
        // Aggregate vector shift fallback.
        self.requireVector(ty, "shift");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "shift");
        const rhs_is_vec = rhs_ty.zigTypeTag(self.zcu) == .vector;
        const rhs_elem_ty = if (rhs_is_vec) rhs_ty.childType(self.zcu) else rhs_ty;
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const l = try self.loadVecLane(lhs, ty, lane);
            const r_in = if (rhs_is_vec) try self.loadVecLane(rhs_raw, rhs_ty, lane) else rhs_raw;
            const r_coerced = try self.coerceIntWidth(r_in, rhs_elem_ty, elem_sc);
            const res_raw = try self.freshReg();
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ res_raw, op, elem_sc.name(), l, r_coerced });
            const res = try self.normalizeInt(res_raw, elem_ty);
            try self.storeAggVecLane(slot, ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    const BitCountKind = enum { clz, ctz, popcnt };

    fn emitBitCountScalar(self: *FuncGen, v_in: []const u8, src_ty: Type, src_sc: ScalarTy, dst_ty: Type, dst_sc: ScalarTy, kind: BitCountKind) ![]const u8 {
        const bits = self.mod.intBitWidth(src_ty);
        const container_bits = src_sc.bitWidth(self.mod.ptr_bits);
        var v = v_in;

        // Ensure high padding bits are 0 for non-pow2 unsigned/signed widths.
        if (bits < container_bits) {
            v = try self.maskUnsigned(v, src_sc, bits);
        }

        const raw = try self.freshReg();
        switch (kind) {
            .clz => {
                try self.body.print("    {s} = clz.{s} {s}\n", .{ raw, src_sc.name(), v });
                const adj = if (bits < container_bits) blk: {
                    const diff = container_bits - bits;
                    const s = try self.freshReg();
                    try self.body.print("    {s} = sub.{s} {s}, {d}\n", .{ s, src_sc.name(), raw, diff });
                    break :blk s;
                } else raw;
                const coerced = try self.coerceIntScalar(adj, src_sc, dst_sc, false);
                return try self.normalizeInt(coerced, dst_ty);
            },
            .ctz => {
                if (bits < container_bits) {
                    // Set bit `bits` so ctz stops at `bits` when input is 0!
                    const bit_hi = try self.freshReg();
                    const or_v = try self.freshReg();
                    try self.body.print("    {s} = const.{s} ", .{ bit_hi, src_sc.name() });
                    try self.body.writeU128Lit(@as(u128, 1) << @intCast(bits));
                    try self.body.writeByte('\n');
                    try self.body.print("    {s} = or.{s} {s}, {s}\n", .{ or_v, src_sc.name(), v, bit_hi });
                    try self.body.print("    {s} = ctz.{s} {s}\n", .{ raw, src_sc.name(), or_v });
                } else {
                    try self.body.print("    {s} = ctz.{s} {s}\n", .{ raw, src_sc.name(), v });
                }
                const coerced = try self.coerceIntScalar(raw, src_sc, dst_sc, false);
                return try self.normalizeInt(coerced, dst_ty);
            },
            .popcnt => {
                try self.body.print("    {s} = popcnt.{s} {s}\n", .{ raw, src_sc.name(), v });
                const coerced = try self.coerceIntScalar(raw, src_sc, dst_sc, false);
                return try self.normalizeInt(coerced, dst_ty);
            },
        }
    }

    fn emitBitCount(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type, kind: BitCountKind) !Val {
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const src_ty = self.air.typeOf(operand, self.ip);
        const v = (try self.resolveRef(operand)).expectReg();
        if (dst_ty.zigTypeTag(self.zcu) == .vector) {
            const len = dst_ty.vectorLen(self.zcu);
            const src_elem_ty = src_ty.childType(self.zcu);
            const dst_elem_ty = dst_ty.childType(self.zcu);
            const src_elem_sc = self.expectScalar(src_elem_ty, "bit_count");
            const dst_elem_sc = self.expectScalar(dst_elem_ty, "bit_count");
            var vb = try VecBuilder.init(self, dst_ty);
            for (0..len) |lane| {
                const lv = try self.loadVecLane(v, src_ty, lane);
                const res = try self.emitBitCountScalar(lv, src_elem_ty, src_elem_sc, dst_elem_ty, dst_elem_sc, kind);
                try vb.setLane(self, lane, res);
            }
            return vb.finish();
        }
        const src_sc = self.expectScalar(src_ty, "bit_count");
        const dst_sc = self.expectScalar(dst_ty, "bit_count");
        return .{ .reg = try self.emitBitCountScalar(v, src_ty, src_sc, dst_ty, dst_sc, kind) };
    }

    fn emitByteSwapScalar(self: *FuncGen, v: []const u8, ty: Type, sc: ScalarTy) ![]const u8 {
        const bits = self.mod.intBitWidth(ty);
        if (bits <= 8) return v;
        const container_bits = sc.bitWidth(self.mod.ptr_bits);
        const r = try self.freshReg();
        try self.body.print("    {s} = bswap.{s} {s}\n", .{ r, sc.name(), v });
        if (bits < container_bits) {
            const shifted = try self.freshReg();
            try self.body.print("    {s} = shr.{s} {s}, {d}\n", .{ shifted, sc.name(), r, container_bits - bits });
            return try self.normalizeInt(shifted, ty);
        }
        return r;
    }

    fn emitByteSwap(self: *FuncGen, operand: Air.Inst.Ref, ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const v = (try self.resolveRef(operand)).expectReg();
        if (rep == .scalar) {
            const sc = rep.scalar;
            if (sc.isVec()) {
                const elem_sc = sc.vecElem();
                if (elem_sc == .i8) return .{ .reg = v };
                const len = sc.vecLanes();
                const elem_ty = ty.childType(self.zcu);
                var acc = try self.freshReg();
                try self.body.print("    {s} = splat.{s} 0\n", .{ acc, sc.name() });
                for (0..len) |lane| {
                    const lv = try self.freshReg();
                    try self.body.print("    {s} = extract.{s} {s}, {d}\n", .{ lv, sc.name(), v, lane });
                    const swapped = try self.emitByteSwapScalar(lv, elem_ty, elem_sc);
                    const next = try self.freshReg();
                    try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ next, sc.name(), acc, swapped, lane });
                    acc = next;
                }
                return .{ .reg = acc };
            }
            return .{ .reg = try self.emitByteSwapScalar(v, ty, sc) };
        }
        self.requireVector(ty, "byte_swap");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "byte_swap");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const lv = try self.loadVecLane(v, ty, lane);
            const res = try self.emitByteSwapScalar(lv, elem_ty, elem_sc);
            try self.storeAggVecLane(slot, ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    fn emitBitReverseScalar(self: *FuncGen, v: []const u8, ty: Type, sc: ScalarTy) ![]const u8 {
        const bits = self.mod.intBitWidth(ty);
        if (bits <= 1) return v;
        const container_bits = sc.bitWidth(self.mod.ptr_bits);
        const rev = try self.freshReg();
        try self.body.print("    {s} = bitrev.{s} {s}\n", .{ rev, sc.name(), v });
        if (bits < container_bits) {
            const shifted = try self.freshReg();
            try self.body.print("    {s} = shr.{s} {s}, {d}\n", .{ shifted, sc.name(), rev, container_bits - bits });
            return try self.normalizeInt(shifted, ty);
        }
        return rev;
    }

    fn emitBitReverse(self: *FuncGen, operand: Air.Inst.Ref, ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const v = (try self.resolveRef(operand)).expectReg();
        if (rep == .scalar) {
            const sc = rep.scalar;
            if (sc.isVec()) {
                const r = try self.freshReg();
                try self.body.print("    {s} = bitrev.{s} {s}\n", .{ r, sc.name(), v });
                return .{ .reg = r };
            }
            return .{ .reg = try self.emitBitReverseScalar(v, ty, sc) };
        }
        self.requireVector(ty, "bit_reverse");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "bit_reverse");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const lv = try self.loadVecLane(v, ty, lane);
            const res = try self.emitBitReverseScalar(lv, elem_ty, elem_sc);
            try self.storeAggVecLane(slot, ty, lane, res, false);
        }
        return .{ .reg = slot };
    }

    fn emitNativeFloatMath1(self: *FuncGen, operand: Air.Inst.Ref, ty: Type, pir_op: []const u8) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const v = (try self.resolveRef(operand)).expectReg();
        if (rep == .scalar) {
            const r = try self.freshReg();
            try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, pir_op, rep.scalar.name(), v });
            return .{ .reg = r };
        }
        self.requireVector(ty, "float_math");
        const len = ty.vectorLen(self.zcu);
        const elem_ty = ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "float_math");
        const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
        for (0..len) |lane| {
            const lv = try self.loadVecLane(v, ty, lane);
            const r = try self.freshReg();
            try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, pir_op, elem_sc.name(), lv });
            try self.storeAggVecLane(slot, ty, lane, r, false);
        }
        return .{ .reg = slot };
    }

    fn emitFloatMath1(self: *FuncGen, operand: Air.Inst.Ref, ty: Type, fn32: []const u8, fn64: []const u8) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        if (rep != .scalar) {
            std.process.fatal("zig-pir: unsupported aggregate float math op ({s})", .{fn64});
        }
        const sc = rep.scalar;
        const v = (try self.resolveRef(operand)).expectReg();
        return self.callFloatMath1Reg(v, sc, fn32, fn64);
    }

    fn emitDirectHelperCall(self: *FuncGen, res_reg: ?[]const u8, sym: []const u8, sig_def: []const u8, args: []const []const u8) !void {
        var use_indirect_ptr: ?[]const u8 = null;
        var alt_sig: ?[]const u8 = null;
        if (self.mod.sym_declared_sig.get(sym)) |decl| {
            if (!std.mem.eql(u8, decl.sig_def, sig_def)) {
                alt_sig = try self.mod.getOrRegisterSigRaw(sig_def);
                if (!decl.is_c) {
                    const fp = try self.freshReg();
                    try self.body.print("    {s} = addr ", .{fp});
                    try self.body.writeGlobalSym(sym);
                    try self.body.writeByte('\n');
                    use_indirect_ptr = fp;
                }
            }
        }
        try self.body.writeAll("    ");
        if (res_reg) |rr| try self.body.print("{s} = ", .{rr});
        if (use_indirect_ptr) |fp| {
            try self.body.writeAll("call_indirect ");
            try self.body.writeGlobalSym(alt_sig.?);
            try self.body.print(", {s}(", .{fp});
        } else {
            try self.body.writeAll("call ");
            try self.body.writeGlobalSym(sym);
            if (alt_sig) |asig| {
                try self.body.writeAll(" : ");
                try self.body.writeGlobalSym(asig);
            }
            try self.body.writeByte('(');
        }
        for (args, 0..) |ar, idx| {
            if (idx > 0) try self.body.writeAll(", ");
            try self.body.writeAll(ar);
        }
        try self.body.writeAll(")\n");
    }

    fn callFloatMath1Reg(self: *FuncGen, v: []const u8, sc: ScalarTy, fn32: []const u8, fn64: []const u8) !Val {
        if (sc == .f16) {
            const v32 = try self.freshReg();
            try self.body.print("    {s} = fpext.f32 {s}\n", .{ v32, v });
            const res32 = (try self.callFloatMath1Reg(v32, .f32, fn32, fn64)).expectReg();
            const r16 = try self.freshReg();
            try self.body.print("    {s} = fptrunc.f16 {s}\n", .{ r16, res32 });
            return .{ .reg = r16 };
        }
        const fname = if (sc == .f32) fn32 else fn64;
        const sig_def = try std.fmt.allocPrint(self.arena, "({s}) : {s}, cc \"c\"", .{ sc.name(), sc.name() });
        const decl = try std.fmt.allocPrint(self.arena, ".proc extern @{s} (%x: {s}) : {s}, cc \"c\"", .{
            fname, sc.name(), sc.name(),
        });
        try self.mod.registerHelperExtern(fname, decl, sig_def, true);
        const r = try self.freshReg();
        try self.emitDirectHelperCall(r, fname, sig_def, &.{v});
        return .{ .reg = r };
    }

    fn callFloatMath2Reg(self: *FuncGen, a: []const u8, b: []const u8, sc: ScalarTy, fn32: []const u8, fn64: []const u8) !Val {
        if (sc == .f16) {
            const a32 = try self.freshReg();
            const b32 = try self.freshReg();
            try self.body.print("    {s} = fpext.f32 {s}\n", .{ a32, a });
            try self.body.print("    {s} = fpext.f32 {s}\n", .{ b32, b });
            const res32 = (try self.callFloatMath2Reg(a32, b32, .f32, fn32, fn64)).expectReg();
            const r16 = try self.freshReg();
            try self.body.print("    {s} = fptrunc.f16 {s}\n", .{ r16, res32 });
            return .{ .reg = r16 };
        }
        const fname = if (sc == .f32) fn32 else fn64;
        const sig_def = try std.fmt.allocPrint(self.arena, "({s}, {s}) : {s}, cc \"c\"", .{ sc.name(), sc.name(), sc.name() });
        const decl = try std.fmt.allocPrint(self.arena, ".proc extern @{s} (%a: {s}, %b: {s}) : {s}, cc \"c\"", .{
            fname, sc.name(), sc.name(), sc.name(),
        });
        try self.mod.registerHelperExtern(fname, decl, sig_def, true);
        const r = try self.freshReg();
        try self.emitDirectHelperCall(r, fname, sig_def, &.{ a, b });
        return .{ .reg = r };
    }

    fn emitCmpRegs(self: *FuncGen, lhs: []const u8, rhs: []const u8, op_ty: Type, sc: ScalarTy, op: std.math.CompareOperator) ![]const u8 {
        const r = try self.freshReg();
        if (sc.isFloat()) {
            const fop = switch (op) {
                .eq => "fcmp_oeq",
                .neq => "fcmp_une",
                .lt => "fcmp_olt",
                .lte => "fcmp_ole",
                .gt => "fcmp_ogt",
                .gte => "fcmp_oge",
            };
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, fop, sc.name(), lhs, rhs });
            return r;
        }
        if (sc == .ptr) {
            const pop = switch (op) {
                .eq => "cmp_eq",
                .neq => "cmp_ne",
                .lt => "cmp_lt_u",
                .lte => "cmp_le_u",
                .gt => "cmp_gt_u",
                .gte => "cmp_ge_u",
            };
            try self.body.print("    {s} = {s}.ptr {s}, {s}\n", .{ r, pop, lhs, rhs });
            return r;
        }
        const signed = self.mod.isSignedInt(op_ty);
        const iop = switch (op) {
            .eq => "cmp_eq",
            .neq => "cmp_ne",
            .lt => if (signed) "cmp_lt_s" else "cmp_lt_u",
            .lte => if (signed) "cmp_le_s" else "cmp_le_u",
            .gt => if (signed) "cmp_gt_s" else "cmp_gt_u",
            .gte => if (signed) "cmp_ge_s" else "cmp_ge_u",
        };
        try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ r, iop, sc.name(), lhs, rhs });
        return r;
    }

    fn emitCmpTyped(self: *FuncGen, lhs: []const u8, rhs: []const u8, op_ty: Type, op: std.math.CompareOperator) anyerror![]const u8 {
        const rep = self.mod.classifyType(op_ty);
        switch (rep) {
            .none => {
                const r = try self.freshReg();
                const lit: u8 = switch (op) {
                    .eq, .lte, .gte => 1,
                    .neq, .lt, .gt => 0,
                };
                try self.body.print("    {s} = const.i8 {d}\n", .{ r, lit });
                return r;
            },
            .scalar => |sc| return self.emitCmpRegs(lhs, rhs, op_ty, sc, op),
            .aggregate => {},
        }

        switch (op_ty.zigTypeTag(self.zcu)) {
            .optional => {
                const cmp_op = if (op == .neq) "cmp_ne" else "cmp_eq";
                switch (self.mod.classifyOptional(op_ty)) {
                    .opv_payload => {
                        const lf = try self.freshReg();
                        const rf = try self.freshReg();
                        const ln = try self.freshReg();
                        const rn = try self.freshReg();
                        const r = try self.freshReg();
                        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ lf, lhs });
                        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ rf, rhs });
                        try self.body.print("    {s} = cmp_ne.i8 {s}, 0\n", .{ ln, lf });
                        try self.body.print("    {s} = cmp_ne.i8 {s}, 0\n", .{ rn, rf });
                        try self.body.print("    {s} = {s}.i8 {s}, {s}\n", .{ r, cmp_op, ln, rn });
                        return r;
                    },
                    .@"struct" => {
                        const payload_ty = op_ty.optionalChild(self.zcu);
                        const flag_off = payload_ty.abiSize(self.zcu);
                        const lfp = try self.emitPtrOffset(lhs, flag_off);
                        const rfp = try self.emitPtrOffset(rhs, flag_off);
                        const lf = try self.freshReg();
                        const rf = try self.freshReg();
                        const ln = try self.freshReg();
                        const rn = try self.freshReg();
                        const both_set = try self.freshReg();
                        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ lf, lfp });
                        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ rf, rfp });
                        try self.body.print("    {s} = cmp_ne.i8 {s}, 0\n", .{ ln, lf });
                        try self.body.print("    {s} = cmp_ne.i8 {s}, 0\n", .{ rn, rf });
                        try self.body.print("    {s} = and.i8 {s}, {s}\n", .{ both_set, ln, rn });

                        // Short-circuit: only compare payloads when BOTH optionals are non-null so
                        // uninitialized null payloads are never read.
                        const pay_blk = try self.freshBlock("opt_eq_p");
                        const flg_blk = try self.freshBlock("opt_eq_f");
                        const mrg_blk = try self.freshBlock("opt_eq_m");
                        try self.body.print("    br {s}, {s}, {s}\n", .{ both_set, pay_blk, flg_blk });

                        try self.startBlock(flg_blk);
                        const fres = try self.freshReg();
                        try self.body.print("    {s} = {s}.i8 {s}, {s}\n", .{ fres, cmp_op, ln, rn });
                        try self.body.print("    jmp {s}({s})\n", .{ mrg_blk, fres });

                        try self.startBlock(pay_blk);
                        const pay_rep = self.mod.classifyType(payload_ty);
                        const pay_al = @min(self.mod.getAlignBytes(op_ty), self.mod.getAlignBytes(payload_ty));
                        const lpay = if (pay_rep == .scalar)
                            (try self.loadValueFromPtr(lhs, payload_ty, pay_al)).expectReg()
                        else
                            lhs;
                        const rpay = if (pay_rep == .scalar)
                            (try self.loadValueFromPtr(rhs, payload_ty, pay_al)).expectReg()
                        else
                            rhs;
                        const pres = try self.emitCmpTyped(lpay, rpay, payload_ty, op);
                        try self.body.print("    jmp {s}({s})\n", .{ mrg_blk, pres });

                        const res = try self.freshReg();
                        try self.startBlockWithParam(mrg_blk, res, .i8);
                        return res;
                    },
                    else => unreachable,
                }
            },
            .@"struct", .@"union" => {
                if (op_ty.containerLayout(self.zcu) == .@"packed") {
                    const backing_ty = op_ty.backingIntType(self.zcu);
                    const backing_rep = self.mod.classifyType(backing_ty);
                    const al = self.mod.getAlignBytes(op_ty);
                    if (backing_rep == .scalar) {
                        const lv = (try self.loadValueFromPtr(lhs, backing_ty, al)).expectReg();
                        const rv = (try self.loadValueFromPtr(rhs, backing_ty, al)).expectReg();
                        return self.emitCmpRegs(lv, rv, backing_ty, backing_rep.scalar, op);
                    }
                    // > 128-bit packed struct/union equality: compare exact backing bitSize bytes.
                    const bits = backing_ty.bitSize(self.zcu);
                    const full_bytes = bits / 8;
                    const rem_bits: u3 = @truncate(bits % 8);
                    const total_bytes = (bits + 7) / 8;
                    var diff_acc = try self.freshReg();
                    try self.body.print("    {s} = const.i8 0\n", .{diff_acc});
                    var bi: u64 = 0;
                    while (bi < total_bytes) : (bi += 1) {
                        const byte_off: u64 = if (self.mod.endian == .big) (total_bytes - 1 - bi) else bi;
                        const lp = try self.emitPtrOffset(lhs, byte_off);
                        const rp = try self.emitPtrOffset(rhs, byte_off);
                        const lb = try self.freshReg();
                        const rb = try self.freshReg();
                        const x = try self.freshReg();
                        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ lb, lp });
                        try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ rb, rp });
                        try self.body.print("    {s} = xor.i8 {s}, {s}\n", .{ x, lb, rb });
                        const masked = if (bi == full_bytes and rem_bits != 0) blk: {
                            const mask: u8 = (@as(u8, 1) << rem_bits) - 1;
                            const m = try self.freshReg();
                            try self.body.print("    {s} = and.i8 {s}, {d}\n", .{ m, x, mask });
                            break :blk m;
                        } else x;
                        const nxt = try self.freshReg();
                        try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ nxt, diff_acc, masked });
                        diff_acc = nxt;
                    }
                    const r = try self.freshReg();
                    const cmp_op = if (op == .neq) "cmp_ne" else "cmp_eq";
                    try self.body.print("    {s} = {s}.i8 {s}, 0\n", .{ r, cmp_op, diff_acc });
                    return r;
                }
            },
            else => {},
        }
        _ = self.expectScalar(op_ty, "cmp");
        unreachable;
    }

    fn emitCmp(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), op: std.math.CompareOperator) !Val {
        const op_ty = self.air.typeOf(bin.lhs, self.ip);
        if (self.mod.classifyType(op_ty) == .none) {
            return .{ .reg = try self.emitCmpTyped("", "", op_ty, op) };
        }
        const lhs = (try self.resolveRef(bin.lhs)).expectReg();
        const rhs = (try self.resolveRef(bin.rhs)).expectReg();
        return .{ .reg = try self.emitCmpTyped(lhs, rhs, op_ty, op) };
    }

    fn emitCmpVector(self: *FuncGen, inst: Air.Inst.Index, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), dst_ty: Type) !Val {
        const extra = self.air.extraData(Air.VectorCmp, ty_pl.payload).data;
        const op = extra.compareOperator();
        const op_ty = self.air.typeOf(extra.lhs, self.ip);
        const op_rep = self.mod.classifyType(op_ty);
        const lhs = (try self.resolveRef(extra.lhs)).expectReg();
        const rhs = (try self.resolveRef(extra.rhs)).expectReg();
        if (op_rep == .scalar and op_rep.scalar.isVec()) {
            const sc = op_rep.scalar;
            const mask_reg = try self.emitCmpRegs(lhs, rhs, op_ty, sc, op);
            try self.vec_mask_vals.put(self.gpa, inst, .{
                .reg = mask_reg,
                .vec_ty = sc.vecMaskTy(),
                .lanes = sc.vecLanes(),
                .def_block_id = self.cur_block_id,
            });
            return .none;
        }
        // Fallback for non-legal vectors (e.g. @Vector(3, f32), @Vector(4, f16), @Vector(4, bool)).
        const len = dst_ty.vectorLen(self.zcu);
        const elem_ty = op_ty.childType(self.zcu);
        const elem_sc = self.expectScalar(elem_ty, "cmp_vector");
        const slot = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        try self.emitZeroMem(slot, dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        for (0..len) |lane| {
            const l = try self.loadVecLane(lhs, op_ty, lane);
            const r = try self.loadVecLane(rhs, op_ty, lane);
            const bit = try self.emitCmpRegs(l, r, elem_ty, elem_sc, op);
            try self.emitBoolVecStoreConstBit(slot, len, lane, bit, true);
        }
        return .{ .reg = slot };
    }

    fn emitSelect(self: *FuncGen, pl_op: @FieldType(Air.Inst.Data, "pl_op"), ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const bin = self.air.extraData(Air.Bin, pl_op.payload).data;
        const cond_ty = self.air.typeOf(pl_op.operand, self.ip);

        // Vector select: `pred: @Vector(N, bool)`, `a: @Vector(N, T)`, `b: @Vector(N, T)`.
        if (cond_ty.zigTypeTag(self.zcu) == .vector) {
            const tv = (try self.resolveRef(bin.lhs)).expectReg();
            const fv = (try self.resolveRef(bin.rhs)).expectReg();
            if (rep == .scalar and rep.scalar.isVec()) {
                const sc = rep.scalar;
                const target_mask_ty = sc.vecMaskTy();
                const mask_reg: []const u8 = blk: {
                    if (pl_op.operand.toIndex()) |cidx| {
                        if (self.vec_mask_vals.get(cidx)) |vm| {
                            if (vm.vec_ty == target_mask_ty) break :blk vm.reg;
                            const src_eb = vm.vec_ty.vecElem().bitWidth(self.mod.ptr_bits);
                            const dst_eb = target_mask_ty.vecElem().bitWidth(self.mod.ptr_bits);
                            const conv = try self.freshReg();
                            if (dst_eb > src_eb) {
                                try self.body.print("    {s} = sext.{s} {s}\n", .{ conv, target_mask_ty.name(), vm.reg });
                            } else {
                                try self.body.print("    {s} = trunc.{s} {s}\n", .{ conv, target_mask_ty.name(), vm.reg });
                            }
                            break :blk conv;
                        }
                    }
                    // Convert bitpacked `@Vector(N, bool)` memory slot to native PIR mask vector (`0` or `-1` per lane).
                    const cond_slot = (try self.resolveRef(pl_op.operand)).expectReg();
                    const lanes = sc.vecLanes();
                    const elem_mask_sc = target_mask_ty.vecElem();
                    var cur: []const u8 = undefined;
                    for (0..lanes) |lane| {
                        const bit = try self.emitBoolVecLoadConstBit(cond_slot, lanes, lane);
                        const ext = try self.coerceIntScalar(bit, .i8, elem_mask_sc, false);
                        const neg_m = try self.freshReg();
                        try self.body.print("    {s} = neg.{s} {s}\n", .{ neg_m, elem_mask_sc.name(), ext });
                        const nxt = try self.freshReg();
                        if (lane == 0) {
                            try self.body.print("    {s} = splat.{s} {s}\n", .{ nxt, target_mask_ty.name(), neg_m });
                        } else {
                            try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, target_mask_ty.name(), cur, neg_m, lane });
                        }
                        cur = nxt;
                    }
                    break :blk cur;
                };
                const r = try self.freshReg();
                try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ r, sc.name(), mask_reg, tv, fv });
                return .{ .reg = r };
            }
            // Aggregate vector select fallback.
            const cond_slot = (try self.resolveRef(pl_op.operand)).expectReg();
            const len = ty.vectorLen(self.zcu);
            const elem_ty = ty.childType(self.zcu);
            const elem_rep = self.mod.classifyType(elem_ty);
            const is_bool = elem_ty.zigTypeTag(self.zcu) == .bool;
            const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
            if (is_bool) try self.emitZeroMem(slot, ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
            for (0..len) |lane| {
                const bit = try self.emitBoolVecLoadConstBit(cond_slot, len, lane);
                const tl = try self.loadVecLane(tv, ty, lane);
                const fl = try self.loadVecLane(fv, ty, lane);
                const sel_sc: ScalarTy = if (elem_rep == .scalar) elem_rep.scalar else .ptr;
                const r = try self.freshReg();
                try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ r, sel_sc.name(), bit, tl, fl });
                try self.storeAggVecLane(slot, ty, lane, r, is_bool);
            }
            return .{ .reg = slot };
        }

        const cond = (try self.resolveRef(pl_op.operand)).expectReg();
        const tv = (try self.resolveRef(bin.lhs)).expectReg();
        const fv = (try self.resolveRef(bin.rhs)).expectReg();
        const r = try self.freshReg();
        const sel_ty: ScalarTy = switch (rep) {
            .none => unreachable,
            .scalar => |s| s,
            .aggregate => .ptr,
        };
        try self.body.print("    {s} = select.{s} {s}, {s}, {s}\n", .{ r, sel_ty.name(), cond, tv, fv });
        return .{ .reg = r };
    }

    fn emitShuffleOne(self: *FuncGen, inst: Air.Inst.Index, dst_ty: Type) !Val {
        const u = self.air.unwrapShuffleOne(self.zcu, inst);
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const src_ty = self.air.typeOf(u.operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        const src_val = (try self.resolveRef(u.operand)).expectReg();

        // Fast path: native PIR `shuffle.<V>` when src and dst share the exact same legal PIR vector type.
        if (dst_rep == .scalar and src_rep == .scalar and dst_rep.scalar == src_rep.scalar and dst_rep.scalar.isVec()) {
            const sc = dst_rep.scalar;
            const lanes = sc.vecLanes();
            var has_const = false;
            for (u.mask) |m| {
                if (m.unwrap() == .value) {
                    has_const = true;
                    break;
                }
            }
            var rhs_vec = src_val;
            if (has_const) {
                var cur: ?[]const u8 = null;
                for (u.mask, 0..) |m, k| {
                    switch (m.unwrap()) {
                        .elem => {},
                        .value => |ip_val| {
                            const ev = (try self.materializeConst(ip_val)).expectReg();
                            const nxt = try self.freshReg();
                            if (cur) |c| {
                                try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, sc.name(), c, ev, k });
                            } else {
                                try self.body.print("    {s} = splat.{s} {s}\n", .{ nxt, sc.name(), ev });
                                if (k != 0) {
                                    // splat puts ev in all lanes including lane k!
                                }
                            }
                            cur = nxt;
                        },
                    }
                }
                rhs_vec = cur orelse src_val;
            }
            const r = try self.freshReg();
            try self.body.print("    {s} = shuffle.{s} {s}, {s} [", .{ r, sc.name(), src_val, rhs_vec });
            for (u.mask, 0..) |m, k| {
                if (k > 0) try self.body.writeAll(", ");
                switch (m.unwrap()) {
                    .elem => |idx| try self.body.print("{d}", .{idx}),
                    .value => try self.body.print("{d}", .{lanes + k}),
                }
            }
            try self.body.writeAll("]\n");
            return .{ .reg = r };
        }

        // General path (differing lengths or aggregate vector): build element-wise.
        const elem_ty = dst_ty.childType(self.zcu);
        const is_bool = elem_ty.zigTypeTag(self.zcu) == .bool;
        if (dst_rep == .scalar and dst_rep.scalar.isVec()) {
            const sc = dst_rep.scalar;
            var cur: []const u8 = undefined;
            for (u.mask, 0..) |m, k| {
                const ev = switch (m.unwrap()) {
                    .elem => |idx| try self.loadVecLane(src_val, src_ty, idx),
                    .value => |ip_val| (try self.materializeConst(ip_val)).expectReg(),
                };
                const nxt = try self.freshReg();
                if (k == 0) {
                    try self.body.print("    {s} = splat.{s} {s}\n", .{ nxt, sc.name(), ev });
                } else {
                    try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, sc.name(), cur, ev, k });
                }
                cur = nxt;
            }
            return .{ .reg = cur };
        }
        const slot = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        if (is_bool) try self.emitZeroMem(slot, dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        for (u.mask, 0..) |m, k| {
            const ev = switch (m.unwrap()) {
                .elem => |idx| try self.loadVecLane(src_val, src_ty, idx),
                .value => |ip_val| (try self.materializeConst(ip_val)).expectReg(),
            };
            try self.storeAggVecLane(slot, dst_ty, k, ev, is_bool);
        }
        return .{ .reg = slot };
    }

    fn emitShuffleTwo(self: *FuncGen, inst: Air.Inst.Index, dst_ty: Type) !Val {
        const u = self.air.unwrapShuffleTwo(self.zcu, inst);
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const a_ty = self.air.typeOf(u.operand_a, self.ip);
        const b_ty = self.air.typeOf(u.operand_b, self.ip);
        const a_rep = self.mod.classifyType(a_ty);
        const b_rep = self.mod.classifyType(b_ty);
        const a_val = (try self.resolveRef(u.operand_a)).expectReg();
        const b_val = (try self.resolveRef(u.operand_b)).expectReg();

        // Fast path: native PIR `shuffle.<V>` when a, b, and dst share the same legal PIR vector type.
        if (dst_rep == .scalar and a_rep == .scalar and b_rep == .scalar and
            dst_rep.scalar == a_rep.scalar and dst_rep.scalar == b_rep.scalar and dst_rep.scalar.isVec())
        {
            const sc = dst_rep.scalar;
            const lanes = sc.vecLanes();
            const r = try self.freshReg();
            try self.body.print("    {s} = shuffle.{s} {s}, {s} [", .{ r, sc.name(), a_val, b_val });
            for (u.mask, 0..) |m, k| {
                if (k > 0) try self.body.writeAll(", ");
                switch (m.unwrap()) {
                    .a_elem => |idx| try self.body.print("{d}", .{idx}),
                    .b_elem => |idx| try self.body.print("{d}", .{lanes + idx}),
                    .undef => try self.body.writeAll("0"),
                }
            }
            try self.body.writeAll("]\n");
            return .{ .reg = r };
        }

        // General path: build element-wise.
        const elem_ty = dst_ty.childType(self.zcu);
        const elem_rep = self.mod.classifyType(elem_ty);
        const is_bool = elem_ty.zigTypeTag(self.zcu) == .bool;
        if (dst_rep == .scalar and dst_rep.scalar.isVec()) {
            const sc = dst_rep.scalar;
            const elem_sc = sc.vecElem();
            var cur: []const u8 = undefined;
            for (u.mask, 0..) |m, k| {
                const ev = switch (m.unwrap()) {
                    .a_elem => |idx| try self.loadVecLane(a_val, a_ty, idx),
                    .b_elem => |idx| try self.loadVecLane(b_val, b_ty, idx),
                    .undef => blk: {
                        const z = try self.freshReg();
                        if (elem_sc.isFloat()) {
                            try self.body.print("    {s} = const.{s} 0.0\n", .{ z, elem_sc.name() });
                        } else {
                            try self.body.print("    {s} = const.{s} 0\n", .{ z, elem_sc.name() });
                        }
                        break :blk z;
                    },
                };
                const nxt = try self.freshReg();
                if (k == 0) {
                    try self.body.print("    {s} = splat.{s} {s}\n", .{ nxt, sc.name(), ev });
                } else {
                    try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, sc.name(), cur, ev, k });
                }
                cur = nxt;
            }
            return .{ .reg = cur };
        }
        const slot = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        if (is_bool) try self.emitZeroMem(slot, dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
        for (u.mask, 0..) |m, k| {
            const ev = switch (m.unwrap()) {
                .a_elem => |idx| try self.loadVecLane(a_val, a_ty, idx),
                .b_elem => |idx| try self.loadVecLane(b_val, b_ty, idx),
                .undef => blk: {
                    const z = try self.freshReg();
                    const esc = elem_rep.scalar;
                    if (esc.isFloat()) {
                        try self.body.print("    {s} = const.{s} 0.0\n", .{ z, esc.name() });
                    } else {
                        try self.body.print("    {s} = const.{s} 0\n", .{ z, esc.name() });
                    }
                    break :blk z;
                },
            };
            try self.storeAggVecLane(slot, dst_ty, k, ev, is_bool);
        }
        return .{ .reg = slot };
    }

    fn emitReduce(self: *FuncGen, red: @FieldType(Air.Inst.Data, "reduce"), dst_ty: Type) !Val {
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const vec_ty = self.air.typeOf(red.operand, self.ip);
        const len = vec_ty.vectorLen(self.zcu);
        const vec_val = (try self.resolveRef(red.operand)).expectReg();
        const sc = dst_rep.scalar;
        var acc = try self.loadVecLane(vec_val, vec_ty, 0);
        for (1..len) |lane| {
            const cur = try self.loadVecLane(vec_val, vec_ty, lane);
            acc = switch (red.operation) {
                .Add => try self.emitBinArithReg(acc, cur, dst_ty, sc, .add, false),
                .Mul => try self.emitBinArithReg(acc, cur, dst_ty, sc, .mul, false),
                .Min => try self.emitMinMaxReg(acc, cur, dst_ty, sc, true),
                .Max => try self.emitMinMaxReg(acc, cur, dst_ty, sc, false),
                .And => blk: {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = and.{s} {s}, {s}\n", .{ r, sc.name(), acc, cur });
                    break :blk r;
                },
                .Or => blk: {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = or.{s} {s}, {s}\n", .{ r, sc.name(), acc, cur });
                    break :blk r;
                },
                .Xor => blk: {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = xor.{s} {s}, {s}\n", .{ r, sc.name(), acc, cur });
                    break :blk r;
                },
            };
        }
        return .{ .reg = acc };
    }

    // =========================================================================
    // Casts & Conversions
    // =========================================================================

    fn emitBitCast(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type) !Val {
        const src_ty = self.air.typeOf(operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        if (src_rep == .none) {
            const dst = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
            return .{ .reg = dst };
        }
        const v = (try self.resolveRef(operand)).expectReg();

        switch (src_rep) {
            .scalar => |src_sc| switch (dst_rep) {
                .scalar => |dst_sc| {
                    if (src_sc == dst_sc) {
                        return .{ .reg = try self.normalizeInt(v, dst_ty) };
                    }
                    if (src_sc == .ptr and dst_sc.isScalarInt()) {
                        const r = try self.freshReg();
                        try self.body.print("    {s} = ptrtoint.{s} {s}\n", .{ r, dst_sc.name(), v });
                        return .{ .reg = try self.normalizeInt(r, dst_ty) };
                    }
                    if (src_sc.isScalarInt() and dst_sc == .ptr) {
                        const p = try self.coerceIntScalar(v, src_sc, self.mod.ptr_int_ty, false);
                        const r = try self.freshReg();
                        try self.body.print("    {s} = inttoptr.ptr {s}\n", .{ r, p });
                        return .{ .reg = r };
                    }
                    if (src_sc.bitWidth(self.mod.ptr_bits) == dst_sc.bitWidth(self.mod.ptr_bits)) {
                        const r = try self.freshReg();
                        try self.body.print("    {s} = bitcast.{s} {s}\n", .{ r, dst_sc.name(), v });
                        return .{ .reg = try self.normalizeInt(r, dst_ty) };
                    }
                    // Fallback through memory slot when container widths differ (e.g., packed int widths).
                    const sz = @max(src_ty.abiSize(self.zcu), dst_ty.abiSize(self.zcu));
                    const al = @max(self.mod.getAlignBytes(src_ty), self.mod.getAlignBytes(dst_ty));
                    const slot = try self.emitEntryAlloca(sz, al);
                    try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ src_sc.name(), v, slot, al });
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, dst_sc.name(), slot, al });
                    return .{ .reg = try self.normalizeInt(r, dst_ty) };
                },
                .aggregate => {
                    const sc_sz = src_sc.byteSize(self.mod.ptr_bytes);
                    const dst_sz = dst_ty.abiSize(self.zcu);
                    const dst_al = self.mod.getAlignBytes(dst_ty);
                    if (dst_sz >= sc_sz and (self.mod.endian == .little or dst_sz == sc_sz)) {
                        const al = @max(self.mod.getAlignBytes(src_ty), dst_al);
                        const slot = try self.emitEntryAlloca(dst_sz, al);
                        if (dst_sz > sc_sz) try self.emitZeroMem(slot, dst_sz, al);
                        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ src_sc.name(), v, slot, al });
                        return .{ .reg = slot };
                    }
                    // Non-pow2 scalar -> narrower aggregate (e.g. u24 -> [3]u8) or big-endian layout:
                    // store container into aligned scratch, then copy exact LSB bytes into dst_slot.
                    const sc_al: u32 = @max(self.mod.getAlignBytes(src_ty), @as(u32, @intCast(sc_sz)));
                    const tmp = try self.emitEntryAlloca(sc_sz, sc_al);
                    try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ src_sc.name(), v, tmp, sc_al });
                    const dst_slot = try self.emitEntryAlloca(dst_sz, dst_al);
                    const copy_sz = @min(dst_sz, sc_sz);
                    if (dst_sz > copy_sz) try self.emitZeroMem(dst_slot, dst_sz, dst_al);
                    const src_off: u64 = if (self.mod.endian == .big and sc_sz > copy_sz) sc_sz - copy_sz else 0;
                    const src_p = try self.emitPtrOffset(tmp, src_off);
                    try self.emitMemcpy(dst_slot, src_p, copy_sz, 1);
                    return .{ .reg = dst_slot };
                },
                .none => return .none,
            },
            .aggregate => switch (dst_rep) {
                .scalar => |dst_sc| {
                    const src_sz = src_ty.abiSize(self.zcu);
                    const sc_sz = dst_sc.byteSize(self.mod.ptr_bytes);
                    if (src_sz < sc_sz) {
                        // Avoid OOB load on narrower aggregate (e.g. [3]u8 -> u24) and place bytes
                        // in LSB positions on big-endian targets.
                        const sc_al: u32 = @max(self.mod.getAlignBytes(dst_ty), @as(u32, @intCast(sc_sz)));
                        const tmp = try self.emitEntryAlloca(sc_sz, sc_al);
                        try self.emitZeroMem(tmp, sc_sz, sc_al);
                        const dst_off: u64 = if (self.mod.endian == .big) sc_sz - src_sz else 0;
                        const dst_p = try self.emitPtrOffset(tmp, dst_off);
                        try self.emitMemcpy(dst_p, v, src_sz, 1);
                        const r = try self.freshReg();
                        try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, dst_sc.name(), tmp, sc_al });
                        return .{ .reg = try self.normalizeInt(r, dst_ty) };
                    }
                    const r = try self.freshReg();
                    try self.body.print("    {s} = load.{s} {s}, align 1\n", .{ r, dst_sc.name(), v });
                    return .{ .reg = try self.normalizeInt(r, dst_ty) };
                },
                .aggregate => {
                    const sz = dst_ty.abiSize(self.zcu);
                    const al = self.mod.getAlignBytes(dst_ty);
                    const slot = try self.emitEntryAlloca(sz, al);
                    try self.emitMemcpy(slot, v, @min(sz, src_ty.abiSize(self.zcu)), 1);
                    return .{ .reg = slot };
                },
                .none => return .none,
            },
            .none => unreachable,
        }
    }

    fn emitPtrFromInt(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const src_ty = self.air.typeOf(operand, self.ip);
        const v = (try self.resolveRef(operand)).expectReg();
        const pi = try self.coerceIntWidth(v, src_ty, self.mod.ptr_int_ty);
        const r = try self.freshReg();
        try self.body.print("    {s} = inttoptr.ptr {s}\n", .{ r, pi });
        return .{ .reg = r };
    }

    fn emitIntFromPtr(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type) !Val {
        const v = (try self.resolveRef(operand)).expectReg();
        const dst_sc = self.expectScalar(dst_ty, "int_from_ptr");
        const pi = try self.freshReg();
        try self.body.print("    {s} = ptrtoint.{s} {s}\n", .{ pi, self.mod.ptr_int_ty.name(), v });
        const coerced = try self.coerceIntScalar(pi, self.mod.ptr_int_ty, dst_sc, false);
        return .{ .reg = try self.normalizeInt(coerced, dst_ty) };
    }

    fn emitIntCast(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type) !Val {
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const src_ty = self.air.typeOf(operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        if (dst_rep == .scalar and src_rep == .none) {
            const dst_sc = dst_rep.scalar;
            const r = try self.freshReg();
            if (dst_sc.isVec()) {
                try self.body.print("    {s} = splat.{s} 0\n", .{ r, dst_sc.name() });
            } else {
                try self.body.print("    {s} = const.{s} 0\n", .{ r, dst_sc.name() });
            }
            return .{ .reg = r };
        }
        if (dst_rep == .scalar and src_rep == .scalar) {
            const v = (try self.resolveRef(operand)).expectReg();
            const coerced = try self.coerceIntWidth(v, src_ty, dst_rep.scalar);
            return .{ .reg = try self.normalizeInt(coerced, dst_ty) };
        }
        self.requireVector(dst_ty, "int_cast");
        const len = dst_ty.vectorLen(self.zcu);
        const src_elem_ty = src_ty.childType(self.zcu);
        const dst_elem_ty = dst_ty.childType(self.zcu);
        const dst_elem_sc = self.expectScalar(dst_elem_ty, "int_cast");
        const v = if (src_rep == .none) "" else (try self.resolveRef(operand)).expectReg();
        var vb = try VecBuilder.init(self, dst_ty);
        for (0..len) |lane| {
            const res = if (src_rep == .none) blk: {
                const z = try self.freshReg();
                try self.body.print("    {s} = const.{s} 0\n", .{ z, dst_elem_sc.name() });
                break :blk z;
            } else blk: {
                const lv = try self.loadVecLane(v, src_ty, lane);
                const coerced = try self.coerceIntWidth(lv, src_elem_ty, dst_elem_sc);
                break :blk try self.normalizeInt(coerced, dst_elem_ty);
            };
            try vb.setLane(self, lane, res);
        }
        return vb.finish();
    }

    fn emitFpConv(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type, op: []const u8) !Val {
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const src_ty = self.air.typeOf(operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        if (src_rep == .none) return .none;
        if (src_rep != .scalar or dst_rep != .scalar) {
            std.process.fatal("zig-pir: unsupported aggregate float conversion ({s})", .{op});
        }
        const dst_sc = dst_rep.scalar;
        const src_sc = src_rep.scalar;
        const v = (try self.resolveRef(operand)).expectReg();
        if (src_sc == dst_sc) return .{ .reg = v };
        const r = try self.freshReg();
        try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, op, dst_sc.name(), v });
        return .{ .reg = r };
    }

    fn emitIntFromFloat(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type) !Val {
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const src_ty = self.air.typeOf(operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        if (src_rep == .none) return .none;
        if (src_rep != .scalar or dst_rep != .scalar) {
            std.process.fatal("zig-pir: unsupported aggregate int_from_float conversion", .{});
        }
        const dst_sc = dst_rep.scalar;
        const v = (try self.resolveRef(operand)).expectReg();
        const signed = self.mod.isSignedInt(dst_ty);
        const op = if (signed) "fptosi" else "fptoui";
        const r = try self.freshReg();
        try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, op, dst_sc.name(), v });
        return .{ .reg = try self.normalizeInt(r, dst_ty) };
    }

    fn emitFloatFromInt(self: *FuncGen, operand: Air.Inst.Ref, dst_ty: Type) !Val {
        const dst_rep = self.mod.classifyType(dst_ty);
        if (dst_rep == .none) return .none;
        const src_ty = self.air.typeOf(operand, self.ip);
        const src_rep = self.mod.classifyType(src_ty);
        if (src_rep == .none) return .none;
        if (src_rep != .scalar or dst_rep != .scalar) {
            std.process.fatal("zig-pir: unsupported aggregate float_from_int conversion", .{});
        }
        const dst_sc = dst_rep.scalar;
        const v = (try self.resolveRef(operand)).expectReg();
        const signed = self.mod.isSignedInt(src_ty);
        const op = if (signed) "sitofp" else "uitofp";
        const r = try self.freshReg();
        try self.body.print("    {s} = {s}.{s} {s}\n", .{ r, op, dst_sc.name(), v });
        return .{ .reg = r };
    }

    // =========================================================================
    // Pointers, Structs, Slices, Arrays, Unions, Optionals, Errors
    // =========================================================================

    fn mulByConstPtrInt(self: *FuncGen, reg: []const u8, factor: u64) ![]const u8 {
        if (factor == 1) return reg;
        const r = try self.freshReg();
        try self.body.print("    {s} = mul.{s} {s}, {d}\n", .{ r, self.mod.ptr_int_ty.name(), reg, factor });
        return r;
    }

    fn emitPtrAddSub(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), is_sub: bool) !Val {
        const bin = self.air.extraData(Air.Bin, ty_pl.payload).data;
        const ptr_ty = ty_pl.ty;
        const elem_sz = ptr_ty.childType(self.zcu).abiSize(self.zcu);
        const base = (try self.resolveRef(bin.lhs)).expectReg();
        if (elem_sz == 0) return .{ .reg = base };
        const idx_ty = self.air.typeOf(bin.rhs, self.ip);
        const idx_raw = (try self.resolveRef(bin.rhs)).expectReg();
        var off = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        off = try self.mulByConstPtrInt(off, elem_sz);
        if (is_sub) {
            const neg = try self.freshReg();
            try self.body.print("    {s} = sub.{s} 0, {s}\n", .{ neg, self.mod.ptr_int_ty.name(), off });
            off = neg;
        }
        const r = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ r, self.mod.ptr_int_ty.name(), base, off });
        return .{ .reg = r };
    }

    fn emitPtrElemPtr(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl")) !Val {
        const bin = self.air.extraData(Air.Bin, ty_pl.payload).data;
        const ptr_ty = self.air.typeOf(bin.lhs, self.ip);
        const child = ptr_ty.childType(self.zcu);
        const elem_ty = switch (child.zigTypeTag(self.zcu)) {
            .array, .vector => child.childType(self.zcu),
            else => child,
        };
        const elem_sz = elem_ty.abiSize(self.zcu);
        const base = (try self.resolveRef(bin.lhs)).expectReg();
        if (elem_sz == 0) return .{ .reg = base };
        const idx_ty = self.air.typeOf(bin.rhs, self.ip);
        const idx_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        const off = try self.mulByConstPtrInt(idx, elem_sz);
        const r = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ r, self.mod.ptr_int_ty.name(), base, off });
        return .{ .reg = r };
    }

    fn emitSliceElemPtr(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl")) !Val {
        const bin = self.air.extraData(Air.Bin, ty_pl.payload).data;
        const slice_ty = self.air.typeOf(bin.lhs, self.ip);
        const elem_sz = slice_ty.childType(self.zcu).abiSize(self.zcu);
        const sl = (try self.resolveRef(bin.lhs)).expectReg();
        const base = try self.loadSlicePtr(sl);
        if (elem_sz == 0) return .{ .reg = base };
        const idx_ty = self.air.typeOf(bin.rhs, self.ip);
        const idx_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        const off = try self.mulByConstPtrInt(idx, elem_sz);
        const r = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ r, self.mod.ptr_int_ty.name(), base, off });
        return .{ .reg = r };
    }

    fn emitSliceElemVal(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), elem_ty: Type) !Val {
        const rep = self.mod.classifyType(elem_ty);
        if (rep == .none) return .none;
        const slice_ty = self.air.typeOf(bin.lhs, self.ip);
        const elem_sz = elem_ty.abiSize(self.zcu);
        const sl = (try self.resolveRef(bin.lhs)).expectReg();
        const base = try self.loadSlicePtr(sl);
        const idx_ty = self.air.typeOf(bin.rhs, self.ip);
        const idx_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        const off = try self.mulByConstPtrInt(idx, elem_sz);
        const ep = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ ep, self.mod.ptr_int_ty.name(), base, off });
        const elem_al = PirModule.alignForOffset(self.mod.ptrAlignBytes(slice_ty), elem_sz);
        return self.loadValueFromPtrEx(ep, elem_ty, @min(elem_al, self.mod.getAlignBytes(elem_ty)), slice_ty.isVolatilePtr(self.zcu));
    }

    fn emitVecElemFromNative(self: *FuncGen, vec_val: []const u8, vec_ty: Type, sc: ScalarTy, idx_ref: Air.Inst.Ref, elem_ty: Type) !Val {
        if (idx_ref.toInterned()) |idx_ip| {
            const idx_val = Value.fromInterned(idx_ip);
            var space: Value.BigIntSpace = undefined;
            const lane = idx_val.toBigInt(&space, self.zcu).toInt(u64) catch 0;
            const r = try self.freshReg();
            try self.body.print("    {s} = extract.{s} {s}, {d}\n", .{ r, sc.name(), vec_val, lane });
            return .{ .reg = r };
        }
        // Dynamic lane index into an SSA vector: spill vector to an entry slot and load element.
        const slot = try self.emitEntryAlloca(vec_ty.abiSize(self.zcu), self.mod.getAlignBytes(vec_ty));
        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ sc.name(), vec_val, slot, self.mod.getAlignBytes(vec_ty) });
        const idx_ty = self.air.typeOf(idx_ref, self.ip);
        const idx_raw = (try self.resolveRef(idx_ref)).expectReg();
        const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        const off = try self.mulByConstPtrInt(idx, elem_ty.abiSize(self.zcu));
        const ep = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ ep, self.mod.ptr_int_ty.name(), slot, off });
        return self.loadValueFromPtr(ep, elem_ty, self.mod.getAlignBytes(elem_ty));
    }

    fn emitArrayElemVal(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), elem_ty: Type) !Val {
        const rep = self.mod.classifyType(elem_ty);
        if (rep == .none) return .none;
        const lhs_ty = self.air.typeOf(bin.lhs, self.ip);
        const lhs_rep = self.mod.classifyType(lhs_ty);
        const arr_val = (try self.resolveRef(bin.lhs)).expectReg();
        if (lhs_rep == .scalar and lhs_rep.scalar.isVec()) {
            return self.emitVecElemFromNative(arr_val, lhs_ty, lhs_rep.scalar, bin.rhs, elem_ty);
        }
        const elem_sz = elem_ty.abiSize(self.zcu);
        const idx_ty = self.air.typeOf(bin.rhs, self.ip);
        const idx_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        const off = try self.mulByConstPtrInt(idx, elem_sz);
        const ep = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ ep, self.mod.ptr_int_ty.name(), arr_val, off });
        return self.loadValueFromPtr(ep, elem_ty, self.mod.getAlignBytes(elem_ty));
    }

    fn emitVecElemVal(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), elem_ty: Type) !Val {
        const vec_ty = self.air.typeOf(bin.lhs, self.ip);
        const vec_rep = self.mod.classifyType(vec_ty);
        if (vec_rep == .scalar and vec_rep.scalar.isVec()) {
            const vec_val = (try self.resolveRef(bin.lhs)).expectReg();
            return self.emitVecElemFromNative(vec_val, vec_ty, vec_rep.scalar, bin.rhs, elem_ty);
        }
        if (elem_ty.zigTypeTag(self.zcu) == .bool) {
            const vec_len = vec_ty.vectorLen(self.zcu);
            const vec_ptr = (try self.resolveRef(bin.lhs)).expectReg();
            const idx_ty = self.air.typeOf(bin.rhs, self.ip);
            const idx_raw = (try self.resolveRef(bin.rhs)).expectReg();
            const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
            const bit_idx = try self.emitBoolVecDynamicBitIndex(vec_len, idx);
            const byte_off = try self.freshReg();
            const bit_off_w = try self.freshReg();
            const bit_off = try self.freshReg();
            const bp = try self.freshReg();
            const b = try self.freshReg();
            const sh = try self.freshReg();
            const res = try self.freshReg();
            try self.body.print("    {s} = shr.{s} {s}, 3\n", .{ byte_off, self.mod.ptr_int_ty.name(), bit_idx });
            try self.body.print("    {s} = and.{s} {s}, 7\n", .{ bit_off_w, self.mod.ptr_int_ty.name(), bit_idx });
            try self.body.print("    {s} = trunc.i8 {s}\n", .{ bit_off, bit_off_w });
            try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ bp, self.mod.ptr_int_ty.name(), vec_ptr, byte_off });
            try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ b, bp });
            try self.body.print("    {s} = shr.i8 {s}, {s}\n", .{ sh, b, bit_off });
            try self.body.print("    {s} = and.i8 {s}, 1\n", .{ res, sh });
            return .{ .reg = res };
        }
        return self.emitArrayElemVal(bin, elem_ty);
    }

    fn emitVecStoreElem(self: *FuncGen, pl_op: @FieldType(Air.Inst.Data, "pl_op")) !Val {
        const extra = self.air.extraData(Air.Bin, pl_op.payload).data;
        const vec_ptr_ty = self.air.typeOf(pl_op.operand, self.ip);
        const vec_ty = vec_ptr_ty.childType(self.zcu);
        const elem_ty = vec_ty.childType(self.zcu);
        const elem_sz = elem_ty.abiSize(self.zcu);
        if (elem_sz == 0) return .none;
        const vec_ptr = (try self.resolveRef(pl_op.operand)).expectReg();
        const idx_ty = self.air.typeOf(extra.lhs, self.ip);
        const idx_raw = (try self.resolveRef(extra.lhs)).expectReg();
        const idx = try self.coerceIntWidth(idx_raw, idx_ty, self.mod.ptr_int_ty);
        if (elem_ty.zigTypeTag(self.zcu) == .bool) {
            const vec_len = vec_ty.vectorLen(self.zcu);
            const bit_idx = try self.emitBoolVecDynamicBitIndex(vec_len, idx);
            const eval = (try self.resolveRef(extra.rhs)).expectReg();
            const byte_off = try self.freshReg();
            const bit_off_w = try self.freshReg();
            const bit_off = try self.freshReg();
            const bp = try self.freshReg();
            const old_b = try self.freshReg();
            const mask = try self.freshReg();
            const inv_mask = try self.freshReg();
            const cleared = try self.freshReg();
            const bit1 = try self.freshReg();
            const sh = try self.freshReg();
            const new_b = try self.freshReg();
            try self.body.print("    {s} = shr.{s} {s}, 3\n", .{ byte_off, self.mod.ptr_int_ty.name(), bit_idx });
            try self.body.print("    {s} = and.{s} {s}, 7\n", .{ bit_off_w, self.mod.ptr_int_ty.name(), bit_idx });
            try self.body.print("    {s} = trunc.i8 {s}\n", .{ bit_off, bit_off_w });
            try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ bp, self.mod.ptr_int_ty.name(), vec_ptr, byte_off });
            try self.body.print("    {s} = load.i8 {s}, align 1\n", .{ old_b, bp });
            try self.body.print("    {s} = shl.i8 1, {s}\n", .{ mask, bit_off });
            try self.body.print("    {s} = xor.i8 {s}, -1\n", .{ inv_mask, mask });
            try self.body.print("    {s} = and.i8 {s}, {s}\n", .{ cleared, old_b, inv_mask });
            try self.body.print("    {s} = and.i8 {s}, 1\n", .{ bit1, eval });
            try self.body.print("    {s} = shl.i8 {s}, {s}\n", .{ sh, bit1, bit_off });
            try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ new_b, cleared, sh });
            try self.body.print("    store.i8 {s}, {s}, align 1\n", .{ new_b, bp });
            return .none;
        }
        const off = try self.mulByConstPtrInt(idx, elem_sz);
        const ep = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ ep, self.mod.ptr_int_ty.name(), vec_ptr, off });
        const eval = try self.resolveRef(extra.rhs);
        const elem_al = PirModule.alignForOffset(self.mod.ptrAlignBytes(vec_ptr_ty), elem_sz);
        try self.storeValueToPtrEx(ep, eval, elem_ty, @min(elem_al, self.mod.getAlignBytes(elem_ty)), vec_ptr_ty.isVolatilePtr(self.zcu));
        return .none;
    }

    fn loadValueFromPtr(self: *FuncGen, ptr: []const u8, ty: Type, align_bytes: u32) !Val {
        return self.loadValueFromPtrEx(ptr, ty, align_bytes, false);
    }

    fn loadValueFromPtrEx(self: *FuncGen, ptr: []const u8, ty: Type, align_bytes: u32, is_volatile: bool) !Val {
        const rep = self.mod.classifyType(ty);
        switch (rep) {
            .none => return .none,
            .scalar => |sc| {
                const r = try self.freshReg();
                const vol = if (is_volatile) " [volatile]" else "";
                try self.body.print("    {s} = load.{s} {s}, align {d}{s}\n", .{ r, sc.name(), ptr, @max(align_bytes, 1), vol });
                return .{ .reg = try self.normalizeInt(r, ty) };
            },
            .aggregate => {
                const dst = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
                try self.emitMemcpyEx(dst, ptr, ty.abiSize(self.zcu), @min(@max(align_bytes, 1), self.mod.getAlignBytes(ty)), is_volatile);
                return .{ .reg = dst };
            },
        }
    }

    fn storeValueToPtr(self: *FuncGen, ptr: []const u8, val: Val, ty: Type, align_bytes: u32) !void {
        return self.storeValueToPtrEx(ptr, val, ty, align_bytes, false);
    }

    fn storeValueToPtrEx(self: *FuncGen, ptr: []const u8, val: Val, ty: Type, align_bytes: u32, is_volatile: bool) !void {
        const rep = self.mod.classifyType(ty);
        switch (rep) {
            .none => {},
            .scalar => |sc| {
                const vol = if (is_volatile) " [volatile]" else "";
                try self.body.print("    store.{s} {s}, {s}, align {d}{s}\n", .{ sc.name(), val.expectReg(), ptr, @max(align_bytes, 1), vol });
            },
            .aggregate => {
                const src = val.expectReg();
                if (is_volatile or !std.mem.eql(u8, ptr, src)) {
                    try self.emitMemmoveEx(ptr, src, ty.abiSize(self.zcu), @min(@max(align_bytes, 1), self.mod.getAlignBytes(ty)), is_volatile);
                }
            },
        }
    }

    const MemSpan = struct {
        ptr: []const u8,
        len: ?[]const u8,
        elem_ty: Type,
        ptr_align: u32,
        is_volatile: bool,
    };

    fn resolveMemSpan(self: *FuncGen, ref: Air.Inst.Ref) !MemSpan {
        const ty = self.air.typeOf(ref, self.ip);
        const ptr_align = self.mod.ptrAlignBytes(ty);
        const is_volatile = ty.isVolatilePtr(self.zcu);
        const v = (try self.resolveRef(ref)).expectReg();
        if (ty.isSlice(self.zcu)) {
            return .{
                .ptr = try self.loadSlicePtr(v),
                .len = try self.loadSliceLen(v),
                .elem_ty = ty.childType(self.zcu),
                .ptr_align = ptr_align,
                .is_volatile = is_volatile,
            };
        }
        const child = ty.childType(self.zcu);
        switch (child.zigTypeTag(self.zcu)) {
            .array => {
                const c = try self.freshReg();
                try self.body.print("    {s} = const.{s} {d}\n", .{ c, self.mod.ptr_int_ty.name(), child.arrayLen(self.zcu) });
                return .{
                    .ptr = v,
                    .len = c,
                    .elem_ty = child.childType(self.zcu),
                    .ptr_align = ptr_align,
                    .is_volatile = is_volatile,
                };
            },
            .vector => {
                const c = try self.freshReg();
                try self.body.print("    {s} = const.{s} {d}\n", .{ c, self.mod.ptr_int_ty.name(), child.vectorLen(self.zcu) });
                return .{
                    .ptr = v,
                    .len = c,
                    .elem_ty = child.childType(self.zcu),
                    .ptr_align = ptr_align,
                    .is_volatile = is_volatile,
                };
            },
            else => {
                // Many-item pointer (`[*]T`): length comes from the other operand.
                return .{
                    .ptr = v,
                    .len = null,
                    .elem_ty = child,
                    .ptr_align = ptr_align,
                    .is_volatile = is_volatile,
                };
            },
        }
    }

    fn emitMemCopyOrMove(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), op: []const u8) !Val {
        const dst = try self.resolveMemSpan(bin.lhs);
        const src = try self.resolveMemSpan(bin.rhs);
        const elem_sz = dst.elem_ty.abiSize(self.zcu);
        if (elem_sz == 0) return .none;
        const len = dst.len orelse src.len.?;
        const bytes = try self.mulByConstPtrInt(len, elem_sz);
        const vol = if (dst.is_volatile or src.is_volatile) " [volatile]" else "";
        try self.body.print("    {s} {s}, {s}, {s}, align 1{s}\n", .{ op, dst.ptr, src.ptr, bytes, vol });
        return .none;
    }

    fn emitMemset(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op")) !Val {
        const dst = try self.resolveMemSpan(bin.lhs);
        const elem_ty = dst.elem_ty;
        const elem_sz = elem_ty.abiSize(self.zcu);
        if (elem_sz == 0) return .none;
        const dst_p = dst.ptr;
        const len = dst.len.?;
        const elem_val = try self.resolveRef(bin.rhs);

        if (elem_sz == 1 and self.mod.classifyType(elem_ty) == .scalar) {
            const vol = if (dst.is_volatile) " [volatile]" else "";
            try self.body.print("    memset {s}, {s}, {s}, align 1{s}\n", .{ dst_p, elem_val.expectReg(), len, vol });
            return .none;
        }
        // General loop for multi-byte element memset.
        const elem_al = @min(PirModule.alignForOffset(dst.ptr_align, elem_sz), self.mod.getAlignBytes(elem_ty));
        const hdr = try self.freshBlock("mset_h");
        const bdy = try self.freshBlock("mset_b");
        const ext = try self.freshBlock("mset_e");
        const idx_reg = try self.freshReg();
        try self.body.print("    jmp {s}(0)\n", .{hdr});
        try self.startBlockWithParam(hdr, idx_reg, self.mod.ptr_int_ty);
        const done = try self.freshReg();
        try self.body.print("    {s} = cmp_ge_u.{s} {s}, {s}\n", .{ done, self.mod.ptr_int_ty.name(), idx_reg, len });
        try self.body.print("    br {s}, {s}, {s}\n", .{ done, ext, bdy });

        try self.startBlock(bdy);
        const off = try self.mulByConstPtrInt(idx_reg, elem_sz);
        const ep = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ ep, self.mod.ptr_int_ty.name(), dst_p, off });
        try self.storeValueToPtrEx(ep, elem_val, elem_ty, elem_al, dst.is_volatile);
        const next_i = try self.freshReg();
        try self.body.print("    {s} = add.{s} {s}, 1\n", .{ next_i, self.mod.ptr_int_ty.name(), idx_reg });
        try self.body.print("    jmp {s}({s})\n", .{ hdr, next_i });

        try self.startBlock(ext);
        return .none;
    }

    fn emitStructFieldPtr(self: *FuncGen, struct_ptr_ref: Air.Inst.Ref, field_index: u32, dst_ptr_ty: Type) !Val {
        const ptr_agg_ty = self.air.typeOf(struct_ptr_ref, self.ip);
        const base = (try self.resolveRef(struct_ptr_ref)).expectReg();
        const byte_off = self.mod.fieldByteOffset(ptr_agg_ty, dst_ptr_ty, field_index);
        return .{ .reg = try self.emitPtrOffset(base, byte_off) };
    }

    fn emitAggFieldVal(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), field_ty: Type) !Val {
        const rep = self.mod.classifyType(field_ty);
        if (rep == .none) return .none;
        const extra = self.air.extraData(Air.StructField, ty_pl.payload).data;
        const agg_ty = self.air.typeOf(extra.struct_operand, self.ip);
        const agg_rep = self.mod.classifyType(agg_ty);
        if (agg_rep == .scalar and agg_rep.scalar.isVec()) {
            const v = (try self.resolveRef(extra.struct_operand)).expectReg();
            const r = try self.freshReg();
            try self.body.print("    {s} = extract.{s} {s}, {d}\n", .{ r, agg_rep.scalar.name(), v, extra.field_index });
            return .{ .reg = r };
        }
        // Fast path: extract lane directly from a native SIMD mask vector before bitpacking.
        if (agg_ty.zigTypeTag(self.zcu) == .vector and field_ty.zigTypeTag(self.zcu) == .bool) {
            if (extra.struct_operand.toIndex()) |sidx| {
                if (self.vec_mask_vals.get(sidx)) |vm| {
                    const lane_v = try self.freshReg();
                    const bit = try self.freshReg();
                    try self.body.print("    {s} = extract.{s} {s}, {d}\n", .{ lane_v, vm.vec_ty.name(), vm.reg, extra.field_index });
                    try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ bit, vm.vec_ty.vecElem().name(), lane_v });
                    return .{ .reg = bit };
                }
            }
        }
        const base = (try self.resolveRef(extra.struct_operand)).expectReg();
        if (agg_ty.zigTypeTag(self.zcu) == .vector and field_ty.zigTypeTag(self.zcu) == .bool) {
            return .{ .reg = try self.emitBoolVecLoadConstBit(base, agg_ty.vectorLen(self.zcu), extra.field_index) };
        }
        const byte_off: u64 = switch (agg_ty.zigTypeTag(self.zcu)) {
            .@"union" => self.mod.unionOffsets(agg_ty).payload_off,
            .array, .vector => agg_ty.childType(self.zcu).abiSize(self.zcu) * extra.field_index,
            else => agg_ty.structFieldOffset(extra.field_index, self.zcu),
        };
        const fp = try self.emitPtrOffset(base, byte_off);
        const fal = self.mod.fieldAlignBytes(agg_ty, extra.field_index, field_ty, self.mod.getAlignBytes(agg_ty), byte_off);
        return self.loadValueFromPtr(fp, field_ty, fal);
    }

    fn emitFieldParentPtr(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), dst_ptr_ty: Type) !Val {
        const extra = self.air.extraData(Air.FieldParentPtr, ty_pl.payload).data;
        const field_ptr_ty = self.air.typeOf(extra.field_ptr, self.ip);
        const fp = (try self.resolveRef(extra.field_ptr)).expectReg();
        const off = self.mod.fieldByteOffset(dst_ptr_ty, field_ptr_ty, extra.field_index);
        if (off == 0) return .{ .reg = fp };
        const neg_off: i64 = -@as(i64, @intCast(off));
        const r = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {d}\n", .{ r, self.mod.ptr_int_ty.name(), fp, neg_off });
        return .{ .reg = r };
    }

    fn loadSlicePtr(self: *FuncGen, slice_slot: []const u8) ![]const u8 {
        const r = try self.freshReg();
        try self.body.print("    {s} = load.ptr {s}, align {d}\n", .{ r, slice_slot, self.mod.ptr_bytes });
        return r;
    }

    fn loadSliceLen(self: *FuncGen, slice_slot: []const u8) ![]const u8 {
        const lp = try self.emitPtrOffset(slice_slot, self.mod.ptr_bytes);
        const r = try self.freshReg();
        try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, self.mod.ptr_int_ty.name(), lp, self.mod.ptr_bytes });
        return r;
    }

    fn emitSliceInit(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), slice_ty: Type) !Val {
        const bin = self.air.extraData(Air.Bin, ty_pl.payload).data;
        const p = (try self.resolveRef(bin.lhs)).expectReg();
        const len_raw = (try self.resolveRef(bin.rhs)).expectReg();
        const len_ty = self.air.typeOf(bin.rhs, self.ip);
        const len = try self.coerceIntWidth(len_raw, len_ty, self.mod.ptr_int_ty);

        const slot = try self.emitEntryAlloca(slice_ty.abiSize(self.zcu), @intCast(self.mod.ptr_bytes));
        try self.body.print("    store.ptr {s}, {s}, align {d}\n", .{ p, slot, self.mod.ptr_bytes });
        const lp = try self.emitPtrOffset(slot, self.mod.ptr_bytes);
        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ self.mod.ptr_int_ty.name(), len, lp, self.mod.ptr_bytes });
        return .{ .reg = slot };
    }

    fn emitAggregateInit(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), agg_ty: Type) !Val {
        if (!agg_ty.hasRuntimeBits(self.zcu)) return .none;
        // Native PIR SIMD vector construction via `splat.<V>` + `insert.<V>`.
        const agg_rep = self.mod.classifyType(agg_ty);
        if (agg_rep == .scalar and agg_rep.scalar.isVec()) {
            const sc = agg_rep.scalar;
            const len: usize = @intCast(agg_ty.vectorLen(self.zcu));
            const elems: []const Air.Inst.Ref = @ptrCast(self.air.extra.items[ty_pl.payload..][0..len]);
            const e0 = (try self.resolveRef(elems[0])).expectReg();
            var cur = try self.freshReg();
            try self.body.print("    {s} = splat.{s} {s}\n", .{ cur, sc.name(), e0 });
            for (elems[1..], 1..) |eref, idx| {
                const ek = (try self.resolveRef(eref)).expectReg();
                const nxt = try self.freshReg();
                try self.body.print("    {s} = insert.{s} {s}, {s}, {d}\n", .{ nxt, sc.name(), cur, ek, idx });
                cur = nxt;
            }
            return .{ .reg = cur };
        }

        const agg_al = self.mod.getAlignBytes(agg_ty);
        const slot = try self.emitEntryAlloca(agg_ty.abiSize(self.zcu), agg_al);

        switch (self.ip.indexToKey(agg_ty.toIntern())) {
            .struct_type => {
                const st = self.ip.loadStructType(agg_ty.toIntern());
                const n = st.field_types.len;
                const elems: []const Air.Inst.Ref = @ptrCast(self.air.extra.items[ty_pl.payload..][0..n]);
                const field_types = st.field_types.get(self.ip);
                const offsets = st.field_offsets.get(self.ip);
                var it = st.iterateRuntimeOrder(self.ip);
                while (it.next()) |fi| {
                    const fty = Type.fromInterned(field_types[fi]);
                    if (!fty.hasRuntimeBits(self.zcu)) continue;
                    const fval = try self.resolveRef(elems[fi]);
                    const off = offsets[fi];
                    const fp = try self.emitPtrOffset(slot, off);
                    const fal = self.mod.fieldAlignBytes(agg_ty, fi, fty, agg_al, off);
                    try self.storeValueToPtr(fp, fval, fty, fal);
                }
            },
            .tuple_type => |tup| {
                const n = tup.types.len;
                const elems: []const Air.Inst.Ref = @ptrCast(self.air.extra.items[ty_pl.payload..][0..n]);
                for (tup.types.get(self.ip), tup.values.get(self.ip), 0..) |fty_ip, fval_ip, fi| {
                    if (fval_ip != .none) continue;
                    const fty = Type.fromInterned(fty_ip);
                    if (!fty.hasRuntimeBits(self.zcu)) continue;
                    const fval = try self.resolveRef(elems[fi]);
                    const off = agg_ty.structFieldOffset(fi, self.zcu);
                    const fp = try self.emitPtrOffset(slot, off);
                    const fal = self.mod.fieldAlignBytes(agg_ty, fi, fty, agg_al, off);
                    try self.storeValueToPtr(fp, fval, fty, fal);
                }
            },
            .array_type => {
                const len: usize = @intCast(agg_ty.arrayLen(self.zcu));
                const elem_ty = agg_ty.childType(self.zcu);
                const elem_sz = elem_ty.abiSize(self.zcu);
                const elems: []const Air.Inst.Ref = @ptrCast(self.air.extra.items[ty_pl.payload..][0..len]);
                for (elems, 0..) |eref, idx| {
                    const eval = try self.resolveRef(eref);
                    const ep = try self.emitPtrOffset(slot, elem_sz * idx);
                    try self.storeValueToPtr(ep, eval, elem_ty, self.mod.getAlignBytes(elem_ty));
                }
                if (agg_ty.sentinel(self.zcu)) |sent| {
                    const sval = try self.materializeConst(sent.toIntern());
                    const sp = try self.emitPtrOffset(slot, elem_sz * len);
                    try self.storeValueToPtr(sp, sval, elem_ty, self.mod.getAlignBytes(elem_ty));
                }
            },
            .vector_type => {
                const len: usize = @intCast(agg_ty.vectorLen(self.zcu));
                const elem_ty = agg_ty.childType(self.zcu);
                const elems: []const Air.Inst.Ref = @ptrCast(self.air.extra.items[ty_pl.payload..][0..len]);
                if (elem_ty.zigTypeTag(self.zcu) == .bool) {
                    try self.emitZeroMem(slot, agg_ty.abiSize(self.zcu), agg_al);
                    for (elems, 0..) |eref, idx| {
                        const eval = (try self.resolveRef(eref)).expectReg();
                        try self.emitBoolVecStoreConstBit(slot, len, idx, eval, true);
                    }
                } else {
                    const elem_sz = elem_ty.abiSize(self.zcu);
                    for (elems, 0..) |eref, idx| {
                        const eval = try self.resolveRef(eref);
                        const ep = try self.emitPtrOffset(slot, elem_sz * idx);
                        try self.storeValueToPtr(ep, eval, elem_ty, self.mod.getAlignBytes(elem_ty));
                    }
                }
            },
            else => {},
        }
        return .{ .reg = slot };
    }

    fn emitSplat(self: *FuncGen, operand: Air.Inst.Ref, vec_ty: Type) !Val {
        const eval = try self.resolveRef(operand);
        const vec_rep = self.mod.classifyType(vec_ty);
        if (vec_rep == .scalar and vec_rep.scalar.isVec()) {
            const r = try self.freshReg();
            try self.body.print("    {s} = splat.{s} {s}\n", .{ r, vec_rep.scalar.name(), eval.expectReg() });
            return .{ .reg = r };
        }
        const vec_sz = vec_ty.abiSize(self.zcu);
        const vec_al = self.mod.getAlignBytes(vec_ty);
        const slot = try self.emitEntryAlloca(vec_sz, vec_al);
        const len: usize = @intCast(vec_ty.vectorLen(self.zcu));
        const elem_ty = vec_ty.childType(self.zcu);
        if (elem_ty.zigTypeTag(self.zcu) == .bool) {
            try self.emitZeroMem(slot, vec_sz, vec_al);
            const ev = eval.expectReg();
            for (0..len) |idx| {
                try self.emitBoolVecStoreConstBit(slot, len, idx, ev, true);
            }
            return .{ .reg = slot };
        }
        const elem_sz = elem_ty.abiSize(self.zcu);
        for (0..len) |idx| {
            const ep = try self.emitPtrOffset(slot, elem_sz * idx);
            try self.storeValueToPtr(ep, eval, elem_ty, self.mod.getAlignBytes(elem_ty));
        }
        return .{ .reg = slot };
    }

    fn emitUnionInit(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), union_ty: Type) !Val {
        if (!union_ty.hasRuntimeBits(self.zcu)) return .none;
        const extra = self.air.extraData(Air.UnionInit, ty_pl.payload).data;
        const offs = self.mod.unionOffsets(union_ty);
        const union_al = self.mod.getAlignBytes(union_ty);
        const slot = try self.emitEntryAlloca(union_ty.abiSize(self.zcu), union_al);
        const union_obj = self.zcu.typeToUnion(union_ty).?;
        const field_ty = Type.fromInterned(union_obj.field_types.get(self.ip)[extra.field_index]);

        if (field_ty.hasRuntimeBits(self.zcu)) {
            const init_val = try self.resolveRef(extra.init);
            const pp = try self.emitPtrOffset(slot, offs.payload_off);
            const fal = self.mod.fieldAlignBytes(union_ty, extra.field_index, field_ty, union_al, offs.payload_off);
            try self.storeValueToPtr(pp, init_val, field_ty, fal);
        }
        if (offs.tag_size > 0) {
            const tag_ty = union_ty.unionTagTypeRuntime(self.zcu).?;
            const tag_val = try self.pt.enumValueFieldIndex(tag_ty, extra.field_index);
            const tval = try self.materializeConst(tag_val.toIntern());
            const tp = try self.emitPtrOffset(slot, offs.tag_off);
            const tal = @min(PirModule.alignForOffset(union_al, offs.tag_off), self.mod.getAlignBytes(tag_ty));
            try self.storeValueToPtr(tp, tval, tag_ty, tal);
        }
        return .{ .reg = slot };
    }

    fn emitGetUnionTag(self: *FuncGen, operand: Air.Inst.Ref, tag_ty: Type) !Val {
        if (!tag_ty.hasRuntimeBits(self.zcu)) return .none;
        const union_ty = self.air.typeOf(operand, self.ip);
        const offs = self.mod.unionOffsets(union_ty);
        const u_slot = (try self.resolveRef(operand)).expectReg();
        const tp = try self.emitPtrOffset(u_slot, offs.tag_off);
        const tal = @min(PirModule.alignForOffset(self.mod.getAlignBytes(union_ty), offs.tag_off), self.mod.getAlignBytes(tag_ty));
        return self.loadValueFromPtr(tp, tag_ty, tal);
    }

    fn emitSetUnionTag(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op")) !Val {
        const union_ptr_ty = self.air.typeOf(bin.lhs, self.ip);
        const union_ty = union_ptr_ty.childType(self.zcu);
        const offs = self.mod.unionOffsets(union_ty);
        if (offs.tag_size == 0) return .none;
        const tag_ty = self.air.typeOf(bin.rhs, self.ip);
        const u_ptr = (try self.resolveRef(bin.lhs)).expectReg();
        const tval = try self.resolveRef(bin.rhs);
        const tp = try self.emitPtrOffset(u_ptr, offs.tag_off);
        const tal = @min(PirModule.alignForOffset(self.mod.ptrAlignBytes(union_ptr_ty), offs.tag_off), self.mod.getAlignBytes(tag_ty));
        try self.storeValueToPtrEx(tp, tval, tag_ty, tal, union_ptr_ty.isVolatilePtr(self.zcu));
        return .none;
    }

    fn emitUnionFromEnum(self: *FuncGen, operand: Air.Inst.Ref, union_ty: Type) !Val {
        if (!union_ty.hasRuntimeBits(self.zcu)) return .none;
        const tag_ty = self.air.typeOf(operand, self.ip);
        const offs = self.mod.unionOffsets(union_ty);
        const union_al = self.mod.getAlignBytes(union_ty);
        const slot = try self.emitEntryAlloca(union_ty.abiSize(self.zcu), union_al);
        if (offs.tag_size > 0) {
            const tval = try self.resolveRef(operand);
            const tp = try self.emitPtrOffset(slot, offs.tag_off);
            const tal = @min(PirModule.alignForOffset(union_al, offs.tag_off), self.mod.getAlignBytes(tag_ty));
            try self.storeValueToPtr(tp, tval, tag_ty, tal);
        }
        return .{ .reg = slot };
    }

    // ---- Optionals ----

    fn emitIsNull(self: *FuncGen, operand: Air.Inst.Ref, invert: bool, is_ptr: bool) !Val {
        const raw_ty = self.air.typeOf(operand, self.ip);
        const opt_ty = if (is_ptr) raw_ty.childType(self.zcu) else raw_ty;
        const v = (try self.resolveRef(operand)).expectReg();
        const op = if (invert) "cmp_ne" else "cmp_eq";
        const base_al = if (is_ptr) self.mod.ptrAlignBytes(raw_ty) else self.mod.getAlignBytes(opt_ty);
        const is_vol = is_ptr and raw_ty.isVolatilePtr(self.zcu);
        const vol = if (is_vol) " [volatile]" else "";

        switch (self.mod.classifyOptional(opt_ty)) {
            .ptr_like => {
                const p = if (is_ptr) blk: {
                    const lp = try self.freshReg();
                    const al = @min(base_al, @as(u32, @intCast(self.mod.ptr_bytes)));
                    try self.body.print("    {s} = load.ptr {s}, align {d}{s}\n", .{ lp, v, al, vol });
                    break :blk lp;
                } else v;
                const r = try self.freshReg();
                try self.body.print("    {s} = {s}.ptr {s}, 0\n", .{ r, op, p });
                return .{ .reg = r };
            },
            .error_set => {
                const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
                const code = if (is_ptr) blk: {
                    const lc = try self.freshReg();
                    const al = @min(base_al, @as(u32, @intCast(err_sc.byteSize(self.mod.ptr_bytes))));
                    try self.body.print("    {s} = load.{s} {s}, align {d}{s}\n", .{ lc, err_sc.name(), v, al, vol });
                    break :blk lc;
                } else v;
                const r = try self.freshReg();
                try self.body.print("    {s} = {s}.{s} {s}, 0\n", .{ r, op, err_sc.name(), code });
                return .{ .reg = r };
            },
            .slice_like => {
                // `?[]T` uses the slice's `ptr` at offset 0 as the null sentinel (no flag byte).
                const lp = try self.freshReg();
                const al = @min(base_al, @as(u32, @intCast(self.mod.ptr_bytes)));
                try self.body.print("    {s} = load.ptr {s}, align {d}{s}\n", .{ lp, v, al, vol });
                const r = try self.freshReg();
                try self.body.print("    {s} = {s}.ptr {s}, 0\n", .{ r, op, lp });
                return .{ .reg = r };
            },
            .opv_payload, .@"struct" => {
                // Non-sentinel optional: flag byte lives right after payload (offset = payload_ty.abiSize).
                const payload_ty = opt_ty.optionalChild(self.zcu);
                const flag_off = if (payload_ty.hasRuntimeBits(self.zcu)) payload_ty.abiSize(self.zcu) else 0;
                const fp = try self.emitPtrOffset(v, flag_off);
                const flag = try self.freshReg();
                try self.body.print("    {s} = load.i8 {s}, align 1{s}\n", .{ flag, fp, vol });
                const r = try self.freshReg();
                try self.body.print("    {s} = {s}.i8 {s}, 0\n", .{ r, op, flag });
                return .{ .reg = r };
            },
        }
    }

    fn emitOptionalPayload(self: *FuncGen, operand: Air.Inst.Ref, payload_ty: Type) !Val {
        const rep = self.mod.classifyType(payload_ty);
        if (rep == .none) return .none;
        const opt_ty = self.air.typeOf(operand, self.ip);
        const v = (try self.resolveRef(operand)).expectReg();
        return switch (self.mod.classifyOptional(opt_ty)) {
            .ptr_like, .error_set => .{ .reg = v },
            .opv_payload => .none,
            .slice_like, .@"struct" => self.loadValueFromPtr(v, payload_ty, @min(self.mod.getAlignBytes(opt_ty), self.mod.getAlignBytes(payload_ty))),
        };
    }

    fn emitOptionalPayloadPtrSet(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const ptr_ty = self.air.typeOf(operand, self.ip);
        const opt_ty = ptr_ty.childType(self.zcu);
        const v = (try self.resolveRef(operand)).expectReg();
        switch (self.mod.classifyOptional(opt_ty)) {
            .ptr_like, .error_set, .slice_like => {},
            .opv_payload, .@"struct" => {
                const payload_ty = opt_ty.optionalChild(self.zcu);
                const flag_off = if (payload_ty.hasRuntimeBits(self.zcu)) payload_ty.abiSize(self.zcu) else 0;
                const fp = try self.emitPtrOffset(v, flag_off);
                const vol = if (ptr_ty.isVolatilePtr(self.zcu)) " [volatile]" else "";
                try self.body.print("    store.i8 1, {s}, align 1{s}\n", .{ fp, vol });
            },
        }
        return .{ .reg = v };
    }

    fn emitWrapOptional(self: *FuncGen, operand: Air.Inst.Ref, opt_ty: Type) !Val {
        switch (self.mod.classifyOptional(opt_ty)) {
            .ptr_like, .error_set => return self.resolveRef(operand),
            .slice_like => {
                const payload_ty = opt_ty.optionalChild(self.zcu);
                const slot = try self.emitEntryAlloca(opt_ty.abiSize(self.zcu), self.mod.getAlignBytes(opt_ty));
                const pv = try self.resolveRef(operand);
                try self.storeValueToPtr(slot, pv, payload_ty, @min(self.mod.getAlignBytes(opt_ty), self.mod.getAlignBytes(payload_ty)));
                return .{ .reg = slot };
            },
            .opv_payload, .@"struct" => {
                const payload_ty = opt_ty.optionalChild(self.zcu);
                const slot = try self.emitEntryAlloca(opt_ty.abiSize(self.zcu), self.mod.getAlignBytes(opt_ty));
                if (payload_ty.hasRuntimeBits(self.zcu)) {
                    const pv = try self.resolveRef(operand);
                    try self.storeValueToPtr(slot, pv, payload_ty, @min(self.mod.getAlignBytes(opt_ty), self.mod.getAlignBytes(payload_ty)));
                }
                const flag_off = if (payload_ty.hasRuntimeBits(self.zcu)) payload_ty.abiSize(self.zcu) else 0;
                const fp = try self.emitPtrOffset(slot, flag_off);
                try self.body.print("    store.i8 1, {s}, align 1\n", .{fp});
                return .{ .reg = slot };
            },
        }
    }

    // ---- Error Unions ----

    fn loadErrUnionCode(self: *FuncGen, eu_ptr: []const u8, eu_ty: Type, base_align: u32, is_volatile: bool) ![]const u8 {
        const payload_ty = eu_ty.errorUnionPayload(self.zcu);
        const err_off = codegen.errUnionErrorOffset(payload_ty, self.zcu);
        const ep = try self.emitPtrOffset(eu_ptr, err_off);
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const err_al = @min(PirModule.alignForOffset(base_align, err_off), @as(u32, @intCast(err_sc.byteSize(self.mod.ptr_bytes))));
        const vol = if (is_volatile) " [volatile]" else "";
        const r = try self.freshReg();
        try self.body.print("    {s} = load.{s} {s}, align {d}{s}\n", .{
            r, err_sc.name(), ep, err_al, vol,
        });
        return r;
    }

    fn emitIsErr(self: *FuncGen, operand: Air.Inst.Ref, invert: bool, is_ptr: bool) !Val {
        const raw_ty = self.air.typeOf(operand, self.ip);
        const eu_ty = if (is_ptr) raw_ty.childType(self.zcu) else raw_ty;
        const eu_ptr = (try self.resolveRef(operand)).expectReg();
        const base_al = if (is_ptr) self.mod.ptrAlignBytes(raw_ty) else self.mod.getAlignBytes(eu_ty);
        const code = try self.loadErrUnionCode(eu_ptr, eu_ty, base_al, is_ptr and raw_ty.isVolatilePtr(self.zcu));
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const r = try self.freshReg();
        const op = if (invert) "cmp_eq" else "cmp_ne";
        try self.body.print("    {s} = {s}.{s} {s}, 0\n", .{ r, op, err_sc.name(), code });
        return .{ .reg = r };
    }

    fn emitUnwrapErrUnionPayload(self: *FuncGen, operand: Air.Inst.Ref, payload_ty: Type) !Val {
        if (!payload_ty.hasRuntimeBits(self.zcu)) return .none;
        const eu_ty = self.air.typeOf(operand, self.ip);
        const eu_ptr = (try self.resolveRef(operand)).expectReg();
        const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
        const pp = try self.emitPtrOffset(eu_ptr, pay_off);
        const pay_al = @min(PirModule.alignForOffset(self.mod.getAlignBytes(eu_ty), pay_off), self.mod.getAlignBytes(payload_ty));
        return self.loadValueFromPtr(pp, payload_ty, pay_al);
    }

    fn emitUnwrapErrUnionErr(self: *FuncGen, operand: Air.Inst.Ref, err_ty: Type) !Val {
        _ = err_ty;
        const eu_ty = self.air.typeOf(operand, self.ip);
        const eu_ptr = (try self.resolveRef(operand)).expectReg();
        return .{ .reg = try self.loadErrUnionCode(eu_ptr, eu_ty, self.mod.getAlignBytes(eu_ty), false) };
    }

    fn emitUnwrapErrUnionPayloadPtr(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const eu_ptr_ty = self.air.typeOf(operand, self.ip);
        const payload_ty = eu_ptr_ty.childType(self.zcu).errorUnionPayload(self.zcu);
        const eu_ptr = (try self.resolveRef(operand)).expectReg();
        const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
        return .{ .reg = try self.emitPtrOffset(eu_ptr, pay_off) };
    }

    fn emitUnwrapErrUnionErrPtr(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const eu_ptr_ty = self.air.typeOf(operand, self.ip);
        const payload_ty = eu_ptr_ty.childType(self.zcu).errorUnionPayload(self.zcu);
        const eu_ptr = (try self.resolveRef(operand)).expectReg();
        const err_off = codegen.errUnionErrorOffset(payload_ty, self.zcu);
        return .{ .reg = try self.emitPtrOffset(eu_ptr, err_off) };
    }

    fn emitErrUnionPayloadPtrSet(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const eu_ptr_ty = self.air.typeOf(operand, self.ip);
        const payload_ty = eu_ptr_ty.childType(self.zcu).errorUnionPayload(self.zcu);
        const eu_ptr = (try self.resolveRef(operand)).expectReg();
        const err_off = codegen.errUnionErrorOffset(payload_ty, self.zcu);
        const ep = try self.emitPtrOffset(eu_ptr, err_off);
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const err_al = @min(PirModule.alignForOffset(self.mod.ptrAlignBytes(eu_ptr_ty), err_off), @as(u32, @intCast(err_sc.byteSize(self.mod.ptr_bytes))));
        const vol = if (eu_ptr_ty.isVolatilePtr(self.zcu)) " [volatile]" else "";
        try self.body.print("    store.{s} 0, {s}, align {d}{s}\n", .{
            err_sc.name(), ep, err_al, vol,
        });
        const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
        return .{ .reg = try self.emitPtrOffset(eu_ptr, pay_off) };
    }

    fn emitWrapErrUnionPayload(self: *FuncGen, operand: Air.Inst.Ref, eu_ty: Type) !Val {
        const payload_ty = eu_ty.errorUnionPayload(self.zcu);
        const eu_al = self.mod.getAlignBytes(eu_ty);
        const slot = try self.emitEntryAlloca(eu_ty.abiSize(self.zcu), eu_al);
        const err_off = codegen.errUnionErrorOffset(payload_ty, self.zcu);
        const ep = try self.emitPtrOffset(slot, err_off);
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const err_al = @min(PirModule.alignForOffset(eu_al, err_off), @as(u32, @intCast(err_sc.byteSize(self.mod.ptr_bytes))));
        try self.body.print("    store.{s} 0, {s}, align {d}\n", .{
            err_sc.name(), ep, err_al,
        });
        if (payload_ty.hasRuntimeBits(self.zcu)) {
            const pv = try self.resolveRef(operand);
            const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
            const pp = try self.emitPtrOffset(slot, pay_off);
            const pay_al = @min(PirModule.alignForOffset(eu_al, pay_off), self.mod.getAlignBytes(payload_ty));
            try self.storeValueToPtr(pp, pv, payload_ty, pay_al);
        }
        return .{ .reg = slot };
    }

    fn emitWrapErrUnionErr(self: *FuncGen, operand: Air.Inst.Ref, eu_ty: Type) !Val {
        const payload_ty = eu_ty.errorUnionPayload(self.zcu);
        const eu_al = self.mod.getAlignBytes(eu_ty);
        const slot = try self.emitEntryAlloca(eu_ty.abiSize(self.zcu), eu_al);
        const err_off = codegen.errUnionErrorOffset(payload_ty, self.zcu);
        const ep = try self.emitPtrOffset(slot, err_off);
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const err_al = @min(PirModule.alignForOffset(eu_al, err_off), @as(u32, @intCast(err_sc.byteSize(self.mod.ptr_bytes))));
        const ev = (try self.resolveRef(operand)).expectReg();
        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{
            err_sc.name(), ev, ep, err_al,
        });
        return .{ .reg = slot };
    }

    fn emitTry(self: *FuncGen, inst: Air.Inst.Index, payload_ty: Type) !Val {
        const u = self.air.unwrapTry(inst);
        const eu_ty = self.air.typeOf(u.error_union, self.ip);
        const eu_ptr = (try self.resolveRef(u.error_union)).expectReg();
        const eu_al = self.mod.getAlignBytes(eu_ty);
        const code = try self.loadErrUnionCode(eu_ptr, eu_ty, eu_al, false);
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const is_err = try self.freshReg();
        try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ is_err, err_sc.name(), code });

        const err_blk = try self.freshBlock("try_err");
        const ok_blk = try self.freshBlock("try_ok");
        try self.body.print("    br {s}, {s}, {s}\n", .{ is_err, err_blk, ok_blk });

        try self.startBlock(err_blk);
        try self.emitBody(u.else_body);
        if (!self.terminated) {
            try self.body.writeAll("    unreachable\n");
            self.terminated = true;
        }

        try self.startBlock(ok_blk);
        if (!payload_ty.hasRuntimeBits(self.zcu)) return .none;
        const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
        const pp = try self.emitPtrOffset(eu_ptr, pay_off);
        const pay_al = @min(PirModule.alignForOffset(eu_al, pay_off), self.mod.getAlignBytes(payload_ty));
        return self.loadValueFromPtr(pp, payload_ty, pay_al);
    }

    fn emitTryPtr(self: *FuncGen, inst: Air.Inst.Index, payload_ptr_ty: Type) !Val {
        _ = payload_ptr_ty;
        const u = self.air.unwrapTryPtr(inst);
        const eu_ptr_ty = self.air.typeOf(u.error_union_ptr, self.ip);
        const eu_ty = eu_ptr_ty.childType(self.zcu);
        const eu_ptr = (try self.resolveRef(u.error_union_ptr)).expectReg();
        const code = try self.loadErrUnionCode(eu_ptr, eu_ty, self.mod.ptrAlignBytes(eu_ptr_ty), eu_ptr_ty.isVolatilePtr(self.zcu));
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const is_err = try self.freshReg();
        try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ is_err, err_sc.name(), code });

        const err_blk = try self.freshBlock("tryp_err");
        const ok_blk = try self.freshBlock("tryp_ok");
        try self.body.print("    br {s}, {s}, {s}\n", .{ is_err, err_blk, ok_blk });

        try self.startBlock(err_blk);
        try self.emitBody(u.else_body);
        if (!self.terminated) {
            try self.body.writeAll("    unreachable\n");
            self.terminated = true;
        }

        try self.startBlock(ok_blk);
        const payload_ty = eu_ty.errorUnionPayload(self.zcu);
        const pay_off = codegen.errUnionPayloadOffset(payload_ty, self.zcu);
        return .{ .reg = try self.emitPtrOffset(eu_ptr, pay_off) };
    }

    fn emitErrorName(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        self.mod.need_error_name_table = true;
        const code_raw = (try self.resolveRef(operand)).expectReg();
        const err_ty = self.air.typeOf(operand, self.ip);
        const code = try self.coerceIntWidth(code_raw, err_ty, self.mod.ptr_int_ty);
        const tbl = try self.freshReg();
        try self.body.print("    {s} = addr @__zig_errname_table\n", .{tbl});
        const off = try self.mulByConstPtrInt(code, self.mod.ptr_bytes * 2);
        const ep = try self.freshReg();
        try self.body.print("    {s} = ptr_add.{s} {s}, {s}\n", .{ ep, self.mod.ptr_int_ty.name(), tbl, off });
        const slot = try self.emitEntryAlloca(self.mod.ptr_bytes * 2, @intCast(self.mod.ptr_bytes));
        try self.emitMemcpy(slot, ep, self.mod.ptr_bytes * 2, @intCast(self.mod.ptr_bytes));
        return .{ .reg = slot };
    }

    fn emitTagName(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const enum_ty = self.air.typeOf(operand, self.ip);
        const sc = self.mod.classifyType(enum_ty).scalar;
        const v = (try self.resolveRef(operand)).expectReg();
        const slot = try self.emitEntryAlloca(self.mod.ptr_bytes * 2, @intCast(self.mod.ptr_bytes));
        const enum_info = self.ip.loadEnumType(enum_ty.toIntern());
        const names = enum_info.field_names.get(self.ip);
        const merge = try self.freshBlock("tagn_m");
        const def_blk = try self.freshBlock("tagn_def");

        // Emit PIR v1.0.0 multi-line switch over enum field values.
        const case_blks = try self.arena.alloc([]const u8, names.len);
        for (0..names.len) |idx| {
            case_blks[idx] = try self.freshBlock("tagn_c");
        }
        try self.body.print("    switch.{s} {s}, {s}\n", .{ sc.name(), v, def_blk });
        for (names, 0..) |_, idx| {
            const tv = try self.pt.enumValueFieldIndex(enum_ty, @intCast(idx));
            const tag_int = try self.pt.getCoerced(tv, enum_ty.backingIntType(self.zcu));
            const masked = self.mod.constValToMaskedU128(tag_int, sc);
            try self.body.writeAll("        .case ");
            try self.body.writeU128Lit(masked);
            try self.body.print(", {s}\n", .{case_blks[idx]});
        }
        try self.body.writeAll("    .endswitch\n");

        for (names, 0..) |name_nts, idx| {
            try self.startBlock(case_blks[idx]);
            const s = name_nts.toSlice(self.ip);
            // Register a deduplicated null-terminated string constant in auxiliary `.rodata`.
            const str_sym = try std.fmt.allocPrint(self.mod.arena, "__zig_tagstr_{d}_{d}", .{
                @backingInt(enum_ty.toIntern()), idx,
            });
            try self.mod.registerRodataBytesZ(str_sym, s);
            const a = try self.freshReg();
            try self.body.print("    {s} = addr ", .{a});
            try self.body.writeGlobalSym(str_sym);
            try self.body.writeByte('\n');
            try self.body.print("    store.ptr {s}, {s}, align {d}\n", .{ a, slot, self.mod.ptr_bytes });
            const lp = try self.emitPtrOffset(slot, self.mod.ptr_bytes);
            try self.body.print("    store.{s} {d}, {s}, align {d}\n", .{ self.mod.ptr_int_ty.name(), s.len, lp, self.mod.ptr_bytes });
            try self.body.print("    jmp {s}\n", .{merge});
        }
        try self.startBlock(def_blk);
        try self.body.writeAll("    unreachable\n");
        try self.startBlock(merge);
        return .{ .reg = slot };
    }

    fn emitIsNamedEnumValue(self: *FuncGen, operand: Air.Inst.Ref) !Val {
        const enum_ty = self.air.typeOf(operand, self.ip);
        const sc = self.mod.classifyType(enum_ty).scalar;
        const v = (try self.resolveRef(operand)).expectReg();
        const enum_info = self.ip.loadEnumType(enum_ty.toIntern());
        const names = enum_info.field_names.get(self.ip);
        var acc = try self.freshReg();
        try self.body.print("    {s} = const.i8 0\n", .{acc});
        for (0..names.len) |idx| {
            const tv = try self.pt.enumValueFieldIndex(enum_ty, @intCast(idx));
            const tag_int = try self.pt.getCoerced(tv, enum_ty.backingIntType(self.zcu));
            const c = try self.emitIntConst(tag_int, enum_ty.backingIntType(self.zcu), sc);
            const eq = try self.freshReg();
            const nx = try self.freshReg();
            try self.body.print("    {s} = cmp_eq.{s} {s}, {s}\n", .{ eq, sc.name(), v, c });
            try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ nx, acc, eq });
            acc = nx;
        }
        return .{ .reg = acc };
    }

    fn emitErrorSetHasValue(self: *FuncGen, ty_op: @FieldType(Air.Inst.Data, "ty_op")) !Val {
        const set_ty = ty_op.ty;
        const v = (try self.resolveRef(ty_op.operand)).expectReg();
        const err_sc = ScalarTy.intForBits(self.zcu.errorSetBits());
        const resolved_ty: Type = switch (self.ip.indexToKey(set_ty.toIntern())) {
            .inferred_error_set_type => |func_ip| blk: {
                const res = self.ip.funcIesResolvedUnordered(func_ip);
                if (res == .anyerror_type) {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ r, err_sc.name(), v });
                    return .{ .reg = r };
                }
                break :blk Type.fromInterned(res);
            },
            else => set_ty,
        };
        if (resolved_ty.toIntern() == .anyerror_type) {
            const r = try self.freshReg();
            try self.body.print("    {s} = cmp_ne.{s} {s}, 0\n", .{ r, err_sc.name(), v });
            return .{ .reg = r };
        }
        const names = resolved_ty.errorSetNames(self.zcu).get(self.ip);
        var acc = try self.freshReg();
        try self.body.print("    {s} = const.i8 0\n", .{acc});
        for (names) |ename| {
            const code = try self.pt.getErrorValue(ename);
            const eq = try self.freshReg();
            const nx = try self.freshReg();
            try self.body.print("    {s} = cmp_eq.{s} {s}, {d}\n", .{ eq, err_sc.name(), v, code });
            try self.body.print("    {s} = or.i8 {s}, {s}\n", .{ nx, acc, eq });
            acc = nx;
        }
        return .{ .reg = acc };
    }

    // =========================================================================
    // Control Flow: block, br, loop, cond_br, switch_br, loop_switch_br
    // =========================================================================

    fn emitBlock(self: *FuncGen, inst: Air.Inst.Index, ty: Type) !Val {
        const u = self.air.unwrapBlock(inst);
        return self.emitBlockCommon(inst, u.body, ty);
    }

    fn emitBlockCommon(self: *FuncGen, inst: Air.Inst.Index, body: []const Air.Inst.Index, ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        const merge_label = try self.freshBlock("blk_m");
        var target: BlockTarget = .{
            .label = merge_label,
            .result_rep = rep,
            .result_ty = ty,
        };
        switch (rep) {
            .none => {},
            .scalar => {
                target.scalar_param = try self.freshReg();
            },
            .aggregate => {
                target.agg_slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
            },
        }
        try self.block_targets.put(self.gpa, inst, target);

        try self.emitBody(body);

        const final_target = self.block_targets.get(inst).?;
        if (!self.terminated) {
            // Fallthrough (only valid for void/noreturn blocks if somehow reached).
            if (rep == .none) {
                try self.body.print("    jmp {s}\n", .{merge_label});
                self.terminated = true;
            } else {
                try self.body.writeAll("    unreachable\n");
                self.terminated = true;
            }
        }

        if (!final_target.has_incoming and rep != .none) {
            // Block never breaks (e.g., all paths return/trap/unreachable); remain terminated!
            return .none;
        }

        switch (rep) {
            .none => {
                if (final_target.has_incoming or ty.zigTypeTag(self.zcu) != .noreturn) {
                    try self.startBlock(merge_label);
                }
                return .none;
            },
            .scalar => |sc| {
                try self.startBlockWithParam(merge_label, final_target.scalar_param.?, sc);
                return .{ .reg = final_target.scalar_param.? };
            },
            .aggregate => {
                try self.startBlock(merge_label);
                return .{ .reg = final_target.agg_slot.? };
            },
        }
    }

    fn emitBr(self: *FuncGen, br_data: @FieldType(Air.Inst.Data, "br")) !Val {
        const tgt_ptr = self.block_targets.getPtr(br_data.block_inst).?;
        tgt_ptr.has_incoming = true;
        const tgt = tgt_ptr.*;
        switch (tgt.result_rep) {
            .none => {
                try self.body.print("    jmp {s}\n", .{tgt.label});
            },
            .scalar => {
                const v = (try self.resolveRef(br_data.operand)).expectReg();
                try self.body.print("    jmp {s}({s})\n", .{ tgt.label, v });
            },
            .aggregate => {
                const v = (try self.resolveRef(br_data.operand)).expectReg();
                const slot = tgt.agg_slot.?;
                if (!std.mem.eql(u8, slot, v)) {
                    try self.emitMemmove(slot, v, tgt.result_ty.abiSize(self.zcu), self.mod.getAlignBytes(tgt.result_ty));
                }
                try self.body.print("    jmp {s}\n", .{tgt.label});
            },
        }
        self.terminated = true;
        return .none;
    }

    fn emitLoop(self: *FuncGen, inst: Air.Inst.Index) !Val {
        const u = self.air.unwrapBlock(inst);
        const hdr = try self.freshBlock("loop");
        try self.loop_targets.put(self.gpa, inst, hdr);
        try self.body.print("    jmp {s}\n", .{hdr});
        try self.startBlock(hdr);
        try self.emitBody(u.body);
        if (!self.terminated) {
            try self.body.print("    jmp {s}\n", .{hdr});
            self.terminated = true;
        }
        return .none;
    }

    fn emitCondBr(self: *FuncGen, inst: Air.Inst.Index) !Val {
        const u = self.air.unwrapCondBr(inst);
        const cond = (try self.resolveRef(u.condition)).expectReg();
        const then_blk = try self.freshBlock("then");
        const else_blk = try self.freshBlock("else");
        try self.body.print("    br {s}, {s}, {s}\n", .{ cond, then_blk, else_blk });

        try self.startBlock(then_blk);
        try self.emitBody(u.then_body);
        if (!self.terminated) {
            try self.body.writeAll("    unreachable\n");
            self.terminated = true;
        }

        try self.startBlock(else_blk);
        try self.emitBody(u.else_body);
        if (!self.terminated) {
            try self.body.writeAll("    unreachable\n");
            self.terminated = true;
        }
        return .none;
    }

    fn emitSwitchBr(self: *FuncGen, inst: Air.Inst.Index, is_loop: bool) !Val {
        var sw = self.air.unwrapSwitch(inst);
        const op_ty = self.air.typeOf(sw.operand, self.ip);
        const sc = self.mod.classifyType(op_ty).scalar;
        const signed = self.mod.isSignedInt(op_ty);
        const init_val = (try self.resolveRef(sw.operand)).expectReg();

        var cond_val = init_val;
        if (is_loop) {
            const slot = try self.emitEntryAlloca(op_ty.abiSize(self.zcu), self.mod.getAlignBytes(op_ty));
            try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{
                sc.name(), init_val, slot, self.mod.getAlignBytes(op_ty),
            });
            const hdr = try self.freshBlock("lsw_hdr");
            try self.loop_switch_targets.put(self.gpa, inst, .{
                .hdr_label = hdr,
                .slot_ptr = slot,
                .op_ty = op_ty,
                .op_scalar = sc,
            });
            try self.body.print("    jmp {s}\n", .{hdr});
            try self.startBlock(hdr);
            const loaded = try self.freshReg();
            try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                loaded, sc.name(), slot, self.mod.getAlignBytes(op_ty),
            });
            cond_val = try self.normalizeInt(loaded, op_ty);
        }

        // Collect cases and labels.
        const CaseInfo = struct {
            label: []const u8,
            items: []const Air.Inst.Ref,
            ranges: []const [2]Air.Inst.Ref,
            body: []const Air.Inst.Index,
        };
        var cases: std.ArrayList(CaseInfo) = .empty;
        defer cases.deinit(self.gpa);

        var has_any_arm = false;
        var it = sw.iterateCases();
        while (it.next()) |c| {
            const lbl = try self.freshBlock("sw_c");
            if (c.items.len > 0 or c.ranges.len > 0) has_any_arm = true;
            try cases.append(self.gpa, .{
                .label = lbl,
                .items = c.items,
                .ranges = c.ranges,
                .body = c.body,
            });
        }
        const else_body = it.elseBody();
        const else_lbl = try self.freshBlock("sw_else");

        if (has_any_arm) {
            try self.body.print("    switch.{s} {s}, {s}\n", .{ sc.name(), cond_val, else_lbl });
            const range_dir = if (signed) ".range_s" else ".range_u";
            for (cases.items) |c| {
                for (c.items) |item_ref| {
                    try self.body.writeAll("        .case ");
                    if (signed) {
                        const sval = try self.constRefToSignedI128(item_ref, op_ty);
                        try self.body.writeI128Lit(sval);
                    } else {
                        const uval = try self.constRefToMaskedU128(item_ref, op_ty, sc);
                        try self.body.writeU128Lit(uval);
                    }
                    try self.body.print(", {s}\n", .{c.label});
                }
                for (c.ranges) |rng| {
                    try self.body.print("        {s} ", .{range_dir});
                    if (signed) {
                        const lo_s = try self.constRefToSignedI128(rng[0], op_ty);
                        const hi_s = try self.constRefToSignedI128(rng[1], op_ty);
                        try self.body.writeI128Lit(lo_s);
                        try self.body.writeAll(", ");
                        try self.body.writeI128Lit(hi_s);
                    } else {
                        const lo_u = try self.constRefToMaskedU128(rng[0], op_ty, sc);
                        const hi_u = try self.constRefToMaskedU128(rng[1], op_ty, sc);
                        try self.body.writeU128Lit(lo_u);
                        try self.body.writeAll(", ");
                        try self.body.writeU128Lit(hi_u);
                    }
                    try self.body.print(", {s}\n", .{c.label});
                }
            }
            try self.body.writeAll("    .endswitch\n");
        } else {
            try self.body.print("    jmp {s}\n", .{else_lbl});
        }
        self.terminated = true;

        for (cases.items) |c| {
            try self.startBlock(c.label);
            try self.emitBody(c.body);
            if (!self.terminated) {
                try self.body.writeAll("    unreachable\n");
                self.terminated = true;
            }
        }

        try self.startBlock(else_lbl);
        if (else_body.len > 0) {
            try self.emitBody(else_body);
        }
        if (!self.terminated) {
            try self.body.writeAll("    unreachable\n");
            self.terminated = true;
        }
        return .none;
    }

    fn emitSwitchDispatch(self: *FuncGen, br_data: @FieldType(Air.Inst.Data, "br")) !Val {
        const tgt = self.loop_switch_targets.get(br_data.block_inst).?;
        const next_val = (try self.resolveRef(br_data.operand)).expectReg();
        try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{
            tgt.op_scalar.name(), next_val, tgt.slot_ptr, self.mod.getAlignBytes(tgt.op_ty),
        });
        try self.body.print("    jmp {s}\n", .{tgt.hdr_label});
        self.terminated = true;
        return .none;
    }

    fn constRefToSignedI128(self: *FuncGen, ref: Air.Inst.Ref, op_ty: Type) !i128 {
        const ip_idx = ref.toInterned().?;
        const val = Value.fromInterned(ip_idx);
        const eff_val: Value = switch (self.ip.indexToKey(ip_idx)) {
            .enum_tag => |et| try self.pt.getCoerced(Value.fromInterned(et.int), op_ty.backingIntType(self.zcu)),
            else => val,
        };
        var space: Value.BigIntSpace = undefined;
        const big = eff_val.toBigInt(&space, self.zcu);
        return big.toInt(i128) catch unreachable;
    }

    fn constRefToMaskedU128(self: *FuncGen, ref: Air.Inst.Ref, op_ty: Type, sc: ScalarTy) !u128 {
        const ip_idx = ref.toInterned().?;
        const val = Value.fromInterned(ip_idx);
        switch (self.ip.indexToKey(ip_idx)) {
            .simple_value => |sv| return if (sv == .true) 1 else 0,
            .err => |err| return @intCast(try self.pt.getErrorValue(err.name)),
            .enum_tag => |et| {
                const tag_ty = op_ty.backingIntType(self.zcu);
                const coerced = try self.pt.getCoerced(Value.fromInterned(et.int), tag_ty);
                return self.mod.constValToMaskedU128(coerced, sc);
            },
            else => return self.mod.constValToMaskedU128(val, sc),
        }
    }

    // =========================================================================
    // Calls (Direct, Indirect, C ABI byval/retbuf, Variadic, Compiler-RT)
    // =========================================================================

    fn emitCall(self: *FuncGen, inst: Air.Inst.Index, ret_ty: Type) !Val {
        const tag = self.air.instructions.items(.tag)[@backingInt(inst)];
        const u = self.air.unwrapCall(inst);
        const callee_ty = self.air.typeOf(u.callee, self.ip);
        const fn_ty = if (callee_ty.zigTypeTag(self.zcu) == .pointer) callee_ty.childType(self.zcu) else callee_ty;
        const fn_info = self.zcu.typeToFunc(fn_ty).?;
        const is_c = PirModule.isCCallConv(fn_info.cc);
        const ret_rep = self.mod.classifyType(ret_ty);
        const ret_packed = if (is_c) self.mod.packedCAbiBacking(ret_ty) else null;

        // Check whether `.call_always_tail` can lower directly to PIR `tailcall`/`tailcall_indirect`.
        // Note: internal aggregate params pass a caller-frame copy slot pointer, so disallow
        // tailcall when any argument allocates a caller-frame slot that would dangle after pop.
        var can_tailcall = (tag == .call_always_tail) and !is_c and !fn_info.is_var_args and !self.is_c_cc;
        if (can_tailcall) {
            const ret_compat = switch (ret_rep) {
                .none => self.ret_rep == .none,
                .scalar => |sc| self.ret_rep == .scalar and self.ret_rep.scalar == sc,
                .aggregate => self.ret_rep == .aggregate and self.ret_cabi_packed == null,
            };
            if (!ret_compat) can_tailcall = false;
        }
        if (can_tailcall) {
            for (u.args) |arg_ref| {
                const arg_ty = self.air.typeOf(arg_ref, self.ip);
                if (self.mod.classifyType(arg_ty) == .aggregate) {
                    can_tailcall = false;
                    break;
                }
            }
        }

        // Determine direct symbol vs indirect function pointer.
        var direct_sym: ?[]const u8 = null;
        var indirect_ptr: ?[]const u8 = null;
        if (u.callee.toInterned()) |callee_ip| {
            switch (self.ip.indexToKey(callee_ip)) {
                .func => {
                    direct_sym = try self.mod.enqueueFunc(callee_ip);
                },
                .@"extern" => |ext| {
                    try self.mod.enqueueNav(ext.owner_nav);
                    direct_sym = try self.mod.getNavSymbol(ext.owner_nav);
                },
                .ptr => |p| switch (p.base_addr) {
                    .nav => |nav_idx| {
                        try self.mod.enqueueNav(nav_idx);
                        const nav = self.ip.getNav(nav_idx);
                        if (nav.resolved) |res| {
                            if (res.value != .none and (self.ip.indexToKey(res.value) == .func or self.ip.indexToKey(res.value) == .@"extern")) {
                                direct_sym = try self.mod.getNavSymbol(nav_idx);
                            }
                        }
                        if (direct_sym == null) indirect_ptr = (try self.resolveRef(u.callee)).expectReg();
                    },
                    .uav => |uav| {
                        const uty = Type.fromInterned(self.ip.typeOf(uav.val));
                        if (uty.zigTypeTag(self.zcu) == .@"fn") {
                            direct_sym = try self.mod.enqueueFunc(uav.val);
                        } else {
                            indirect_ptr = (try self.resolveRef(u.callee)).expectReg();
                        }
                    },
                    else => indirect_ptr = (try self.resolveRef(u.callee)).expectReg(),
                },
                else => indirect_ptr = (try self.resolveRef(u.callee)).expectReg(),
            }
        } else {
            indirect_ptr = (try self.resolveRef(u.callee)).expectReg();
        }

        // Check whether a direct symbol's declared signature differs from this call site's signature.
        var direct_alt_sig: ?[]const u8 = null;
        if (direct_sym) |sym| {
            const call_sig_def = try self.mod.formatFuncSig(fn_ty);
            if (self.mod.sym_declared_sig.get(sym)) |decl| {
                if (!std.mem.eql(u8, decl.sig_def, call_sig_def)) {
                    if (decl.is_c == is_c) {
                        direct_alt_sig = try self.mod.getOrRegisterSigRaw(call_sig_def);
                    } else {
                        // Calling convention mismatch: fall back to indirect call through symbol address.
                        const fp = try self.freshReg();
                        try self.body.print("    {s} = addr ", .{fp});
                        try self.body.writeGlobalSym(sym);
                        try self.body.writeByte('\n');
                        direct_sym = null;
                        indirect_ptr = fp;
                    }
                }
            }
        }

        // Prepare aggregate return buffer if needed (forward `%ret_out` directly on tailcall).
        var ret_slot: ?[]const u8 = null;
        if (ret_rep == .aggregate and ret_packed == null) {
            if (can_tailcall) {
                ret_slot = "%ret_out";
            } else {
                ret_slot = try self.emitEntryAlloca(ret_ty.abiSize(self.zcu), self.mod.getAlignBytes(ret_ty));
            }
        }

        // Evaluate all arguments before emitting the call line.
        const fixed_count = fn_info.param_types.len;
        const ArgItem = struct {
            reg: []const u8,
            c_byval_type: ?[]const u8 = null,
            vararg_scalar: ?ScalarTy = null,
        };
        var eval_args: std.ArrayList(ArgItem) = .empty;
        defer eval_args.deinit(self.gpa);

        for (u.args, 0..) |arg_ref, idx| {
            const arg_ty = self.air.typeOf(arg_ref, self.ip);
            const arg_rep = self.mod.classifyType(arg_ty);
            if (arg_rep == .none) continue;
            const val = (try self.resolveRef(arg_ref)).expectReg();
            const is_vararg = fn_info.is_var_args and idx >= fixed_count;
            switch (arg_rep) {
                .none => unreachable,
                .scalar => |sc| {
                    var arg_reg = val;
                    var out_sc = sc;
                    // C default argument promotions for variadic calls (float -> double, small int -> c_int).
                    if (is_vararg and is_c) {
                        const is_16bit_c_int = self.mod.target.cTypeByteSize(.int) == 2 or self.mod.ptr_bytes == 2;
                        if (sc == .f16 or sc == .f32) {
                            const w = try self.freshReg();
                            try self.body.print("    {s} = fpext.f64 {s}\n", .{ w, val });
                            arg_reg = w;
                            out_sc = .f64;
                        } else if (is_16bit_c_int) {
                            if (sc == .i8) {
                                arg_reg = try self.coerceIntScalar(val, sc, .i16, self.mod.isSignedInt(arg_ty));
                                out_sc = .i16;
                            }
                        } else if (sc == .i8 or sc == .i16) {
                            arg_reg = try self.coerceIntScalar(val, sc, .i32, self.mod.isSignedInt(arg_ty));
                            out_sc = .i32;
                        }
                    }
                    try eval_args.append(self.gpa, .{
                        .reg = arg_reg,
                        .vararg_scalar = if (is_vararg) out_sc else null,
                    });
                },
                .aggregate => {
                    if (is_c) {
                        if (self.mod.packedCAbiBacking(arg_ty)) |pb| {
                            // Packed struct/union <= 128 bits passes as its backing integer scalar in C ABI.
                            const loaded = try self.freshReg();
                            try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{
                                loaded, pb.sc.name(), val, self.mod.getAlignBytes(arg_ty),
                            });
                            var arg_reg = try self.normalizeInt(loaded, pb.backing_ty);
                            var out_sc = pb.sc;
                            if (is_vararg) {
                                const is_16bit_c_int = self.mod.target.cTypeByteSize(.int) == 2 or self.mod.ptr_bytes == 2;
                                if (is_16bit_c_int) {
                                    if (out_sc == .i8) {
                                        arg_reg = try self.coerceIntScalar(arg_reg, out_sc, .i16, self.mod.isSignedInt(pb.backing_ty));
                                        out_sc = .i16;
                                    }
                                } else if (out_sc == .i8 or out_sc == .i16) {
                                    arg_reg = try self.coerceIntScalar(arg_reg, out_sc, .i32, self.mod.isSignedInt(pb.backing_ty));
                                    out_sc = .i32;
                                }
                            }
                            try eval_args.append(self.gpa, .{
                                .reg = arg_reg,
                                .vararg_scalar = if (is_vararg) out_sc else null,
                            });
                            continue;
                        }
                    }
                    // Copy aggregate into a fresh temp slot so callee cannot mutate caller's variable.
                    const copy_slot = try self.emitEntryAlloca(arg_ty.abiSize(self.zcu), self.mod.getAlignBytes(arg_ty));
                    try self.emitMemcpy(copy_slot, val, arg_ty.abiSize(self.zcu), self.mod.getAlignBytes(arg_ty));
                    // Only annotate `: byval(@T)` on variadic argument positions (after `...`), never fixed params.
                    const byval_t: ?[]const u8 = if (is_c and is_vararg) try self.mod.getOrRegisterCAbiType(arg_ty) else null;
                    try eval_args.append(self.gpa, .{
                        .reg = copy_slot,
                        .c_byval_type = byval_t,
                    });
                },
            }
        }

        // Emit call / call_indirect / tailcall / tailcall_indirect.
        var res_reg: ?[]const u8 = null;
        try self.body.writeAll("    ");
        if (!can_tailcall and (ret_rep == .scalar or ret_packed != null)) {
            res_reg = try self.freshReg();
            try self.body.print("{s} = ", .{res_reg.?});
        }
        if (direct_sym) |sym| {
            try self.body.writeAll(if (can_tailcall) "tailcall " else "call ");
            try self.body.writeGlobalSym(sym);
            if (direct_alt_sig) |alt| {
                try self.body.writeAll(" : ");
                try self.body.writeGlobalSym(alt);
            }
            try self.body.writeByte('(');
        } else {
            const sig_name = try self.mod.getOrRegisterSig(fn_ty);
            try self.body.writeAll(if (can_tailcall) "tailcall_indirect " else "call_indirect ");
            try self.body.writeGlobalSym(sig_name);
            try self.body.print(", {s}(", .{indirect_ptr.?});
        }

        var first = true;
        if (ret_slot) |rs| {
            try self.body.writeAll(rs);
            first = false;
        }
        for (eval_args.items) |ai| {
            if (!first) try self.body.writeAll(", ");
            first = false;
            try self.body.writeAll(ai.reg);
            if (ai.vararg_scalar) |vs| {
                // PIR allows bare SSA regs in varargs (type is known from SSA def),
                // and requires explicit tag for byval structs.
                _ = vs;
            } else if (ai.c_byval_type) |bt| {
                try self.body.writeAll(": byval(");
                try self.body.writeGlobalSym(bt);
                try self.body.writeByte(')');
            }
        }
        try self.body.writeAll(")\n");

        if (can_tailcall) {
            self.terminated = true;
            return .none;
        }
        if (ret_ty.zigTypeTag(self.zcu) == .noreturn) {
            try self.body.writeAll("    unreachable\n");
            self.terminated = true;
            return .none;
        }
        if (ret_packed) |pb| {
            const out_slot = try self.emitEntryAlloca(ret_ty.abiSize(self.zcu), self.mod.getAlignBytes(ret_ty));
            try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{
                pb.sc.name(), res_reg.?, out_slot, self.mod.getAlignBytes(ret_ty),
            });
            return .{ .reg = out_slot };
        }
        if (ret_slot) |rs| return .{ .reg = rs };
        if (res_reg) |rr| return .{ .reg = rr };
        return .none;
    }

    fn emitCompilerRtCall(self: *FuncGen, inst: Air.Inst.Index, ret_ty: Type) !Val {
        const u = self.air.unwrapCompilerRtCall(inst);
        const fname = @tagName(u.func);
        const ret_rep = self.mod.classifyType(ret_ty);

        var decl = Buf.init(self.gpa);
        defer decl.deinit();
        var sig_buf = Buf.init(self.gpa);
        defer sig_buf.deinit();
        try decl.print(".proc extern @{s} (", .{fname});
        try sig_buf.writeByte('(');
        var arg_regs: std.ArrayList([]const u8) = .empty;
        defer arg_regs.deinit(self.gpa);

        var ret_slot: ?[]const u8 = null;
        var first = true;
        if (ret_rep == .aggregate) {
            const rs = try self.emitEntryAlloca(ret_ty.abiSize(self.zcu), self.mod.getAlignBytes(ret_ty));
            ret_slot = rs;
            try arg_regs.append(self.gpa, rs);
            const tname = try self.mod.getOrRegisterCAbiType(ret_ty);
            try decl.writeAll("%ret_out: retbuf(");
            try decl.writeGlobalSym(tname);
            try decl.writeAll(") noalias");
            try sig_buf.writeAll("retbuf(");
            try sig_buf.writeGlobalSym(tname);
            try sig_buf.writeAll(") noalias");
            first = false;
        }
        for (u.args, 0..) |aref, idx| {
            const aty = self.air.typeOf(aref, self.ip);
            const arep = self.mod.classifyType(aty);
            if (arep == .none) continue;
            const r = (try self.resolveRef(aref)).expectReg();
            if (!first) {
                try decl.writeAll(", ");
                try sig_buf.writeAll(", ");
            }
            first = false;
            switch (arep) {
                .none => unreachable,
                .scalar => |sc| {
                    try arg_regs.append(self.gpa, r);
                    try decl.print("%a{d}: {s}", .{ idx, sc.name() });
                    try self.mod.writeSmallIntExtParamAttr(&decl, aty, sc);
                    try sig_buf.writeAll(sc.name());
                    try self.mod.writeSmallIntExtParamAttr(&sig_buf, aty, sc);
                },
                .aggregate => {
                    const copy_slot = try self.emitEntryAlloca(aty.abiSize(self.zcu), self.mod.getAlignBytes(aty));
                    try self.emitMemcpy(copy_slot, r, aty.abiSize(self.zcu), self.mod.getAlignBytes(aty));
                    try arg_regs.append(self.gpa, copy_slot);
                    const tname = try self.mod.getOrRegisterCAbiType(aty);
                    try decl.print("%a{d}: byval(", .{idx});
                    try decl.writeGlobalSym(tname);
                    try decl.writeAll(") noalias");
                    try sig_buf.writeAll("byval(");
                    try sig_buf.writeGlobalSym(tname);
                    try sig_buf.writeAll(") noalias");
                },
            }
        }
        try decl.writeAll(") : ");
        try sig_buf.writeAll(") : ");
        switch (ret_rep) {
            .scalar => |s| {
                try decl.writeAll(s.name());
                try sig_buf.writeAll(s.name());
            },
            .none, .aggregate => {
                try decl.writeAll("void");
                try sig_buf.writeAll("void");
            },
        }
        try decl.writeAll(", cc \"c\"");
        try sig_buf.writeAll(", cc \"c\"");
        if (ret_rep == .scalar) {
            try self.mod.writeSmallIntExtRetAttr(&decl, ret_ty, ret_rep.scalar);
            try self.mod.writeSmallIntExtRetAttr(&sig_buf, ret_ty, ret_rep.scalar);
        }
        try self.mod.registerHelperExtern(fname, decl.items(), sig_buf.items(), true);

        const res_reg: ?[]const u8 = if (ret_rep == .scalar) try self.freshReg() else null;
        try self.emitDirectHelperCall(res_reg, fname, sig_buf.items(), arg_regs.items);
        if (ret_slot) |rs| return .{ .reg = rs };
        if (res_reg) |rr| return .{ .reg = rr };
        return .none;
    }

    // =========================================================================
    // Atomics & C Varargs
    // =========================================================================

    fn pirMemOrder(order: std.lang.AtomicOrder) []const u8 {
        return switch (order) {
            .unordered, .monotonic => "relaxed",
            .acquire => "acquire",
            .release => "release",
            .acq_rel => "acq_rel",
            .seq_cst => "seq_cst",
        };
    }

    fn atomicIntScalar(sc: ScalarTy) ScalarTy {
        return switch (sc) {
            .f16 => .i16,
            .f32 => .i32,
            .f64 => .i64,
            else => sc,
        };
    }

    fn atomicCarrierScalar(self: *const FuncGen, ty: Type, rep: PirRep) ScalarTy {
        return switch (rep) {
            .aggregate => ScalarTy.intForBits(ty.abiSize(self.zcu) * 8),
            .scalar => |sc| atomicIntScalar(sc),
            .none => unreachable,
        };
    }

    fn emitAtomicValToInt(self: *FuncGen, val_reg: []const u8, ty: Type, rep: PirRep, int_sc: ScalarTy) ![]const u8 {
        return switch (rep) {
            .aggregate => {
                const r = try self.freshReg();
                try self.body.print("    {s} = load.{s} {s}, align {d}\n", .{ r, int_sc.name(), val_reg, self.mod.getAlignBytes(ty) });
                return r;
            },
            .scalar => |sc| {
                if (sc.isFloat()) {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = bitcast.{s} {s}\n", .{ r, int_sc.name(), val_reg });
                    return r;
                }
                return val_reg;
            },
            .none => unreachable,
        };
    }

    fn emitAtomicIntToVal(self: *FuncGen, int_reg: []const u8, ty: Type, rep: PirRep, int_sc: ScalarTy) ![]const u8 {
        return switch (rep) {
            .aggregate => {
                const slot = try self.emitEntryAlloca(ty.abiSize(self.zcu), self.mod.getAlignBytes(ty));
                try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ int_sc.name(), int_reg, slot, self.mod.getAlignBytes(ty) });
                return slot;
            },
            .scalar => |sc| {
                if (sc.isFloat()) {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = bitcast.{s} {s}\n", .{ r, sc.name(), int_reg });
                    return r;
                }
                return try self.normalizeInt(int_reg, ty);
            },
            .none => unreachable,
        };
    }

    fn emitAtomicLoad(self: *FuncGen, al: @FieldType(Air.Inst.Data, "atomic_load"), ty: Type) !Val {
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const ptr = (try self.resolveRef(al.ptr)).expectReg();
        const isc = self.atomicCarrierScalar(ty, rep);
        const raw = try self.freshReg();
        try self.body.print("    {s} = atomic_load.{s} {s} [{s}]\n", .{ raw, isc.name(), ptr, pirMemOrder(al.order) });
        return .{ .reg = try self.emitAtomicIntToVal(raw, ty, rep, isc) };
    }

    fn emitAtomicStore(self: *FuncGen, bin: @FieldType(Air.Inst.Data, "bin_op"), ord: []const u8) !Val {
        const val_ty = self.air.typeOf(bin.rhs, self.ip);
        const rep = self.mod.classifyType(val_ty);
        if (rep == .none) return .none;
        const ptr = (try self.resolveRef(bin.lhs)).expectReg();
        const val = (try self.resolveRef(bin.rhs)).expectReg();
        const isc = self.atomicCarrierScalar(val_ty, rep);
        const raw = try self.emitAtomicValToInt(val, val_ty, rep, isc);
        try self.body.print("    atomic_store.{s} {s}, {s} [{s}]\n", .{ isc.name(), raw, ptr, ord });
        return .none;
    }

    fn emitAtomicRmw(self: *FuncGen, pl_op: @FieldType(Air.Inst.Data, "pl_op"), ty: Type) !Val {
        const extra = self.air.extraData(Air.AtomicRmw, pl_op.payload).data;
        const rep = self.mod.classifyType(ty);
        if (rep == .none) return .none;
        const ptr = (try self.resolveRef(pl_op.operand)).expectReg();
        const val_raw = (try self.resolveRef(extra.operand)).expectReg();
        const ord = pirMemOrder(extra.ordering());
        const is_agg = (rep == .aggregate);
        const is_float = (!is_agg and rep.scalar.isFloat());
        const sc = self.atomicCarrierScalar(ty, rep);

        if (is_float) {
            const fsc = rep.scalar;
            if (extra.op() == .Xchg) {
                const val_bits = try self.emitAtomicValToInt(val_raw, ty, rep, sc);
                const old_bits = try self.freshReg();
                try self.body.print("    {s} = atomic_rmw.xchg.{s} {s}, {s} [{s}]\n", .{ old_bits, sc.name(), ptr, val_bits, ord });
                return .{ .reg = try self.emitAtomicIntToVal(old_bits, ty, rep, sc) };
            }
            const hdr = try self.freshBlock("rmw_fcas");
            const exit_b = try self.freshBlock("rmw_fdone");
            const init_old = try self.freshReg();
            try self.body.print("    {s} = atomic_load.{s} {s} [relaxed]\n", .{ init_old, sc.name(), ptr });
            try self.body.print("    jmp {s}({s})\n", .{ hdr, init_old });
            const cur = try self.freshReg();
            try self.startBlockWithParam(hdr, cur, sc);
            const cur_f = try self.emitAtomicIntToVal(cur, ty, rep, sc);
            const next_f = try self.freshReg();
            const fop = switch (extra.op()) {
                .Add => "fadd",
                .Sub => "fsub",
                .Min => "fmin",
                .Max => "fmax",
                else => unreachable,
            };
            try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ next_f, fop, fsc.name(), cur_f, val_raw });
            const next_bits = try self.emitAtomicValToInt(next_f, ty, rep, sc);
            const fail_ord = if (extra.ordering() == .release or extra.ordering() == .acq_rel) "relaxed" else ord;
            const prev = try self.freshReg();
            const ok = try self.freshReg();
            try self.body.print("    {s}, {s} = atomic_cmpxchg.{s} {s}, {s}, {s} [{s}, {s}]\n", .{
                prev, ok, sc.name(), ptr, cur, next_bits, ord, fail_ord,
            });
            const res_bits = try self.freshReg();
            try self.body.print("    br {s}, {s}({s}), {s}({s})\n", .{ ok, exit_b, prev, hdr, prev });
            try self.startBlockWithParam(exit_b, res_bits, sc);
            return .{ .reg = try self.emitAtomicIntToVal(res_bits, ty, rep, sc) };
        }

        const val = try self.emitAtomicValToInt(val_raw, ty, rep, sc);
        const bits = self.mod.intBitWidth(ty);
        const signed = self.mod.isSignedInt(ty);
        const is_nonpow2_int = !is_agg and bits > 0 and bits < sc.bitWidth(self.mod.ptr_bits);
        const pir_op: ?[]const u8 = switch (extra.op()) {
            .Xchg => "xchg",
            .Add => if (is_nonpow2_int) null else "add",
            .Sub => if (is_nonpow2_int) null else "sub",
            .And => "and",
            .Or => "or",
            .Xor => "xor",
            .Nand => if (is_nonpow2_int) null else "nand",
            .Min => if (is_nonpow2_int or is_agg) null else if (signed) "min_s" else "min_u",
            .Max => if (is_nonpow2_int or is_agg) null else if (signed) "max_s" else "max_u",
        };
        if (pir_op) |op| {
            const r = try self.freshReg();
            try self.body.print("    {s} = atomic_rmw.{s}.{s} {s}, {s} [{s}]\n", .{ r, op, sc.name(), ptr, val, ord });
            return .{ .reg = try self.emitAtomicIntToVal(r, ty, rep, sc) };
        }
        // Emulate non-pow2 integer RMW via CAS loop.
        const hdr = try self.freshBlock("rmw_cas");
        const exit_b = try self.freshBlock("rmw_done");
        const init_old = try self.freshReg();
        try self.body.print("    {s} = atomic_load.{s} {s} [relaxed]\n", .{ init_old, sc.name(), ptr });
        try self.body.print("    jmp {s}({s})\n", .{ hdr, init_old });
        const cur = try self.freshReg();
        try self.startBlockWithParam(hdr, cur, sc);
        const cur_norm = try self.normalizeInt(cur, ty);
        const next_val = try self.freshReg();
        switch (extra.op()) {
            .Add => try self.body.print("    {s} = add.{s} {s}, {s}\n", .{ next_val, sc.name(), cur_norm, val }),
            .Sub => try self.body.print("    {s} = sub.{s} {s}, {s}\n", .{ next_val, sc.name(), cur_norm, val }),
            .Nand => {
                const a = try self.freshReg();
                try self.body.print("    {s} = and.{s} {s}, {s}\n", .{ a, sc.name(), cur_norm, val });
                try self.body.print("    {s} = not.{s} {s}\n", .{ next_val, sc.name(), a });
            },
            .Min => {
                try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ next_val, if (signed) "min_s" else "min_u", sc.name(), val, cur_norm });
            },
            .Max => {
                try self.body.print("    {s} = {s}.{s} {s}, {s}\n", .{ next_val, if (signed) "max_s" else "max_u", sc.name(), val, cur_norm });
            },
            else => unreachable,
        }
        const next_norm = try self.normalizeInt(next_val, ty);
        const fail_ord = if (extra.ordering() == .release or extra.ordering() == .acq_rel) "relaxed" else ord;
        const prev = try self.freshReg();
        const ok = try self.freshReg();
        try self.body.print("    {s}, {s} = atomic_cmpxchg.{s} {s}, {s}, {s} [{s}, {s}]\n", .{
            prev, ok, sc.name(), ptr, cur, next_norm, ord, fail_ord,
        });
        const res = try self.freshReg();
        try self.body.print("    br {s}, {s}({s}), {s}({s})\n", .{ ok, exit_b, prev, hdr, prev });
        try self.startBlockWithParam(exit_b, res, sc);
        return .{ .reg = try self.emitAtomicIntToVal(res, ty, rep, sc) };
    }

    fn emitCmpxchg(self: *FuncGen, ty_pl: @FieldType(Air.Inst.Data, "ty_pl"), opt_ty: Type, is_weak: bool) !Val {
        _ = is_weak;
        const extra = self.air.extraData(Air.Cmpxchg, ty_pl.payload).data;
        const child_ty = opt_ty.optionalChild(self.zcu);
        const child_rep = self.mod.classifyType(child_ty);
        const sc = self.atomicCarrierScalar(child_ty, child_rep);
        const ptr = (try self.resolveRef(extra.ptr)).expectReg();
        const exp_raw = (try self.resolveRef(extra.expected_value)).expectReg();
        const new_raw = (try self.resolveRef(extra.new_value)).expectReg();
        const exp = try self.emitAtomicValToInt(exp_raw, child_ty, child_rep, sc);
        const new_v = try self.emitAtomicValToInt(new_raw, child_ty, child_rep, sc);
        const succ_ord = pirMemOrder(extra.successOrder());
        const fail_ord = pirMemOrder(extra.failureOrder());

        const old_r = try self.freshReg();
        const ok_r = try self.freshReg();
        try self.body.print("    {s}, {s} = atomic_cmpxchg.{s} {s}, {s}, {s} [{s}, {s}]\n", .{
            old_r, ok_r, sc.name(), ptr, exp, new_v, succ_ord, fail_ord,
        });

        // Result of Zig cmpxchg is `?T`: null if succeeded (ok == 1), else old_r (ok == 0)!
        switch (self.mod.classifyOptional(opt_ty)) {
            .ptr_like => {
                const null_p = try self.freshReg();
                const res = try self.freshReg();
                try self.body.print("    {s} = const.ptr 0\n", .{null_p});
                try self.body.print("    {s} = select.ptr {s}, {s}, {s}\n", .{ res, ok_r, null_p, old_r });
                return .{ .reg = res };
            },
            .error_set => {
                const res = try self.freshReg();
                try self.body.print("    {s} = select.{s} {s}, 0, {s}\n", .{ res, sc.name(), ok_r, old_r });
                return .{ .reg = res };
            },
            else => {
                const slot = try self.emitEntryAlloca(opt_ty.abiSize(self.zcu), self.mod.getAlignBytes(opt_ty));
                try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{ sc.name(), old_r, slot, self.mod.getAlignBytes(child_ty) });
                const flag_off = child_ty.abiSize(self.zcu);
                const fp = try self.emitPtrOffset(slot, flag_off);
                const not_ok = try self.freshReg();
                try self.body.print("    {s} = xor.i8 {s}, 1\n", .{ not_ok, ok_r });
                try self.body.print("    store.i8 {s}, {s}, align 1\n", .{ not_ok, fp });
                return .{ .reg = slot };
            },
        }
    }

    fn emitVaArg(self: *FuncGen, ap_ref: Air.Inst.Ref, dst_ty: Type) !Val {
        const rep = self.mod.classifyType(dst_ty);
        if (rep == .none) return .none;
        const ap = (try self.resolveRef(ap_ref)).expectReg();
        switch (rep) {
            .none => return .none,
            .scalar => |sc| {
                const r = try self.freshReg();
                try self.body.print("    {s} = va_arg.{s} {s}\n", .{ r, sc.name(), ap });
                return .{ .reg = try self.normalizeInt(r, dst_ty) };
            },
            .aggregate => {
                if (self.mod.packedCAbiBacking(dst_ty)) |pb| {
                    const r = try self.freshReg();
                    try self.body.print("    {s} = va_arg.{s} {s}\n", .{ r, pb.sc.name(), ap });
                    const norm = try self.normalizeInt(r, pb.backing_ty);
                    const slot = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
                    try self.body.print("    store.{s} {s}, {s}, align {d}\n", .{
                        pb.sc.name(), norm, slot, self.mod.getAlignBytes(dst_ty),
                    });
                    return .{ .reg = slot };
                }
                const tname = try self.mod.getOrRegisterCAbiType(dst_ty);
                const slot = try self.emitEntryAlloca(dst_ty.abiSize(self.zcu), self.mod.getAlignBytes(dst_ty));
                try self.body.writeAll("    va_arg_buf ");
                try self.body.writeGlobalSym(tname);
                try self.body.print(", {s}, {s}\n", .{ slot, ap });
                return .{ .reg = slot };
            },
        }
    }
};
