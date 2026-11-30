// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause

//! Extracts and legalizes Zig AIR for a function using Zig's unmodified public
//! `Sema`, `Air`, and `Air.Legalize` APIs.

const std = @import("std");
const assert = std.debug.assert;
const zc = @import("zig_compiler");

const Air = zc.Air;
const InternPool = zc.InternPool;
const Sema = zc.Sema;
const Type = zc.Type;
const Zcu = zc.Zcu;

pub fn pirLegalizeFeatures() *const Air.Legalize.Features {
    return comptime &.initMany(&.{
        // Expand runtime-safety checked ops into explicit branches + panic calls.
        .expand_bit_cast_safe,
        .expand_int_cast_safe,
        .expand_int_from_float_safe,
        .expand_int_from_float_optimized_safe,
        .expand_add_safe,
        .expand_sub_safe,
        .expand_mul_safe,

        // Expand packed struct bitfield ops & aggregate conveniences.
        .expand_packed_load,
        .expand_packed_store,
        .expand_packed_agg_field_val,
        .expand_packed_aggregate_init,
        .expand_array_splat,
        .expand_array_to_vector,
        .expand_ptr_elem_val,
        .expand_array_to_slice,
        .expand_div_ceil,
        .expand_div_ceil_optimized,

        // Scalarize vector ops so arbitrary Zig @Vector(N, T) widths work cleanly on all PIR targets.
        .scalarize_add,
        .scalarize_add_optimized,
        .scalarize_add_wrap,
        .scalarize_add_sat,
        .scalarize_sub,
        .scalarize_sub_optimized,
        .scalarize_sub_wrap,
        .scalarize_sub_sat,
        .scalarize_mul,
        .scalarize_mul_optimized,
        .scalarize_mul_wrap,
        .scalarize_mul_sat,
        .scalarize_div_float,
        .scalarize_div_float_optimized,
        .scalarize_div_trunc,
        .scalarize_div_trunc_optimized,
        .scalarize_div_floor,
        .scalarize_div_floor_optimized,
        .scalarize_div_exact,
        .scalarize_div_exact_optimized,
        .scalarize_rem,
        .scalarize_rem_optimized,
        .scalarize_mod,
        .scalarize_mod_optimized,
        .scalarize_max,
        .scalarize_min,
        .scalarize_add_with_overflow,
        .scalarize_sub_with_overflow,
        .scalarize_mul_with_overflow,
        .scalarize_shl_with_overflow,
        .scalarize_bit_and,
        .scalarize_bit_or,
        .scalarize_shr,
        .scalarize_shr_exact,
        .scalarize_shl,
        .scalarize_shl_exact,
        .scalarize_shl_sat,
        .scalarize_xor,
        .scalarize_not,
        .scalarize_clz,
        .scalarize_ctz,
        .scalarize_popcount,
        .scalarize_byte_swap,
        .scalarize_bit_reverse,
        .scalarize_sqrt,
        .scalarize_sin,
        .scalarize_cos,
        .scalarize_tan,
        .scalarize_exp,
        .scalarize_exp2,
        .scalarize_log,
        .scalarize_log2,
        .scalarize_log10,
        .scalarize_abs,
        .scalarize_floor,
        .scalarize_ceil,
        .scalarize_round,
        .scalarize_trunc_float,
        .scalarize_neg,
        .scalarize_neg_optimized,
        .scalarize_cmp_vector,
        .scalarize_cmp_vector_optimized,
        .scalarize_fptrunc,
        .scalarize_fpext,
        .scalarize_int_cast,
        .scalarize_ptr_cast,
        .scalarize_ptr_from_int,
        .scalarize_int_from_ptr,
        .scalarize_trunc,
        .scalarize_int_from_float,
        .scalarize_int_from_float_optimized,
        .scalarize_float_from_int,
        .scalarize_reduce,
        .scalarize_reduce_optimized,
        .scalarize_shuffle_one,
        .scalarize_shuffle_two,
        .scalarize_select,
        .scalarize_mul_add,

        .scalarize_bit_cast_array,
        .scalarize_bit_cast_vector_non_elementwise,
        .scalarize_bit_cast_padded_elems,

        .unsplat_shift_rhs,
        .reduce_one_elem_to_bit_cast,
        .splat_one_elem_to_bit_cast,
    });
}

/// Re-runs Zig's unmodified `Sema.analyzeFnBody` on an already-validated runtime
/// function `func_index`, then runs `Air.legalize` with `pirLegalizeFeatures()`.
/// Caller owns the returned `Air` and must call `air.deinit(pt.zcu.gpa)`.
pub fn extractFunctionAir(
    pt: Zcu.PerThread,
    func_index: InternPool.Index,
) !Air {
    const zcu = pt.zcu;
    const comp = zcu.comp;
    const gpa = comp.gpa;
    const io = comp.io;
    const ip = &zcu.intern_pool;

    const anal_unit: InternPool.AnalUnit = .wrap(.{ .func = func_index });
    const func = zcu.funcInfo(func_index);

    const decl_analysis = if (func.generic_owner == .none)
        ip.getNav(func.owner_nav).analysis.?
    else
        ip.getNav(zcu.funcInfo(func.generic_owner).owner_nav).analysis.?;

    const file = zcu.fileByIndex(decl_analysis.zir_index.resolveFile(ip));
    const zir = file.zir.?;

    try zcu.analysis_in_progress.putNoClobber(gpa, anal_unit, null);
    defer assert(zcu.analysis_in_progress.swapRemove(anal_unit));

    const func_nav = ip.getNav(func.owner_nav);

    var analysis_arena = std.heap.ArenaAllocator.init(gpa);
    defer analysis_arena.deinit();

    var comptime_err_ret_trace = std.array_list.Managed(Zcu.LazySrcLoc).init(gpa);
    defer comptime_err_ret_trace.deinit();

    const fn_ty = Type.fromInterned(func.ty);
    const fn_ty_info = zcu.typeToFunc(fn_ty).?;

    var sema: Sema = .{
        .pt = pt,
        .gpa = gpa,
        .arena = analysis_arena.allocator(),
        .code = zir,
        .owner = anal_unit,
        .func_index = func_index,
        .func_is_naked = fn_ty_info.cc == .naked,
        .fn_ret_ty = Type.fromInterned(fn_ty_info.return_type),
        .fn_ret_ty_ies = null,
        .branch_quota = @max(func.branchQuotaUnordered(ip), Sema.default_branch_quota),
        .comptime_err_ret_trace = &comptime_err_ret_trace,
    };
    defer sema.deinit();

    if (func.analysisUnordered(ip).inferred_error_set) {
        const ies = try analysis_arena.allocator().create(Sema.InferredErrorSet);
        ies.* = .{ .func = func_index };
        sema.fn_ret_ty_ies = ies;
    }

    ip.funcSetHasErrorTrace(io, func_index, fn_ty_info.cc == .auto);

    const reserved_count = @typeInfo(Air.ExtraIndex).@"enum".field_names.len;
    try sema.air_extra.ensureTotalCapacity(gpa, reserved_count);
    sema.air_extra.items.len += reserved_count;

    var inner_block: Sema.Block = .{
        .parent = null,
        .sema = &sema,
        .namespace = decl_analysis.namespace,
        .instructions = .empty,
        .inlining = null,
        .comptime_reason = null,
        .src_baseline = .{
            .inst = decl_analysis.zir_index,
            .node = .main,
        },
        .type_name_ctx = func_nav.name,
        .type_fqn_ctx = func_nav.fqn,
    };
    defer inner_block.instructions.deinit(gpa);

    const fn_info = sema.code.getFnInfo(func.zirBodyInstUnordered(ip).resolve(ip).?);

    const runtime_params_len = fn_ty_info.param_types.len;
    try inner_block.instructions.ensureTotalCapacityPrecise(gpa, runtime_params_len);
    try sema.air_instructions.ensureUnusedCapacity(gpa, fn_info.total_params_len);
    try sema.inst_map.ensureSpaceForInstructions(gpa, fn_info.param_body);

    if (func.comptime_args.len != 0) {
        for (
            fn_info.param_body[0..func.comptime_args.len],
            func.comptime_args.get(ip),
        ) |inst, comptime_arg| {
            if (comptime_arg == .none) continue;
            sema.inst_map.putAssumeCapacityNoClobber(inst, Air.internedToRef(comptime_arg));
        }
    }

    const src_params_len = if (func.comptime_args.len != 0)
        func.comptime_args.len
    else
        runtime_params_len;

    var runtime_param_index: usize = 0;
    for (fn_info.param_body[0..src_params_len], 0..) |inst, zir_param_index| {
        const gop = sema.inst_map.getOrPutAssumeCapacity(inst);
        if (gop.found_existing) continue;

        const param_ty: Type = .fromInterned(fn_ty_info.param_types.get(ip)[runtime_param_index]);
        runtime_param_index += 1;

        if (param_ty.isGenericPoison()) continue;

        const param_ty_src = inner_block.src(.{ .func_decl_param_ty = @intCast(zir_param_index) });
        try sema.ensureLayoutResolved(param_ty, param_ty_src, .parameter);
        if (try param_ty.onePossibleValue(pt)) |opv| {
            gop.value_ptr.* = .fromValue(opv);
            continue;
        }
        const arg_index: Air.Inst.Index = @fromBackingInt(@intCast(sema.air_instructions.len));
        gop.value_ptr.* = arg_index.toRef();
        inner_block.instructions.appendAssumeCapacity(arg_index);
        sema.air_instructions.appendAssumeCapacity(.{
            .tag = .arg,
            .data = .{ .arg = .{
                .ty = param_ty,
                .zir_param_index = @intCast(zir_param_index),
            } },
        });
    }

    try sema.ensureLayoutResolved(sema.fn_ret_ty, inner_block.src(.{ .node_offset_fn_type_ret_ty = .zero }), .return_type);

    const last_arg_index = inner_block.instructions.items.len;
    const error_return_trace_index = try sema.analyzeSaveErrRetIndex(&inner_block);
    sema.error_return_trace_index_on_fn_entry = error_return_trace_index;
    inner_block.error_return_trace_index = error_return_trace_index;

    sema.analyzeFnBody(&inner_block, fn_info.body) catch |err| switch (err) {
        error.ComptimeReturn => unreachable,
        else => |e| return e,
    };

    for (sema.unresolved_inferred_allocs.keys()) |ptr_inst| {
        sema.air_instructions.set(@backingInt(ptr_inst), .{
            .tag = .alloc,
            .data = .{ .ty = .ptr_const_comptime_int },
        });
    }

    if (zcu.comp.config.any_error_tracing and func.analysisUnordered(ip).has_error_trace and fn_ty_info.cc != .auto) {
        sema.setupErrorReturnTrace(&inner_block, last_arg_index) catch |err| switch (err) {
            error.ComptimeReturn => unreachable,
            error.ComptimeBreak => unreachable,
            else => |e| return e,
        };
    }

    try sema.air_extra.ensureUnusedCapacity(gpa, @typeInfo(Air.Block).@"struct".field_names.len +
        inner_block.instructions.items.len);
    const main_block_index = sema.addExtraAssumeCapacity(Air.Block{
        .body_len = @intCast(inner_block.instructions.items.len),
    });
    sema.air_extra.appendSliceAssumeCapacity(@ptrCast(inner_block.instructions.items));
    sema.air_extra.items[@backingInt(Air.ExtraIndex.main_block)] = main_block_index;

    if (sema.fn_ret_ty_ies) |ies| {
        sema.resolveInferredErrorSetPtr(&inner_block, .{
            .baseline = inner_block.src_baseline,
            .offset = Zcu.LazySrcLoc.Offset.nodeOffset(.zero),
        }, ies) catch |err| switch (err) {
            error.ComptimeReturn => unreachable,
            error.ComptimeBreak => unreachable,
            else => |e| return e,
        };
        assert(ies.resolved != .none);
        func.setResolvedErrorSet(ip, io, ies.resolved);
    }

    var air: Air = .{
        .instructions = sema.air_instructions.slice(),
        .extra = sema.air_extra,
    };
    sema.air_instructions = .empty;
    sema.air_extra = .empty;
    errdefer air.deinit(gpa);

    Air.Verify.run(pt, func_index, &air);
    try air.legalize(pt, pirLegalizeFeatures());
    Air.Verify.run(pt, func_index, &air);

    return air;
}
