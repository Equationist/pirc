' Copyright (c) 2026 Ummon Karpe
' SPDX-License-Identifier: MIT
'
' CLI driver for fbc-pir: Zero-Upstream-Edits FreeBASIC (fbc) -> PIR v1.0.0 HIR compiler bridge.

#include once "pir_common.bi"
#include once "hash.bi"
#include once "file.bi"

#ifdef __FB_WIN32__
declare function GetCurrentProcessId alias "GetCurrentProcessId" ( ) as ulong
private function hGetPid( ) as ulong
	return GetCurrentProcessId( )
end function
#else
extern "c"
declare function getpid( ) as long
end extern
private function hGetPid( ) as ulong
	return culng( getpid( ) )
end function
#endif

enum FBC_PIR_MODE
	MODE_LINK_EXE = 0
	MODE_EMIT_PIR
	MODE_VERIFY_HIR
	MODE_INTERP
	MODE_EMIT_ASM
	MODE_EMIT_OBJ
end enum

type PIRTARGETINFO
	valid      as integer
	triple     as string
	arch       as string
	os         as string
	abi        as string
	obj_format as string
	pal        as string
	ptr_bytes  as integer
	endian     as string
	sym_prefix as string
end type

private function hShellQuote( byref s as string ) as string
	dim as string out_s = "'"
	for i as integer = 0 to len( s ) - 1
		dim as integer c = s[i]
		if( c = asc("'") ) then
			out_s += "'\''"
		else
			out_s += chr( c )
		end if
	next
	out_s += "'"
	return out_s
end function

private function hDirName( byref p as string ) as string
	dim as integer last_sep = -1
	for i as integer = len( p ) - 1 to 0 step -1
		if( p[i] = asc("/") or p[i] = asc("\") ) then
			last_sep = i
			exit for
		end if
	next
	if( last_sep < 0 ) then return "."
	if( last_sep = 0 ) then return "/"
	return left( p, last_sep )
end function

private function hBaseNameNoExt( byref p as string ) as string
	dim as integer start_idx = 0
	for i as integer = len( p ) - 1 to 0 step -1
		if( p[i] = asc("/") or p[i] = asc("\") ) then
			start_idx = i + 1
			exit for
		end if
	next
	dim as string bn = mid( p, start_idx + 1 )
	dim as integer dot_idx = -1
	for i as integer = len( bn ) - 1 to 0 step -1
		if( bn[i] = asc(".") ) then
			dot_idx = i
			exit for
		end if
	next
	if( dot_idx > 0 ) then
		return left( bn, dot_idx )
	end if
	return bn
end function

private function hGetTmpDir( ) as string
	dim as string d = environ( "TMPDIR" )
	if( len( d ) = 0 ) then d = environ( "TEMP" )
	if( len( d ) = 0 ) then d = environ( "TMP" )
	if( len( d ) = 0 ) then d = "/tmp"
	while( len( d ) > 1 andalso (right( d, 1 ) = "/" or right( d, 1 ) = "\") )
		d = left( d, len( d ) - 1 )
	wend
	return d
end function

'' Query canonical target metadata directly from `pirc [--target=...] --print-target-info`.
private function hQueryTargetInfo _
	( _
		byref pirc_path as string, _
		byref req_triple as string, _
		byref info as PIRTARGETINFO _
	) as integer

	info.valid = FALSE
	info.triple = ""
	info.arch = ""
	info.os = ""
	info.abi = ""
	info.obj_format = ""
	info.pal = ""
	info.ptr_bytes = 8
	info.endian = "little"
	info.sym_prefix = ""

	dim as string cmd = hShellQuote( pirc_path )
	if( len( req_triple ) > 0 ) then
		cmd += " --target=" + hShellQuote( req_triple )
	end if
	cmd += " --print-target-info"

	dim as integer f = freefile
	if( open pipe( cmd, for input, as #f ) <> 0 ) then
		return FALSE
	end if

	dim as string ln
	while( not eof( f ) )
		line input #f, ln
		if( len( ln ) > 0 andalso right( ln, 1 ) = chr( 13 ) ) then
			ln = left( ln, len( ln ) - 1 )
		end if
		dim as integer eq = instr( ln, "=" )
		if( eq > 1 ) then
			dim as string k = left( ln, eq - 1 )
			dim as string v = mid( ln, eq + 1 )
			select case k
			case "triple"     : info.triple = v
			case "arch"       : info.arch = v
			case "os"         : info.os = v
			case "abi"        : info.abi = v
			case "obj_format" : info.obj_format = v
			case "pal"        : info.pal = v
			case "ptr_bytes"  : info.ptr_bytes = valint( v )
			case "endian"     : info.endian = v
			case "sym_prefix" : info.sym_prefix = v
			end select
		end if
	wend
	close #f

	if( len( info.triple ) > 0 ) then
		info.valid = TRUE
		if( info.ptr_bytes <= 0 ) then info.ptr_bytes = 8
		return TRUE
	end if
	return FALSE
end function

private sub hMapTargetInfoToFb _
	( _
		byref info as PIRTARGETINFO, _
		byref out_os as integer, _
		byref out_cpu as integer _
	)
	select case lcase( info.os )
	case "macos", "darwin"
		out_os = FB_COMPTARGET_DARWIN
	case "windows"
		out_os = FB_COMPTARGET_WIN32
	case "freebsd"
		out_os = FB_COMPTARGET_FREEBSD
	case "openbsd"
		out_os = FB_COMPTARGET_OPENBSD
	case "netbsd"
		out_os = FB_COMPTARGET_NETBSD
	case "dragonfly"
		out_os = FB_COMPTARGET_DRAGONFLY
	case else
		out_os = FB_COMPTARGET_LINUX
	end select

	select case lcase( info.arch )
	case "aarch64", "arm64"
		out_cpu = FB_CPUTYPE_AARCH64
	case "x86_64", "amd64"
		out_cpu = FB_CPUTYPE_X86_64
	case "ppc64le", "powerpc64le"
		out_cpu = FB_CPUTYPE_PPC64LE
	case "ppc64", "powerpc64"
		out_cpu = FB_CPUTYPE_PPC64
	case "ppc", "powerpc"
		out_cpu = FB_CPUTYPE_PPC
	case "i386", "i486", "i586", "i686"
		out_cpu = FB_CPUTYPE_686
	case else
		if( info.ptr_bytes >= 8 ) then
			if( info.endian = "big" ) then
				out_cpu = FB_CPUTYPE_PPC64
			else
				out_cpu = FB_CPUTYPE_AARCH64
			end if
		else
			if( info.endian = "big" ) then
				out_cpu = FB_CPUTYPE_PPC
			else
				out_cpu = FB_CPUTYPE_ARMV7A
			end if
		end if
	end select
end sub

private function hFbTargetLibSubdir( byref info as PIRTARGETINFO ) as string
	dim as string os_l = lcase( info.os )
	dim as string os_part = "linux"
	if( os_l = "macos" or os_l = "darwin" ) then
		os_part = "darwin"
	elseif( os_l = "windows" ) then
		return iif( info.ptr_bytes >= 8, "win64", "win32" )
	elseif( os_l = "freebsd" or os_l = "openbsd" or os_l = "netbsd" ) then
		os_part = os_l
	end if

	dim as string arch_l = lcase( info.arch )
	dim as string arch_part = arch_l
	if( arch_l = "aarch64" or arch_l = "arm64" ) then
		arch_part = "aarch64"
	elseif( arch_l = "x86_64" or arch_l = "amd64" ) then
		arch_part = "x86_64"
	elseif( arch_l = "i386" or arch_l = "i686" ) then
		arch_part = "x86"
	elseif( left( arch_l, 3 ) = "arm" ) then
		arch_part = "arm"
	end if
	return os_part + "-" + arch_part
end function

private sub hApplyErrOpt( byval level as integer )
	if( level >= 1 ) then
		fbSetOption( FB_COMPOPT_ERRORCHECK, TRUE )
		fbSetOption( FB_COMPOPT_UNWINDINFO, TRUE )
	end if
	if( level >= 2 ) then
		fbSetOption( FB_COMPOPT_RESUMEERROR, TRUE )
	end if
	if( level >= 3 ) then
		fbSetOption( FB_COMPOPT_EXTRAERRCHECK, TRUE )
		fbSetOption( FB_COMPOPT_ERRLOCATION, TRUE )
		fbSetOption( FB_COMPOPT_ARRAYBOUNDCHECK, TRUE )
		fbSetOption( FB_COMPOPT_NULLPTRCHECK, TRUE )
	end if
end sub

private sub hPrintUsage( )
	print "fbc-pir — Zero-Upstream-Edits FreeBASIC (fbc) -> PIR v1.0.0 HIR Compiler Bridge"
	print ""
	print "Usage: fbc-pir [options] <file.bas> [more.bas ...]"
	print ""
	print "Modes:"
	print "  --emit-pir            Emit PIR v1.0.0 HIR text (to stdout or -o <file>)"
	print "  --verify-hir          Run pirc --verify-hir on emitted PIR"
	print "  --interp              Execute via pirc --interp (with pure-PIR runtime)"
	print "  -S, --emit-asm        Emit target assembly via pirc"
	print "  -c                    Emit native object file (.o) via pirc"
	print "  (default)             Compile and link native executable"
	print ""
	print "Options:"
	print "  -O0 | -O1 | -O2 | -O3 Optimization level passed to pirc (default: -O0)"
	print "  --target=<triple>     PIR target triple (default: host triple from pirc)"
	print "  -lang <dialect>       FreeBASIC dialect: fb, fblite, qb, deprecated (default: fb)"
	print "  -i <dir>              Add include search path"
	print "  -d <sym>[=<val>]      Predefine preprocessor symbol"
	print "  -e | -ex | -exx       Runtime error checking / RESUME / bounds+null+location checks"
	print "  -g, --debug           Emit PIR .file/.loc debug line locations"
	print "  -w <level>            Warning level (all, pedantic, none, or number)"
	print "  -m <module>           Specify main module name"
	print "  -o, --output <path>   Output file path"
	print "  -l<lib> / -L<dir>     Extra linker library / library search directory"
	print "  --no-rt               Skip linking fbrt0.o/libfb.a (freestanding mode)"
	print "  --pirc=<path>         Override pirc binary path (or $PIRC)"
	print "  --fbc-root=<dir>      Override upstream FreeBASIC root directory (or $FBC_ROOT)"
	print "  -v, --verbose         Print invoked pirc / linker commands"
	print "  -h, --help            Show this help"
	print "  --version             Show version"
end sub

private function hRunCmd( byref cmd as string, byval verbose as integer ) as integer
	if( verbose ) then
		print #0, "[fbc-pir] " + cmd
	end if
	dim as integer rc = shell( cmd )
	return rc
end function

private function hReadEntireFile( byref path as string ) as string
	dim as integer f = freefile
	if( open( path, for binary, access read, as #f ) <> 0 ) then
		return ""
	end if
	dim as longint flen = lof( f )
	dim as string buf = space( flen )
	if( flen > 0 ) then
		get #f, , buf
	end if
	close #f
	return buf
end function

private function hWriteEntireFile( byref path as string, byref content as string ) as integer
	dim as integer f = freefile
	if( open( path, for binary, access write, as #f ) <> 0 ) then
		return FALSE
	end if
	if( len( content ) > 0 ) then
		put #f, , content
	end if
	close #f
	return TRUE
end function

'' ---------------------------------------------------------------------------
'' --interp PIR Module & Runtime Merger (deduplicates externs & resolves iptr)
'' ---------------------------------------------------------------------------

private function hIsWordChar( byval c as integer ) as integer
	return ((c >= asc("A") and c <= asc("Z")) or _
	        (c >= asc("a") and c <= asc("z")) or _
	        (c >= asc("0") and c <= asc("9")) or _
	        (c = asc("_")))
end function

'' Replace standalone token `iptr` with concrete target int-ptr type ("i64" / "i32")
'' so the portable runtime matches compiled FreeBASIC call sites on both 64-bit and 32-bit.
private function hSpecializeIptr( byref text as string, byref concrete as string ) as string
	dim as string out_s = ""
	dim as integer n = len( text )
	dim as integer i = 1
	while( i <= n )
		dim as integer p = instr( i, text, "iptr" )
		if( p <= 0 ) then
			out_s += mid( text, i )
			exit while
		end if
		dim as integer ok_before = (p = 1) orelse (not hIsWordChar( text[p - 2] ))
		dim as integer ok_after = (p + 4 > n) orelse (not hIsWordChar( text[p + 3] ))
		if( ok_before and ok_after ) then
			out_s += mid( text, i, p - i ) + concrete
			i = p + 4
		else
			out_s += mid( text, i, p - i + 4 )
			i = p + 4
		end if
	wend
	return out_s
end function

'' Extract a PIR symbol token (`@ident` or `@"..."`) starting at the first `@` in s.
private function hExtractPirSym( byref s as string ) as string
	dim as integer p = instr( s, "@" )
	if( p <= 0 ) then return ""
	dim as integer n = len( s )
	if( p < n andalso s[p] = asc("""") ) then
		dim as integer j = p + 2
		while( j <= n )
			dim as integer c = s[j - 1]
			if( c = asc("\") and j < n ) then
				j += 2
			elseif( c = asc("""") ) then
				return mid( s, p, j - p + 1 )
			else
				j += 1
			end if
		wend
		return mid( s, p )
	else
		dim as integer j = p + 1
		while( j <= n andalso hIsWordChar( s[j - 1] ) )
			j += 1
		wend
		return mid( s, p, j - p )
	end if
end function

private sub hStrSetMark( byval st as TSTRSET ptr, byref key as string )
	if( len( key ) > 0 andalso hashLookup( @st->hash, strptr( key ) ) = NULL ) then
		strsetAdd( st, key, 1 )
	end if
end sub

private function hStrSetHas( byval st as TSTRSET ptr, byref key as string ) as integer
	if( len( key ) = 0 ) then return FALSE
	return (hashLookup( @st->hash, strptr( key ) ) <> NULL)
end function

private function hNextLine( byref text as string, byref pos_i as integer ) as string
	dim as integer n = len( text )
	if( pos_i > n ) then return ""
	dim as integer nl = instr( pos_i, text, !"\n" )
	dim as string ln
	if( nl <= 0 ) then
		ln = mid( text, pos_i )
		pos_i = n + 1
	else
		ln = mid( text, pos_i, nl - pos_i )
		pos_i = nl + 1
	end if
	if( len( ln ) > 0 andalso right( ln, 1 ) = chr( 13 ) ) then
		ln = left( ln, len( ln ) - 1 )
	end if
	return ln
end function

private function hMergePirForInterp _
	( _
		mods() as string, _
		byval mod_count as integer, _
		byref raw_rt as string, _
		byval ptr_bytes as integer _
	) as string

	dim as TSTRSET def_procs
	dim as TSTRSET def_globs
	dim as TSTRSET seen_proc_ext
	dim as TSTRSET seen_data_ext
	strsetInit( @def_procs, 256 )
	strsetInit( @def_globs, 256 )
	strsetInit( @seen_proc_ext, 256 )
	strsetInit( @seen_data_ext, 256 )

	'' Pass 1: collect all defined procedures and globals from user modules
	for m as integer = 0 to mod_count - 1
		dim as integer p = 1
		dim as integer n = len( mods(m) )
		while( p <= n )
			dim as string ln = hNextLine( mods(m), p )
			if( left( ln, 6 ) = ".proc " and left( ln, 13 ) <> ".proc extern " ) then
				hStrSetMark( @def_procs, hExtractPirSym( ln ) )
			elseif( (left( ln, 6 ) = ".data " and left( ln, 13 ) <> ".data extern ") or _
			        (left( ln, 8 ) = ".rodata " and left( ln, 15 ) <> ".rodata extern ") or _
			        (left( ln, 5 ) = ".tls " and left( ln, 12 ) <> ".tls extern ") ) then
				hStrSetMark( @def_globs, hExtractPirSym( ln ) )
			end if
		wend
	next

	'' Pass 2: specialize runtime `iptr` -> concrete target int-ptr width & filter out
	'' any runtime procedure already defined by user code (e.g. user-defined @nearbyint).
	dim as string filtered_rt = ""
	if( len( raw_rt ) > 0 ) then
		dim as string concrete_iptr = iif( ptr_bytes = 4, "i32", "i64" )
		dim as string rt = hSpecializeIptr( raw_rt, concrete_iptr )
		dim as integer p = 1
		dim as integer n = len( rt )
		dim as integer skipping = FALSE
		while( p <= n )
			dim as string ln = hNextLine( rt, p )
			if( skipping ) then
				if( trim( ln ) = ".endproc" ) then
					skipping = FALSE
				end if
				continue while
			end if
			if( left( ln, 6 ) = ".proc " and left( ln, 13 ) <> ".proc extern " ) then
				dim as string sym = hExtractPirSym( ln )
				if( hStrSetHas( @def_procs, sym ) ) then
					skipping = TRUE
					continue while
				end if
				hStrSetMark( @def_procs, sym )
			elseif( (left( ln, 6 ) = ".data " and left( ln, 13 ) <> ".data extern ") or _
			        (left( ln, 8 ) = ".rodata " and left( ln, 15 ) <> ".rodata extern ") or _
			        (left( ln, 5 ) = ".tls " and left( ln, 12 ) <> ".tls extern ") ) then
				hStrSetMark( @def_globs, hExtractPirSym( ln ) )
			end if
			filtered_rt += ln + !"\n"
		wend
	end if

	'' Pass 3: concatenate modules + filtered runtime, stripping redundant .target and extern decls
	dim as string out_s = ""
	dim as integer total_chunks = mod_count + iif( len( filtered_rt ) > 0, 1, 0 )
	for c as integer = 0 to total_chunks - 1
		dim as string chunk
		if( c < mod_count ) then
			chunk = mods(c)
		else
			chunk = filtered_rt
		end if
		dim as integer p = 1
		dim as integer n = len( chunk )
		while( p <= n )
			dim as string ln = hNextLine( chunk, p )
			if( c > 0 and left( ln, 8 ) = ".target " ) then
				continue while
			end if
			if( left( ln, 13 ) = ".proc extern " ) then
				dim as string sym = hExtractPirSym( ln )
				if( hStrSetHas( @def_procs, sym ) or hStrSetHas( @seen_proc_ext, sym ) ) then
					continue while
				end if
				hStrSetMark( @seen_proc_ext, sym )
			elseif( left( ln, 13 ) = ".data extern " or _
			        left( ln, 15 ) = ".rodata extern " or _
			        left( ln, 12 ) = ".tls extern " ) then
				dim as string sym = hExtractPirSym( ln )
				if( hStrSetHas( @def_globs, sym ) or hStrSetHas( @seen_data_ext, sym ) ) then
					continue while
				end if
				hStrSetMark( @seen_data_ext, sym )
			end if
			out_s += ln + !"\n"
		wend
		if( c + 1 < total_chunks ) then
			out_s += !"\n"
		end if
	next

	strsetEnd( @def_procs )
	strsetEnd( @def_globs )
	strsetEnd( @seen_proc_ext )
	strsetEnd( @seen_data_ext )
	return out_s
end function

'' Called by upstream pp.bas when a source file contains `#cmdline "..."`.
sub fbcParseArgsFromString _
	( _
		byval args_in as zstring ptr, _
		byval is_source as integer, _
		byval is_file as integer _
	)
	if( args_in = NULL ) then exit sub
	dim as string s = trim( *args_in )
	if( len( s ) = 0 ) then exit sub

	'' Parse whitespace-delimited tokens for #cmdline flags (-lang, -forcelang, -d, -i, -e/-ex/-exx)
	dim as integer pos_i = 1
	dim as integer slen = len( s )
	while( pos_i <= slen )
		while( pos_i <= slen andalso (mid( s, pos_i, 1 ) = " " or mid( s, pos_i, 1 ) = chr( 9 )) )
			pos_i += 1
		wend
		if( pos_i > slen ) then exit while
		dim as integer start_i = pos_i
		while( pos_i <= slen andalso mid( s, pos_i, 1 ) <> " " andalso mid( s, pos_i, 1 ) <> chr( 9 ) )
			pos_i += 1
		wend
		dim as string tok = mid( s, start_i, pos_i - start_i )
		if( tok = "-e" ) then
			hApplyErrOpt( 1 )
			if( is_source ) then fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
		elseif( tok = "-ex" ) then
			hApplyErrOpt( 2 )
			if( is_source ) then fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
		elseif( tok = "-exx" ) then
			hApplyErrOpt( 3 )
			if( is_source ) then fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
		elseif( tok = "-lang" or tok = "-forcelang" ) then
			while( pos_i <= slen andalso (mid( s, pos_i, 1 ) = " " or mid( s, pos_i, 1 ) = chr( 9 )) )
				pos_i += 1
			wend
			dim as integer vstart = pos_i
			while( pos_i <= slen andalso mid( s, pos_i, 1 ) <> " " andalso mid( s, pos_i, 1 ) <> chr( 9 ) )
				pos_i += 1
			wend
			dim as string ls = lcase( mid( s, vstart, pos_i - vstart ) )
			dim as integer lv = fbGetLangId( strptr( ls ) )
			if( lv <> FB_LANG_INVALID ) then
				if( tok = "-forcelang" or fbGetOption( FB_COMPOPT_FORCELANG ) = FALSE ) then
					fbSetOption( FB_COMPOPT_LANG, lv )
					if( tok = "-forcelang" ) then
						fbSetOption( FB_COMPOPT_FORCELANG, TRUE )
					end if
					if( is_source ) then
						fbSetOption( FB_COMPOPT_RESTART_LANG, lv )
						fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
					end if
				end if
			end if
		elseif( tok = "-d" or tok = "-i" ) then
			while( pos_i <= slen andalso (mid( s, pos_i, 1 ) = " " or mid( s, pos_i, 1 ) = chr( 9 )) )
				pos_i += 1
			wend
			dim as integer vstart = pos_i
			while( pos_i <= slen andalso mid( s, pos_i, 1 ) <> " " andalso mid( s, pos_i, 1 ) <> chr( 9 ) )
				pos_i += 1
			wend
			dim as string v = mid( s, vstart, pos_i - vstart )
			if( len( v ) > 0 ) then
				if( tok = "-d" ) then
					fbAddPreDefine( v )
				else
					fbAddIncludePath( v )
				end if
				if( is_source ) then fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
			end if
		elseif( left( tok, 2 ) = "-D" and len( tok ) > 2 ) then
			fbAddPreDefine( mid( tok, 3 ) )
			if( is_source ) then fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
		elseif( left( tok, 2 ) = "-I" and len( tok ) > 2 ) then
			fbAddIncludePath( mid( tok, 3 ) )
			if( is_source ) then fbRestartBeginRequest( FB_RESTART_PARSER_CMDLINE )
		end if
	wend
end sub

'' ---------------------------------------------------------------------------
'' Main Driver
'' ---------------------------------------------------------------------------

private function mainDriver( ) as integer
	dim as FBC_PIR_MODE mode = MODE_LINK_EXE
	dim as string opt_level = "-O0"
	dim as string req_triple = ""
	dim as string output_path = ""
	dim as string main_mod = ""
	dim as integer main_mod_explicit = FALSE
	dim as string pirc_path = environ( "PIRC" )
	dim as string fbc_root = environ( "FBC_ROOT" )
	dim as string cc_exe = environ( "CC" )
	if( len( cc_exe ) = 0 ) then cc_exe = "cc"

	dim as integer lang_id = FB_LANG_FB
	dim as integer emit_debug = FALSE
	dim as integer err_level = 0
	dim as integer warn_level = -1
	dim as integer no_rt = FALSE
	dim as integer verbose = FALSE

	dim as string inputs(any)
	dim as integer input_count = 0
	dim as string inc_paths(any)
	dim as integer inc_count = 0
	dim as string pre_defs(any)
	dim as integer def_count = 0
	dim as string extra_link_flags = ""

	'' Locate default paths relative to our binary (`frontends/fbc-pir/bin/fbc-pir`)
	dim as string exe_dir = hDirName( command( 0 ) )
	dim as string bridge_dir = exe_dir + "/.."
	if( len( pirc_path ) = 0 ) then
		dim as string cand = bridge_dir + "/../../build/pirc"
		if( fileexists( cand ) ) then
			pirc_path = cand
		else
			pirc_path = "pirc"
		end if
	end if
	if( len( fbc_root ) = 0 ) then
		fbc_root = bridge_dir + "/build/upstream/fbc"
	end if
	dim as string interp_rt_path = bridge_dir + "/runtime/fbc_pir_rt_interp.pir"

	'' Parse CLI arguments
	dim as integer argc = 1
	while( len( command( argc ) ) > 0 )
		dim as string arg = command( argc )
		argc += 1

		if( arg = "-h" or arg = "--help" ) then
			hPrintUsage( )
			return 0
		elseif( arg = "--version" ) then
			print "fbc-pir 1.0.0 (FreeBASIC " + FB_SIGN + " -> PIR v1.0.0 HIR)"
			return 0
		elseif( arg = "--emit-pir" ) then
			mode = MODE_EMIT_PIR
		elseif( arg = "--verify-hir" ) then
			mode = MODE_VERIFY_HIR
		elseif( arg = "--interp" ) then
			mode = MODE_INTERP
		elseif( arg = "-S" or arg = "--emit-asm" ) then
			mode = MODE_EMIT_ASM
		elseif( arg = "-c" ) then
			mode = MODE_EMIT_OBJ
		elseif( arg = "-O0" or arg = "-O1" or arg = "-O2" or arg = "-O3" ) then
			opt_level = arg
		elseif( left( arg, 9 ) = "--target=" ) then
			req_triple = mid( arg, 10 )
			if( len( req_triple ) = 0 ) then
				print #0, "fbc-pir: error: option '--target=' requires a non-empty triple"
				return 1
			end if
		elseif( arg = "--target" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '--target' requires an argument"
				return 1
			end if
			req_triple = command( argc )
			argc += 1
		elseif( left( arg, 7 ) = "--pirc=" ) then
			pirc_path = mid( arg, 8 )
		elseif( left( arg, 11 ) = "--fbc-root=" ) then
			fbc_root = mid( arg, 12 )
		elseif( arg = "--no-rt" ) then
			no_rt = TRUE
		elseif( arg = "-g" or arg = "--debug" ) then
			emit_debug = TRUE
		elseif( arg = "-v" or arg = "--verbose" ) then
			verbose = TRUE
		elseif( arg = "-e" ) then
			if( err_level < 1 ) then err_level = 1
		elseif( arg = "-ex" ) then
			if( err_level < 2 ) then err_level = 2
		elseif( arg = "-exx" ) then
			if( err_level < 3 ) then err_level = 3
		elseif( arg = "-o" or arg = "--output" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '" + arg + "' requires an argument"
				return 1
			end if
			output_path = command( argc )
			argc += 1
		elseif( arg = "-m" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '-m' requires an argument"
				return 1
			end if
			main_mod = command( argc )
			main_mod_explicit = TRUE
			argc += 1
		elseif( arg = "-lang" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '-lang' requires an argument"
				return 1
			end if
			dim as string ls = lcase( command( argc ) )
			argc += 1
			select case ls
			case "fb"         : lang_id = FB_LANG_FB
			case "fblite"     : lang_id = FB_LANG_FB_FBLITE
			case "qb"         : lang_id = FB_LANG_QB
			case "deprecated" : lang_id = FB_LANG_FB_DEPRECATED
			case else
				print #0, "fbc-pir: error: unknown dialect '" + ls + "'"
				return 1
			end select
		elseif( arg = "-i" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '-i' requires an argument"
				return 1
			end if
			inc_count += 1
			redim preserve inc_paths(0 to inc_count - 1)
			inc_paths(inc_count - 1) = command( argc )
			argc += 1
		elseif( left( arg, 2 ) = "-I" and len( arg ) > 2 ) then
			inc_count += 1
			redim preserve inc_paths(0 to inc_count - 1)
			inc_paths(inc_count - 1) = mid( arg, 3 )
		elseif( arg = "-d" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '-d' requires an argument"
				return 1
			end if
			def_count += 1
			redim preserve pre_defs(0 to def_count - 1)
			pre_defs(def_count - 1) = command( argc )
			argc += 1
		elseif( left( arg, 2 ) = "-D" and len( arg ) > 2 ) then
			def_count += 1
			redim preserve pre_defs(0 to def_count - 1)
			pre_defs(def_count - 1) = mid( arg, 3 )
		elseif( arg = "-w" ) then
			if( len( command( argc ) ) = 0 ) then
				print #0, "fbc-pir: error: option '-w' requires an argument"
				return 1
			end if
			dim as string ws = lcase( command( argc ) )
			argc += 1
			if( ws = "none" ) then
				warn_level = 999
			elseif( ws = "all" or ws = "pedantic" ) then
				warn_level = 0
			else
				warn_level = valint( ws )
			end if
		elseif( left( arg, 2 ) = "-l" or left( arg, 2 ) = "-L" ) then
			extra_link_flags += " " + hShellQuote( arg )
		elseif( left( arg, 1 ) = "-" ) then
			print #0, "fbc-pir: error: unknown option '" + arg + "'"
			return 1
		else
			input_count += 1
			redim preserve inputs(0 to input_count - 1)
			inputs(input_count - 1) = arg
		end if
	wend

	if( input_count = 0 ) then
		print #0, "fbc-pir: error: no input .bas files"
		return 1
	end if

	if( (mode = MODE_EMIT_PIR or mode = MODE_EMIT_ASM or mode = MODE_EMIT_OBJ) and input_count > 1 ) then
		print #0, "fbc-pir: error: --emit-pir / -S / -c expect a single input file"
		return 1
	end if

	'' Query authoritative target metadata from pirc
	dim as PIRTARGETINFO tinfo
	if( hQueryTargetInfo( pirc_path, req_triple, tinfo ) = FALSE ) then
		print #0, "fbc-pir: error: failed to query target info from '" + pirc_path + "'" + iif( len( req_triple ) > 0, " for target '" + req_triple + "'", "" )
		return 1
	end if
	dim as string target_triple = tinfo.triple

	'' Configure upstream fbc compiler library
	fbGlobalInit( )
	fbSetOption( FB_COMPOPT_BACKEND, FB_BACKEND_GCC )

	dim as integer fb_os = FB_COMPTARGET_LINUX
	dim as integer fb_cpu = FB_CPUTYPE_X86_64
	hMapTargetInfoToFb( tinfo, fb_os, fb_cpu )
	fbSetOption( FB_COMPOPT_TARGET, fb_os )
	fbSetOption( FB_COMPOPT_CPUTYPE, fb_cpu )
	fbSetOption( FB_COMPOPT_LANG, lang_id )
	fbSetOption( FB_COMPOPT_OBJINFO, FALSE )
	fbSetOption( FB_COMPOPT_STACKSIZE, 1024 * 1024 )
	fbSetOption( FB_COMPOPT_OUTTYPE, iif( mode = MODE_EMIT_OBJ, FB_OUTTYPE_OBJECT, FB_OUTTYPE_EXECUTABLE ) )

	if( emit_debug ) then
		fbSetOption( FB_COMPOPT_DEBUG, TRUE )
		fbSetOption( FB_COMPOPT_DEBUGINFO, TRUE )
	end if
	hApplyErrOpt( err_level )
	if( warn_level >= 0 ) then
		fbSetOption( FB_COMPOPT_WARNINGLEVEL, warn_level )
	end if

	'' Add include paths (user paths + upstream fbc/inc)
	for i as integer = 0 to inc_count - 1
		fbAddIncludePath( inc_paths(i) )
	next
	dim as string std_inc = fbc_root + "/inc"
	if( fileexists( std_inc + "/crt.bi" ) or fileexists( std_inc + "/file.bi" ) ) then
		fbAddIncludePath( std_inc )
	end if

	'' Add predefines
	for i as integer = 0 to def_count - 1
		fbAddPreDefine( pre_defs(i) )
	next

	pir_opt.target_triple = target_triple
	pir_opt.target_os = tinfo.os
	pir_opt.obj_format = tinfo.obj_format
	pir_opt.sym_prefix = tinfo.sym_prefix
	pir_opt.ptr_bytes = tinfo.ptr_bytes
	pir_opt.emit_debug = emit_debug
	pir_opt.use_interp_rt = (mode = MODE_INTERP)
	pir_opt.mod_prefix = ""
	pir_opt.file_id_base = 0

	'' Determine main module name
	if( len( main_mod ) = 0 ) then
		main_mod = hBaseNameNoExt( inputs(0) )
	end if

	'' Temp prefix honoring $TMPDIR / $TEMP + PID to avoid parallel collisions
	dim as string tmp_base = hGetTmpDir( ) + "/fbc_pir_" + str( hGetPid( ) ) + "_" + str( clngint( timer * 10000 ) ) + "_" + hBaseNameNoExt( inputs(0) )
	dim as string pir_files(0 to input_count - 1)
	dim as string obj_files(0 to input_count - 1)

	'' Compile each .bas input to .pir via unmodified upstream fbc frontend + ir_pir.bas
	dim as integer next_file_id = 0
	for i as integer = 0 to input_count - 1
		dim as string src = inputs(i)
		if( fileexists( src ) = FALSE ) then
			print #0, "fbc-pir: error: input file not found: " + src
			return 1
		end if

		dim as integer is_main = FALSE
		if( mode = MODE_EMIT_OBJ ) then
			if( main_mod_explicit andalso lcase( hBaseNameNoExt( src ) ) = lcase( main_mod ) ) then
				is_main = TRUE
			end if
		else
			if( input_count = 1 ) then
				is_main = TRUE
			elseif( lcase( hBaseNameNoExt( src ) ) = lcase( main_mod ) ) then
				is_main = TRUE
			end if
		end if

		if( mode = MODE_INTERP and input_count > 1 ) then
			pir_opt.mod_prefix = "__m" + str( i ) + "_"
			pir_opt.file_id_base = next_file_id
		else
			pir_opt.mod_prefix = ""
			pir_opt.file_id_base = 0
		end if

		dim as string pfile
		if( mode = MODE_EMIT_PIR and len( output_path ) > 0 ) then
			pfile = output_path
		else
			pfile = tmp_base + "_" + str( i ) + ".pir"
		end if
		pir_files(i) = pfile

		'' Compile with upstream #lang / #cmdline restart loop (mirrors fbc.bas)
		dim as integer prev_lang = fbGetOption( FB_COMPOPT_LANG )
		do
			if( fbGetOption( FB_COMPOPT_RESTART_LANG ) <> FB_LANG_INVALID ) then
				fbSetOption( FB_COMPOPT_LANG, fbGetOption( FB_COMPOPT_RESTART_LANG ) )
			end if
			fbInit( is_main, "", input_count )
			fbCompile( src, pfile, "", is_main )
			if( errGetCount( ) > 0 ) then
				fbEnd( )
				return 1
			end if
			if( fbShouldRestart( ) = FALSE ) then
				fbEnd( )
				exit do
			end if
			fbRestartEndRequest( FB_RESTART_PARSER or FB_RESTART_FBC_CMDLINE )
			fbEnd( )
		loop

		if( fbGetOption( FB_COMPOPT_RESTART_LANG ) = FB_LANG_INVALID ) then
			fbSetOption( FB_COMPOPT_LANG, prev_lang )
		end if

		if( mode = MODE_INTERP and input_count > 1 ) then
			next_file_id += pirGetFileCount( )
		end if
	next

	'' Mode: --emit-pir
	if( mode = MODE_EMIT_PIR ) then
		if( len( output_path ) = 0 ) then
			dim as string content = hReadEntireFile( pir_files(0) )
			print content;
			kill pir_files(0)
		end if
		return 0
	end if

	'' Mode: --verify-hir
	if( mode = MODE_VERIFY_HIR ) then
		for i as integer = 0 to input_count - 1
			dim as string cmd = hShellQuote( pirc_path ) + " --verify-hir --target=" + hShellQuote( target_triple ) + " " + hShellQuote( pir_files(i) )
			dim as integer rc = hRunCmd( cmd, verbose )
			kill pir_files(i)
			if( rc <> 0 ) then return 1
		next
		return 0
	end if

	'' Mode: --interp
	if( mode = MODE_INTERP ) then
		dim as string merged_pir = tmp_base + "_interp.pir"
		dim as string mod_texts(0 to input_count - 1)
		for i as integer = 0 to input_count - 1
			mod_texts(i) = hReadEntireFile( pir_files(i) )
			kill pir_files(i)
		next
		dim as string rt_text = ""
		if( no_rt = FALSE and fileexists( interp_rt_path ) ) then
			rt_text = hReadEntireFile( interp_rt_path )
		end if
		dim as string combined = hMergePirForInterp( mod_texts(), input_count, rt_text, tinfo.ptr_bytes )
		hWriteEntireFile( merged_pir, combined )
		dim as string cmd = hShellQuote( pirc_path ) + " --interp " + opt_level + " --target=" + hShellQuote( target_triple ) + " " + hShellQuote( merged_pir )
		dim as integer rc = hRunCmd( cmd, verbose )
		kill merged_pir
		return iif( rc = 0, 0, 1 )
	end if

	'' Mode: -S (emit target assembly)
	if( mode = MODE_EMIT_ASM ) then
		dim as string asm_out = iif( len( output_path ) > 0, output_path, hBaseNameNoExt( inputs(0) ) + ".s" )
		dim as string cmd = hShellQuote( pirc_path ) + " -S " + opt_level + " --target=" + hShellQuote( target_triple ) + " " + hShellQuote( pir_files(0) ) + " -o " + hShellQuote( asm_out )
		dim as integer rc = hRunCmd( cmd, verbose )
		kill pir_files(0)
		return iif( rc = 0, 0, 1 )
	end if

	'' Mode: -c (emit native object file)
	if( mode = MODE_EMIT_OBJ ) then
		dim as string obj_out = iif( len( output_path ) > 0, output_path, hBaseNameNoExt( inputs(0) ) + ".o" )
		dim as string cmd = hShellQuote( pirc_path ) + " -c " + opt_level + " --target=" + hShellQuote( target_triple ) + " " + hShellQuote( pir_files(0) ) + " -o " + hShellQuote( obj_out )
		dim as integer rc = hRunCmd( cmd, verbose )
		kill pir_files(0)
		return iif( rc = 0, 0, 1 )
	end if

	'' Mode: compile each PIR -> .o via pirc, then link native executable
	for i as integer = 0 to input_count - 1
		obj_files(i) = tmp_base + "_" + str( i ) + ".o"
		dim as string cmd = hShellQuote( pirc_path ) + " -c " + opt_level + " --target=" + hShellQuote( target_triple ) + " " + hShellQuote( pir_files(i) ) + " -o " + hShellQuote( obj_files(i) )
		dim as integer rc = hRunCmd( cmd, verbose )
		kill pir_files(i)
		if( rc <> 0 ) then
			for j as integer = 0 to i - 1
				kill obj_files(j)
			next
			return 1
		end if
	next

	dim as string exe_out = iif( len( output_path ) > 0, output_path, hBaseNameNoExt( inputs(0) ) )
	dim as string link_cmd = hShellQuote( cc_exe )

	'' On Darwin/macOS, pass -arch matching target arch
	if( tinfo.os = "macos" or tinfo.os = "darwin" ) then
		if( tinfo.arch = "x86_64" ) then
			link_cmd += " -arch x86_64"
		elseif( tinfo.arch = "aarch64" or tinfo.arch = "arm64" ) then
			link_cmd += " -arch arm64"
		end if
	end if

	link_cmd += " -o " + hShellQuote( exe_out )

	dim as string fb_subdir = hFbTargetLibSubdir( tinfo )
	dim as string libdir = fbc_root + "/lib/freebasic/" + fb_subdir
	if( no_rt = FALSE ) then
		dim as string rt0 = libdir + "/fbrt0.o"
		if( fileexists( rt0 ) ) then
			link_cmd += " " + hShellQuote( rt0 )
		end if
	end if

	for i as integer = 0 to input_count - 1
		link_cmd += " " + hShellQuote( obj_files(i) )
	next

	if( no_rt = FALSE ) then
		dim as string libfb = libdir + "/libfb.a"
		if( fileexists( libfb ) ) then
			link_cmd += " " + hShellQuote( libfb )
		else
			print #0, "fbc-pir: warning: FreeBASIC runtime library not found at " + libfb
		end if
		if( tinfo.pal = "posix" ) then
			link_cmd += " -lncurses -lm -lpthread"
		end if
	else
		if( tinfo.pal = "posix" ) then
			link_cmd += " -lm"
		end if
	end if

	link_cmd += extra_link_flags

	dim as integer lrc = hRunCmd( link_cmd, verbose )
	for i as integer = 0 to input_count - 1
		kill obj_files(i)
	next
	return iif( lrc = 0, 0, 1 )
end function

end mainDriver( )
