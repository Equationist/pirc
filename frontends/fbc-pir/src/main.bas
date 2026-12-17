' Copyright (c) 2026 Ummon Karpe
' SPDX-License-Identifier: MIT
'
' CLI driver for fbc-pir: Zero-upstream-edits FreeBASIC (fbc) -> PIR v1.0.0 HIR compiler bridge.

#include once "pir_common.bi"
#include once "file.bi"

enum FBC_PIR_MODE
	MODE_LINK_EXE = 0
	MODE_EMIT_PIR
	MODE_VERIFY_HIR
	MODE_INTERP
	MODE_EMIT_ASM
	MODE_EMIT_OBJ
end enum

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

private function hDefaultHostTriple( ) as string
#if defined( __FB_DARWIN__ )
	#if defined( __FB_ARM__ ) or defined( __FB_AARCH64__ )
		return "aarch64-apple-darwin"
	#elseif defined( __FB_64BIT__ )
		return "x86_64-apple-darwin"
	#else
		return "i386-apple-darwin"
	#endif
#elseif defined( __FB_LINUX__ )
	#if defined( __FB_ARM__ ) or defined( __FB_AARCH64__ )
		#if defined( __FB_64BIT__ )
			return "aarch64-unknown-linux-gnu"
		#else
			return "armv7-unknown-linux-gnueabihf"
		#endif
	#elseif defined( __FB_64BIT__ )
		return "x86_64-unknown-linux-gnu"
	#else
		return "i386-unknown-linux-gnu"
	#endif
#elseif defined( __FB_FREEBSD__ )
	return "x86_64-unknown-freebsd"
#elseif defined( __FB_WIN32__ )
	#if defined( __FB_64BIT__ )
		return "x86_64-pc-windows-msvc"
	#else
		return "i386-pc-windows-msvc"
	#endif
#else
	return "x86_64-unknown-linux-gnu"
#endif
end function

private sub hMapTargetTripleToFb _
	( _
		byref triple as string, _
		byref out_os as integer, _
		byref out_cpu as integer _
	)
	dim as string lt = lcase( triple )

	'' OS
	if( instr( lt, "darwin" ) > 0 or instr( lt, "macos" ) > 0 ) then
		out_os = FB_COMPTARGET_DARWIN
	elseif( instr( lt, "windows" ) > 0 or instr( lt, "mingw" ) > 0 or instr( lt, "msvc" ) > 0 ) then
		out_os = FB_COMPTARGET_WIN32
	elseif( instr( lt, "freebsd" ) > 0 ) then
		out_os = FB_COMPTARGET_FREEBSD
	elseif( instr( lt, "openbsd" ) > 0 ) then
		out_os = FB_COMPTARGET_OPENBSD
	elseif( instr( lt, "netbsd" ) > 0 ) then
		out_os = FB_COMPTARGET_NETBSD
	elseif( instr( lt, "dragonfly" ) > 0 ) then
		out_os = FB_COMPTARGET_DRAGONFLY
	else
		out_os = FB_COMPTARGET_LINUX
	end if

	'' CPU / pointer width
	if( left( lt, 7 ) = "aarch64" or left( lt, 5 ) = "arm64" ) then
		out_cpu = FB_CPUTYPE_AARCH64
	elseif( left( lt, 6 ) = "x86_64" or left( lt, 5 ) = "amd64" ) then
		out_cpu = FB_CPUTYPE_X86_64
	elseif( left( lt, 7 ) = "riscv64" or left( lt, 11 ) = "loongarch64" or _
	        left( lt, 7 ) = "sparc64" or left( lt, 6 ) = "mips64" or left( lt, 5 ) = "s390x" ) then
		'' 64-bit LP64 Unix CPU layout
		out_cpu = FB_CPUTYPE_AARCH64
	elseif( left( lt, 11 ) = "powerpc64le" or left( lt, 7 ) = "ppc64le" ) then
		out_cpu = FB_CPUTYPE_PPC64LE
	elseif( left( lt, 9 ) = "powerpc64" or left( lt, 5 ) = "ppc64" ) then
		out_cpu = FB_CPUTYPE_PPC64
	elseif( left( lt, 7 ) = "powerpc" or left( lt, 3 ) = "ppc" ) then
		out_cpu = FB_CPUTYPE_PPC
	elseif( left( lt, 4 ) = "i386" or left( lt, 4 ) = "i486" or left( lt, 4 ) = "i586" or left( lt, 4 ) = "i686" ) then
		out_cpu = FB_CPUTYPE_686
	elseif( left( lt, 3 ) = "arm" or left( lt, 5 ) = "thumb" or left( lt, 7 ) = "riscv32" or _
	        left( lt, 6 ) = "wasm32" or left( lt, 4 ) = "mips" or left( lt, 5 ) = "sparc" or _
	        left( lt, 4 ) = "m68k" or left( lt, 6 ) = "xtensa" ) then
		out_cpu = FB_CPUTYPE_ARMV7A
	else
		out_cpu = FB_CPUTYPE_X86_64
	end if
end sub

private function hFbTargetLibSubdir( byref triple as string ) as string
	dim as string lt = lcase( triple )
	dim as string os_part = "linux"
	if( instr( lt, "darwin" ) > 0 or instr( lt, "macos" ) > 0 ) then
		os_part = "darwin"
	elseif( instr( lt, "freebsd" ) > 0 ) then
		os_part = "freebsd"
	elseif( instr( lt, "openbsd" ) > 0 ) then
		os_part = "openbsd"
	elseif( instr( lt, "netbsd" ) > 0 ) then
		os_part = "netbsd"
	elseif( instr( lt, "windows" ) > 0 ) then
		if( left( lt, 6 ) = "x86_64" ) then return "win64"
		return "win32"
	end if

	dim as string arch_part = "x86_64"
	if( left( lt, 7 ) = "aarch64" or left( lt, 5 ) = "arm64" ) then
		arch_part = "aarch64"
	elseif( left( lt, 6 ) = "x86_64" ) then
		arch_part = "x86_64"
	elseif( left( lt, 4 ) = "i386" or left( lt, 4 ) = "i686" ) then
		arch_part = "x86"
	elseif( left( lt, 3 ) = "arm" ) then
		arch_part = "arm"
	end if
	return os_part + "-" + arch_part
end function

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
	print "  --target=<triple>     PIR target triple (default: host triple)"
	print "  -lang <dialect>       FreeBASIC dialect: fb, fblite, qb, deprecated (default: fb)"
	print "  -i <dir>              Add include search path"
	print "  -d <sym>[=<val>]      Predefine preprocessor symbol"
	print "  -e | -ex | -exx       Runtime error checking / RESUME / bounds+null checks"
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

'' Strip `.target "..."` line from a PIR string (for merging modules)
private function hStripTargetLine( byref s as string ) as string
	dim as integer p = instr( s, ".target " )
	if( p <= 0 ) then return s
	dim as integer nl = instr( p, s, !"\n" )
	if( nl <= 0 ) then return left( s, p - 1 )
	return left( s, p - 1 ) + mid( s, nl + 1 )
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

	'' Parse simple whitespace-delimited tokens for common #cmdline flags (-lang, -d, -i, -e/-ex/-exx)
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
			fbSetOption( FB_COMPOPT_ERRORCHECK, TRUE )
		elseif( tok = "-ex" ) then
			fbSetOption( FB_COMPOPT_ERRORCHECK, TRUE )
			fbSetOption( FB_COMPOPT_RESUMEERROR, TRUE )
		elseif( tok = "-exx" ) then
			fbSetOption( FB_COMPOPT_ERRORCHECK, TRUE )
			fbSetOption( FB_COMPOPT_RESUMEERROR, TRUE )
			fbSetOption( FB_COMPOPT_EXTRAERRCHECK, TRUE )
			fbSetOption( FB_COMPOPT_ARRAYBOUNDCHECK, TRUE )
			fbSetOption( FB_COMPOPT_NULLPTRCHECK, TRUE )
		elseif( tok = "-lang" ) then
			while( pos_i <= slen andalso (mid( s, pos_i, 1 ) = " " or mid( s, pos_i, 1 ) = chr( 9 )) )
				pos_i += 1
			wend
			dim as integer vstart = pos_i
			while( pos_i <= slen andalso mid( s, pos_i, 1 ) <> " " andalso mid( s, pos_i, 1 ) <> chr( 9 ) )
				pos_i += 1
			wend
			dim as string ls = lcase( mid( s, vstart, pos_i - vstart ) )
			if( ls = "fb" ) then fbSetOption( FB_COMPOPT_LANG, FB_LANG_FB )
			if( ls = "fblite" ) then fbSetOption( FB_COMPOPT_LANG, FB_LANG_FB_FBLITE )
			if( ls = "qb" ) then fbSetOption( FB_COMPOPT_LANG, FB_LANG_QB )
			if( ls = "deprecated" ) then fbSetOption( FB_COMPOPT_LANG, FB_LANG_FB_DEPRECATED )
		end if
	wend
end sub

'' ---------------------------------------------------------------------------
'' Main Driver
'' ---------------------------------------------------------------------------

private function mainDriver( ) as integer
	dim as FBC_PIR_MODE mode = MODE_LINK_EXE
	dim as string opt_level = "-O0"
	dim as string target_triple = hDefaultHostTriple( )
	dim as string output_path = ""
	dim as string main_mod = ""
	dim as string pirc_path = environ( "PIRC" )
	dim as string fbc_root = environ( "FBC_ROOT" )
	dim as string cc_exe = environ( "CC" )
	if( len( cc_exe ) = 0 ) then cc_exe = "cc"

	dim as integer lang_id = FB_LANG_FB
	dim as integer emit_debug = FALSE
	dim as integer err_e = FALSE
	dim as integer err_ex = FALSE
	dim as integer err_exx = FALSE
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
			target_triple = mid( arg, 10 )
		elseif( arg = "--target" ) then
			target_triple = command( argc )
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
			err_e = TRUE
		elseif( arg = "-ex" ) then
			err_e = TRUE : err_ex = TRUE
		elseif( arg = "-exx" ) then
			err_e = TRUE : err_ex = TRUE : err_exx = TRUE
		elseif( arg = "-o" or arg = "--output" ) then
			output_path = command( argc )
			argc += 1
		elseif( arg = "-m" ) then
			main_mod = command( argc )
			argc += 1
		elseif( arg = "-lang" ) then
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
			inc_count += 1
			redim preserve inc_paths(0 to inc_count - 1)
			inc_paths(inc_count - 1) = command( argc )
			argc += 1
		elseif( left( arg, 2 ) = "-I" and len( arg ) > 2 ) then
			inc_count += 1
			redim preserve inc_paths(0 to inc_count - 1)
			inc_paths(inc_count - 1) = mid( arg, 3 )
		elseif( arg = "-d" ) then
			def_count += 1
			redim preserve pre_defs(0 to def_count - 1)
			pre_defs(def_count - 1) = command( argc )
			argc += 1
		elseif( left( arg, 2 ) = "-D" and len( arg ) > 2 ) then
			def_count += 1
			redim preserve pre_defs(0 to def_count - 1)
			pre_defs(def_count - 1) = mid( arg, 3 )
		elseif( arg = "-w" ) then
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

	'' Configure upstream fbc compiler library
	fbGlobalInit( )
	fbSetOption( FB_COMPOPT_BACKEND, FB_BACKEND_GCC )

	dim as integer fb_os = FB_COMPTARGET_LINUX
	dim as integer fb_cpu = FB_CPUTYPE_X86_64
	hMapTargetTripleToFb( target_triple, fb_os, fb_cpu )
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
	if( err_e ) then
		fbSetOption( FB_COMPOPT_ERRORCHECK, TRUE )
	end if
	if( err_ex ) then
		fbSetOption( FB_COMPOPT_RESUMEERROR, TRUE )
	end if
	if( err_exx ) then
		fbSetOption( FB_COMPOPT_EXTRAERRCHECK, TRUE )
		fbSetOption( FB_COMPOPT_ARRAYBOUNDCHECK, TRUE )
		fbSetOption( FB_COMPOPT_NULLPTRCHECK, TRUE )
	end if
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
	pir_opt.emit_debug = emit_debug
	pir_opt.use_interp_rt = (mode = MODE_INTERP)

	'' Determine main module name
	if( len( main_mod ) = 0 ) then
		main_mod = hBaseNameNoExt( inputs(0) )
	end if

	'' Temp prefix for intermediate .pir / .o files
	dim as string tmp_base = "/tmp/fbc_pir_" + str( cint( timer * 1000 ) ) + "_" + hBaseNameNoExt( inputs(0) )
	dim as string pir_files(0 to input_count - 1)
	dim as string obj_files(0 to input_count - 1)

	'' Compile each .bas input to .pir via unmodified upstream fbc frontend + ir_pir.bas
	for i as integer = 0 to input_count - 1
		dim as string src = inputs(i)
		if( fileexists( src ) = FALSE ) then
			print #0, "fbc-pir: error: input file not found: " + src
			return 1
		end if

		dim as integer is_main = FALSE
		if( mode <> MODE_EMIT_OBJ ) then
			if( input_count = 1 ) then
				is_main = TRUE
			elseif( lcase( hBaseNameNoExt( src ) ) = lcase( main_mod ) ) then
				is_main = TRUE
			end if
		end if

		dim as string pfile
		if( mode = MODE_EMIT_PIR and len( output_path ) > 0 ) then
			pfile = output_path
		else
			pfile = tmp_base + "_" + str( i ) + ".pir"
		end if
		pir_files(i) = pfile

		'' Compile with upstream #lang restart loop (mirrors fbc.bas)
		do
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
			fbRestartEndRequest( FB_RESTART_PARSER )
			fbEnd( )
		loop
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
		dim as string combined = hReadEntireFile( pir_files(0) )
		kill pir_files(0)
		for i as integer = 1 to input_count - 1
			combined += !"\n" + hStripTargetLine( hReadEntireFile( pir_files(i) ) )
			kill pir_files(i)
		next
		if( no_rt = FALSE and fileexists( interp_rt_path ) ) then
			combined += !"\n" + hReadEntireFile( interp_rt_path )
		end if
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

	'' On macOS cross-compiling to x86_64-apple-darwin, pass -arch x86_64 to clang linker
	dim as string lt = lcase( target_triple )
	if( instr( lt, "darwin" ) > 0 ) then
		if( left( lt, 6 ) = "x86_64" ) then
			link_cmd += " -arch x86_64"
		elseif( left( lt, 7 ) = "aarch64" or left( lt, 5 ) = "arm64" ) then
			link_cmd += " -arch arm64"
		end if
	end if

	link_cmd += " -o " + hShellQuote( exe_out )

	dim as string fb_subdir = hFbTargetLibSubdir( target_triple )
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
		link_cmd += " -lncurses -lm -lpthread"
	else
		link_cmd += " -lm"
	end if

	link_cmd += extra_link_flags

	dim as integer lrc = hRunCmd( link_cmd, verbose )
	for i as integer = 0 to input_count - 1
		kill obj_files(i)
	next
	return iif( lrc = 0, 0, 1 )
end function

end mainDriver( )
