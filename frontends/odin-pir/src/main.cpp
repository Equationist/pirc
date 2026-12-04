/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * odin-pir: Zero-upstream-edits Odin compiler frontend -> PIR v1.0.0 HIR backend.
 *
 * Unity-includes unmodified upstream Odin's pure C++ frontend (common, tokenizer,
 * big_int, big_rat, exact_value, build_settings, parser, checker — ZERO LLVM!)
 * and replaces Odin's LLVM backend with our PIR v1.0.0 HIR generator + pirc driver.
 */

/* =========================================================================
 * 1. Unmodified Upstream Odin Frontend (Zero LLVM Dependency)
 * ========================================================================= */

#include "common.cpp"
#include "timings.cpp"
#include "tokenizer.cpp"
#include "big_int.cpp"
#include "big_rat.cpp"
#include "exact_value.cpp"
#include "build_settings.cpp"

gb_internal void init_global_thread_pool(void) {
	isize thread_count = gb_max(build_context.thread_count, 1);
	thread_pool_init(&global_thread_pool, thread_count, "ThreadPoolWorker");
}

gb_internal i64 PRINT_PEAK_USAGE(void) {
	return 0;
}

gb_global BlockingMutex debugf_mutex;

gb_internal void debugf(char const *fmt, ...) {
	if (build_context.show_debug_messages) {
		mutex_lock(&debugf_mutex);
		gb_printf_err("[DEBUG] ");
		va_list va;
		va_start(va, fmt);
		(void)gb_printf_err_va(fmt, va);
		va_end(va);
		mutex_unlock(&debugf_mutex);
	}
}

gb_global Timings global_timings = {0};

gb_internal bool is_in_doc_writer(void) {
	return false;
}

gb_internal String get_final_microarchitecture(void) {
	return str_lit("generic");
}

#include "parser.hpp"
#include "checker.hpp"
#include "asm_tables.cpp"
#include "parser.cpp"
#include "checker.cpp"

/* =========================================================================
 * 2. PIR v1.0.0 HIR Backend Bridge
 * ========================================================================= */

#include "pir_internal.hpp"
#include "pir_writer.cpp"
#include "pir_types.cpp"
#include "pir_const.cpp"
#include "pir_builtins.cpp"
#include "pir_expr.cpp"
#include "pir_stmt.cpp"
#include "pir_module.cpp"

/* =========================================================================
 * 3. CLI Driver & `pirc` / Linker Invocation
 * ========================================================================= */

#include <sys/stat.h>
#include <sys/wait.h>

enum OdinPirMode {
	MODE_LINK_EXEC = 0,
	MODE_EMIT_PIR,
	MODE_VERIFY_HIR,
	MODE_INTERP,
	MODE_EMIT_ASM,
	MODE_EMIT_OBJ,
};

static int run_subproc(const std::vector<std::string> &argv) {
	pid_t pid = fork();
	if (pid < 0) {
		std::perror("fork");
		return 1;
	}
	if (pid == 0) {
		std::vector<char *> cargs;
		cargs.reserve(argv.size() + 1);
		for (const auto &s : argv) cargs.push_back(const_cast<char *>(s.c_str()));
		cargs.push_back(nullptr);
		execvp(cargs[0], cargs.data());
		std::fprintf(stderr, "odin-pir: failed to exec '%s'\n", cargs[0]);
		_exit(127);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {}
	if (WIFEXITED(status)) return WEXITSTATUS(status);
	if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
	return 1;
}

static bool write_text_file(const std::string &path, const char *data, size_t len) {
	FILE *fp = std::fopen(path.c_str(), "wb");
	if (!fp) {
		std::fprintf(stderr, "odin-pir: cannot open '%s' for writing\n", path.c_str());
		return false;
	}
	if (len > 0 && std::fwrite(data, 1, len, fp) != len) {
		std::fprintf(stderr, "odin-pir: write error on '%s'\n", path.c_str());
		std::fclose(fp);
		return false;
	}
	std::fclose(fp);
	return true;
}

static std::string find_default_pirc(const char *argv0) {
	const char *env = std::getenv("PIRC");
	if (env && env[0]) return std::string(env);
	/* Resolve relative to bin/odin-pir -> ../../../build/pirc */
	std::string self(argv0 ? argv0 : "");
	size_t slash = self.rfind('/');
	if (slash != std::string::npos) {
		std::string dir = self.substr(0, slash);
		std::string cand = dir + "/../../../build/pirc";
		if (access(cand.c_str(), X_OK) == 0) return cand;
	}
	if (access("./build/pirc", X_OK) == 0) return "./build/pirc";
	return "pirc";
}

static bool is_directory(const std::string &p) {
	struct stat st;
	return (stat(p.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
}

static void print_usage(void) {
	std::fprintf(stderr,
		"Usage: odin-pir [options] <file.odin | package_dir>\n"
		"Zero-upstream-edits Odin compiler frontend -> PIR v1.0.0 HIR backend.\n\n"
		"Options:\n"
		"  --emit-pir             Emit PIR v1.0.0 HIR text (to stdout or -o <file>)\n"
		"  --verify-hir           Verify emitted PIR HIR via pirc --verify-hir\n"
		"  --interp               Execute via pirc --interp\n"
		"  -S, --emit-asm         Emit target assembly via pirc\n"
		"  -c                     Emit native object file (.o) via pirc\n"
		"  -O0 | -O1 | -O2        pirc optimization level (default: -O0)\n"
		"  --target=<triple>      PIR target triple (default: host)\n"
		"  --odin-root=<dir>      Override Odin root directory (default: upstream clone)\n"
		"  --pirc=<path>          Override pirc binary path (or set $PIRC)\n"
		"  -g, --debug            Emit PIR file/loc debug directives\n"
		"  -o, --output <path>    Output file path\n"
		"  -l<lib>                Extra link library\n"
		"  -D <name>[=<val>]      Define compile-time #config value\n"
		"  -define:<name>=<val>   Odin-compatible #config define\n"
		"  -collection:<k>=<dir>  Register custom package collection\n"
		"  --no-bounds-check      Disable runtime bounds/assertion checks\n"
		"  --no-entry             Compile without requiring an entry point\n"
		"  -h, --help             Show this help\n");
}

int main(int argc, char **argv) {
	OdinPirMode mode = MODE_LINK_EXEC;
	std::string opt_flag = "-O0";
	std::string req_triple;
	std::string odin_root;
	std::string pirc_path;
	std::string out_path;
	std::string input_path;
	std::vector<std::string> extra_libs;
	std::vector<std::string> extra_objs;
	std::vector<std::pair<std::string, std::string>> defines;
	std::vector<std::pair<std::string, std::string>> custom_collections;
	bool emit_debug = false;
	bool no_bounds  = false;
	bool no_entry   = false;

	for (int i = 1; i < argc; i++) {
		std::string a = argv[i];
		if (a == "-h" || a == "--help") {
			print_usage();
			return 0;
		} else if (a == "--emit-pir") {
			mode = MODE_EMIT_PIR;
		} else if (a == "--verify-hir") {
			mode = MODE_VERIFY_HIR;
		} else if (a == "--interp") {
			mode = MODE_INTERP;
		} else if (a == "-S" || a == "--emit-asm") {
			mode = MODE_EMIT_ASM;
		} else if (a == "-c") {
			mode = MODE_EMIT_OBJ;
		} else if (a == "-O0" || a == "-O1" || a == "-O2") {
			opt_flag = a;
		} else if (a == "-g" || a == "--debug") {
			emit_debug = true;
		} else if (a == "--no-bounds-check" || a == "-no-bounds-check") {
			no_bounds = true;
		} else if (a == "--no-entry" || a == "-no-entry-point") {
			no_entry = true;
		} else if (a.rfind("--target=", 0) == 0) {
			req_triple = a.substr(9);
		} else if (a.rfind("--odin-root=", 0) == 0) {
			odin_root = a.substr(12);
		} else if (a.rfind("--pirc=", 0) == 0) {
			pirc_path = a.substr(7);
		} else if ((a == "-o" || a == "--output") && i + 1 < argc) {
			out_path = argv[++i];
		} else if (a.rfind("-l", 0) == 0 && a.size() > 2) {
			extra_libs.push_back(a.substr(2));
		} else if (a == "-D" && i + 1 < argc) {
			std::string kv = argv[++i];
			size_t eq = kv.find('=');
			if (eq != std::string::npos) defines.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
			else defines.push_back({kv, "true"});
		} else if (a.rfind("-define:", 0) == 0) {
			std::string kv = a.substr(8);
			size_t eq = kv.find('=');
			if (eq != std::string::npos) defines.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
			else defines.push_back({kv, "true"});
		} else if (a.rfind("-collection:", 0) == 0) {
			std::string kv = a.substr(12);
			size_t eq = kv.find('=');
			if (eq != std::string::npos) custom_collections.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
		} else if (a.size() > 2 && a.substr(a.size() - 2) == ".o") {
			extra_objs.push_back(a);
		} else if (a[0] == '-') {
			std::fprintf(stderr, "odin-pir: unknown option '%s'\n", a.c_str());
			return 1;
		} else {
			input_path = a;
		}
	}

	if (input_path.empty()) {
		print_usage();
		return 1;
	}

	if (pirc_path.empty()) pirc_path = find_default_pirc(argv[0]);
	if (odin_root.empty()) {
		const char *env_root = std::getenv("ODIN_ROOT");
		if (env_root && env_root[0]) odin_root = env_root;
#ifdef ODIN_DEFAULT_ROOT
		else odin_root = ODIN_DEFAULT_ROOT;
#endif
	}

	/* Ensure ODIN_ROOT is visible to Odin's internal odin_root_dir() */
	if (!odin_root.empty()) {
		setenv("ODIN_ROOT", odin_root.c_str(), 1);
	}

	/* Query pirc target metadata */
	PirTargetInfo tinfo;
	pir_query_target_info(pirc_path.c_str(), req_triple.c_str(), &tinfo);

	/* Initialize Odin's global allocators, error collector, and build_context */
	virtual_memory_init();
	init_string_interner();
	init_global_error_collector();
	init_keyword_hash_table();

	array_init(&library_collections, heap_allocator());
	auto register_coll = [&](const std::string &name, const std::string &dir) {
		String sname = make_string(reinterpret_cast<const u8 *>(name.c_str()), static_cast<isize>(name.size()));
		String sdir  = make_string(reinterpret_cast<const u8 *>(dir.c_str()),  static_cast<isize>(dir.size()));
		add_library_collection(copy_string(permanent_allocator(), sname),
		                       copy_string(permanent_allocator(), sdir));
	};
	register_coll("base",   odin_root + "/base");
	register_coll("core",   odin_root + "/core");
	register_coll("vendor", odin_root + "/vendor");
	for (const auto &cc : custom_collections) {
		register_coll(cc.first, cc.second);
	}

	map_init(&build_context.defined_values);
	build_context.extra_packages.allocator = heap_allocator();
	build_context.sandbox_roots.allocator  = heap_allocator();
	build_context.export_semantics_for.allocator = heap_allocator();

	TargetMetrics *metrics = pir_target_info_to_odin_metrics(&tinfo);
	build_context.command_kind = Command_build;
	build_context.build_mode   = BuildMode_Executable;
	build_context.no_bounds_check = no_bounds;
	build_context.no_entry_point  = no_entry;
	build_context.ODIN_DEBUG      = emit_debug;
	build_context.thread_count    = 1; /* Deterministic single-threaded check */

	init_build_context_error_pos_style();
	init_build_context(metrics, Subtarget_Default);

	/* Register -D / -define: compile-time #config values */
	for (const auto &def : defines) {
		String k = copy_string(permanent_allocator(),
		                       make_string(reinterpret_cast<const u8 *>(def.first.c_str()), static_cast<isize>(def.first.size())));
		String sv = copy_string(permanent_allocator(),
		                        make_string(reinterpret_cast<const u8 *>(def.second.c_str()), static_cast<isize>(def.second.size())));
		char const *key = string_intern_cstring(k);
		map_set(&build_context.defined_values, key, sv);
	}

	init_global_thread_pool();
	init_universal();
	init_asm_tables(build_context.metrics.ptr_size);

	Parser  *parser  = permanent_alloc_item<Parser>();
	Checker *checker = permanent_alloc_item<Checker>();
	checker->parser = parser;
	init_checker(checker);
	if (!init_parser(parser)) {
		return 1;
	}
	parser->package_parsed_proc = check_collect_package_entities_worker_proc;

	String raw_input = make_string(reinterpret_cast<const u8 *>(input_path.c_str()), static_cast<isize>(input_path.size()));
	String init_filename = path_to_full_path(permanent_allocator(), raw_input);
	init_build_paths(init_filename);

	if (parse_packages(parser, init_filename) != ParseFile_None) {
		if (any_errors()) print_all_errors();
		thread_pool_destroy(&global_thread_pool);
		return 1;
	}
	if (any_errors()) {
		print_all_errors();
		thread_pool_destroy(&global_thread_pool);
		return 1;
	}
	release_held_errors();

	check_parsed_files(checker);
	if (any_errors()) {
		print_all_errors();
		thread_pool_destroy(&global_thread_pool);
		return 1;
	}

	/* Run PIR v1.0.0 HIR Code Generator */
	PirGen gen;
	gen.cfg.target_triple   = tinfo.triple;
	gen.cfg.target_info     = tinfo;
	gen.cfg.emit_debug_loc  = emit_debug;
	gen.cfg.interp_mode     = (mode == MODE_INTERP);
	gen.cfg.no_bounds_check = no_bounds;
	gen.cfg.no_entry_point  = no_entry;

	PirBuf pir_out;
	pir_buf_init(&pir_out);
	bool gen_ok = pir_generate_module(&gen, checker, &pir_out);
	thread_pool_destroy(&global_thread_pool);

	if (!gen_ok) {
		pir_buf_free(&pir_out);
		return 1;
	}

	/* Handle output mode */
	if (mode == MODE_EMIT_PIR) {
		if (!out_path.empty()) {
			bool ok = write_text_file(out_path, pir_out.data, pir_out.len);
			pir_buf_free(&pir_out);
			return ok ? 0 : 1;
		}
		std::fwrite(pir_out.data, 1, pir_out.len, stdout);
		pir_buf_free(&pir_out);
		return 0;
	}

	/* Write PIR to temporary file for pirc */
	char tmp_pir_tmpl[] = "/tmp/odin_pir_XXXXXX.pir";
	int tmp_fd = mkstemps(tmp_pir_tmpl, 4);
	if (tmp_fd < 0) {
		std::perror("mkstemps");
		pir_buf_free(&pir_out);
		return 1;
	}
	close(tmp_fd);
	std::string tmp_pir(tmp_pir_tmpl);
	if (!write_text_file(tmp_pir, pir_out.data, pir_out.len)) {
		unlink(tmp_pir.c_str());
		pir_buf_free(&pir_out);
		return 1;
	}
	pir_buf_free(&pir_out);

	int rc = 0;
	if (mode == MODE_VERIFY_HIR) {
		rc = run_subproc({pirc_path, "--verify-hir", tmp_pir});
	} else if (mode == MODE_INTERP) {
		rc = run_subproc({pirc_path, "--interp", opt_flag, tmp_pir});
	} else if (mode == MODE_EMIT_ASM) {
		std::string dst = out_path.empty() ? "out.s" : out_path;
		rc = run_subproc({pirc_path, "--target=" + std::string(tinfo.triple), opt_flag, "-S", tmp_pir, "-o", dst});
	} else if (mode == MODE_EMIT_OBJ) {
		std::string dst = out_path.empty() ? "out.o" : out_path;
		rc = run_subproc({pirc_path, "--target=" + std::string(tinfo.triple), opt_flag, "-c", tmp_pir, "-o", dst});
	} else {
		/* Compile to object file via pirc, then link with cc */
		std::string tmp_obj = tmp_pir + ".o";
		rc = run_subproc({pirc_path, "--target=" + std::string(tinfo.triple), opt_flag, "-c", tmp_pir, "-o", tmp_obj});
		if (rc == 0) {
			std::string dst = out_path.empty() ? "a.out" : out_path;
			std::vector<std::string> link_cmd;
			link_cmd.push_back("cc");
#if defined(__APPLE__)
			if (std::strcmp(tinfo.os, "darwin") == 0 || std::strcmp(tinfo.os, "macos") == 0 ||
			    std::strstr(tinfo.triple, "darwin") != nullptr) {
				link_cmd.push_back("-arch");
				link_cmd.push_back((std::strcmp(tinfo.arch, "arm64") == 0 || std::strcmp(tinfo.arch, "aarch64") == 0) ? "arm64" : "x86_64");
			}
#endif
			link_cmd.push_back(tmp_obj);
			for (const auto &obj : extra_objs) link_cmd.push_back(obj);
			link_cmd.push_back("-o");
			link_cmd.push_back(dst);
			link_cmd.push_back("-lm");
			link_cmd.push_back("-lpthread");
			for (const auto &lib : gen.foreign_libs) link_cmd.push_back("-l" + lib);
			for (const auto &lib : extra_libs) link_cmd.push_back("-l" + lib);
			rc = run_subproc(link_cmd);
		}
		unlink(tmp_obj.c_str());
	}

	unlink(tmp_pir.c_str());
	return rc;
}
