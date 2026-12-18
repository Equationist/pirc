' Copyright (c) 2026 Ummon Karpe
' SPDX-License-Identifier: MIT
'
' FreeBASIC -> PIR v1.0.0 type, aggregate layout, and C-ABI signature lowering.

#include once "pir_common.bi"
#include once "hash.bi"

type PIRUDTENTRY
	udt_sym  as FBSYMBOL ptr
	pir_name as string
	emitted  as integer
	in_prog  as integer
end type

type PIRSYMSIGENTRY
	sig_body   as string
	is_defined as integer
end type

type PIRTYPESCTX
	fbstring_emitted as integer
	udts(any)        as PIRUDTENTRY
	udt_count        as integer
	sig_set          as TSTRSET
	sig_inited       as integer
	sig_count        as integer
	sym_sig_set      as TSTRSET
	sym_sig_inited   as integer
	sym_sigs(any)    as PIRSYMSIGENTRY
	sym_sig_count    as integer
end type

dim shared tctx as PIRTYPESCTX

sub pirTypesReset( )
	tctx.fbstring_emitted = FALSE
	tctx.udt_count = 0
	erase tctx.udts
	if( tctx.sig_inited ) then
		strsetEnd( @tctx.sig_set )
		tctx.sig_inited = FALSE
	end if
	strsetInit( @tctx.sig_set, 128 )
	tctx.sig_inited = TRUE
	tctx.sig_count = 0

	if( tctx.sym_sig_inited ) then
		strsetEnd( @tctx.sym_sig_set )
		tctx.sym_sig_inited = FALSE
	end if
	strsetInit( @tctx.sym_sig_set, 256 )
	tctx.sym_sig_inited = TRUE
	tctx.sym_sig_count = 0
	erase tctx.sym_sigs
end sub

function pirPtrSize( ) as integer
	if( fbIs64Bit( ) ) then
		return 8
	end if
	return 4
end function

function pirIntPtrType( ) as string
	if( fbIs64Bit( ) ) then
		return "i64"
	end if
	return "i32"
end function

function pirIsVaListType( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as integer
	if( typeGetDtOnly( dtype ) = FB_DATATYPE_VA_LIST ) then
		return (typeGetPtrCnt( dtype ) = 0)
	end if
	if( symbIsBuiltinVaListType( dtype, subtype ) ) then
		if( symbGetValistType( dtype, subtype ) = FB_CVA_LIST_BUILTIN_POINTER ) then
			return (typeGetPtrCnt( dtype ) = 1)
		else
			return (typeGetPtrCnt( dtype ) = 0)
		end if
	end if
	return FALSE
end function

function pirIsAggregateType( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as integer
	if( pirIsVaListType( dtype, subtype ) ) then
		return FALSE
	end if
	if( typeGetPtrCnt( dtype ) > 0 ) then
		return FALSE
	end if
	select case typeGetDtOnly( dtype )
	case FB_DATATYPE_STRUCT, FB_DATATYPE_STRING
		return TRUE
	case else
		return FALSE
	end select
end function

function pirAggregateTypeName( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as string
	if( typeGetDtOnly( dtype ) = FB_DATATYPE_STRING ) then
		return pirEnsureFbStringType( )
	end if
	return pirEnsureStructType( subtype )
end function

function pirScalarType( byval dtype as integer ) as string
	if( typeGetPtrCnt( dtype ) > 0 ) then
		return "ptr"
	end if

	dim as integer dt = typeGetDtOnly( dtype )
	select case dt
	case FB_DATATYPE_VOID
		return "void"
	case FB_DATATYPE_BOOLEAN, FB_DATATYPE_BYTE, FB_DATATYPE_UBYTE, FB_DATATYPE_CHAR, FB_DATATYPE_FIXSTR
		return "i8"
	case FB_DATATYPE_SHORT, FB_DATATYPE_USHORT
		return "i16"
	case FB_DATATYPE_LONG, FB_DATATYPE_ULONG
		return "i32"
	case FB_DATATYPE_LONGINT, FB_DATATYPE_ULONGINT
		return "i64"
	case FB_DATATYPE_INTEGER, FB_DATATYPE_UINT
		return pirIntPtrType( )
	case FB_DATATYPE_WCHAR, FB_DATATYPE_ENUM
		return pirScalarType( typeGetRemapType( dt ) )
	case FB_DATATYPE_SINGLE
		return "f32"
	case FB_DATATYPE_DOUBLE
		return "f64"
	case FB_DATATYPE_VA_LIST
		return "va_list"
	case FB_DATATYPE_FUNCTION, FB_DATATYPE_FWDREF
		return "ptr"
	case else
		return pirIntPtrType( )
	end select
end function

'' Returns " signext" or " zeroext" for sub-word / 32-bit C ABI integer types, else "".
'' When for_vararg = TRUE, restricts to i8/i16 per PIR v1.0.0 §7.1 #7.
function pirExtAttr( byval dtype as integer, byval for_vararg as integer = FALSE ) as string
	if( typeGetPtrCnt( dtype ) > 0 ) then
		return ""
	end if
	dim as integer dt = typeGetDtOnly( dtype )
	if( dt = FB_DATATYPE_WCHAR or dt = FB_DATATYPE_ENUM ) then
		dt = typeGetRemapType( dt )
	end if
	select case dt
	case FB_DATATYPE_BYTE, FB_DATATYPE_SHORT
		return " signext"
	case FB_DATATYPE_BOOLEAN, FB_DATATYPE_UBYTE, FB_DATATYPE_CHAR, FB_DATATYPE_USHORT
		return " zeroext"
	case FB_DATATYPE_LONG
		if( not for_vararg ) then return " signext"
	case FB_DATATYPE_ULONG
		if( not for_vararg ) then return " zeroext"
	case FB_DATATYPE_INTEGER
		if( (not for_vararg) and (not fbIs64Bit( )) ) then return " signext"
	case FB_DATATYPE_UINT
		if( (not for_vararg) and (not fbIs64Bit( )) ) then return " zeroext"
	end select
	return ""
end function

function pirEnsureFbStringType( ) as string
	dim as string tname = "@" + pir_opt.mod_prefix + "FBSTRING"
	if( tctx.fbstring_emitted = FALSE ) then
		tctx.fbstring_emitted = TRUE
		dim as string it = pirIntPtrType( )
		pirEmitTypeLine( ".type " + tname + ", struct" )
		pirEmitTypeLine( "    .field ptr" )
		pirEmitTypeLine( "    .field " + it )
		pirEmitTypeLine( "    .field " + it )
		pirEmitTypeLine( ".endtype" )
	end if
	return tname
end function

private function hFindOrAddUdt( byval udt as FBSYMBOL ptr ) as integer
	for i as integer = 0 to tctx.udt_count - 1
		if( tctx.udts(i).udt_sym = udt ) then
			return i
		end if
	next
	dim as integer idx = tctx.udt_count
	tctx.udt_count += 1
	redim preserve tctx.udts(0 to tctx.udt_count - 1)
	tctx.udts(idx).udt_sym = udt
	tctx.udts(idx).pir_name = "@" + pir_opt.mod_prefix + "__fb_udt_" + str( idx )
	tctx.udts(idx).emitted = FALSE
	tctx.udts(idx).in_prog = FALSE
	return idx
end function

function pirTypeAlign( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as integer
	if( typeGetPtrCnt( dtype ) > 0 ) then
		return pirPtrSize( )
	end if
	dim as integer dt = typeGetDtOnly( dtype )
	select case dt
	case FB_DATATYPE_STRUCT
		if( subtype <> NULL ) then
			dim as longint nat = subtype->udt.natalign
			if( nat <= 0 ) then nat = 1
			dim as integer pack = symbGetUDTAlign( subtype )
			if( pack > 0 and pack < nat ) then nat = pack
			return pirClampTypeAlign( nat )
		end if
		return 1
	case FB_DATATYPE_STRING
		return pirPtrSize( )
	case FB_DATATYPE_FIXSTR, FB_DATATYPE_CHAR, FB_DATATYPE_BYTE, FB_DATATYPE_UBYTE, FB_DATATYPE_BOOLEAN
		return 1
	case FB_DATATYPE_SHORT, FB_DATATYPE_USHORT
		return 2
	case FB_DATATYPE_LONG, FB_DATATYPE_ULONG, FB_DATATYPE_SINGLE
		return 4
	case FB_DATATYPE_LONGINT, FB_DATATYPE_ULONGINT, FB_DATATYPE_DOUBLE
		return 8
	case FB_DATATYPE_INTEGER, FB_DATATYPE_UINT
		return pirPtrSize( )
	case FB_DATATYPE_WCHAR, FB_DATATYPE_ENUM
		return pirTypeAlign( typeGetRemapType( dt ), NULL )
	case else
		return pirPtrSize( )
	end select
end function

function pirTypeByteSize( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as longint
	if( typeGetPtrCnt( dtype ) > 0 ) then
		return pirPtrSize( )
	end if
	dim as integer dt = typeGetDtOnly( dtype )
	select case dt
	case FB_DATATYPE_STRUCT
		if( subtype <> NULL ) then
			return symbGetLen( subtype )
		end if
		return 0
	case FB_DATATYPE_STRING
		return pirPtrSize( ) * 3
	case FB_DATATYPE_VOID
		return 0
	case else
		dim as longint sz = typeGetSize( dtype )
		if( sz <= 0 ) then sz = 1
		return sz
	end select
end function

function pirSymAlign( byval sym as FBSYMBOL ptr ) as integer
	if( sym = NULL ) then return pirPtrSize( )
	dim as integer dtype = symbGetFullType( sym )
	dim as FBSYMBOL ptr subtype = symbGetSubtype( sym )
	if( symbIsVar( sym ) or symbIsField( sym ) ) then
		symbGetRealType( sym, dtype, subtype )
	elseif( symbIsRef( sym ) or symbIsImport( sym ) ) then
		return pirPtrSize( )
	end if
	if( pirIsVaListType( dtype, subtype ) ) then
		return pirPtrSize( )
	end if
	return pirTypeAlign( dtype, subtype )
end function

private function hFieldTotalElems( byval fld as FBSYMBOL ptr ) as longint
	dim as longint elems = 1
	if( symbIsDynamic( fld ) = FALSE ) then
		for i as integer = 0 to symbGetArrayDimensions( fld ) - 1
			dim as longint dim_len = symbArrayUbound( fld, i ) - symbArrayLbound( fld, i ) + 1
			if( dim_len < 0 ) then dim_len = 0
			elems *= dim_len
		next
	end if
	if( symbIsRef( fld ) = FALSE and typeGetPtrCnt( symbGetFullType( fld ) ) = 0 ) then
		dim as longint slen = 0
		select case symbGetType( fld )
		case FB_DATATYPE_FIXSTR, FB_DATATYPE_CHAR
			slen = symbGetStrLen( fld )
		case FB_DATATYPE_WCHAR
			slen = symbGetWstrLen( fld )
		end select
		if( slen > 0 ) then
			elems *= slen
		end if
	end if
	return elems
end function

function pirFieldTypeStr( byval fld as FBSYMBOL ptr ) as string
	dim as integer dtype = symbGetFullType( fld )
	dim as FBSYMBOL ptr subtype = symbGetSubtype( fld )
	if( symbIsRef( fld ) ) then
		return "ptr"
	end if

	dim as string elem_ty
	if( typeGetPtrCnt( dtype ) > 0 ) then
		elem_ty = "ptr"
	elseif( typeGetDtOnly( dtype ) = FB_DATATYPE_STRUCT ) then
		if( subtype <> NULL ) then
			elem_ty = pirEnsureStructType( subtype )
		else
			elem_ty = "i8"
		end if
	elseif( typeGetDtOnly( dtype ) = FB_DATATYPE_STRING ) then
		elem_ty = pirEnsureFbStringType( )
	elseif( typeGetDtOnly( dtype ) = FB_DATATYPE_FIXSTR or typeGetDtOnly( dtype ) = FB_DATATYPE_CHAR ) then
		elem_ty = "i8"
	elseif( typeGetDtOnly( dtype ) = FB_DATATYPE_WCHAR ) then
		elem_ty = pirScalarType( typeGetRemapType( FB_DATATYPE_WCHAR ) )
	else
		elem_ty = pirScalarType( dtype )
	end if

	dim as longint total_elems = hFieldTotalElems( fld )
	dim as integer is_arr = FALSE
	if( symbIsDynamic( fld ) = FALSE and symbGetArrayDimensions( fld ) > 0 ) then
		is_arr = TRUE
	end if
	if( typeGetPtrCnt( dtype ) = 0 ) then
		select case symbGetType( fld )
		case FB_DATATYPE_FIXSTR, FB_DATATYPE_CHAR
			if( symbGetStrLen( fld ) > 0 ) then is_arr = TRUE
		case FB_DATATYPE_WCHAR
			if( symbGetWstrLen( fld ) > 0 ) then is_arr = TRUE
		end select
	end if

	if( is_arr ) then
		return "array(" + str( total_elems ) + ", " + elem_ty + ")"
	end if
	return elem_ty
end function

function pirEnsureStructType( byval udt as FBSYMBOL ptr ) as string
	if( udt = NULL ) then
		return pirEnsureFbStringType( )
	end if

	dim as integer idx = hFindOrAddUdt( udt )
	if( tctx.udts(idx).emitted or tctx.udts(idx).in_prog ) then
		return tctx.udts(idx).pir_name
	end if

	tctx.udts(idx).in_prog = TRUE

	dim as longint total_sz = symbGetLen( udt )
	if( total_sz < 0 ) then total_sz = 0
	dim as integer udt_align = pirTypeAlign( FB_DATATYPE_STRUCT, udt )

	'' Ensure all non-pointer field UDTs are emitted first (avoiding cycles; pointers map to opaque ptr)
	dim as integer has_bf = symbGetUdtHasBitfield( udt )
	dim as string body_lines = ""

	if( has_bf ) then
		if( total_sz > 0 ) then
			body_lines = "    .at 0, array(" + str( total_sz ) + ", i8)" + !"\n"
		end if
	else
		dim as FBSYMBOL ptr fld = symbUdtGetFirstField( udt )
		while( fld <> NULL )
			if( symbIsDynamic( fld ) = FALSE ) then
				dim as longint fofs = fld->ofs
				dim as string fty = pirFieldTypeStr( fld )
				dim as longint fsz = symbGetRealSize( fld )
				if( fofs >= 0 and fsz >= 0 and (fofs + fsz) <= total_sz ) then
					body_lines += "    .at " + str( fofs ) + ", " + fty + !"\n"
				end if
			end if
			fld = symbUdtGetNextField( fld )
		wend
	end if

	dim as string pir_name = tctx.udts(idx).pir_name
	pirEmitTypeLine( ".type " + pir_name + ", layout, size " + str( total_sz ) + ", align " + str( udt_align ) )
	if( len( body_lines ) > 0 ) then
		'' strip trailing newline because pirEmitTypeLine adds one
		pirEmitTypeLine( left( body_lines, len( body_lines ) - 1 ) )
	end if
	pirEmitTypeLine( ".endtype" )

	tctx.udts(idx).in_prog = FALSE
	tctx.udts(idx).emitted = TRUE
	return pir_name
end function

function pirProcReturnsAggregate( byval proc as FBSYMBOL ptr ) as integer
	dim as integer rdt = symbGetProcRealType( proc )
	dim as FBSYMBOL ptr rsub = symbGetProcRealSubtype( proc )
	return pirIsAggregateType( rdt, rsub )
end function

function pirProcRetAggType( byval proc as FBSYMBOL ptr ) as string
	dim as integer rdt = symbGetProcRealType( proc )
	dim as FBSYMBOL ptr rsub = symbGetProcRealSubtype( proc )
	return pirAggregateTypeName( rdt, rsub )
end function

function pirProcRetScalarType( byval proc as FBSYMBOL ptr ) as string
	if( pirProcReturnsAggregate( proc ) ) then
		return "void"
	end if
	return pirScalarType( symbGetProcRealType( proc ) )
end function

'' Formats the parameter type list and return type for .sig or .proc extern.
function pirFormatProcSigBody( byval proc as FBSYMBOL ptr ) as string
	dim as string plist = ""
	dim as integer pcnt = 0

	'' 1. Aggregate return buffer (retbuf(@T)) is always parameter 0
	if( pirProcReturnsAggregate( proc ) ) then
		plist += "retbuf(" + pirProcRetAggType( proc ) + ")"
		pcnt += 1
	end if

	'' 2. Non-trivial UDT hidden result pointer (lowered by FB frontend)
	if( symbProcReturnsOnStack( proc ) ) then
		if( pcnt > 0 ) then plist += ", "
		plist += "ptr"
		pcnt += 1
	end if

	'' 3. Regular parameters (same reverse traversal order as ir-hlc.bas!)
	dim as FBSYMBOL ptr param = symbGetProcLastParam( proc )
	while( param <> NULL )
		if( pcnt > 0 ) then plist += ", "
		if( symbGetParamMode( param ) = FB_PARAMMODE_VARARG ) then
			plist += "..."
		else
			dim as integer dtype = any
			dim as FBSYMBOL ptr subtype = any
			symbGetRealParamDtype( param, dtype, subtype )
			if( pirIsVaListType( dtype, subtype ) ) then
				plist += "byval(va_list)"
			elseif( pirIsAggregateType( dtype, subtype ) ) then
				plist += "byval(" + pirAggregateTypeName( dtype, subtype ) + ")"
			else
				plist += pirScalarType( dtype ) + pirExtAttr( dtype )
			end if
		end if
		pcnt += 1
		param = symbGetProcPrevParam( proc, param )
	wend

	dim as string ret_ty = pirProcRetScalarType( proc )
	dim as string ret_ext = ""
	if( pirProcReturnsAggregate( proc ) = FALSE ) then
		ret_ext = pirExtAttr( symbGetProcRealType( proc ) )
	end if

	dim as string res = "(" + plist + ") : " + ret_ty + ", cc ""c"""
	if( len( ret_ext ) > 0 ) then
		res += "," + ret_ext
	end if
	return res
end function

function pirEnsureProcSig( byval proc as FBSYMBOL ptr ) as string
	dim as string body = pirFormatProcSigBody( proc )
	dim as any ptr found = hashLookup( @tctx.sig_set.hash, strptr( body ) )
	if( found <> NULL ) then
		dim as TSTRSETITEM ptr item = cptr( TSTRSETITEM ptr, found )
		return "@" + pir_opt.mod_prefix + "__fb_sig_" + str( item->userdata )
	end if
	dim as integer sid = tctx.sig_count
	tctx.sig_count += 1
	strsetAdd( @tctx.sig_set, body, sid )
	dim as string sname = "@" + pir_opt.mod_prefix + "__fb_sig_" + str( sid )
	pirEmitSigLine( ".sig " + sname + " " + body )
	return sname
end function

function pirGetSymSig( byref mname as string ) as string
	dim as any ptr found = hashLookup( @tctx.sym_sig_set.hash, strptr( mname ) )
	if( found <> NULL ) then
		dim as TSTRSETITEM ptr item = cptr( TSTRSETITEM ptr, found )
		return tctx.sym_sigs(item->userdata).sig_body
	end if
	return ""
end function

sub pirSetSymSig( byref mname as string, byref sig_body as string, byval is_defined as integer = FALSE )
	dim as any ptr found = hashLookup( @tctx.sym_sig_set.hash, strptr( mname ) )
	if( found <> NULL ) then
		dim as TSTRSETITEM ptr item = cptr( TSTRSETITEM ptr, found )
		dim as integer idx = item->userdata
		if( is_defined ) then
			tctx.sym_sigs(idx).sig_body = sig_body
			tctx.sym_sigs(idx).is_defined = TRUE
		elseif( len( tctx.sym_sigs(idx).sig_body ) = 0 ) then
			tctx.sym_sigs(idx).sig_body = sig_body
		end if
		exit sub
	end if
	dim as integer idx = tctx.sym_sig_count
	tctx.sym_sig_count += 1
	redim preserve tctx.sym_sigs(0 to tctx.sym_sig_count - 1)
	tctx.sym_sigs(idx).sig_body = sig_body
	tctx.sym_sigs(idx).is_defined = is_defined
	strsetAdd( @tctx.sym_sig_set, mname, idx )
end sub

function pirIsProcNameDefined( byref mname as string ) as integer
	dim as any ptr found = hashLookup( @tctx.sym_sig_set.hash, strptr( mname ) )
	if( found <> NULL ) then
		dim as TSTRSETITEM ptr item = cptr( TSTRSETITEM ptr, found )
		return tctx.sym_sigs(item->userdata).is_defined
	end if
	return FALSE
end function

function pirFormatProcExternWithBody( byref mname as string, byref sig_body as string ) as string
	dim as string qname = pirQuoteSym( mname )
	dim as string body = sig_body
	'' Special case: setjmp / _setjmp needs returns_twice so pirc preserves live values across GOSUB/setjmp
	if( mname = "setjmp" or mname = "_setjmp" or mname = "__setjmp" or mname = "sigsetjmp" ) then
		body += ", returns_twice"
	end if
	return ".proc extern " + qname + " " + body
end function

function pirFormatProcExtern( byval proc as FBSYMBOL ptr ) as string
	dim as string mname = *symbGetMangledName( proc )
	return pirFormatProcExternWithBody( mname, pirFormatProcSigBody( proc ) )
end function

sub pirEnsureExternFunc( byref cname as string, byref pir_sig_line as string, byref sig_body as string = "" )
	if( len( sig_body ) > 0 ) then
		pirSetSymSig( cname, sig_body, FALSE )
	end if
	dim as string key = "extfn:" + cname
	if( pirHasDeclKey( key ) = FALSE ) then
		pirMarkDeclKey( key )
		pirEmitExternLine( pir_sig_line )
	end if
end sub
