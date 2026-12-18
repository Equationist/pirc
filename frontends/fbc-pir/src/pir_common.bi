' Copyright (c) 2026 Ummon Karpe
' SPDX-License-Identifier: MIT
'
' Shared declarations for the FreeBASIC (fbc) -> PIR v1.0.0 HIR bridge.

#ifndef __PIR_COMMON_BI__
#define __PIR_COMMON_BI__

#include once "fb.bi"
#include once "fbint.bi"
#include once "ir.bi"
#include once "rtl.bi"
#include once "flist.bi"
#include once "lex.bi"
#include once "ir-private.bi"

'' Bridge configuration set by main.bas before calling fbCompile()
type PIRBRIDGEOPT
	target_triple   as string
	target_os       as string
	obj_format      as string
	sym_prefix      as string
	ptr_bytes       as integer
	emit_debug      as integer
	use_interp_rt   as integer
	mod_prefix      as string
	file_id_base    as integer
end type

extern pir_opt as PIRBRIDGEOPT

'' pir_writer.bas
declare sub pirWriterReset( )
declare function pirIsIdentStart( byval c as integer ) as integer
declare function pirIsIdentChar( byval c as integer ) as integer
declare function pirEscapeString( byref s as string, byval allow_nul_nl as integer = TRUE ) as string
declare function pirQuoteSym( byref raw_name as string ) as string
declare function pirSanitizeLabel( byval raw_name as zstring ptr ) as string
declare function pirFormatF32( byval v as single ) as string
declare function pirFormatF64( byval v as double ) as string
declare function pirFormatBytesLiteral( byval buf as ubyte ptr, byval n as integer ) as string
declare function pirNextPow2Align( byval a as longint ) as integer
declare function pirClampTypeAlign( byval a as longint ) as integer

declare sub pirEmitTypeLine( byref ln as string )
declare sub pirEmitSigLine( byref ln as string )
declare sub pirEmitExternLine( byref ln as string )
declare sub pirEmitRodataLine( byref ln as string )
declare sub pirEmitDataLine( byref ln as string )
declare sub pirEmitCtorLine( byref ln as string )
declare sub pirEmitProcText( byref txt as string )
declare sub pirEmitFileLine( byref ln as string )

declare function pirHasDeclKey( byref key as string ) as integer
declare sub pirMarkDeclKey( byref key as string )
declare function pirInternStrLit( byval raw_bytes as ubyte ptr, byval byte_len as integer, byval align_val as integer ) as string
declare function pirInternWstrLit( byval codes as ulong ptr, byval wlen as integer, byval wcsz as integer ) as string
declare function pirInternFile( byref path as string ) as integer
declare function pirGetFileCount( ) as integer
declare function pirGetFullOutput( byref target_triple as string ) as string

'' pir_types.bas
declare sub pirTypesReset( )
declare function pirPtrSize( ) as integer
declare function pirIntPtrType( ) as string
declare function pirIsVaListType( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as integer
declare function pirIsAggregateType( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as integer
declare function pirAggregateTypeName( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as string
declare function pirScalarType( byval dtype as integer ) as string
declare function pirExtAttr( byval dtype as integer, byval for_vararg as integer = FALSE ) as string
declare function pirEnsureFbStringType( ) as string
declare function pirEnsureStructType( byval udt as FBSYMBOL ptr ) as string
declare function pirFieldTypeStr( byval fld as FBSYMBOL ptr ) as string
declare function pirSymAlign( byval sym as FBSYMBOL ptr ) as integer
declare function pirTypeAlign( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as integer
declare function pirTypeByteSize( byval dtype as integer, byval subtype as FBSYMBOL ptr ) as longint
declare function pirProcReturnsAggregate( byval proc as FBSYMBOL ptr ) as integer
declare function pirProcRetAggType( byval proc as FBSYMBOL ptr ) as string
declare function pirProcRetScalarType( byval proc as FBSYMBOL ptr ) as string
declare function pirFormatProcSigBody( byval proc as FBSYMBOL ptr ) as string
declare function pirEnsureProcSig( byval proc as FBSYMBOL ptr ) as string
declare function pirGetSymSig( byref mname as string ) as string
declare sub pirSetSymSig( byref mname as string, byref sig_body as string, byval is_defined as integer = FALSE )
declare function pirIsProcNameDefined( byref mname as string ) as integer
declare function pirFormatProcExtern( byval proc as FBSYMBOL ptr ) as string
declare function pirFormatProcExternWithBody( byref mname as string, byref sig_body as string ) as string
declare sub pirEnsureExternFunc( byref cname as string, byref pir_sig_line as string, byref sig_body as string = "" )

#endif '' __PIR_COMMON_BI__
