' Copyright (c) 2026 Ummon Karpe
' SPDX-License-Identifier: MIT
'
' PIR v1.0.0 HIR text writer, symbol quoting, float bit formatting, and interning.

#include once "pir_common.bi"
#include once "hash.bi"

dim shared pir_opt as PIRBRIDGEOPT

type PIRSTRENTRY
	key_bytes   as string
	align_val   as integer
	sym_name    as string
end type

type PIRWRITERCTX
	sec_files   as string
	sec_types   as string
	sec_sigs    as string
	sec_externs as string
	sec_rodata  as string
	sec_data    as string
	sec_ctors   as string
	sec_procs   as string

	decl_set    as TSTRSET
	decl_inited as integer

	str_set       as TSTRSET
	str_count     as integer
	str_inited    as integer

	files(any)    as string
	file_count    as integer
end type

dim shared wctx as PIRWRITERCTX

sub pirWriterReset( )
	if( wctx.decl_inited ) then
		strsetEnd( @wctx.decl_set )
		wctx.decl_inited = FALSE
	end if
	strsetInit( @wctx.decl_set, 256 )
	wctx.decl_inited = TRUE

	if( wctx.str_inited ) then
		strsetEnd( @wctx.str_set )
		wctx.str_inited = FALSE
	end if
	strsetInit( @wctx.str_set, 256 )
	wctx.str_inited = TRUE

	wctx.sec_files   = ""
	wctx.sec_types   = ""
	wctx.sec_sigs    = ""
	wctx.sec_externs = ""
	wctx.sec_rodata  = ""
	wctx.sec_data    = ""
	wctx.sec_ctors   = ""
	wctx.sec_procs   = ""

	wctx.str_count = 0

	wctx.file_count = 0
	erase wctx.files
end sub

function pirIsIdentStart( byval c as integer ) as integer
	if( (c >= asc("A") and c <= asc("Z")) or _
	    (c >= asc("a") and c <= asc("z")) or _
	    (c = asc("_")) ) then
		return TRUE
	end if
	return FALSE
end function

function pirIsIdentChar( byval c as integer ) as integer
	if( pirIsIdentStart( c ) or (c >= asc("0") and c <= asc("9")) ) then
		return TRUE
	end if
	return FALSE
end function

function pirQuoteSym( byref raw_name as string ) as string
	dim as integer n = len( raw_name )
	if( n = 0 ) then
		return "@""__fb_empty"""
	end if

	dim as integer ok = pirIsIdentStart( raw_name[0] )
	if( ok ) then
		for i as integer = 1 to n - 1
			if( pirIsIdentChar( raw_name[i] ) = FALSE ) then
				ok = FALSE
				exit for
			end if
		next
	end if

	if( ok ) then
		return "@" + raw_name
	end if

	dim as string out_s = "@"""
	for i as integer = 0 to n - 1
		dim as integer c = raw_name[i]
		select case c
		case asc("\")
			out_s += "\\"
		case asc("""")
			out_s += "\"""
		case 10
			out_s += "\n"
		case 13
			out_s += "\r"
		case 9
			out_s += "\t"
		case else
			if( c < 32 or c >= 127 ) then
				out_s += "\x" + hex( c, 2 )
			else
				out_s += chr( c )
			end if
		end select
	next
	out_s += """"
	return out_s
end function

function pirSanitizeLabel( byval raw_name as zstring ptr ) as string
	if( raw_name = NULL ) then
		return "L_null"
	end if
	dim as string src = *raw_name
	dim as string res = "L_"
	for i as integer = 0 to len( src ) - 1
		dim as integer c = src[i]
		if( pirIsIdentChar( c ) ) then
			res += chr( c )
		elseif( c = asc("$") ) then
			res += "_d_"
		elseif( c = asc(".") ) then
			res += "_p_"
		else
			res += "_x" + hex( c, 2 ) + "_"
		end if
	next
	return res
end function

function pirFormatF32( byval v as single ) as string
	dim as ulong bits = *cptr( ulong ptr, @v )
	return "f32:0x" + hex( bits, 8 )
end function

function pirFormatF64( byval v as double ) as string
	dim as ulongint bits = *cptr( ulongint ptr, @v )
	return "f64:0x" + hex( bits, 16 )
end function

function pirFormatBytesLiteral( byval buf as ubyte ptr, byval n as integer ) as string
	dim as string out_s = """"
	for i as integer = 0 to n - 1
		dim as integer c = buf[i]
		select case c
		case 0
			out_s += "\0"
		case 9
			out_s += "\t"
		case 10
			out_s += "\n"
		case 13
			out_s += "\r"
		case asc("\")
			out_s += "\\"
		case asc("""")
			out_s += "\"""
		case else
			if( c >= 32 and c < 127 ) then
				out_s += chr( c )
			else
				out_s += "\x" + hex( c, 2 )
			end if
		end select
	next
	out_s += """"
	return out_s
end function

function pirNextPow2Align( byval a as longint ) as integer
	if( a <= 1 ) then return 1
	dim as longint p = 1
	while( p < a and p < 4096 )
		p shl= 1
	wend
	return cint( p )
end function

function pirClampTypeAlign( byval a as longint ) as integer
	dim as integer p = pirNextPow2Align( a )
	if( p > 4096 ) then p = 4096
	if( p < 1 ) then p = 1
	return p
end function

sub pirEmitTypeLine( byref ln as string )
	wctx.sec_types += ln + !"\n"
end sub

sub pirEmitSigLine( byref ln as string )
	wctx.sec_sigs += ln + !"\n"
end sub

sub pirEmitExternLine( byref ln as string )
	wctx.sec_externs += ln + !"\n"
end sub

sub pirEmitRodataLine( byref ln as string )
	wctx.sec_rodata += ln + !"\n"
end sub

sub pirEmitDataLine( byref ln as string )
	wctx.sec_data += ln + !"\n"
end sub

sub pirEmitCtorLine( byref ln as string )
	wctx.sec_ctors += ln + !"\n"
end sub

sub pirEmitProcText( byref txt as string )
	wctx.sec_procs += txt
end sub

sub pirEmitFileLine( byref ln as string )
	wctx.sec_files += ln + !"\n"
end sub

function pirHasDeclKey( byref key as string ) as integer
	return (hashLookup( @wctx.decl_set.hash, strptr( key ) ) <> NULL)
end function

sub pirMarkDeclKey( byref key as string )
	if( pirHasDeclKey( key ) = FALSE ) then
		strsetAdd( @wctx.decl_set, key, 1 )
	end if
end sub

function pirInternStrLit( byval raw_bytes as ubyte ptr, byval byte_len as integer, byval align_val as integer ) as string
	'' Build an unambiguous hash key from align + hex bytes (avoiding NUL truncation in zstring hash)
	dim as string hkey = str( align_val ) + ":"
	for i as integer = 0 to byte_len - 1
		hkey += hex( raw_bytes[i], 2 )
	next

	dim as any ptr found = hashLookup( @wctx.str_set.hash, strptr( hkey ) )
	if( found <> NULL ) then
		dim as TSTRSETITEM ptr item = cptr( TSTRSETITEM ptr, found )
		return "@__fb_str_" + str( item->userdata )
	end if

	dim as integer idx = wctx.str_count
	wctx.str_count += 1
	strsetAdd( @wctx.str_set, hkey, idx )
	dim as string sym_name = "@__fb_str_" + str( idx )

	'' Emit into .rodata
	dim as integer a = pirNextPow2Align( align_val )
	pirEmitRodataLine( ".rodata " + sym_name + ", align " + str( a ) )
	if( byte_len > 0 ) then
		pirEmitRodataLine( "    .bytes " + pirFormatBytesLiteral( raw_bytes, byte_len ) )
	else
		pirEmitRodataLine( "    .zero 1" )
	end if
	pirEmitRodataLine( ".enddata" )

	return sym_name
end function

function pirInternFile( byref path as string ) as integer
	for i as integer = 0 to wctx.file_count - 1
		if( wctx.files(i) = path ) then
			return i
		end if
	next
	dim as integer fid = wctx.file_count
	wctx.file_count += 1
	redim preserve wctx.files(0 to wctx.file_count - 1)
	wctx.files(fid) = path

	dim as string esc = ""
	for i as integer = 0 to len( path ) - 1
		dim as integer c = path[i]
		if( c = asc("\") ) then
			esc += "\\"
		elseif( c = asc("""") ) then
			esc += "\"""
		elseif( c >= 32 and c < 127 ) then
			esc += chr( c )
		end if
	next
	pirEmitFileLine( ".file " + str( fid ) + ", """ + esc + """" )
	return fid
end function

function pirGetFullOutput( byref target_triple as string ) as string
	dim as string out_s = "; Generated by fbc-pir (FreeBASIC -> PIR v1.0.0 HIR)" + !"\n"
	if( len( target_triple ) > 0 ) then
		out_s += ".target """ + target_triple + """" + !"\n"
	end if
	if( len( wctx.sec_files ) > 0 ) then
		out_s += wctx.sec_files
	end if
	out_s += !"\n"
	if( len( wctx.sec_types ) > 0 ) then
		out_s += "; --- Types ---" + !"\n" + wctx.sec_types + !"\n"
	end if
	if( len( wctx.sec_sigs ) > 0 ) then
		out_s += "; --- Signatures ---" + !"\n" + wctx.sec_sigs + !"\n"
	end if
	if( len( wctx.sec_externs ) > 0 ) then
		out_s += "; --- Extern Declarations ---" + !"\n" + wctx.sec_externs + !"\n"
	end if
	if( len( wctx.sec_rodata ) > 0 ) then
		out_s += "; --- Read-Only Data ---" + !"\n" + wctx.sec_rodata + !"\n"
	end if
	if( len( wctx.sec_data ) > 0 ) then
		out_s += "; --- Mutable Data ---" + !"\n" + wctx.sec_data + !"\n"
	end if
	if( len( wctx.sec_ctors ) > 0 ) then
		out_s += "; --- Constructors / Destructors ---" + !"\n" + wctx.sec_ctors + !"\n"
	end if
	if( len( wctx.sec_procs ) > 0 ) then
		out_s += "; --- Procedures ---" + !"\n" + wctx.sec_procs
	end if
	return out_s
end function
