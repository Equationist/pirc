// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

//! `zig-pir`: Zig AIR -> PIR v1.0.0 HIR compiler driver.
//! Uses Zig's unmodified upstream frontend (`Compilation`/`Zcu`/`Sema`/`Air`)
//! and emits portable PIR HIR for `pirc`.

const std = @import("std");
const Io = std.Io;
const mem = std.mem;
const build_options = @import("build_options");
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
    target_triple: ?[]const u8 = null,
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

const PirTargetInfo = struct {
    triple: []const u8 = "",
    arch: []const u8 = "",
    os: []const u8 = "",
    abi: []const u8 = "",
    obj_format: []const u8 = "",
    pal: []const u8 = "",
};

fn queryPircTargetInfo(
    arena: mem.Allocator,
    io: Io,
    pirc: []const u8,
    requested_triple: ?[]const u8,
) !PirTargetInfo {
    var argv_buf: [3][]const u8 = undefined;
    var argc: usize = 0;
    argv_buf[argc] = pirc;
    argc += 1;
    if (requested_triple) |t| {
        argv_buf[argc] = try std.fmt.allocPrint(arena, "--target={s}", .{t});
        argc += 1;
    }
    argv_buf[argc] = "--print-target-info";
    argc += 1;

    const res = std.process.run(arena, io, .{
        .argv = argv_buf[0..argc],
    }) catch |err| {
        std.process.fatal("zig-pir: failed to invoke '{s}' for target info: {t}", .{ pirc, err });
    };

    const exit_ok = switch (res.term) {
        .exited => |code| code == 0,
        else => false,
    };
    if (!exit_ok) {
        if (res.stderr.len > 0) {
            std.debug.print("{s}", .{res.stderr});
        } else if (requested_triple) |t| {
            std.debug.print("zig-pir: unsupported target '{s}'\n", .{t});
        }
        std.process.exit(1);
    }

    var info: PirTargetInfo = .{};
    var lines = mem.splitScalar(u8, res.stdout, '\n');
    while (lines.next()) |raw_line| {
        const line = mem.trimEnd(u8, raw_line, "\r");
        if (line.len == 0) continue;
        const eq = mem.indexOfScalar(u8, line, '=') orelse continue;
        const k = line[0..eq];
        const v = line[eq + 1 ..];
        if (mem.eql(u8, k, "triple")) info.triple = v
        else if (mem.eql(u8, k, "arch")) info.arch = v
        else if (mem.eql(u8, k, "os")) info.os = v
        else if (mem.eql(u8, k, "abi")) info.abi = v
        else if (mem.eql(u8, k, "obj_format")) info.obj_format = v
        else if (mem.eql(u8, k, "pal")) info.pal = v;
    }
    if (info.triple.len == 0 or info.arch.len == 0 or info.os.len == 0) {
        std.process.fatal("zig-pir: malformed --print-target-info output from '{s}'", .{pirc});
    }
    return info;
}

fn pirInfoToZigQuery(arena: mem.Allocator, info: PirTargetInfo) !std.Target.Query {
    const zig_arch: []const u8 = if (mem.eql(u8, info.arch, "x86_64"))
        "x86_64"
    else if (mem.eql(u8, info.arch, "aarch64"))
        "aarch64"
    else if (mem.eql(u8, info.arch, "i386"))
        "x86"
    else if (mem.eql(u8, info.arch, "riscv64"))
        "riscv64"
    else if (mem.eql(u8, info.arch, "riscv32"))
        "riscv32"
    else if (mem.eql(u8, info.arch, "powerpc64le"))
        "powerpc64le"
    else if (mem.eql(u8, info.arch, "powerpc64"))
        "powerpc64"
    else if (mem.eql(u8, info.arch, "powerpc"))
        "powerpc"
    else if (mem.startsWith(u8, info.arch, "arm"))
        "arm"
    else if (mem.startsWith(u8, info.arch, "thumb"))
        "thumb"
    else if (mem.eql(u8, info.arch, "mips64"))
        "mips64"
    else if (mem.eql(u8, info.arch, "mips64el"))
        "mips64el"
    else if (mem.eql(u8, info.arch, "mips"))
        "mips"
    else if (mem.eql(u8, info.arch, "mipsel"))
        "mipsel"
    else if (mem.eql(u8, info.arch, "sparc64"))
        "sparc64"
    else if (mem.eql(u8, info.arch, "sparc"))
        "sparc"
    else if (mem.eql(u8, info.arch, "s390x"))
        "s390x"
    else if (mem.eql(u8, info.arch, "loongarch64"))
        "loongarch64"
    else if (mem.eql(u8, info.arch, "m68k"))
        "m68k"
    else if (mem.eql(u8, info.arch, "xtensa"))
        "xtensa"
    else if (mem.eql(u8, info.arch, "avr"))
        "avr"
    else if (mem.eql(u8, info.arch, "msp430"))
        "msp430"
    else if (mem.eql(u8, info.arch, "wasm32"))
        "wasm32"
    else if (mem.eql(u8, info.arch, "wasm64"))
        "wasm64"
    else
        std.process.fatal("zig-pir: Zig frontend does not support architecture '{s}'", .{info.arch});

    const zig_os: []const u8 = if (mem.eql(u8, info.os, "linux"))
        "linux"
    else if (mem.eql(u8, info.os, "macos"))
        "macos"
    else if (mem.eql(u8, info.os, "windows"))
        "windows"
    else if (mem.eql(u8, info.os, "freebsd"))
        "freebsd"
    else if (mem.eql(u8, info.os, "openbsd"))
        "openbsd"
    else if (mem.eql(u8, info.os, "netbsd"))
        "netbsd"
    else if (mem.eql(u8, info.os, "dragonfly"))
        "dragonfly"
    else if (mem.eql(u8, info.os, "uefi"))
        "uefi"
    else if (mem.eql(u8, info.os, "wasi"))
        "wasi"
    else if (mem.eql(u8, info.os, "baremetal") or mem.eql(u8, info.os, "unknown"))
        "freestanding"
    else
        std.process.fatal("zig-pir: Zig frontend does not support OS '{s}'", .{info.os});

    const zig_abi: ?[]const u8 = if (mem.eql(u8, info.os, "linux")) blk: {
        if (mem.eql(u8, info.abi, "musleabihf") or mem.eql(u8, info.abi, "musleabi") or
            mem.eql(u8, info.abi, "gnueabihf") or mem.eql(u8, info.abi, "gnueabi"))
        {
            break :blk info.abi;
        }
        const is_musl = mem.startsWith(u8, info.abi, "musl");
        if (mem.startsWith(u8, info.arch, "arm")) {
            break :blk if (is_musl) "musleabihf" else "gnueabihf";
        } else if (mem.eql(u8, info.arch, "mips64") or mem.eql(u8, info.arch, "mips64el")) {
            break :blk if (is_musl) "muslabi64" else "gnuabi64";
        } else {
            break :blk if (is_musl) "musl" else "gnu";
        }
    } else if (mem.eql(u8, info.os, "windows")) blk: {
        break :blk if (mem.eql(u8, info.abi, "gnu")) "gnu" else "msvc";
    } else if (mem.eql(u8, info.os, "baremetal") or mem.eql(u8, info.os, "unknown")) blk: {
        if (mem.startsWith(u8, info.arch, "thumb") or mem.startsWith(u8, info.arch, "arm"))
            break :blk if (mem.eql(u8, info.abi, "eabihf")) "eabihf" else "eabi";
        break :blk "none";
    } else null;

    const zig_triple = if (zig_abi) |abi|
        try std.fmt.allocPrint(arena, "{s}-{s}-{s}", .{ zig_arch, zig_os, abi })
    else
        try std.fmt.allocPrint(arena, "{s}-{s}", .{ zig_arch, zig_os });

    var q = std.Target.Query.parse(.{ .arch_os_abi = zig_triple }) catch |err| {
        std.process.fatal("zig-pir: Zig failed to parse target '{s}' (from '{s}'): {t}", .{ zig_triple, info.triple, err });
    };
    // Force `.c` object format in the frontend config so Zig never requires LLVM/LLD
    // for any target architecture; we set `emit_bin = .no` so Zig's C backend never runs.
    q.ofmt = .c;
    return q;
}

fn defaultZigLibDir(arena: mem.Allocator, self_exe_path: []const u8, environ_map: *const std.process.Environ.Map) ?[]const u8 {
    if (environ_map.get("ZIG_LIB_DIR")) |v| return v;
    if (std.fs.path.dirname(self_exe_path)) |bin_dir| {
        if (std.fs.path.dirname(bin_dir)) |root_dir| {
            const zig_dir = std.fmt.allocPrint(arena, "zig-{s}", .{build_options.version}) catch return null;
            return std.fs.path.join(arena, &.{ root_dir, "build", "upstream", zig_dir, "lib" }) catch null;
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

pub fn main(init: std.process.Init.Minimal) !u8 {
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
        } else if (mem.eql(u8, arg, "-O0") or mem.eql(u8, arg, "-O1") or mem.eql(u8, arg, "-O2") or mem.eql(u8, arg, "-O3")) {
            opts.opt_level = arg;
        } else if (mem.eql(u8, arg, "-o")) {
            if (i + 1 >= args.len) std.process.fatal("missing argument after '{s}'", .{arg});
            i += 1;
            opts.output_path = args[i];
        } else if (mem.cutPrefix(u8, arg, "--target=")) |t| {
            opts.target_triple = t;
        } else if (mem.eql(u8, arg, "--target")) {
            if (i + 1 >= args.len) std.process.fatal("missing argument after '{s}'", .{arg});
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
                \\  --emit-pir             Emit PIR v1.0.0 HIR text (stdout or -o)
                \\  --dump-air             Dump legalized Zig AIR to stderr
                \\  --target=<triple>      PIR target triple (default: pirc host triple)
                \\  --zig-mode=<mode>      Zig optimize mode (Debug|ReleaseSafe|ReleaseFast|ReleaseSmall)
                \\  --zig-lib=<dir>        Path to upstream Zig lib/ directory
                \\  --pirc=<path>          Path to pirc binary (or PIRC env var)
                \\  -O0 | -O1 | -O2 | -O3  pirc optimization level (default: -O0)
                \\  -S | --emit-asm        Emit target assembly via pirc
                \\  -c                     Compile to native object file (.o) via pirc
                \\  -o <file>              Output path
                \\  --verify-hir           Verify emitted PIR via pirc --verify-hir
                \\  --interp               Execute emitted PIR via pirc --interp
                \\
            , .{});
            return 0;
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

    const tinfo = try queryPircTargetInfo(arena, io, pirc, opts.target_triple);
    const canonical_triple = tinfo.triple;

    const target_query = try pirInfoToZigQuery(arena, tinfo);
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
    const is_hosted = !mem.eql(u8, tinfo.os, "baremetal") and !mem.eql(u8, tinfo.os, "uefi") and !mem.eql(u8, tinfo.os, "unknown");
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
        .link_libc = is_hosted,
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
        return 1;
    }

    const zcu = comp.zcu orelse std.process.fatal("no ZCU produced", .{});
    const ip = &zcu.intern_pool;

    const tid = Zcu.PerThread.Id.acquire(io);
    defer Zcu.PerThread.Id.release(tid, io);
    const pt: Zcu.PerThread = .{ .zcu = zcu, .tid = tid };

    // Initialize PIR module and collect exports.
    const dbg_opt_level: u32 = switch (opts.zig_mode) {
        .debug => 0,
        .safe => 1,
        .fast, .small => 2,
    };
    var mod = pm.PirModule.init(gpa, arena, pt, canonical_triple, opts.zig_mode == .debug, input_dir, dbg_opt_level);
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
        return 0;
    }

    // Write temporary .pir file with a portable random suffix so parallel builds do not collide
    // and defers clean up on both success and error returns.
    var rand_bytes: [8]u8 = undefined;
    io.random(&rand_bytes);
    const rand_id = std.mem.readInt(u64, &rand_bytes, .little);
    const tmp_base = try std.fmt.allocPrint(arena, "{s}.zigpir.{x:0>16}.tmp", .{ opts.output_path orelse std.fs.path.stem(input_base), rand_id });
    const tmp_pir = try std.fmt.allocPrint(arena, "{s}.pir", .{tmp_base});
    try writeFileAll(io, tmp_pir, pir_text);
    defer Io.Dir.cwd().deleteFile(io, tmp_pir) catch {};

    const target_arg = try std.fmt.allocPrint(arena, "--target={s}", .{canonical_triple});

    if (opts.verify_hir) {
        return try runSubprocess(io, &.{ pirc, "--verify-hir", tmp_pir });
    }

    if (opts.run_interp) {
        return try runSubprocess(io, &.{ pirc, "--interp", opts.opt_level, tmp_pir });
    }

    if (opts.emit_asm) {
        const out_s = opts.output_path orelse try std.fmt.allocPrint(arena, "{s}.s", .{std.fs.path.stem(input_base)});
        return try runSubprocess(io, &.{ pirc, target_arg, opts.opt_level, "-S", tmp_pir, "-o", out_s });
    }

    if (opts.compile_only) {
        const out_o = opts.output_path orelse try std.fmt.allocPrint(arena, "{s}.o", .{std.fs.path.stem(input_base)});
        return try runSubprocess(io, &.{ pirc, target_arg, opts.opt_level, "-c", tmp_pir, "-o", out_o });
    }

    // Default: compile to native object via pirc and link executable via cc.
    const tmp_obj = try std.fmt.allocPrint(arena, "{s}.o", .{tmp_base});
    defer Io.Dir.cwd().deleteFile(io, tmp_obj) catch {};

    const pirc_rc = try runSubprocess(io, &.{ pirc, target_arg, opts.opt_level, "-c", tmp_pir, "-o", tmp_obj });
    if (pirc_rc != 0) return pirc_rc;

    const out_exe = opts.output_path orelse "a.out";
    const cc = environ_map.get("CC") orelse "cc";
    var link_argv: std.ArrayList([]const u8) = .empty;
    defer link_argv.deinit(gpa);
    try link_argv.append(gpa, cc);
    if (mem.eql(u8, tinfo.os, "macos")) {
        if (mem.eql(u8, tinfo.arch, "aarch64")) {
            try link_argv.appendSlice(gpa, &.{ "-arch", "arm64" });
        } else if (mem.eql(u8, tinfo.arch, "x86_64")) {
            try link_argv.appendSlice(gpa, &.{ "-arch", "x86_64" });
        }
    }
    try link_argv.appendSlice(gpa, &.{ tmp_obj, "-o", out_exe });
    if (!mem.eql(u8, tinfo.pal, "win32") and !mem.eql(u8, tinfo.pal, "baremetal") and !mem.eql(u8, tinfo.pal, "uefi")) {
        try link_argv.append(gpa, "-lm");
    }

    return try runSubprocess(io, link_argv.items);
}
