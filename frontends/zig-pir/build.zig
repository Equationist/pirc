// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

const std = @import("std");

const IoMode = enum { threaded, evented };
const ValueInterpretMode = enum { direct, by_name };
const DevEnv = enum {
    bootstrap,
    core,
    full,
    c_source,
    ast_gen,
    sema,
    @"aarch64-linux",
    cbe,
    llvm,
    @"loongarch-linux",
    @"powerpc-linux",
    @"riscv64-linux",
    spirv,
    spork8,
    wasm,
    @"x86_64-linux",
    @"x86_64-windows",
};

pub fn build(b: *std.Build) !void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    const zig_version_str = b.option([]const u8, "zig-version", "Upstream Zig version string") orelse "0.17.1";
    const semver = try std.SemanticVersion.parse(zig_version_str);
    const enable_debug_extensions = b.option(bool, "debug-extensions", "Enable AIR printing/verification extensions") orelse true;

    const build_options = b.addOptions();
    build_options.addOption(u32, "mem_leak_frames", 0);
    build_options.addOption(bool, "have_llvm", false);
    build_options.addOption(bool, "llvm_has_m68k", false);
    build_options.addOption(bool, "llvm_has_csky", false);
    build_options.addOption(bool, "llvm_has_arc", false);
    build_options.addOption(bool, "llvm_has_xtensa", false);
    build_options.addOption(bool, "debug_gpa", false);
    build_options.addOption([:0]const u8, "version", try b.graph.arena.dupeSentinel(u8, zig_version_str, 0));
    build_options.addOption(std.SemanticVersion, "semver", semver);
    build_options.addOption(bool, "enable_debug_extensions", enable_debug_extensions);
    build_options.addOption(bool, "enable_logging", false);
    build_options.addOption(bool, "enable_link_snapshots", false);
    build_options.addOption(bool, "enable_tracy", false);
    build_options.addOption(bool, "enable_tracy_callstack", false);
    build_options.addOption(bool, "enable_tracy_allocation", false);
    build_options.addOption(u32, "tracy_callstack_depth", 0);
    build_options.addOption(bool, "value_tracing", false);
    build_options.addOption(bool, "skip_non_native", false);
    build_options.addOption(DevEnv, "dev", .cbe);
    build_options.addOption(IoMode, "io_mode", .threaded);
    build_options.addOption(ValueInterpretMode, "value_interpret_mode", .direct);

    // Upstream Zig compiler frontend exposed read-only via build/mod_root/zig_api.zig.
    // Upstream Zig source files are NEVER modified or vendored into this repository.
    const zig_compiler_mod = b.createModule(.{
        .root_source_file = b.path("build/mod_root/zig_api.zig"),
        .target = target,
        .optimize = optimize,
    });
    zig_compiler_mod.addOptions("build_options", build_options);

    const root_mod = b.createModule(.{
        .root_source_file = b.path("src/main.zig"),
        .target = target,
        .optimize = optimize,
    });
    root_mod.addImport("zig_compiler", zig_compiler_mod);
    root_mod.addOptions("build_options", build_options);

    const exe = b.addExecutable(.{
        .name = "zig-pir",
        .root_module = root_mod,
    });
    exe.stack_size = 46 * 1024 * 1024;
    b.installArtifact(exe);
}
