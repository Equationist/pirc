// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause

//! `zig-pir`: Zig AIR -> PIR v0.3.0 HIR compiler driver.
//! Uses Zig's unmodified upstream frontend (`Compilation`/`Zcu`/`Sema`/`Air`)
//! and emits portable PIR HIR for `pirc`.

const std = @import("std");
const Io = std.Io;
const mem = std.mem;
const zc = @import("zig_compiler");
const air_extract = @import("air_extract.zig");
const pm = @import("pir_module.zig");
const cg = @import("codegen_pir.zig");

const Compilation = zc.Compilation;
const Module = zc.Module;
const Zcu = zc.Zcu;

const thread_stack_size = 60 << 20;

pub const std_options: std.Options = .{
    .log_level = .err,
};

pub const CliOptions = struct {
    input_path: []const u8 = "",
    output_path: ?[]const u8 = null,
    target_triple: []const u8 = "aarch64-apple-darwin",
    zig_lib_dir: ?[]const u8 = null,
    zig_mode: std.lang.Optimize = .fast,
    emit_pir: bool = false,
    emit_asm: bool = false,
    dump_air: bool = false,
    output_mode: std.lang.OutputMode = .Obj,
    opt_level: []const u8 = "-O0",
    compile_only: bool = false,
    run_interp: bool = false,
    verify_hir: bool = false,
    pirc_path: ?[]const u8 = null,
};

fn parseTargetToZig(triple: []const u8) !std.Target.Query {
    const zig_triple: []const u8 = if (mem.eql(u8, triple, "aarch64-apple-darwin") or mem.eql(u8, triple, "arm64-apple-darwin"))
        "aarch64-macos"
    else if (mem.eql(u8, triple, "x86_64-apple-darwin"))
        "x86_64-macos"
    else if (mem.eql(u8, triple, "x86_64-unknown-linux-gnu") or mem.eql(u8, triple, "x86_64-linux-gnu"))
        "x86_64-linux-gnu"
    else if (mem.eql(u8, triple, "aarch64-unknown-linux-gnu") or mem.eql(u8, triple, "aarch64-linux-gnu"))
        "aarch64-linux-gnu"
    else if (mem.eql(u8, triple, "x86_64-pc-windows-msvc") or mem.eql(u8, triple, "x86_64-windows-msvc"))
        "x86_64-windows-msvc"
    else if (mem.eql(u8, triple, "aarch64-pc-windows-msvc") or mem.eql(u8, triple, "aarch64-windows-msvc"))
        "aarch64-windows-msvc"
    else if (mem.eql(u8, triple, "riscv64-unknown-linux-gnu") or mem.eql(u8, triple, "riscv64-linux-gnu"))
        "riscv64-linux-gnu"
    else if (mem.eql(u8, triple, "riscv32-unknown-elf") or mem.eql(u8, triple, "riscv32-unknown-linux-gnu"))
        "riscv32-freestanding"
    else if (mem.eql(u8, triple, "i386-unknown-linux-gnu") or mem.eql(u8, triple, "i686-unknown-linux-gnu"))
        "x86-linux-gnu"
    else
        triple;

    var q = try std.Target.Query.parse(.{ .arch_os_abi = zig_triple });
    // Force `.c` object format in the frontend config so Zig never requires LLVM/LLD
    // for any target architecture; we set `emit_bin = .no` so Zig's C backend never runs.
    q.ofmt = .c;
    return q;
}

fn defaultZigLibDir(arena: mem.Allocator, self_exe_path: []const u8, environ_map: *const std.process.Environ.Map) ?[]const u8 {
    if (environ_map.get("ZIG_LIB_DIR")) |v| return v;
    if (std.fs.path.dirname(self_exe_path)) |bin_dir| {
        if (std.fs.path.dirname(bin_dir)) |root_dir| {
            return std.fs.path.join(arena, &.{ root_dir, "build", "upstream", "zig-0.17.1", "lib" }) catch null;
        }
    }
    return null;
}

fn defaultPircPath(arena: mem.Allocator, self_exe_path: []const u8, environ_map: *const std.process.Environ.Map) []const u8 {
    if (environ_map.get("PIRC")) |v| return v;
    if (std.fs.path.dirname(self_exe_path)) |bin_dir| {
        if (std.fs.path.dirname(bin_dir)) |zig_pir_dir| {
            if (std.fs.path.dirname(zig_pir_dir)) |frontends_dir| {
                if (std.fs.path.dirname(frontends_dir)) |repo_root| {
                    return std.fs.path.join(arena, &.{ repo_root, "build", "pirc" }) catch "pirc";
                }
            }
        }
    }
    return "pirc";
}

fn runSubprocess(io: Io, argv: []const []const u8) !u8 {
    var child = try std.process.spawn(io, .{
        .argv = argv,
        .stdin = .inherit,
        .stdout = .inherit,
        .stderr = .inherit,
    });
    const term = try child.wait(io);
    return switch (term) {
        .exited => |code| code,
        else => 1,
    };
}

fn writeFileAll(io: Io, path: []const u8, data: []const u8) !void {
    const file = try Io.Dir.cwd().createFile(io, path, .{ .truncate = true });
    defer file.close(io);
    try file.writeStreamingAll(io, data);
}

pub fn main(init: std.process.Init.Minimal) !void {
    const root_gpa = std.heap.smp_allocator;
    var io_impl: Io.Threaded = .init(root_gpa, .{
        .stack_size = thread_stack_size,
        .argv0 = .init(init.args),
        .environ = init.environ,
    });
    defer io_impl.deinit();
    const io = io_impl.io();
    const gpa = root_gpa;

    var arena_instance = std.heap.ArenaAllocator.init(gpa);
    defer arena_instance.deinit();
    const arena = arena_instance.allocator();

    const args = try init.args.toSlice(arena);
    var environ_map = try init.environ.createMap(arena);

    var opts: CliOptions = .{};
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const arg = args[i];
        if (mem.eql(u8, arg, "--emit-pir")) {
            opts.emit_pir = true;
        } else if (mem.eql(u8, arg, "-S") or mem.eql(u8, arg, "--emit-asm")) {
            opts.emit_asm = true;
        } else if (mem.eql(u8, arg, "--dump-air")) {
            opts.dump_air = true;
        } else if (mem.eql(u8, arg, "--verify-hir")) {
            opts.verify_hir = true;
        } else if (mem.eql(u8, arg, "--interp")) {
            opts.run_interp = true;
        } else if (mem.eql(u8, arg, "-c")) {
            opts.compile_only = true;
        } else if (mem.eql(u8, arg, "-O0") or mem.eql(u8, arg, "-O1") or mem.eql(u8, arg, "-O2")) {
            opts.opt_level = arg;
        } else if (mem.eql(u8, arg, "-o") and i + 1 < args.len) {
            i += 1;
            opts.output_path = args[i];
        } else if (mem.cutPrefix(u8, arg, "--target=")) |t| {
            opts.target_triple = t;
        } else if (mem.eql(u8, arg, "--target") and i + 1 < args.len) {
            i += 1;
            opts.target_triple = args[i];
        } else if (mem.cutPrefix(u8, arg, "--zig-lib=")) |d| {
            opts.zig_lib_dir = d;
        } else if (mem.cutPrefix(u8, arg, "--pirc=")) |p| {
            opts.pirc_path = p;
        } else if (mem.cutPrefix(u8, arg, "--zig-mode=")) |m| {
            if (mem.eql(u8, m, "Debug")) opts.zig_mode = .debug
            else if (mem.eql(u8, m, "ReleaseSafe")) opts.zig_mode = .safe
            else if (mem.eql(u8, m, "ReleaseFast")) opts.zig_mode = .fast
            else if (mem.eql(u8, m, "ReleaseSmall")) opts.zig_mode = .small
            else std.process.fatal("unknown --zig-mode: {s}", .{m});
        } else if (mem.eql(u8, arg, "-h") or mem.eql(u8, arg, "--help")) {
            std.debug.print(
                \\Usage: zig-pir [options] <input.zig>
                \\  --emit-pir             Emit PIR v0.3.0 HIR text (stdout or -o)
                \\  --dump-air             Dump legalized Zig AIR to stderr
                \\  --target=<triple>      PIR target triple (default: aarch64-apple-darwin)
                \\  --zig-mode=<mode>      Zig optimize mode (Debug|ReleaseSafe|ReleaseFast|ReleaseSmall)
                \\  --zig-lib=<dir>        Path to upstream Zig lib/ directory
                \\  --pirc=<path>          Path to pirc binary (or PIRC env var)
                \\  -O0 | -O1 | -O2        pirc optimization level (default: -O0)
                \\  -S | --emit-asm        Emit target assembly via pirc
                \\  -c                     Compile to native object file (.o) via pirc
                \\  -o <file>              Output path
                \\  --verify-hir           Verify emitted PIR via pirc --verify-hir
                \\  --interp               Execute emitted PIR via pirc --interp
                \\
            , .{});
            return;
        } else if (!mem.startsWith(u8, arg, "-")) {
            opts.input_path = arg;
        } else {
            std.process.fatal("unknown option: {s}", .{arg});
        }
    }

    if (opts.input_path.len == 0) {
        std.process.fatal("missing input .zig file", .{});
    }

    const self_exe_path = try std.process.executablePathAlloc(io, arena);
    const cwd_path = try std.zig.getResolvedCwd(io, arena);
    const lib_dir = opts.zig_lib_dir orelse defaultZigLibDir(arena, self_exe_path, &environ_map);
    const pirc = opts.pirc_path orelse defaultPircPath(arena, self_exe_path, &environ_map);

    var dirs: std.zig.Directories = .init(arena, io, .{
        .override_zig_lib = lib_dir,
        .override_global_cache = environ_map.get("ZIG_GLOBAL_CACHE_DIR"),
        .build_root = null,
        .local_cache_strat = .global,
        .preopens = .empty,
        .self_exe_path = self_exe_path,
        .environ_map = &environ_map,
        .cwd = cwd_path,
    });
    defer dirs.deinit(io);

    const target_query = try parseTargetToZig(opts.target_triple);
    const resolved_target: Module.ResolvedTarget = .{
        .result = std.zig.resolveTargetQueryOrFatal(io, target_query),
        .is_native_os = false,
        .is_native_abi = false,
        .is_explicit_dynamic_linker = false,
    };

    const abs_input = if (std.fs.path.isAbsolute(opts.input_path))
        opts.input_path
    else
        try std.fs.path.join(arena, &.{ cwd_path, opts.input_path });
    const input_dir = std.fs.path.dirname(abs_input) orelse ".";
    const input_base = std.fs.path.basename(abs_input);

    const strip = opts.zig_mode != .debug;
    const config = try Compilation.Config.resolve(.{
        .output_mode = opts.output_mode,
        .root_strip = strip,
        .root_optimize_mode = opts.zig_mode,
        .resolved_target = resolved_target,
        .have_zcu = true,
        .emit_bin = false,
        .is_test = false,
        .use_llvm = false,
        .use_lld = false,
        .root_error_tracing = false,
        .any_error_tracing = false,
    });

    const root_path = try Compilation.Path.fromUnresolved(arena, dirs, &.{input_dir});
    const root_mod = try Module.create(arena, .{
        .paths = .{
            .root = root_path,
            .root_src_path = input_base,
        },
        .fully_qualified_name = "root",
        .cc_argv = &.{},
        .inherited = .{
            .resolved_target = resolved_target,
            .optimize_mode = opts.zig_mode,
            .strip = strip,
            .error_tracing = false,
        },
        .global = config,
        .parent = null,
    });

    const thread_limit: usize = 4;
    try Zcu.PerThread.Id.allocate(arena, thread_limit);

    var create_diag: Compilation.CreateDiagnostic = undefined;
    const comp = Compilation.create(gpa, arena, io, &create_diag, .{
        .dirs = dirs,
        .root_name = std.fs.path.stem(input_base),
        .config = config,
        .root_mod = root_mod,
        .main_mod = root_mod,
        .emit_bin = .no,
        .self_exe_path = self_exe_path,
        .thread_limit = thread_limit,
        .cache_mode = .none,
        .environ_map = &environ_map,
    }) catch |err| switch (err) {
        error.CreateFail => std.process.fatal("Compilation.create failed: {f}", .{create_diag}),
        else => std.process.fatal("Compilation.create failed: {t}", .{err}),
    };
    defer comp.destroy();

    const prog_node = std.Progress.start(io, .{ .disable_printing = true });
    defer prog_node.end();

    try comp.update(prog_node);

    var error_bundle = try comp.getAllErrorsAlloc();
    defer error_bundle.deinit(gpa);
    if (error_bundle.errorMessageCount() > 0) {
        var stderr_buf: [4096]u8 = undefined;
        var stderr_w = Io.File.stderr().writer(io, &stderr_buf);
        try error_bundle.renderToWriter(.{}, &stderr_w.interface);
        try stderr_w.interface.flush();
        std.process.exit(1);
    }

    const zcu = comp.zcu orelse std.process.fatal("no ZCU produced", .{});
    const ip = &zcu.intern_pool;

    const tid = Zcu.PerThread.Id.acquire(io);
    defer Zcu.PerThread.Id.release(tid, io);
    const pt: Zcu.PerThread = .{ .zcu = zcu, .tid = tid };

    // Initialize PIR module and collect exports.
    var mod = pm.PirModule.init(gpa, arena, pt, opts.target_triple);
    defer mod.deinit();

    try mod.collectExports();

    // Fixed-point worklist: extract AIR & emit every reachable function, global, and UAV.
    var fn_cursor: usize = 0;
    while (true) {
        var progress = false;
        while (fn_cursor < mod.func_queue.count()) : (fn_cursor += 1) {
            progress = true;
            const func_ip = mod.func_queue.keys()[fn_cursor];
            var air = try air_extract.extractFunctionAir(pt, func_ip);
            defer air.deinit(gpa);

            if (opts.dump_air) {
                var err_buf: [8192]u8 = undefined;
                var err_w = Io.File.stderr().writer(io, &err_buf);
                const nav = ip.getNav(zcu.funcInfo(func_ip).owner_nav);
                try err_w.interface.print("# Function AIR: {s}\n", .{nav.fqn.toSlice(ip)});
                try air.write(&err_w.interface, zcu, null);
                try err_w.interface.writeByte('\n');
                try err_w.interface.flush();
            }

            try cg.FuncGen.emitFunction(&mod, func_ip, &air);
        }
        const before_funcs = mod.func_queue.count();
        try mod.emitPendingGlobalsAndUavs();
        if (!progress and mod.func_queue.count() == before_funcs) break;
    }

    const pir_text = try mod.assembleModule();
    defer gpa.free(pir_text);

    if (opts.emit_pir) {
        if (opts.output_path) |out_path| {
            try writeFileAll(io, out_path, pir_text);
        } else {
            var out_buf: [8192]u8 = undefined;
            var stdout_w = Io.File.stdout().writer(io, &out_buf);
            try stdout_w.interface.writeAll(pir_text);
            try stdout_w.interface.flush();
        }
        return;
    }

    // Write temporary .pir file for pirc invocation.
    const tmp_base = try std.fmt.allocPrint(arena, "{s}.zigpir.tmp", .{opts.output_path orelse std.fs.path.stem(input_base)});
    const tmp_pir = try std.fmt.allocPrint(arena, "{s}.pir", .{tmp_base});
    try writeFileAll(io, tmp_pir, pir_text);
    defer Io.Dir.cwd().deleteFile(io, tmp_pir) catch {};

    const target_arg = try std.fmt.allocPrint(arena, "--target={s}", .{opts.target_triple});

    if (opts.verify_hir) {
        const rc = try runSubprocess(io, &.{ pirc, "--verify-hir", tmp_pir });
        if (rc != 0) std.process.exit(rc);
        return;
    }

    if (opts.run_interp) {
        const rc = try runSubprocess(io, &.{ pirc, "--interp", opts.opt_level, tmp_pir });
        if (rc != 0) std.process.exit(rc);
        return;
    }

    if (opts.emit_asm) {
        const out_s = opts.output_path orelse try std.fmt.allocPrint(arena, "{s}.s", .{std.fs.path.stem(input_base)});
        const rc = try runSubprocess(io, &.{ pirc, target_arg, opts.opt_level, "-S", tmp_pir, "-o", out_s });
        if (rc != 0) std.process.exit(rc);
        return;
    }

    if (opts.compile_only) {
        const out_o = opts.output_path orelse try std.fmt.allocPrint(arena, "{s}.o", .{std.fs.path.stem(input_base)});
        const rc = try runSubprocess(io, &.{ pirc, target_arg, opts.opt_level, "-c", tmp_pir, "-o", out_o });
        if (rc != 0) std.process.exit(rc);
        return;
    }

    // Default: compile to native object via pirc and link executable via cc.
    const tmp_obj = try std.fmt.allocPrint(arena, "{s}.o", .{tmp_base});
    defer Io.Dir.cwd().deleteFile(io, tmp_obj) catch {};

    const pirc_rc = try runSubprocess(io, &.{ pirc, target_arg, opts.opt_level, "-c", tmp_pir, "-o", tmp_obj });
    if (pirc_rc != 0) std.process.exit(pirc_rc);

    const out_exe = opts.output_path orelse "a.out";
    var link_argv: std.ArrayList([]const u8) = .empty;
    defer link_argv.deinit(gpa);
    try link_argv.append(gpa, "cc");
    if (mem.eql(u8, opts.target_triple, "aarch64-apple-darwin") or mem.eql(u8, opts.target_triple, "arm64-apple-darwin")) {
        try link_argv.appendSlice(gpa, &.{ "-arch", "arm64" });
    } else if (mem.eql(u8, opts.target_triple, "x86_64-apple-darwin")) {
        try link_argv.appendSlice(gpa, &.{ "-arch", "x86_64" });
    }
    try link_argv.appendSlice(gpa, &.{ tmp_obj, "-o", out_exe, "-lm" });

    const link_rc = try runSubprocess(io, link_argv.items);
    if (link_rc != 0) std.process.exit(link_rc);
}
