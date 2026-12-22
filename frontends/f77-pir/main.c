/****************************************************************
Copyright 1990-1996, 2000-2001 by AT&T, Lucent Technologies and Bellcore.

Permission to use, copy, modify, and distribute this software
and its documentation for any purpose and without fee is hereby
granted, provided that the above copyright notice appear in all
copies and that both that the copyright notice and this
permission notice and warranty disclaimer appear in supporting
documentation, and that the names of AT&T, Bell Laboratories,
Lucent or Bellcore or any of their entities not be used in
advertising or publicity pertaining to distribution of the
software without specific, written prior permission.

AT&T, Lucent and Bellcore disclaim all warranties with regard to
this software, including all implied warranties of
merchantability and fitness.  In no event shall AT&T, Lucent or
Bellcore be liable for any special, indirect or consequential
damages or any damages whatsoever resulting from loss of use,
data or profits, whether in an action of contract, negligence or
other tortious action, arising out of or in connection with the
use or performance of this software.
****************************************************************/

extern char F2C_version[];

#include "defs.h"
#include "parse.h"
#include "pir_emit.h"

int complex_seen, dcomplex_seen;

LOCAL int Max_ftn_files;

int badargs;
char **ftn_files;
int current_ftn_file = 0;

flag ftn66flag = NO;
flag nowarnflag = NO;
flag noextflag = NO;
flag  no66flag = NO;		/* Must also set noextflag to this
					   same value */
flag zflag = YES;		/* recognize double complex intrinsics */
flag debugflag = NO;
flag onetripflag = NO;
flag shiftcase = YES;
flag undeftype = NO;
flag checksubs = NO;
flag r8flag = NO;
flag use_bs = YES;
flag keepsubs = NO;
flag byterev = NO;
int intr_omit;
static int no_cd, no_i90;
#ifdef TYQUAD
flag use_tyquad = YES;
#ifndef NO_LONG_LONG
flag allow_i8c = YES;
#endif
#endif
int tyreal = TYREAL;
int tycomplex = TYCOMPLEX;

int maxregvar = MAXREGVAR;	/* if maxregvar > MAXREGVAR, error */
int maxequiv = MAXEQUIV;
int maxext = MAXEXT;
int maxstno = MAXSTNO;
int maxctl = MAXCTL;
int maxhash = MAXHASH;
int maxliterals = MAXLITERALS;
int maxcontin = MAXCONTIN;
int maxlablist = MAXLABLIST;
int extcomm, ext1comm, useauto = YES;
int can_include = YES;	/* so we can disable includes for netlib */

static int useshortints = NO;	/* YES => tyint = TYSHORT */
static int uselongints = NO;	/* YES => tyint = TYLONG */
int uselonglong = NO;		/* YES => tyint = TYLONG; adjust typesizes for 64-bit ints */
int addftnsrc = NO;		/* Include ftn source in output */
int usedefsforcommon = NO;	/* Use #defines for common reference */
int forcedouble = -1;		/* force real functions to double (-1 = target default) */
int dneg = NO;			/* f77 treatment of unary minus */
int Ansi = YES;
int def_equivs = YES;
int tyioint = TYLONG;
int szleng = SZLENG;
int inqmask = M(TYLONG)|M(TYLOGICAL);
int wordalign = NO;
int forcereal = NO;
int warn72 = NO;
static int help, showver, skipC, skipversion;
char *file_name, *filename0, *parens;
int Castargs = 1;
static int Castargs1;
static int typedefs = 0;
int chars_per_wd = 4, gflag, protostatus;
static int target_flag_seen = 0;
int retcode = 0;
int infertypes = 1;
char used_rets[TYSUBR+1];
extern char *tmpdir;
static int h0align = 0;
char *halign, *ohalign;
int krparens = NO;
int hsize;	/* for padding under -h */
int htype;	/* for wr_equiv_init under -h */
int trapuv;
chainp Iargs;
int wantfname = NO;

#define f2c_entry(swit,count,type,store,size) \
	p_entry ("-", swit, 0, count, type, store, size)

static arg_info table[] = {
    f2c_entry ("w66", P_NO_ARGS, P_INT, &ftn66flag, YES),
    f2c_entry ("w", P_NO_ARGS, P_INT, &nowarnflag, YES),
    f2c_entry ("66", P_NO_ARGS, P_INT, &no66flag, YES),
    f2c_entry ("1", P_NO_ARGS, P_INT, &onetripflag, YES),
    f2c_entry ("onetrip", P_NO_ARGS, P_INT, &onetripflag, YES),
    f2c_entry ("I2", P_NO_ARGS, P_INT, &useshortints, YES),
    f2c_entry ("I4", P_NO_ARGS, P_INT, &uselongints, YES),
    f2c_entry ("U", P_NO_ARGS, P_INT, &shiftcase, NO),
    f2c_entry ("u", P_NO_ARGS, P_INT, &undeftype, YES),
    f2c_entry ("O", P_ONE_ARG, P_INT, &maxregvar, 0),
    f2c_entry ("C", P_NO_ARGS, P_INT, &checksubs, YES),
    f2c_entry ("Nq", P_ONE_ARG, P_INT, &maxequiv, 0),
    f2c_entry ("Nx", P_ONE_ARG, P_INT, &maxext, 0),
    f2c_entry ("Ns", P_ONE_ARG, P_INT, &maxstno, 0),
    f2c_entry ("Nc", P_ONE_ARG, P_INT, &maxctl, 0),
    f2c_entry ("Nn", P_ONE_ARG, P_INT, &maxhash, 0),
    f2c_entry ("NL", P_ONE_ARG, P_INT, &maxliterals, 0),
    f2c_entry ("NC", P_ONE_ARG, P_INT, &maxcontin, 0),
    f2c_entry ("Nl", P_ONE_ARG, P_INT, &maxlablist, 0),
    f2c_entry ("c", P_NO_ARGS, P_INT, &addftnsrc, YES),
    f2c_entry ("p", P_NO_ARGS, P_INT, &usedefsforcommon, YES),
    f2c_entry ("R", P_NO_ARGS, P_INT, &forcedouble, NO),
    f2c_entry ("!R", P_NO_ARGS, P_INT, &forcedouble, YES),
    f2c_entry ("A", P_NO_ARGS, P_INT, &Ansi, YES),
    f2c_entry ("K", P_NO_ARGS, P_INT, &Ansi, NO),
    f2c_entry ("ext", P_NO_ARGS, P_INT, &noextflag, YES),
    f2c_entry ("z", P_NO_ARGS, P_INT, &zflag, NO),
    f2c_entry ("a", P_NO_ARGS, P_INT, &useauto, YES),
    f2c_entry ("!a", P_NO_ARGS, P_INT, &useauto, NO),
    f2c_entry ("o", P_ONE_ARG, P_STRING, &pir_output_path, 0),
    f2c_entry ("target", P_ONE_ARG, P_STRING, &pir_target_triple, 0),
    f2c_entry ("-target", P_ONE_ARG, P_STRING, &pir_target_triple, 0),
    f2c_entry ("no-noalias", P_NO_ARGS, P_INT, &pir_use_noalias, 0),
    f2c_entry ("-no-noalias", P_NO_ARGS, P_INT, &pir_use_noalias, 0),
    f2c_entry ("r8", P_NO_ARGS, P_INT, &r8flag, YES),
    f2c_entry ("i2", P_NO_ARGS, P_INT, &tyioint, NO),
    f2c_entry ("w8", P_NO_ARGS, P_INT, &wordalign, YES),
    f2c_entry ("!I", P_NO_ARGS, P_INT, &can_include, NO),
    f2c_entry ("W", P_ONE_ARG, P_INT, &chars_per_wd, 0),
    f2c_entry ("g", P_NO_ARGS, P_INT, &gflag, YES),
    f2c_entry ("T", P_ONE_ARG, P_STRING, &tmpdir, 0),
    f2c_entry ("E", P_NO_ARGS, P_INT, &extcomm, 1),
    f2c_entry ("e1c", P_NO_ARGS, P_INT, &ext1comm, 1),
    f2c_entry ("ec", P_NO_ARGS, P_INT, &ext1comm, 2),
    f2c_entry ("C++", P_NO_ARGS, P_INT, &Ansi, 2),
    f2c_entry ("P", P_NO_ARGS, P_INT, &Castargs, 3),
    f2c_entry ("Ps", P_NO_ARGS, P_INT, &protostatus, 1),
    f2c_entry ("!P", P_NO_ARGS, P_INT, &Castargs, 0),
    f2c_entry ("!c", P_NO_ARGS, P_INT, &skipC, 1),
    f2c_entry ("!it", P_NO_ARGS, P_INT, &infertypes, 0),
    f2c_entry ("h", P_NO_ARGS, P_INT, &h0align, 1),
    f2c_entry ("hd", P_NO_ARGS, P_INT, &h0align, 2),
    f2c_entry ("kr", P_NO_ARGS, P_INT, &krparens, 1),
    f2c_entry ("krd", P_NO_ARGS, P_INT, &krparens, 2),
    f2c_entry ("!bs", P_NO_ARGS, P_INT, &use_bs, NO),
    f2c_entry ("r", P_NO_ARGS, P_INT, &forcereal, YES),
    f2c_entry ("72", P_NO_ARGS, P_INT, &warn72, 1),
    f2c_entry ("f", P_NO_ARGS, P_INT, &warn72, 2),
    f2c_entry ("s", P_NO_ARGS, P_INT, &keepsubs, 1),
    f2c_entry ("d", P_ONE_ARG, P_STRING, &outbuf, 0),
    f2c_entry ("cd", P_NO_ARGS, P_INT, &no_cd, 1),
    f2c_entry ("i90", P_NO_ARGS, P_INT, &no_i90, 2),
    f2c_entry ("trapuv", P_NO_ARGS, P_INT, &trapuv, 1),
#ifdef TYQUAD
#ifndef NO_LONG_LONG
    f2c_entry ("!i8const", P_NO_ARGS, P_INT, &allow_i8c, NO),
#endif
    f2c_entry ("!i8", P_NO_ARGS, P_INT, &use_tyquad, NO),
    f2c_entry ("I8", P_NO_ARGS, P_INT, &uselonglong, YES),
    f2c_entry ("cf", P_NO_ARGS, P_INT, &wantfname, NO),
#endif

	/* options omitted from man pages */

	/* -b ==> for unformatted I/O, call do_unio (for noncharacter  */
	/* data of length > 1 byte) and do_ucio (for the rest) rather  */
	/* than do_uio.  This permits modifying libI77 to byte-reverse */
	/* numeric data. */

    f2c_entry ("b", P_NO_ARGS, P_INT, &byterev, YES),

	/* -ev ==> implement equivalence with initialized pointers */
    f2c_entry ("ev", P_NO_ARGS, P_INT, &def_equivs, NO),

	/* -!it used to be the default when -it was more agressive */

    f2c_entry ("it", P_NO_ARGS, P_INT, &infertypes, 1),

	/* -Pd is similar to -P, but omits :ref: lines */
    f2c_entry ("Pd", P_NO_ARGS, P_INT, &Castargs, 2),

	/* -t ==> emit typedefs (under -A or -C++) for procedure
		argument types used.  This is meant for netlib's
		f2c service, so -A and -C++ will work with older
		versions of f2c.h
		*/
    f2c_entry ("t", P_NO_ARGS, P_INT, &typedefs, 1),

	/* -!V ==> omit version msg (to facilitate using diff in
		regression testing)
		*/
    f2c_entry ("!V", P_NO_ARGS, P_INT, &skipversion, 1),

	/* -Dnnn = debug level nnn */

    f2c_entry ("D", P_ONE_ARG, P_INT, &debugflag, YES),

	/* -dneg ==> under (default) -!R, imitate f77's bizarre	*/
	/* treatment of unary minus of REAL expressions by	*/
	/* promoting them to DOUBLE PRECISION . */

    f2c_entry ("dneg", P_NO_ARGS, P_INT, &dneg, YES),

	/* -?, --help, -v, --version */

    f2c_entry ("?", P_NO_ARGS, P_INT, &help, YES),
    f2c_entry ("-help", P_NO_ARGS, P_INT, &help, YES),

    f2c_entry ("v", P_NO_ARGS, P_INT, &showver, YES),
    f2c_entry ("-version", P_NO_ARGS, P_INT, &showver, YES)

}; /* table */

extern char *c_functions;	/* "c_functions"	*/
extern char *coutput;		/* "c_output"		*/
extern char *initfname;		/* "raw_data"		*/
extern char *blkdfname;		/* "block_data"		*/
extern char *p1_file;		/* "p1_file"		*/
extern char *p1_bakfile;	/* "p1_file.BAK"	*/
extern char *sortfname;		/* "init_file"		*/
extern char *proto_fname;	/* "proto_file"		*/
FILE *protofile;

 void
set_externs(Void)
{
    static char *hset[3] = { 0, "integer", "doublereal" };

/* Adjust the global flags according to the command line parameters */

    if (keepsubs) {
	fprintf(diagfile, "Error: -s is not supported by f77-pir\n");
	exit(1);
	}
    if (uselonglong) {
	fprintf(diagfile, "Error: -I8 is not supported by f77-pir\n");
	exit(1);
	}
    if (!tyioint) {
	fprintf(diagfile, "Error: -i2 is not supported by f77-pir\n");
	exit(1);
	}
    if (chars_per_wd != 4) {
	fprintf(diagfile, "Error: -W%d is not supported by f77-pir (only 4-byte words are supported)\n",
		chars_per_wd);
	exit(1);
	}

    if (maxhash < 1 || maxext < 1 || maxequiv < 1 || maxstno < 1
     || maxctl < 1 || maxliterals < 1 || maxcontin < 1 || maxlablist < 1) {
	fprintf(diagfile, "Error: table size limit (-N*) must be >= 1\n");
	exit(1);
	}
    if (maxregvar < 0) {
	fprintf(diagfile, "Error: -O parameter must be >= 0\n");
	exit(1);
	}

    pir_init_target_info();
    pir_sync_target_typesizes();
    if (forcedouble < 0)
	forcedouble = pir_target_default_forcedouble();
    if (wordalign)
	typealign[TYDREAL] = typealign[TYDCOMPLEX] = typealign[TYREAL];
    szleng = typesize[TYLONG];
    if (useshortints) {
	/* inqmask = M(TYLONG); */
	/* used to disallow LOGICAL in INQUIRE under -I2 */
	protorettypes[TYLOGICAL] = "shortlogical";
	casttypes[TYLOGICAL] = "K_fp";
	if (uselongints) {
		err ("Can't use both long and short ints");
		exit(1);
		}
	else {
		tyint = tylogical = TYSHORT;
		tylog = TYLOGICAL2;
		}
	}
    else if (uselongints)
	tyint = TYLONG;

    if (h0align) {
	if (tyint == TYLONG && wordalign)
		h0align = 1;
    	ohalign = halign = hset[h0align];
	htype = h0align == 1 ? tyint : TYDREAL;
	hsize = typesize[htype];
	}

    if (no66flag)
	noextflag = no66flag;
    if (noextflag)
	zflag = 0;

    if (r8flag) {
	tyreal = TYDREAL;
	tycomplex = TYDCOMPLEX;
	r8fix();
	}
    if (forcedouble) {
	protorettypes[TYREAL] = "E_f";
	casttypes[TYREAL] = "E_fp";
	}
    else
	dneg = 0;

#ifndef NO_LONG_LONG
    if (!use_tyquad)
	allow_i8c = 0;
#endif

    if (maxregvar > MAXREGVAR) {
	warni("-O%d: too many register variables", maxregvar);
	maxregvar = MAXREGVAR;
    } /* if maxregvar > MAXREGVAR */

/* Check the list of input files */

    {
	int bad, i, cur_max = Max_ftn_files;

	for (i = bad = 0; i < cur_max && ftn_files[i]; i++)
	    if (ftn_files[i][0] == '-') {
		errstr ("Invalid flag '%s'", ftn_files[i]);
		bad++;
		}
	if (bad)
		exit(1);

    } /* block */
} /* set_externs */


 static int
I_args(int argc, char **a)
{
	char **a0, **a1, **ae, *s;

	ae = a + argc;
	a0 = a;
	for(a1 = ++a; a < ae; a++) {
		if (!(s = *a))
			break;
		if (strncmp(s, "--target=", 9) == 0) {
			pir_target_triple = s + 9;
			target_flag_seen = 1;
			}
		else if (strcmp(s, "--no-noalias") == 0) {
			pir_use_noalias = 0;
			}
		else if (strcmp(s, "--fast-fp") == 0 || strcmp(s, "-ffast-math") == 0) {
			pir_fast_fp = 1;
			}
		else if (strcmp(s, "--strict-fp") == 0) {
			pir_fast_fp = 0;
			}
		else if (*s == '-' && s[1] == 'I' && s[2]
		  && (s[3] || s[2] != '2' && s[2] != '4' && s[2] != '8'))
			Iargs = mkchain(s+2, Iargs);
		else
			*a1++ = s;
		}
	Iargs = revchain(Iargs);
	*a1 = 0;
	return a1 - a0;
	}

 static void
omit_non_f(Void)
{
	/* accept .f, .F, .f77, .F77, .for, .FOR */
	char *s, *dot;
	int i, k;

	for(i = k = 0; (s = ftn_files[k]) != NULL; k++) {
		dot = strrchr(s, '.');
		if (dot && (strcmp(dot, ".f") == 0 || strcmp(dot, ".F") == 0
			 || strcmp(dot, ".f77") == 0 || strcmp(dot, ".F77") == 0
			 || strcmp(dot, ".for") == 0 || strcmp(dot, ".FOR") == 0)) {
			ftn_files[i++] = s;
			continue;
			}
		fprintf(diagfile, "\"%s\" does not have a Fortran 77 extension (.f/.F/.f77/.for)\n", s);
		}
	if (i != k) {
		retcode = 1;
		fflush(diagfile);
		if (!i)
			exit(1);
		ftn_files[i] = 0;
		}
	}

 static void
show_version(Void)
{
	printf("f77-pir (Fortran 77 -> PIR v1.0.0 frontend, adapted from f2c %s)\n", F2C_version);
	}

 static void
show_help(char *progname)
{
	show_version();
	if (!progname)
		progname = "f77-pir";
	printf("Usage: %s [ option ... ] [file.f ...]\n"
	       "Options:\n"
	       "  -o <file.pir>      Write PIR output to <file.pir>\n"
	       "  --target=<triple>  Emit .target \"<triple>\" directive\n"
	       "  --no-noalias       Disable Fortran noalias parameter attributes\n"
	       "  --fast-fp          Emit [fast] FP flags (default; enables FMA & FP vector reductions)\n"
	       "  --strict-fp        Disable [fast] FP contraction/reassociation\n"
	       "  -R / -!R           Return REAL functions as f32 (-R) vs f64 (-!R; auto per target)\n"
	       "  -r8                Promote REAL to DOUBLE PRECISION\n"
	       "  -u                 Implicit none (undeclared variables are errors)\n"
	       "  -a / -!a           Automatic (stack, default) vs static local variables\n"
	       "  -C                 Generate array subscript bounds checks\n"
	       "  -I<dir>            Add INCLUDE search directory\n"
	       "  -w                 Suppress warnings\n",
	       progname);
	}

 static char *
pir_default_outname(const char *src)
{
	const char *s1 = strrchr(src, '/');
	const char *s2 = strrchr(src, '\\');
	const char *sep = (s1 && s2) ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
	const char *base = sep ? sep + 1 : src;
	const char *dot;
	size_t dirlen = (outbuf && *outbuf) ? strlen(outbuf) : 0;
	size_t len;
	char *res;

	dot = strrchr(base, '.');
	len = dot ? (size_t)(dot - base) : strlen(base);
	res = (char *)ckalloc((int)(dirlen + len + 5));
	if (dirlen)
		memcpy(res, outbuf, dirlen);
	memcpy(res + dirlen, base, len);
	memcpy(res + dirlen + len, ".pir", 5);
	return res;
}

 static int
validate_target_triple(const char *t)
{
	const unsigned char *p = (const unsigned char *)t;
	if (!p || !*p) {
		fprintf(diagfile, "Error: --target requires a non-empty target triple\n");
		return 0;
		}
	if (*p == '=') {
		fprintf(diagfile, "Error: invalid target triple '%s' (use --target=<triple> or -target <triple>)\n", t);
		return 0;
		}
	for (; *p; ++p) {
		if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\') {
			fprintf(diagfile, "Error: invalid character in target triple\n");
			return 0;
			}
		}
	return 1;
}

 int
main(int argc, char **argv)
{
	int k;
	FILE *c_output;
	static char stderrbuf[BUFSIZ];
	extern char **dfltproc, *dflt1proc[];

	diagfile = stderr;
	setbuf(stderr, stderrbuf);	/* arrange for fast error msgs */
	pir_argv0 = (argc > 0 && argv) ? argv[0] : NULL;

	argkludge(&argc, &argv);		/* for _WIN32 */
	argc = I_args(argc, argv);	/* extract -I, --target=, --no-noalias args */
	Max_ftn_files = argc - 1;
	ftn_files = (char **)ckalloc((argc+1)*sizeof(char *));

	parse_args (argc, argv, table, sizeof(table)/sizeof(arg_info),
		ftn_files, Max_ftn_files);
	if (badargs)
		return 1;
	if (target_flag_seen || pir_target_triple != NULL) {
		if (!validate_target_triple(pir_target_triple))
			return 1;
		}
	if (help) {
		show_help(argv[0]);
		return 0;
		}
	if (showver && !ftn_files[0]) {
		show_version();
		return 0;
		}
	intr_omit = no_cd | no_i90;
	Castargs = Castargs1 = 1;
	dfltproc = dflt1proc;

	outbuf_adjust();
	set_externs();
	if (pir_output_path && *pir_output_path && ftn_files[0] && ftn_files[1]) {
		fprintf(diagfile, "Error: cannot specify -o with multiple input files\n");
		fflush(diagfile);
		return 1;
		}
	fileinit();
	omit_non_f();

	for(k = 0; ftn_files[k+1]; k++)
		if (dofork(ftn_files[k]))
			break;
	filename0 = file_name = ftn_files[current_ftn_file = k];
	if (!file_name)
		file_name = "";

	set_tmp_names();
	sigcatch(0);

	c_file   = opf(c_functions, textwrite);
	pir_decls_file = opf(pir_decls_fname, textwrite);
	pass1_file = opf(p1_file, binwrite);
	initkey();
	c_output = NULL;
	coutput = NULL;

	if(inilex( copys(file_name) ))
		done(1);
	if (filename0 && wantfname) {
		fprintf(diagfile, "%s:\n", file_name);
		fflush(diagfile);
	}

	procinit();
	if((k = yyparse()) != 0)
	{
		fprintf(diagfile, "Bad parse, return code %d\n", k);
		done(1);
	}

	if (parstate != OUTSIDE) {
		err("missing final END statement");
		nerr = 1;
		goto C_skipped;
	}

	if (nerr || skipC)
		goto C_skipped;

	clf(&c_file, "c_file", 1);
	clf(&pir_decls_file, "pir_decls_file", 1);

	if (pir_output_path && *pir_output_path) {
		if (strcmp(pir_output_path, "-") == 0) {
			c_output = stdout;
			coutput = NULL;
		} else {
			coutput = pir_output_path;
			if (!(c_output = fopen(coutput, textwrite))) {
				char *bad = coutput;
				coutput = NULL;
				fatalstr("can't open %.86s", bad);
			}
		}
	} else if (filename0 && *filename0) {
		coutput = pir_default_outname(filename0);
		if (!(c_output = fopen(coutput, textwrite))) {
			char *bad = coutput;
			coutput = NULL;
			fatalstr("can't open %.86s", bad);
		}
	} else {
		c_output = stdout;
		coutput = NULL;
	}

	/* Emit final PIR v1.0.0 module */
	pir_emit_module_header(c_output);
	if (blkdfile)
		pir_emit_init_data(&blkdfile, blkdfname, c_output, 1);
	pir_emit_commons(c_output);
	pir_emit_literals(c_output);

	if ((pir_decls_file = fopen(pir_decls_fname, textread)) == NULL)
		Fatal("main - couldn't reopen pir_decls_file");
	ffilecopy(pir_decls_file, c_output);
	fclose(pir_decls_file);
	pir_decls_file = NULL;

	pir_emit_externs(c_output);

	if ((c_file = fopen(c_functions, textread)) == NULL)
		Fatal("main - couldn't reopen c_functions");
	ffilecopy(c_file, c_output);
	fclose(c_file);
	c_file = NULL;

	if (*main_alias)
		pir_emit_main_alias(c_output, main_alias);

	clf(&c_output, coutput ? coutput : "stdout", 0);

 C_skipped:
	done(nerr ? 1 : 0);
	/* NOT REACHED */ return 0;
}


 FILEP
#ifdef KR_headers
opf(fn, mode)
	char *fn;
	char *mode;
#else
opf(char *fn, char *mode)
#endif
{
	FILEP fp;
	if( fp = fopen(fn, mode) )
		return(fp);

	fatalstr("cannot open intermediate file %s", fn);
	/* NOT REACHED */ return 0;
}


 void
#ifdef KR_headers
clf(p, what, quit)
	FILEP *p;
	char *what;
	int quit;
#else
clf(FILEP *p, char *what, int quit)
#endif
{
	if (p != NULL && *p != NULL) {
		if (*p == stdout) {
			if (fflush(stdout) != 0 || ferror(stdout)) {
				fprintf(stderr, "I/O error on %s\n", what);
				*p = NULL;
				if (quit)
					done(3);
				retcode = 3;
				return;
				}
		} else {
			int err_seen = ferror(*p);
			if (fclose(*p) != 0)
				err_seen = 1;
			*p = NULL;
			if (err_seen) {
				fprintf(stderr, "I/O error on %s\n", what);
				if (quit)
					done(3);
				retcode = 3;
				return;
				}
			}
		*p = NULL;
		}
}


 void
#ifdef KR_headers
done(k)
	int k;
#else
done(int k)
#endif
{
	clf(&initfile, "initfile", 0);
	clf(&blkdfile, "blkdfile", 0);
	clf(&c_file, "c_file", 0);
	clf(&pir_decls_file, "pir_decls_file", 0);
	clf(&pass1_file, "pass1_file", 0);
	Un_link_all(k);
	exit(k|retcode);
}
