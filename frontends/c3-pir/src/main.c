/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_internal.h"
#include "build/build.h"
#include "compiler/compiler.h"
#include "utils/lib.h"
#include "utils/whereami.h"

#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Symbols required by unmodified upstream c3c frontend library */
bool debug_log = false;
jmp_buf on_error_jump;
const char *compiler_exe_name = "c3-pir";

NORETURN void exit_compiler(int exit_value)
{
	ASSERT(exit_value != 0);
	longjmp(on_error_jump, exit_value);
}

static void c3_cleanup(void)
{
	dir_delete_registered();
	symtab_destroy();
	memory_release();
}

static const char *arch_os_to_c3_flag(ArchOsTarget t)
{
	if (t >= 0 && t <= ARCH_OS_TARGET_LAST) return arch_os_target[t];
	return NULL;
}

static bool path_exists(const char *path)
{
	struct stat st;
	return path && stat(path, &st) == 0;
}

static char *find_self_dir(const char *argv0)
{
	const char *exe = find_executable_path();
	if (exe && exe[0])
	{
		return strdup(exe);
	}
	char *dup = strdup(argv0 ? argv0 : ".");
	char *dir = strdup(dirname(dup));
	free(dup);
	return dir;
}

static char *default_stdlib_dir(const char *self_dir)
{
	const char *env = getenv("C3_STDLIB");
	if (env && env[0] && path_exists(env)) return strdup(env);
	char buf[4096];
	snprintf(buf, sizeof(buf), "%s/../build/upstream/c3c/lib", self_dir);
	if (path_exists(buf)) return strdup(buf);
	snprintf(buf, sizeof(buf), "%s/../build/upstream/c3-release/lib", self_dir);
	if (path_exists(buf)) return strdup(buf);
	return NULL;
}

static char *default_pirc_path(const char *self_dir)
{
	const char *env = getenv("PIRC");
	if (env && env[0]) return strdup(env);
	char buf[4096];
	snprintf(buf, sizeof(buf), "%s/../../../build/pirc", self_dir);
	if (path_exists(buf)) return strdup(buf);
	return strdup("pirc");
}

static int run_cmd(char *const argv[])
{
	pid_t pid = fork();
	if (pid < 0)
	{
		perror("c3-pir: fork");
		return 1;
	}
	if (pid == 0)
	{
		execvp(argv[0], argv);
		fprintf(stderr, "c3-pir: failed to exec '%s': %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	int status = 0;
	if (waitpid(pid, &status, 0) < 0)
	{
		perror("c3-pir: waitpid");
		return 1;
	}
	if (WIFEXITED(status)) return WEXITSTATUS(status);
	if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
	return 1;
}

static bool write_file_all(const char *path, const char *data, size_t len)
{
	FILE *f = fopen(path, "wb");
	if (!f)
	{
		fprintf(stderr, "c3-pir: cannot open '%s' for writing: %s\n", path, strerror(errno));
		return false;
	}
	if (len > 0 && fwrite(data, 1, len, f) != len)
	{
		fprintf(stderr, "c3-pir: failed writing '%s'\n", path);
		fclose(f);
		return false;
	}
	fclose(f);
	return true;
}

static void print_usage(void)
{
	fprintf(stderr,
		"Usage: c3-pir [options] <input.c3> [<input2.c3> ...]\n"
		"  --emit-pir             Emit PIR v1.0.0 HIR text (stdout or -o)\n"
		"  --verify-hir           Verify emitted PIR via pirc --verify-hir\n"
		"  --interp               Execute emitted PIR via pirc --interp\n"
		"  -S | --emit-asm        Emit target assembly via pirc\n"
		"  -c                     Compile to native object file (.o) via pirc\n"
		"  -O0 | -O1 | -O2 | -O3  pirc optimization level (default: -O0)\n"
		"  --target=<triple>      PIR target triple (default: host)\n"
		"  --stdlib=<dir>         Path to upstream C3 lib/ directory\n"
		"  --no-stdlib            Compile without C3 standard library\n"
		"  --no-entry             Do not require a main function\n"
		"  --strip-unused         Strip unused functions/globals (default: on)\n"
		"  --no-strip-unused      Keep all functions/globals\n"
		"  --safe=<yes|no>        Enable/disable C3 safety checks (default: no)\n"
		"  -D <feature>           Define C3 feature flag\n"
		"  -g | --debug           Emit structured PIR debug info (.dbg_*/.file/.loc)\n"
		"  --pirc=<path>          Override pirc binary path (or $PIRC)\n"
		"  -o <path>              Output file path\n"
		"  -l<lib>                Extra link library\n");
}

int main(int argc, char *argv[])
{
	const char *target_triple = NULL;
	const char *output_path   = NULL;
	const char *stdlib_dir    = NULL;
	const char *pirc_path     = NULL;
	const char *opt_level     = "-O0";
	const char *safe_mode     = "no";
	bool emit_pir             = false;
	bool emit_asm             = false;
	bool compile_only         = false;
	bool verify_hir           = false;
	bool run_interp           = false;
	bool no_stdlib            = false;
	bool no_entry             = false;
	bool strip_unused_opt     = true;
	bool debug_loc            = false;

	const char *inputs[256];
	int input_count = 0;
	const char *features[64];
	int feature_count = 0;
	const char *link_libs[64];
	int link_lib_count = 0;

	for (int i = 1; i < argc; i++)
	{
		const char *arg = argv[i];
		if (strcmp(arg, "--emit-pir") == 0)
		{
			emit_pir = true;
		}
		else if (strcmp(arg, "-S") == 0 || strcmp(arg, "--emit-asm") == 0)
		{
			emit_asm = true;
		}
		else if (strcmp(arg, "-c") == 0)
		{
			compile_only = true;
		}
		else if (strcmp(arg, "--verify-hir") == 0)
		{
			verify_hir = true;
		}
		else if (strcmp(arg, "--interp") == 0)
		{
			run_interp = true;
		}
		else if (strcmp(arg, "--no-stdlib") == 0)
		{
			no_stdlib = true;
		}
		else if (strcmp(arg, "--no-entry") == 0)
		{
			no_entry = true;
		}
		else if (strcmp(arg, "--strip-unused") == 0)
		{
			strip_unused_opt = true;
		}
		else if (strcmp(arg, "--no-strip-unused") == 0)
		{
			strip_unused_opt = false;
		}
		else if (strcmp(arg, "-g") == 0 || strcmp(arg, "--debug") == 0)
		{
			debug_loc = true;
		}
		else if (strcmp(arg, "-O0") == 0 || strcmp(arg, "-O1") == 0 ||
			 strcmp(arg, "-O2") == 0 || strcmp(arg, "-O3") == 0)
		{
			opt_level = arg;
		}
		else if ((strcmp(arg, "-o") == 0 || strcmp(arg, "--output") == 0) && i + 1 < argc)
		{
			output_path = argv[++i];
		}
		else if (strncmp(arg, "--target=", 9) == 0)
		{
			target_triple = arg + 9;
		}
		else if (strcmp(arg, "--target") == 0 && i + 1 < argc)
		{
			target_triple = argv[++i];
		}
		else if (strncmp(arg, "--stdlib=", 9) == 0)
		{
			stdlib_dir = arg + 9;
		}
		else if (strcmp(arg, "--stdlib") == 0 && i + 1 < argc)
		{
			stdlib_dir = argv[++i];
		}
		else if (strncmp(arg, "--pirc=", 7) == 0)
		{
			pirc_path = arg + 7;
		}
		else if (strcmp(arg, "--pirc") == 0 && i + 1 < argc)
		{
			pirc_path = argv[++i];
		}
		else if (strncmp(arg, "--safe=", 7) == 0)
		{
			safe_mode = arg + 7;
		}
		else if (strcmp(arg, "-D") == 0 && i + 1 < argc)
		{
			if (feature_count < 64) features[feature_count++] = argv[++i];
		}
		else if (strncmp(arg, "-D", 2) == 0 && arg[2] != '\0')
		{
			if (feature_count < 64) features[feature_count++] = arg + 2;
		}
		else if (strncmp(arg, "-l", 2) == 0 && arg[2] != '\0')
		{
			if (link_lib_count < 64) link_libs[link_lib_count++] = arg;
		}
		else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)
		{
			print_usage();
			return 0;
		}
		else if (arg[0] != '-')
		{
			if (input_count < 256) inputs[input_count++] = arg;
		}
		else
		{
			fprintf(stderr, "c3-pir: unknown option '%s'\n", arg);
			return 1;
		}
	}

	if (input_count == 0)
	{
		fprintf(stderr, "c3-pir: missing input .c3 file\n");
		print_usage();
		return 1;
	}

	char *self_dir     = find_self_dir(argv[0]);
	char *auto_stdlib  = stdlib_dir ? strdup(stdlib_dir) : default_stdlib_dir(self_dir);
	char *resolved_pirc = pirc_path ? strdup(pirc_path) : default_pirc_path(self_dir);

	PirTargetInfo tinfo;
	if (!pir_query_target_info(resolved_pirc, target_triple, &tinfo))
	{
		fprintf(stderr, "c3-pir: unsupported or invalid target '%s'\n",
		        target_triple ? target_triple : "<host>");
		free(self_dir);
		free(auto_stdlib);
		free(resolved_pirc);
		return 1;
	}
	target_triple = tinfo.triple;

	/* Configure bridge global state */
	memset(&g_pir_bridge, 0, sizeof(g_pir_bridge));
	g_pir_bridge.target_triple  = target_triple;
	snprintf(g_pir_bridge.arch, sizeof(g_pir_bridge.arch), "%s", tinfo.arch);
	g_pir_bridge.emit_debug_loc = debug_loc;
	g_pir_bridge.interp_mode    = run_interp;
	g_pir_bridge.strip_unused   = strip_unused_opt;
	g_pir_bridge.ptr_bytes      = tinfo.ptr_bytes;
	g_pir_bridge.ptr_align      = tinfo.ptr_align > 0 ? tinfo.ptr_align : tinfo.ptr_bytes;
	g_pir_bridge.c_int_bytes    = tinfo.c_int_bytes > 0 ? tinfo.c_int_bytes : (tinfo.ptr_bytes == 2 ? 2 : 4);
	g_pir_bridge.is_big_endian  = tinfo.is_big_endian;
	pir_buf_init(&g_pir_bridge.output);

	/* Build synthetic argv for unmodified upstream c3c frontend */
	const char *c3_argv[512];
	int c3_argc = 0;
	c3_argv[c3_argc++] = argv[0];
	c3_argv[c3_argc++] = (compile_only || no_entry) ? "compile-only" : "compile";
	c3_argv[c3_argc++] = "--single-module=yes";
	c3_argv[c3_argc++] = strip_unused_opt ? "--strip-unused=yes" : "--strip-unused=no";
	c3_argv[c3_argc++] = (strcmp(safe_mode, "yes") == 0) ? "--safe=yes" : "--safe=no";
	if (no_entry) c3_argv[c3_argc++] = "--no-entry";
	if (no_stdlib)
	{
		c3_argv[c3_argc++] = "--use-stdlib=no";
	}
	else if (auto_stdlib)
	{
		c3_argv[c3_argc++] = "--stdlib";
		c3_argv[c3_argc++] = auto_stdlib;
	}
	ArchOsTarget aot = pir_target_info_to_arch_os(&tinfo);
	const char *c3_tgt = arch_os_to_c3_flag(aot);
	if (c3_tgt)
	{
		c3_argv[c3_argc++] = "--target";
		c3_argv[c3_argc++] = c3_tgt;
	}
	for (int i = 0; i < feature_count; i++)
	{
		c3_argv[c3_argc++] = "-D";
		c3_argv[c3_argc++] = features[i];
	}
	for (int i = 0; i < input_count; i++)
	{
		c3_argv[c3_argc++] = inputs[i];
	}

	/* Run unmodified upstream c3c frontend -> c_gen() -> PIR buffer */
	compiler_exe_name = argv[0];
	int jmp_res = setjmp(on_error_jump);
	if (jmp_res == 0)
	{
		memory_init(0);
		BuildOptions build_options = parse_arguments(c3_argc, c3_argv);
		compiler_init(&build_options);
		compile_target(&build_options);
		c3_cleanup();
	}
	else
	{
		c3_cleanup();
		if (jmp_res != COMPILER_SUCCESS_EXIT)
		{
			pir_buf_free(&g_pir_bridge.output);
			free(self_dir);
			free(auto_stdlib);
			free(resolved_pirc);
			return jmp_res;
		}
	}

	if (!g_pir_bridge.generated || g_pir_bridge.had_error)
	{
		fprintf(stderr, "c3-pir: PIR generation failed\n");
		pir_buf_free(&g_pir_bridge.output);
		free(self_dir);
		free(auto_stdlib);
		free(resolved_pirc);
		return 1;
	}

	int rc = 0;
	if (emit_pir)
	{
		if (output_path)
		{
			if (!write_file_all(output_path, g_pir_bridge.output.data, g_pir_bridge.output.len)) rc = 1;
		}
		else
		{
			fwrite(g_pir_bridge.output.data, 1, g_pir_bridge.output.len, stdout);
		}
		pir_buf_free(&g_pir_bridge.output);
		free(self_dir);
		free(auto_stdlib);
		free(resolved_pirc);
		return rc;
	}

	/* Write PIR to a unique temporary directory under TMPDIR */
	char tmp_dir[PATH_MAX];
	tmp_dir[0] = '\0';
	char tmp_pir[PATH_MAX];
	tmp_pir[0] = '\0';
	{
		const char *td = getenv("TMPDIR");
		if (!td || td[0] == '\0') td = "/tmp";
		size_t dlen = strlen(td);
		while (dlen > 1 && td[dlen - 1] == '/') dlen--;
		int tn = (dlen == 1 && td[0] == '/')
		             ? snprintf(tmp_dir, sizeof(tmp_dir), "/c3_pir_XXXXXX")
		             : snprintf(tmp_dir, sizeof(tmp_dir), "%.*s/c3_pir_XXXXXX", (int)dlen, td);
		if (tn < 0 || (size_t)tn >= sizeof(tmp_dir) || !mkdtemp(tmp_dir))
		{
			fprintf(stderr, "c3-pir: cannot create temp dir: %s\n", strerror(errno));
			tmp_dir[0] = '\0';
			rc = 1;
			goto done;
		}
		int pn = snprintf(tmp_pir, sizeof(tmp_pir), "%s/mod.pir", tmp_dir);
		if (pn < 0 || (size_t)pn >= sizeof(tmp_pir))
		{
			fprintf(stderr, "c3-pir: temp PIR path too long\n");
			tmp_pir[0] = '\0';
			rc = 1;
			goto done;
		}
	}
	if (!write_file_all(tmp_pir, g_pir_bridge.output.data, g_pir_bridge.output.len))
	{
		rc = 1;
		goto done;
	}

	if (verify_hir)
	{
		char *cmd[] = { resolved_pirc, "--verify-hir", tmp_pir, NULL };
		rc = run_cmd(cmd);
		goto done;
	}

	if (run_interp)
	{
		char *cmd[] = { resolved_pirc, "--interp", (char *)opt_level, tmp_pir, NULL };
		rc = run_cmd(cmd);
		goto done;
	}

	if (emit_asm)
	{
		const char *out_s = output_path ? output_path : "out.s";
		char tgt_flag[128];
		snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", target_triple);
		char *cmd[] = { resolved_pirc, tgt_flag, (char *)opt_level, "-S", "-o", (char *)out_s, tmp_pir, NULL };
		rc = run_cmd(cmd);
		goto done;
	}

	if (compile_only)
	{
		const char *out_o = output_path ? output_path : "out.o";
		char tgt_flag[128];
		snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", target_triple);
		char *cmd[] = { resolved_pirc, tgt_flag, (char *)opt_level, "-c", "-o", (char *)out_o, tmp_pir, NULL };
		rc = run_cmd(cmd);
		goto done;
	}

	/* Native executable: pirc -S -> cc (with arch for macOS cross-compile) */
	{
		const char *out_bin = output_path ? output_path : "a.out";
		char tmp_s[PATH_MAX];
		int sn = snprintf(tmp_s, sizeof(tmp_s), "%s/mod.s", tmp_dir);
		if (sn < 0 || (size_t)sn >= sizeof(tmp_s))
		{
			fprintf(stderr, "c3-pir: temp asm path too long\n");
			rc = 1;
			goto done;
		}
		char tgt_flag[128];
		snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", target_triple);

		char *pirc_cmd[] = { resolved_pirc, tgt_flag, (char *)opt_level, "-S", "-o", tmp_s, tmp_pir, NULL };
		rc = run_cmd(pirc_cmd);
		if (rc != 0)
		{
			unlink(tmp_s);
			goto done;
		}

		char *cc_argv[128];
		int cc_argc = 0;
		cc_argv[cc_argc++] = "cc";
		if (strcmp(tinfo.os, "macos") == 0)
		{
			if (strcmp(tinfo.arch, "x86_64") == 0)
			{
				cc_argv[cc_argc++] = "-arch";
				cc_argv[cc_argc++] = "x86_64";
			}
			else if (strcmp(tinfo.arch, "aarch64") == 0)
			{
				cc_argv[cc_argc++] = "-arch";
				cc_argv[cc_argc++] = "arm64";
			}
		}
		cc_argv[cc_argc++] = tmp_s;
		cc_argv[cc_argc++] = "-o";
		cc_argv[cc_argc++] = (char *)out_bin;
		cc_argv[cc_argc++] = "-lm";
		for (int i = 0; i < link_lib_count; i++)
		{
			cc_argv[cc_argc++] = (char *)link_libs[i];
		}
		cc_argv[cc_argc] = NULL;
		rc = run_cmd(cc_argv);
		unlink(tmp_s);
	}

done:
	if (tmp_pir[0]) unlink(tmp_pir);
	if (tmp_dir[0]) rmdir(tmp_dir);
	pir_buf_free(&g_pir_bridge.output);
	free(self_dir);
	free(auto_stdlib);
	free(resolved_pirc);
	return rc;
}
