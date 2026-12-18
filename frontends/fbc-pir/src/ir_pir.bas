' Copyright (c) 2026 Ummon Karpe
' SPDX-License-Identifier: MIT
'
' FreeBASIC (fbc) IR_VTBL -> PIR v1.0.0 HIR backend (zero upstream edits).
' Implements `irhlc_vtbl` so upstream `ir.bas` dispatches FB_BACKEND_GCC directly here.

#include once "pir_common.bi"

'' ---------------------------------------------------------------------------
'' Per-module & per-procedure state
'' ---------------------------------------------------------------------------

type PIRLOCALENTRY
	sym        as FBSYMBOL ptr
	ssa_ptr    as string       '' "%loc_N" for stack allocas
	is_static  as integer      '' TRUE if static local emitted as module global
	glob_name  as string       '' "@..." if is_static
	slot_align as integer      '' actual alignment emitted on alloca.ptr
end type

type PIRCTORDTOR
	proc     as FBSYMBOL ptr
	raw_prio as integer        '' 0 if unspecified, else 101..65535
	eff_prio as integer        '' 65535 if raw_prio = 0, else raw_prio
	seq      as integer        '' collection order for stable tie-breaking
end type

type PIRREGENTRY
	valid         as integer
	ssa_name      as string   '' "%rN" or "%loc_N"
	pir_ty        as string   '' actual PIR scalar type ("i8".."i64","f32","f64","ptr") or agg type name
	is_agg_ptr    as integer  '' TRUE when ssa_name is a ptr to aggregate memory
	is_valist_ptr as integer  '' TRUE when ssa_name is the address of an alloca va_list
	fb_dtype      as integer  '' original FB dtype when defined
end type

type PIRSTATICMAP
	sym       as FBSYMBOL ptr
	glob_name as string       '' quoted "@..."
	emitted   as integer
end type

type PIRCTX
	'' Current procedure being emitted
	in_proc         as integer
	cur_proc        as FBSYMBOL ptr
	cur_ret_agg     as integer
	cur_ret_agg_ty  as string
	cur_ret_agg_sz  as longint
	cur_ret_ty      as string
	cur_is_naked    as integer
	cur_naked_asm   as string

	proc_header     as string
	proc_entry      as string
	proc_body       as string
	block_term      as integer
	ssa_id          as integer
	blk_id          as integer
	loc_id          as integer

	'' Per-procedure local variable map (keyed by FBSYMBOL ptr)
	locals(any)     as PIRLOCALENTRY
	local_count     as integer

	'' Per-procedure IR_VREGTYPE_REG map (indexed by vreg->reg)
	regs(any)       as PIRREGENTRY
	reg_cap         as integer

	'' Per-procedure address-taken labels (for ON ERROR / RESUME / JUMPPTR)
	addr_labels(any) as FBSYMBOL ptr
	addr_label_count as integer
	used_jumpptr     as integer

	'' Module-wide local-static symbol table (prevents collisions across functions)
	statics(any)     as PIRSTATICMAP
	static_count     as integer
	static_id        as integer

	'' Module-wide defined procedures (so we don't emit extern for defined procs)
	def_procs(any)   as FBSYMBOL ptr
	def_proc_count   as integer

	'' Collected module-level constructors and destructors (emitted sorted in _emitEnd)
	ctors(any)       as PIRCTORDTOR
	ctor_count       as integer
	dtors(any)       as PIRCTORDTOR
	dtor_count       as integer

	'' Global var initializer stream state
	varini_sym       as FBSYMBOL ptr
	varini_name      as string
	varini_export    as integer
	varini_common    as integer
	varini_align     as integer
	varini_total_sz  as longint
	varini_bytes     as longint
	varini_items     as string

	'' Debug line tracking
	cur_file_id      as integer

	'' Pending inline asm rejection flag
	had_inline_asm   as integer
end type

dim shared pctx as PIRCTX

'' Forward declarations
declare sub hMaybeEmitGlobalVar( byval sym as FBSYMBOL ptr )
declare sub hMaybeEmitGlobalVarExceptDataStmt( byval sym as FBSYMBOL ptr )
declare sub hMaybeEmitProcExtern( byval sym as FBSYMBOL ptr )
declare sub hCollectGlobalCtorDtor( byval sym as FBSYMBOL ptr )

'' ---------------------------------------------------------------------------
'' SSA / Basic Block Helpers
'' ---------------------------------------------------------------------------

private function hNextSsa( ) as string
	dim as string r = "%t" + str( pctx.ssa_id )
	pctx.ssa_id += 1
	return r
end function

private function hNextBlk( byref prefix as string ) as string
	dim as string b = "__fb_" + prefix + "_" + str( pctx.blk_id )
	pctx.blk_id += 1
	return b
end function

private sub hEmitEntry( byref ln as string )
	pctx.proc_entry += "    " + ln + !"\n"
end sub

private sub hEnsureOpenBlock( )
	if( pctx.block_term ) then
		dim as string db = hNextBlk( "dead" )
		pctx.proc_body += db + ":" + !"\n"
		pctx.block_term = FALSE
	end if
end sub

private sub hEmitInst( byref ln as string )
	hEnsureOpenBlock( )
	pctx.proc_body += "    " + ln + !"\n"
end sub

private sub hEmitTerm( byref ln as string )
	hEnsureOpenBlock( )
	pctx.proc_body += "    " + ln + !"\n"
	pctx.block_term = TRUE
end sub

private sub hEnsureRegCap( byval r as integer )
	if( r >= pctx.reg_cap ) then
		dim as integer newcap = pctx.reg_cap
		if( newcap < 64 ) then newcap = 64
		while( newcap <= r )
			newcap *= 2
		wend
		redim preserve pctx.regs(0 to newcap - 1)
		pctx.reg_cap = newcap
	end if
end sub

private sub hSetReg( byval r as integer, byref ssa as string, byref pir_ty as string, byval is_agg as integer, byval fb_dt as integer, byval is_vl as integer = FALSE )
	hEnsureRegCap( r )
	pctx.regs(r).valid = TRUE
	pctx.regs(r).ssa_name = ssa
	pctx.regs(r).pir_ty = pir_ty
	pctx.regs(r).is_agg_ptr = is_agg
	pctx.regs(r).is_valist_ptr = is_vl
	pctx.regs(r).fb_dtype = fb_dt
end sub

private function hRegisterAddrLabel( byval lbl as FBSYMBOL ptr ) as integer
	for i as integer = 0 to pctx.addr_label_count - 1
		if( pctx.addr_labels(i) = lbl ) then
			return i + 1
		end if
	next
	dim as integer idx = pctx.addr_label_count
	pctx.addr_label_count += 1
	redim preserve pctx.addr_labels(0 to pctx.addr_label_count - 1)
	pctx.addr_labels(idx) = lbl
	return idx + 1
end function

private function hIsStaticWithDtor( byval sym as FBSYMBOL ptr ) as integer
	return symbIsStatic( sym ) and (not symbIsRef( sym )) and symbHasDtor( sym )
end function

'' Module-unique global name for a local STATIC variable
private function hGetLocalStaticGlobalName( byval sym as FBSYMBOL ptr, byref out_emitted as integer ) as string
	for i as integer = 0 to pctx.static_count - 1
		if( pctx.statics(i).sym = sym ) then
			out_emitted = pctx.statics(i).emitted
			return pctx.statics(i).glob_name
		end if
	next

	dim as integer idx = pctx.static_count
	pctx.static_count += 1
	redim preserve pctx.statics(0 to pctx.static_count - 1)
	pctx.statics(idx).sym = sym
	pctx.statics(idx).emitted = FALSE

	dim as string raw
	if( hIsStaticWithDtor( sym ) ) then
		'' Already given a globally unique name by symb-mangling.bas
		raw = *symbGetMangledName( sym )
	else
		raw = pir_opt.mod_prefix + "__fb_st_" + str( pctx.static_id ) + "_" + *symbGetMangledName( sym )
		pctx.static_id += 1
	end if
	pctx.statics(idx).glob_name = pirQuoteSym( raw )
	out_emitted = FALSE
	return pctx.statics(idx).glob_name
end function

private sub hMarkLocalStaticEmitted( byval sym as FBSYMBOL ptr )
	for i as integer = 0 to pctx.static_count - 1
		if( pctx.statics(i).sym = sym ) then
			pctx.statics(i).emitted = TRUE
			exit sub
		end if
	next
end sub

'' Intern a string/wstring literal FBSYMBOL into .rodata and return its @__fb_str_N name
private function hInternFbLiteral( byval sym as FBSYMBOL ptr ) as string
	if( symbGetType( sym ) = FB_DATATYPE_WCHAR ) then
		dim as wstring ptr w = hUnescapeW( symbGetVarLitTextW( sym ) )
		dim as longint wlen = symbGetWstrLen( sym ) '' includes trailing NUL
		dim as integer wcsz = typeGetSize( FB_DATATYPE_WCHAR )
		if( wcsz <= 0 ) then wcsz = 4
		if( wlen <= 0 ) then wlen = 1
		dim as integer n = cint( wlen )
		dim as ulong codes(0 to n - 1)
		for i as integer = 0 to n - 1
			if( i < n - 1 ) then
				codes(i) = culng( (*w)[i] )
			else
				codes(i) = 0
			end if
		next
		return pirInternWstrLit( @codes(0), n, wcsz )
	else
		dim as zstring ptr z = hUnescape( symbGetVarLitText( sym ) )
		dim as longint slen = symbGetStrLen( sym ) '' includes trailing NUL
		dim as integer blen = cint( slen )
		if( blen <= 0 ) then blen = 1
		dim as ubyte buf(0 to blen - 1)
		for i as integer = 0 to blen - 2
			buf(i) = cubyte( (*z)[i] )
		next
		buf(blen - 1) = 0
		return pirInternStrLit( @buf(0), blen, 1 )
	end if
end function

'' ---------------------------------------------------------------------------
'' Local Variable Allocation (all in entry block for strict dominance)
'' ---------------------------------------------------------------------------

private function hFindLocal( byval sym as FBSYMBOL ptr ) as integer
	for i as integer = 0 to pctx.local_count - 1
		if( pctx.locals(i).sym = sym ) then
			return i
		end if
	next
	return -1
end function

private function hAllocLocalSlot( byval sym as FBSYMBOL ptr, byval force_ptr as integer = FALSE ) as integer
	dim as integer existing = hFindLocal( sym )
	if( existing >= 0 ) then
		return existing
	end if

	dim as integer idx = pctx.local_count
	pctx.local_count += 1
	redim preserve pctx.locals(0 to pctx.local_count - 1)
	pctx.locals(idx).sym = sym

	if( symbIsStatic( sym ) ) then
		dim as integer already_emitted = FALSE
		pctx.locals(idx).is_static = TRUE
		pctx.locals(idx).glob_name = hGetLocalStaticGlobalName( sym, already_emitted )
		pctx.locals(idx).ssa_ptr = ""
		pctx.locals(idx).slot_align = pirSymAlign( sym )
		return idx
	end if

	pctx.locals(idx).is_static = FALSE
	dim as string slot = "%loc_" + str( pctx.loc_id )
	pctx.loc_id += 1
	pctx.locals(idx).ssa_ptr = slot

	dim as integer dtype = symbGetFullType( sym )
	dim as FBSYMBOL ptr subtype = symbGetSubtype( sym )
	if( symbIsVar( sym ) or symbIsField( sym ) ) then
		symbGetRealType( sym, dtype, subtype )
	elseif( symbIsRef( sym ) or symbIsImport( sym ) ) then
		dtype = typeAddrOf( dtype )
	end if

	if( pirIsVaListType( dtype, subtype ) ) then
		pctx.locals(idx).slot_align = pirPtrSize( )
		hEmitEntry( slot + " = alloca va_list" )
	elseif( force_ptr or symbIsRef( sym ) or (symbIsParamVar( sym ) and typeGetPtrCnt( dtype ) > 0) ) then
		dim as integer psize = pirPtrSize( )
		pctx.locals(idx).slot_align = psize
		hEmitEntry( slot + " = alloca.ptr " + str( psize ) + ", align " + str( psize ) )
	else
		dim as longint sz = symbGetRealSize( sym )
		if( sz <= 0 ) then sz = 1
		dim as integer al = pirSymAlign( sym )
		pctx.locals(idx).slot_align = al
		hEmitEntry( slot + " = alloca.ptr " + str( sz ) + ", align " + str( al ) )
	end if

	return idx
end function

'' ---------------------------------------------------------------------------
'' Type Coercion Helpers (pure scalar SSA conversions in PIR)
'' ---------------------------------------------------------------------------

private function hIntBitsOfPirTy( byref ty as string ) as integer
	select case ty
	case "i8"  : return 8
	case "i16" : return 16
	case "i32" : return 32
	case "i64" : return 64
	case "iptr": return pirPtrSize( ) * 8
	case else  : return 0
	end select
end function

private function hIsFloatPirTy( byref ty as string ) as integer
	return (ty = "f32" or ty = "f64")
end function

private function hIsIntPirTy( byref ty as string ) as integer
	return (hIntBitsOfPirTy( ty ) > 0)
end function

'' Coerce an SSA scalar from src_ty to dst_ty (bit-preserving or width-converting).
'' Used for noconv casts, _setVregDataType mutations, pointer-int casts, and stores.
private function hCoerceScalar _
	( _
		byref v as string, _
		byref src_ty as string, _
		byref dst_ty as string, _
		byval src_signed as integer = TRUE _
	) as string

	if( src_ty = dst_ty ) then
		return v
	end if

	dim as string r = hNextSsa( )

	'' ptr <-> int
	if( src_ty = "ptr" and hIsIntPirTy( dst_ty ) ) then
		dim as string ipt = pirIntPtrType( )
		if( dst_ty = ipt ) then
			hEmitInst( r + " = ptrtoint." + dst_ty + " " + v )
			return r
		else
			dim as string tmp = hNextSsa( )
			hEmitInst( tmp + " = ptrtoint." + ipt + " " + v )
			return hCoerceScalar( tmp, ipt, dst_ty, FALSE )
		end if
	end if
	if( hIsIntPirTy( src_ty ) and dst_ty = "ptr" ) then
		dim as string ipt = pirIntPtrType( )
		dim as string iv = v
		if( src_ty <> ipt ) then
			iv = hCoerceScalar( v, src_ty, ipt, src_signed )
		end if
		hEmitInst( r + " = inttoptr.ptr " + iv )
		return r
	end if

	'' int <-> int
	dim as integer sb = hIntBitsOfPirTy( src_ty )
	dim as integer db = hIntBitsOfPirTy( dst_ty )
	if( sb > 0 and db > 0 ) then
		if( db > sb ) then
			if( src_signed ) then
				hEmitInst( r + " = sext." + dst_ty + " " + v )
			else
				hEmitInst( r + " = zext." + dst_ty + " " + v )
			end if
		elseif( db < sb ) then
			hEmitInst( r + " = trunc." + dst_ty + " " + v )
		else
			hEmitInst( r + " = copy." + dst_ty + " " + v )
		end if
		return r
	end if

	'' float <-> float
	if( src_ty = "f32" and dst_ty = "f64" ) then
		hEmitInst( r + " = fpext.f64 " + v )
		return r
	end if
	if( src_ty = "f64" and dst_ty = "f32" ) then
		hEmitInst( r + " = fptrunc.f32 " + v )
		return r
	end if

	'' numeric float <-> int conversion
	if( hIsFloatPirTy( src_ty ) and hIsIntPirTy( dst_ty ) ) then
		if( src_signed ) then
			hEmitInst( r + " = fptosi." + dst_ty + " " + v )
		else
			hEmitInst( r + " = fptoui." + dst_ty + " " + v )
		end if
		return r
	end if
	if( hIsIntPirTy( src_ty ) and hIsFloatPirTy( dst_ty ) ) then
		if( src_signed ) then
			hEmitInst( r + " = sitofp." + dst_ty + " " + v )
		else
			hEmitInst( r + " = uitofp." + dst_ty + " " + v )
		end if
		return r
	end if

	hEmitInst( r + " = copy." + dst_ty + " " + v )
	return r
end function

'' Bit-reinterpreting scalar cast (used exclusively when _setVregDataType mutates a REG vreg's type).
private function hBitcastScalar _
	( _
		byref v as string, _
		byref src_ty as string, _
		byref dst_ty as string, _
		byval src_signed as integer = TRUE _
	) as string

	if( src_ty = dst_ty ) then
		return v
	end if

	if( (src_ty = "f32" and dst_ty = "i32") or (src_ty = "i32" and dst_ty = "f32") or _
	    (src_ty = "f64" and dst_ty = "i64") or (src_ty = "i64" and dst_ty = "f64") ) then
		dim as string r = hNextSsa( )
		hEmitInst( r + " = bitcast." + dst_ty + " " + v )
		return r
	end if

	return hCoerceScalar( v, src_ty, dst_ty, src_signed )
end function

'' Format an integer literal safely within the signed/unsigned range of PIR type ty.
private function hFormatIntConst( byref ty as string, byval v as longint, byval is_signed as integer ) as string
	select case ty
	case "i8"
		if( is_signed ) then
			return str( cbyte( v ) )
		else
			return str( cubyte( v ) )
		end if
	case "i16"
		if( is_signed ) then
			return str( cshort( v ) )
		else
			return str( cushort( v ) )
		end if
	case "i32"
		if( is_signed ) then
			return str( clng( v ) )
		else
			return str( culng( v ) )
		end if
	case else
		if( is_signed ) then
			return str( v )
		else
			return str( culngint( v ) )
		end if
	end select
end function

'' ---------------------------------------------------------------------------
'' Address & Value Evaluation of Symbols and IRVREGs
'' ---------------------------------------------------------------------------

private function hAddrOfSym( byval sym as FBSYMBOL ptr ) as string
	'' Dynamic array symbol -> remap to its array descriptor
	if( symbIsVar( sym ) and symbIsDynamic( sym ) ) then
		sym = sym->var_.array.desc
		assert( sym <> NULL )
	end if

	'' String / wstring literal
	if( symbGetIsLiteral( sym ) ) then
		dim as string sname = hInternFbLiteral( sym )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = addr " + sname )
		return r
	end if

	'' Label address (ON ERROR GOTO / RESUME / RESUME NEXT)
	if( symbIsLabel( sym ) ) then
		dim as integer tok = hRegisterAddrLabel( sym )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = inttoptr.ptr " + str( tok ) + ": " + pirIntPtrType( ) )
		return r
	end if

	'' Procedure address
	if( symbIsProc( sym ) ) then
		dim as string qname = pirQuoteSym( *symbGetMangledName( sym ) )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = addr " + qname )
		return r
	end if

	'' Local variable (stack alloca or local static global)
	if( symbIsLocal( sym ) ) then
		dim as integer idx = hAllocLocalSlot( sym )
		if( pctx.locals(idx).is_static ) then
			dim as string r = hNextSsa( )
			hEmitInst( r + " = addr " + pctx.locals(idx).glob_name )
			return r
		else
			return pctx.locals(idx).ssa_ptr
		end if
	end if

	'' Global variable
	dim as string gname = pirQuoteSym( *symbGetMangledName( sym ) )
	dim as string r = hNextSsa( )
	hEmitInst( r + " = addr " + gname )
	return r
end function

declare function hEvalVreg( byval vreg as IRVREG ptr, byref out_ty as string, byref out_is_agg as integer ) as string

private function hAddrOfVreg( byval vreg as IRVREG ptr ) as string
	select case as const vreg->typ
	case IR_VREGTYPE_REG
		hEnsureRegCap( vreg->reg )
		assert( pctx.regs(vreg->reg).valid )
		return pctx.regs(vreg->reg).ssa_name

	case IR_VREGTYPE_OFS
		dim as string base_p = hAddrOfSym( vreg->sym )
		if( vreg->ofs <> 0 ) then
			dim as string ipt = pirIntPtrType( )
			dim as string r = hNextSsa( )
			hEmitInst( r + " = ptr_add." + ipt + " " + base_p + ", " + hFormatIntConst( ipt, vreg->ofs, TRUE ) )
			return r
		end if
		return base_p

	case IR_VREGTYPE_VAR, IR_VREGTYPE_IDX, IR_VREGTYPE_PTR
		dim as string p
		if( vreg->sym = NULL ) then
			'' Pure pointer/address expression: *(T*)(vidx + ofs) or *(T*)(ofs)
			if( vreg->vidx <> NULL ) then
				dim as string idx_ty = ""
				dim as integer idx_agg = FALSE
				dim as string idx_v = hEvalVreg( vreg->vidx, idx_ty, idx_agg )
				p = hCoerceScalar( idx_v, idx_ty, "ptr", FALSE )
				if( vreg->ofs <> 0 ) then
					dim as string ipt = pirIntPtrType( )
					dim as string r = hNextSsa( )
					hEmitInst( r + " = ptr_add." + ipt + " " + p + ", " + hFormatIntConst( ipt, vreg->ofs, TRUE ) )
					p = r
				end if
			else
				dim as string r = hNextSsa( )
				if( vreg->ofs = 0 ) then
					hEmitInst( r + " = const.ptr null" )
				else
					dim as string ipt = pirIntPtrType( )
					hEmitInst( r + " = inttoptr.ptr " + hFormatIntConst( ipt, vreg->ofs, FALSE ) + ": " + ipt )
				end if
				p = r
			end if
			return p
		end if

		p = hAddrOfSym( vreg->sym )

		'' If vreg->sym is a DLL-imported symbol, load the IAT pointer first
		if( symbIsImport( vreg->sym ) ) then
			dim as string r = hNextSsa( )
			hEmitInst( r + " = load.ptr " + p + ", align " + str( pirPtrSize( ) ) )
			p = r
		end if

		if( vreg->vidx <> NULL ) then
			dim as string idx_ty = ""
			dim as integer idx_agg = FALSE
			dim as string idx_v = hEvalVreg( vreg->vidx, idx_ty, idx_agg )
			dim as string ipt = pirIntPtrType( )
			dim as string idx_i = hCoerceScalar( idx_v, idx_ty, ipt, typeIsSigned( vreg->vidx->dtype ) )
			dim as string r = hNextSsa( )
			hEmitInst( r + " = ptr_add." + ipt + " " + p + ", " + idx_i )
			p = r
		end if

		if( vreg->ofs <> 0 ) then
			dim as string ipt = pirIntPtrType( )
			dim as string r = hNextSsa( )
			hEmitInst( r + " = ptr_add." + ipt + " " + p + ", " + hFormatIntConst( ipt, vreg->ofs, TRUE ) )
			p = r
		end if
		return p

	case else
		'' Should not take address of an immediate
		dim as string r = hNextSsa( )
		hEmitInst( r + " = const.ptr null" )
		return r
	end select
end function

private function hMemAlignForVreg( byval vreg as IRVREG ptr ) as integer
	'' Conservative sound alignment: direct un-offset VAR uses min(type_align, sym_align, slot_align);
	'' any offset, index, or pointer deref uses align 1 to avoid UB on packed structs / PEEK / POKE.
	if( vreg->typ = IR_VREGTYPE_VAR and vreg->sym <> NULL and vreg->vidx = NULL and vreg->ofs = 0 ) then
		dim as integer ta = pirTypeAlign( vreg->dtype, vreg->subtype )
		dim as integer sa = pirSymAlign( vreg->sym )
		if( sa < ta ) then ta = sa
		if( symbIsLocal( vreg->sym ) ) then
			dim as integer lidx = hFindLocal( vreg->sym )
			if( lidx >= 0 andalso pctx.locals(lidx).slot_align > 0 andalso pctx.locals(lidx).slot_align < ta ) then
				ta = pctx.locals(lidx).slot_align
			end if
		end if
		if( ta < 1 ) then ta = 1
		return ta
	end if
	return 1
end function

private function hEvalVreg( byval vreg as IRVREG ptr, byref out_ty as string, byref out_is_agg as integer ) as string
	out_is_agg = FALSE

	select case as const vreg->typ
	case IR_VREGTYPE_IMM
		dim as string r = hNextSsa( )
		if( typeGetClass( vreg->dtype ) = FB_DATACLASS_FPOINT ) then
			if( typeGetDtOnly( vreg->dtype ) = FB_DATATYPE_SINGLE ) then
				out_ty = "f32"
				hEmitInst( r + " = const.f32 " + pirFormatF32( csng( vreg->value.f ) ) )
			else
				out_ty = "f64"
				hEmitInst( r + " = const.f64 " + pirFormatF64( vreg->value.f ) )
			end if
		elseif( typeGetPtrCnt( vreg->dtype ) > 0 ) then
			out_ty = "ptr"
			if( vreg->value.i = 0 ) then
				hEmitInst( r + " = const.ptr null" )
			else
				dim as string ipt = pirIntPtrType( )
				hEmitInst( r + " = inttoptr.ptr " + hFormatIntConst( ipt, vreg->value.i, FALSE ) + ": " + ipt )
			end if
		elseif( typeGetDtOnly( vreg->dtype ) = FB_DATATYPE_BOOLEAN ) then
			out_ty = "i8"
			dim as integer bv = iif( vreg->value.i <> 0, 1, 0 )
			hEmitInst( r + " = const.i8 " + str( bv ) )
		else
			out_ty = pirScalarType( vreg->dtype )
			hEmitInst( r + " = const." + out_ty + " " + hFormatIntConst( out_ty, vreg->value.i, typeIsSigned( vreg->dtype ) ) )
		end if
		return r

	case IR_VREGTYPE_OFS
		dim as string p = hAddrOfVreg( vreg )
		if( typeGetPtrCnt( vreg->dtype ) > 0 or typeGetDtOnly( vreg->dtype ) = FB_DATATYPE_FUNCTION ) then
			out_ty = "ptr"
			return p
		else
			out_ty = pirScalarType( vreg->dtype )
			return hCoerceScalar( p, "ptr", out_ty, FALSE )
		end if

	case IR_VREGTYPE_REG
		hEnsureRegCap( vreg->reg )
		assert( pctx.regs(vreg->reg).valid )
		dim as string sv = pctx.regs(vreg->reg).ssa_name
		dim as string sty = pctx.regs(vreg->reg).pir_ty
		if( pctx.regs(vreg->reg).is_agg_ptr ) then
			if( pirIsAggregateType( vreg->dtype, vreg->subtype ) ) then
				out_is_agg = TRUE
				out_ty = sty
				return sv
			else
				'' Aggregate reg reinterpreted as scalar via _setVregDataType: load from the agg ptr!
				out_ty = pirScalarType( vreg->dtype )
				dim as string r = hNextSsa( )
				hEmitInst( r + " = load." + out_ty + " " + sv + ", align 1" )
				return r
			end if
		end if
		if( pirIsAggregateType( vreg->dtype, vreg->subtype ) ) then
			'' Scalar reg reinterpreted as aggregate (rare): spill to a stack slot
			dim as longint sz = pirTypeByteSize( vreg->dtype, vreg->subtype )
			if( sz <= 0 ) then sz = pirPtrSize( )
			dim as string sp = "%loc_" + str( pctx.loc_id )
			pctx.loc_id += 1
			hEmitEntry( sp + " = alloca.ptr " + str( sz ) + ", align " + str( pirPtrSize( ) ) )
			hEmitInst( "store." + sty + " " + sv + ", " + sp + ", align 1" )
			out_is_agg = TRUE
			out_ty = pirAggregateTypeName( vreg->dtype, vreg->subtype )
			return sp
		end if
		dim as string want_ty = pirScalarType( vreg->dtype )
		out_ty = want_ty
		return hBitcastScalar( sv, sty, want_ty, typeIsSigned( pctx.regs(vreg->reg).fb_dtype ) )

	case IR_VREGTYPE_VAR, IR_VREGTYPE_IDX, IR_VREGTYPE_PTR
		dim as string p = hAddrOfVreg( vreg )
		if( pirIsVaListType( vreg->dtype, vreg->subtype ) ) then
			out_ty = "ptr"
			return p
		end if
		if( pirIsAggregateType( vreg->dtype, vreg->subtype ) ) then
			out_is_agg = TRUE
			out_ty = pirAggregateTypeName( vreg->dtype, vreg->subtype )
			return p
		end if
		out_ty = pirScalarType( vreg->dtype )
		dim as integer al = hMemAlignForVreg( vreg )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = load." + out_ty + " " + p + ", align " + str( al ) )
		return r

	case else
		out_ty = pirIntPtrType( )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = const." + out_ty + " 0" )
		return r
	end select
end function

private sub hStoreVal _
	( _
		byval dst as IRVREG ptr, _
		byref src_v as string, _
		byref src_ty as string, _
		byval src_is_agg as integer, _
		byval src_signed as integer = TRUE _
	)

	if( dst->typ = IR_VREGTYPE_REG ) then
		if( src_is_agg or pirIsAggregateType( dst->dtype, dst->subtype ) ) then
			hSetReg( dst->reg, src_v, src_ty, TRUE, dst->dtype )
		else
			dim as string dty = pirScalarType( dst->dtype )
			dim as string cv = hCoerceScalar( src_v, src_ty, dty, src_signed )
			hSetReg( dst->reg, cv, dty, FALSE, dst->dtype )
		end if
		exit sub
	end if

	'' Memory destination
	dim as string dst_p = hAddrOfVreg( dst )
	if( pirIsAggregateType( dst->dtype, dst->subtype ) ) then
		dim as longint sz = pirTypeByteSize( dst->dtype, dst->subtype )
		if( sz > 0 ) then
			if( src_is_agg ) then
				hEmitInst( "memmove " + dst_p + ", " + src_v + ", " + str( sz ) + ", align 1" )
			else
				hEmitInst( "store." + src_ty + " " + src_v + ", " + dst_p + ", align 1" )
			end if
		end if
		exit sub
	end if

	dim as string dty = pirScalarType( dst->dtype )
	dim as integer al = hMemAlignForVreg( dst )
	dim as string cv = src_v
	if( src_is_agg ) then
		cv = hNextSsa( )
		hEmitInst( cv + " = load." + dty + " " + src_v + ", align 1" )
	else
		cv = hCoerceScalar( src_v, src_ty, dty, src_signed )
	end if
	hEmitInst( "store." + dty + " " + cv + ", " + dst_p + ", align " + str( al ) )
end sub

'' ---------------------------------------------------------------------------
'' Libm / Runtime External Helpers
'' ---------------------------------------------------------------------------

private function hCallLibm1( byref fn_name as string, byref fty as string, byref arg as string ) as string
	dim as string sig_body = "(" + fty + ") : " + fty + ", cc ""c"""
	pirEnsureExternFunc( fn_name, ".proc extern @" + fn_name + " " + sig_body + ", nounwind", sig_body )
	dim as string r = hNextSsa( )
	hEmitInst( r + " = call @" + fn_name + " (" + arg + ")" )
	return r
end function

private function hCallLibm2( byref fn_name as string, byref fty as string, byref a1 as string, byref a2 as string ) as string
	dim as string sig_body = "(" + fty + ", " + fty + ") : " + fty + ", cc ""c"""
	pirEnsureExternFunc( fn_name, ".proc extern @" + fn_name + " " + sig_body + ", nounwind", sig_body )
	dim as string r = hNextSsa( )
	hEmitInst( r + " = call @" + fn_name + " (" + a1 + ", " + a2 + ")" )
	return r
end function

'' ---------------------------------------------------------------------------
'' IR_VTBL Callbacks
'' ---------------------------------------------------------------------------

private sub _init( )
	irhlInit( )
	irSetOption( IR_OPT_FPUIMMEDIATES or IR_OPT_MISSINGOPS )
end sub

private sub _end( )
	irhlEnd( )
end sub

private function _emitBegin( ) as integer
	if( hFileExists( env.outf.name ) ) then
		kill env.outf.name
	end if

	env.outf.num = freefile
	if( open( env.outf.name, for binary, access read write, as #env.outf.num ) <> 0 ) then
		return FALSE
	end if

	pirWriterReset( )
	pirTypesReset( )

	pctx.in_proc = FALSE
	pctx.cur_proc = NULL
	pctx.static_count = 0
	pctx.static_id = 0
	erase pctx.statics
	pctx.def_proc_count = 0
	erase pctx.def_procs
	pctx.ctor_count = 0
	erase pctx.ctors
	pctx.dtor_count = 0
	erase pctx.dtors
	pctx.cur_file_id = -1
	pctx.had_inline_asm = FALSE

	if( pir_opt.emit_debug and len( env.inf.name ) > 0 ) then
		pctx.cur_file_id = pirInternFile( env.inf.name )
	end if

	return TRUE
end function

private function hProcWasDefined( byval proc as FBSYMBOL ptr ) as integer
	for i as integer = 0 to pctx.def_proc_count - 1
		if( pctx.def_procs(i) = proc ) then
			return TRUE
		end if
	next
	return FALSE
end function

private sub hMaybeEmitProcExtern( byval s as FBSYMBOL ptr )
	if( symbGetIsFuncPtr( s ) or (not symbGetIsAccessed( s )) ) then
		exit sub
	end if
	if( symbGetMangledName( s ) = NULL ) then
		exit sub
	end if
	if( hProcWasDefined( s ) ) then
		exit sub
	end if

	dim as string mname = *symbGetMangledName( s )
	if( pirIsProcNameDefined( mname ) ) then
		exit sub
	end if

	dim as string key = "extfn:" + mname
	if( pirHasDeclKey( key ) ) then
		exit sub
	end if
	pirMarkDeclKey( key )

	dim as string recorded_body = pirGetSymSig( mname )
	if( len( recorded_body ) > 0 ) then
		pirEmitExternLine( pirFormatProcExternWithBody( mname, recorded_body ) )
	else
		dim as string body = pirFormatProcSigBody( s )
		pirSetSymSig( mname, body, FALSE )
		pirEmitExternLine( pirFormatProcExternWithBody( mname, body ) )
	end if
end sub

private sub hCollectGlobalCtorDtor( byval proc as FBSYMBOL ptr )
	if( symbGetIsFuncPtr( proc ) ) then
		exit sub
	end if
	if( hProcWasDefined( proc ) = FALSE ) then
		exit sub
	end if

	dim as integer raw_p = symbGetProcPriority( proc )
	dim as integer eff_p = iif( raw_p = 0, 65535, raw_p )

	if( symbGetIsGlobalCtor( proc ) ) then
		dim as integer idx = pctx.ctor_count
		pctx.ctor_count += 1
		redim preserve pctx.ctors(0 to pctx.ctor_count - 1)
		pctx.ctors(idx).proc = proc
		pctx.ctors(idx).raw_prio = raw_p
		pctx.ctors(idx).eff_prio = eff_p
		pctx.ctors(idx).seq = idx
	elseif( symbGetIsGlobalDtor( proc ) ) then
		dim as integer idx = pctx.dtor_count
		pctx.dtor_count += 1
		redim preserve pctx.dtors(0 to pctx.dtor_count - 1)
		pctx.dtors(idx).proc = proc
		pctx.dtors(idx).raw_prio = raw_p
		pctx.dtors(idx).eff_prio = eff_p
		pctx.dtors(idx).seq = idx
	end if
end sub

private sub hEmitAllGlobalCtorsDtors( )
	dim as integer psize = pirPtrSize( )
	dim as integer is_elf = (pir_opt.obj_format = "elf")

	'' Sort ctors ascending by (eff_prio, seq)
	for i as integer = 1 to pctx.ctor_count - 1
		dim as PIRCTORDTOR cur = pctx.ctors(i)
		dim as integer j = i - 1
		while( j >= 0 andalso (pctx.ctors(j).eff_prio > cur.eff_prio or _
		       (pctx.ctors(j).eff_prio = cur.eff_prio and pctx.ctors(j).seq > cur.seq)) )
			pctx.ctors(j + 1) = pctx.ctors(j)
			j -= 1
		wend
		pctx.ctors(j + 1) = cur
	next

	'' Sort dtors descending by (eff_prio, seq) — exact execution order at exit
	for i as integer = 1 to pctx.dtor_count - 1
		dim as PIRCTORDTOR cur = pctx.dtors(i)
		dim as integer j = i - 1
		while( j >= 0 andalso (pctx.dtors(j).eff_prio < cur.eff_prio or _
		       (pctx.dtors(j).eff_prio = cur.eff_prio and pctx.dtors(j).seq < cur.seq)) )
			pctx.dtors(j + 1) = pctx.dtors(j)
			j -= 1
		wend
		pctx.dtors(j + 1) = cur
	next

	'' Emit ctors
	for i as integer = 0 to pctx.ctor_count - 1
		dim as string qname = pirQuoteSym( *symbGetMangledName( pctx.ctors(i).proc ) )
		dim as string cname = "@" + pir_opt.mod_prefix + "__fb_ctor_" + str( i )
		dim as string sec = ".init_array"
		if( is_elf and pctx.ctors(i).raw_prio <> 0 ) then
			sec = ".init_array." + right( "00000" + str( pctx.ctors(i).raw_prio ), 5 )
		end if
		pirEmitCtorLine( ".rodata " + cname + ", align " + str( psize ) + ", section """ + sec + """" )
		pirEmitCtorLine( "    .ptr " + qname )
		pirEmitCtorLine( ".enddata" )
	next

	'' Emit dtors
	if( pctx.dtor_count > 0 ) then
		if( is_elf ) then
			'' ELF .fini_array is executed backwards at exit: emit reverse of descending order
			'' (lowest prio first, highest/default last) so both GNU ld and backward CRT run descending.
			for i as integer = pctx.dtor_count - 1 to 0 step -1
				dim as string qname = pirQuoteSym( *symbGetMangledName( pctx.dtors(i).proc ) )
				dim as string dname = "@" + pir_opt.mod_prefix + "__fb_dtor_" + str( i )
				dim as string sec = ".fini_array"
				if( pctx.dtors(i).raw_prio <> 0 ) then
					sec = ".fini_array." + right( "00000" + str( pctx.dtors(i).raw_prio ), 5 )
				end if
				pirEmitCtorLine( ".rodata " + dname + ", align " + str( psize ) + ", section """ + sec + """" )
				pirEmitCtorLine( "    .ptr " + qname )
				pirEmitCtorLine( ".enddata" )
			next
		else
			'' Non-ELF (Darwin/Mach-O, COFF/Windows): register via .init_array helper calling atexit()
			'' in reverse of descending order so LIFO atexit runs destructors in exact priority order!
			dim as string atexit_body = "(ptr) : i32, cc ""c"", signext"
			pirEnsureExternFunc( "atexit", ".proc extern @atexit " + atexit_body, atexit_body )
			dim as string reg_fn = "@" + pir_opt.mod_prefix + "__fb_register_dtors"
			dim as string ptxt = ".proc " + reg_fn + " () : void, cc ""c""" + !"\n"
			ptxt += "entry:" + !"\n"
			dim as integer ridx = 0
			for i as integer = pctx.dtor_count - 1 to 0 step -1
				dim as string qname = pirQuoteSym( *symbGetMangledName( pctx.dtors(i).proc ) )
				dim as string reg = "%d" + str( ridx )
				ridx += 1
				ptxt += "    " + reg + " = addr " + qname + !"\n"
				ptxt += "    call @atexit (" + reg + ")" + !"\n"
			next
			ptxt += "    ret" + !"\n"
			ptxt += ".endproc" + !"\n\n"
			pirEmitProcText( ptxt )

			dim as string init_sym = "@" + pir_opt.mod_prefix + "__fb_dtor_init"
			pirEmitCtorLine( ".rodata " + init_sym + ", align " + str( psize ) + ", section "".init_array""" )
			pirEmitCtorLine( "    .ptr " + reg_fn )
			pirEmitCtorLine( ".enddata" )
		end if
	end if
end sub

private sub hEmitZeroGlobalVar _
	( _
		byref qname as string, _
		byval sym as FBSYMBOL ptr, _
		byval is_extern as integer, _
		byval is_public as integer, _
		byval is_common as integer _
	)

	dim as string key = "glob:" + qname
	if( pirHasDeclKey( key ) ) then
		exit sub
	end if
	pirMarkDeclKey( key )

	if( is_extern ) then
		pirEmitExternLine( ".data extern " + qname )
		exit sub
	end if

	dim as longint sz = symbGetRealSize( sym )
	if( sz <= 0 ) then sz = 1
	dim as integer al = pirSymAlign( sym )
	dim as string ln = ".data "
	if( is_common ) then
		ln += "weak "
	elseif( is_public ) then
		ln += "export "
	end if
	ln += qname + ", align " + str( al )
	pirEmitDataLine( ln )
	pirEmitDataLine( "    .zero " + str( sz ) )
	pirEmitDataLine( ".enddata" )
end sub

private sub hMaybeEmitGlobalVar( byval sym as FBSYMBOL ptr )
	assert( symbIsLocal( sym ) = FALSE )

	if( symbGetIsLiteral( sym ) or _
	    (symbIsExtern( sym ) and (not symbGetIsAccessed( sym ))) or _
	    symbGetIsDynamic( sym ) ) then
		exit sub
	end if

	'' Pure extern (declared EXTERN and not allocated as PUBLIC/COMMON here)
	dim as integer attrib = symbGetAttrib( sym )
	dim as integer is_pub = ((attrib and FB_SYMBATTRIB_PUBLIC) <> 0)
	dim as integer is_com = ((attrib and FB_SYMBATTRIB_COMMON) <> 0)
	dim as integer is_ext = ((attrib and FB_SYMBATTRIB_EXTERN) <> 0)

	if( is_ext and (not is_pub) and (not is_com) ) then
		dim as string qname = pirQuoteSym( *symbGetMangledName( sym ) )
		hEmitZeroGlobalVar( qname, sym, TRUE, FALSE, FALSE )
		exit sub
	end if

	if( symbGetTypeIniTree( sym ) <> NULL ) then
		if( (not is_pub) and (not is_com) and (not symbGetIsAccessed( sym )) ) then
			exit sub
		end if
		irhlFlushStaticInitializer( sym )
	else
		dim as string qname = pirQuoteSym( *symbGetMangledName( sym ) )
		hEmitZeroGlobalVar( qname, sym, FALSE, is_pub, is_com )
	end if
end sub

private sub hMaybeEmitGlobalVarExceptDataStmt( byval sym as FBSYMBOL ptr )
	if( symbIsDataDesc( sym ) ) then
		exit sub
	end if
	hMaybeEmitGlobalVar( sym )
end sub

private sub _emitEnd( )
	'' Emit extern procedure declarations for all referenced undefined procedures
	symbForEachGlobal( FB_SYMBCLASS_PROC, @hMaybeEmitProcExtern )

	'' Emit global variables and DATA descriptors (PIR allows forward symbol refs, so 1 pass suffices!)
	symbForEachGlobal( FB_SYMBCLASS_VAR, @hMaybeEmitGlobalVarExceptDataStmt )
	irForEachDataStmt( @hMaybeEmitGlobalVar )

	'' Collect and emit global constructors and destructors in priority order
	symbForEachGlobal( FB_SYMBCLASS_PROC, @hCollectGlobalCtorDtor )
	hEmitAllGlobalCtorsDtors( )

	dim as string final_pir = pirGetFullOutput( pir_opt.target_triple )
	if( put( #env.outf.num, , final_pir ) <> 0 ) then
	end if
	if( close( #env.outf.num ) <> 0 ) then
	end if
	env.outf.num = 0
end sub

private function _getOptionValue( byval opt as IR_OPTIONVALUE ) as integer
	select case opt
	case IR_OPTIONVALUE_MAXMEMBLOCKLEN
		return 0
	case else
		errReportEx( FB_ERRMSG_INTERNAL, __FUNCTION__ )
		return 0
	end select
end function

private function _supportsOp( byval op as integer, byval dtype as integer ) as integer
	select case as const op
	case AST_OP_SGN, AST_OP_FIX, AST_OP_FRAC, AST_OP_RSQRT, AST_OP_RCP
		return FALSE
	case else
		return TRUE
	end select
end function

private sub _procBegin( byval proc as FBSYMBOL ptr )
	proc->proc.ext->dbg.iniline = lexLineNum( )
end sub

private sub _procEnd( byval proc as FBSYMBOL ptr )
	proc->proc.ext->dbg.endline = lexLineNum( )
end sub

private sub _scopeBegin( byval s as FBSYMBOL ptr )
end sub

private sub _scopeEnd( byval s as FBSYMBOL ptr )
end sub

private sub hEmitLocalStaticVar( byval sym as FBSYMBOL ptr )
	if( symbGetIsDynamic( sym ) ) then
		exit sub
	end if
	dim as integer already_emitted = FALSE
	dim as string gname = hGetLocalStaticGlobalName( sym, already_emitted )
	if( already_emitted ) then
		exit sub
	end if
	hMarkLocalStaticEmitted( sym )

	if( symbGetTypeIniTree( sym ) <> NULL ) then
		irhlFlushStaticInitializer( sym )
	else
		hEmitZeroGlobalVar( gname, sym, FALSE, FALSE, FALSE )
	end if
end sub

private sub _procAllocStaticVars( byval sym as FBSYMBOL ptr )
	while( sym <> NULL )
		select case symbGetClass( sym )
		case FB_SYMBCLASS_SCOPE
			_procAllocStaticVars( symbGetScopeSymbTbHead( sym ) )
		case FB_SYMBCLASS_VAR
			if( hIsStaticWithDtor( sym ) ) then
				hEmitLocalStaticVar( sym )
				dim as FBSYMBOL ptr desc = symbGetArrayDescriptor( sym )
				if( desc <> NULL ) then
					hEmitLocalStaticVar( desc )
				end if
			end if
		end select
		sym = symbGetNext( sym )
	wend
end sub

private sub _setVregDataType _
	( _
		byval vreg as IRVREG ptr, _
		byval dtype as integer, _
		byval subtype as FBSYMBOL ptr _
	)
	if( vreg <> NULL ) then
		vreg->dtype = dtype
		vreg->subtype = subtype
	end if
end sub

private sub _emitProcBegin _
	( _
		byval proc as FBSYMBOL ptr, _
		byval initlabel as FBSYMBOL ptr _
	)

	irhlEmitProcBegin( )

	'' Record as defined
	dim as integer didx = pctx.def_proc_count
	pctx.def_proc_count += 1
	redim preserve pctx.def_procs(0 to pctx.def_proc_count - 1)
	pctx.def_procs(didx) = proc

	pctx.in_proc = TRUE
	pctx.cur_proc = proc
	pctx.cur_ret_agg = pirProcReturnsAggregate( proc )
	if( pctx.cur_ret_agg ) then
		pctx.cur_ret_agg_ty = pirProcRetAggType( proc )
		pctx.cur_ret_agg_sz = pirTypeByteSize( symbGetProcRealType( proc ), symbGetProcRealSubtype( proc ) )
		pctx.cur_ret_ty = "void"
	else
		pctx.cur_ret_agg_ty = ""
		pctx.cur_ret_agg_sz = 0
		pctx.cur_ret_ty = pirProcRetScalarType( proc )
	end if

	pctx.cur_is_naked = symbIsNaked( proc )
	pctx.cur_naked_asm = ""

	pctx.proc_entry = ""
	pctx.proc_body = ""
	pctx.block_term = FALSE
	pctx.ssa_id = 0
	pctx.blk_id = 0
	pctx.loc_id = 0
	pctx.local_count = 0
	erase pctx.locals
	pctx.reg_cap = 0
	erase pctx.regs
	pctx.addr_label_count = 0
	erase pctx.addr_labels
	pctx.used_jumpptr = FALSE

	if( pir_opt.emit_debug ) then
		dim as zstring ptr incf = symbGetProcIncFile( proc )
		if( incf <> NULL andalso len( *incf ) > 0 ) then
			pctx.cur_file_id = pirInternFile( *incf )
		end if
	end if

	'' Build .proc header and spill incoming parameters into entry-block allocas
	dim as string mname = *symbGetMangledName( proc )
	pirSetSymSig( mname, pirFormatProcSigBody( proc ), TRUE )
	dim as string qname = pirQuoteSym( mname )
	dim as string hdr = ".proc "
	if( symbIsPrivate( proc ) = FALSE ) then
		hdr += "export "
	end if
	hdr += qname + " ("

	dim as integer pcnt = 0

	'' 1. Aggregate return buffer parameter (%__retbuf: retbuf(@T))
	if( pctx.cur_ret_agg ) then
		hdr += "%__retbuf: retbuf(" + pctx.cur_ret_agg_ty + ")"
		pcnt += 1
	end if

	'' 2. Non-trivial UDT hidden result pointer parameter (lowered by FB frontend)
	if( symbProcReturnsOnStack( proc ) ) then
		if( pcnt > 0 ) then hdr += ", "
		dim as FBSYMBOL ptr hidden = proc->proc.ext->res
		dim as string hp = "%__hres"
		hdr += hp + ": ptr"
		pcnt += 1
		if( hidden <> NULL ) then
			dim as integer hidx = hAllocLocalSlot( hidden, TRUE )
			hEmitEntry( "store.ptr " + hp + ", " + pctx.locals(hidx).ssa_ptr + ", align " + str( pirPtrSize( ) ) )
		end if
	end if

	'' 3. Declared parameters (reverse traversal matching ir-hlc.bas!)
	dim as FBSYMBOL ptr param = symbGetProcLastParam( proc )
	dim as integer pid = 0
	while( param <> NULL )
		if( pcnt > 0 ) then hdr += ", "
		if( symbGetParamMode( param ) = FB_PARAMMODE_VARARG ) then
			hdr += "..."
		else
			dim as string pname = "%p_" + str( pid )
			pid += 1
			dim as integer dtype = any
			dim as FBSYMBOL ptr subtype = any
			symbGetRealParamDtype( param, dtype, subtype )
			dim as FBSYMBOL ptr pvar = symbGetParamVar( param )

			if( pirIsVaListType( dtype, subtype ) ) then
				hdr += pname + ": byval(va_list)"
				if( pvar <> NULL ) then
					dim as integer lidx = hAllocLocalSlot( pvar )
					hEmitEntry( "va_copy " + pctx.locals(lidx).ssa_ptr + ", " + pname )
				end if
			elseif( pirIsAggregateType( dtype, subtype ) ) then
				dim as string aty = pirAggregateTypeName( dtype, subtype )
				hdr += pname + ": byval(" + aty + ")"
				if( pvar <> NULL ) then
					dim as integer lidx = hAllocLocalSlot( pvar )
					dim as longint asz = pirTypeByteSize( dtype, subtype )
					if( asz > 0 ) then
						hEmitEntry( "memcpy " + pctx.locals(lidx).ssa_ptr + ", " + pname + ", " + str( asz ) + ", align 1" )
					end if
				end if
			else
				dim as string pty = pirScalarType( dtype )
				hdr += pname + ": " + pty + pirExtAttr( dtype )
				if( pvar <> NULL ) then
					dim as integer lidx = hAllocLocalSlot( pvar, (pty = "ptr") )
					dim as integer al = pctx.locals(lidx).slot_align
					dim as integer ta = pirTypeAlign( dtype, subtype )
					if( ta < al ) then al = ta
					if( al < 1 ) then al = 1
					hEmitEntry( "store." + pty + " " + pname + ", " + pctx.locals(lidx).ssa_ptr + ", align " + str( al ) )
				end if
			end if
		end if
		pcnt += 1
		param = symbGetProcPrevParam( proc, param )
	wend

	hdr += ") : " + pctx.cur_ret_ty + ", cc ""c"""
	if( pctx.cur_ret_agg = FALSE ) then
		dim as string rext = pirExtAttr( symbGetProcRealType( proc ) )
		if( len( rext ) > 0 ) then
			hdr += "," + rext
		end if
	end if
	if( pctx.cur_is_naked ) then
		hdr += ", naked"
	end if
	pctx.proc_header = hdr
end sub

private sub _emitProcEnd _
	( _
		byval proc as FBSYMBOL ptr, _
		byval initlabel as FBSYMBOL ptr, _
		byval exitlabel as FBSYMBOL ptr _
	)

	if( pctx.cur_is_naked ) then
		dim as string out_s = pctx.proc_header + !"\n"
		out_s += "    .asm """ + pirEscapeString( pctx.cur_naked_asm, TRUE ) + """" + !"\n"
		out_s += ".endproc" + !"\n\n"
		pirEmitProcText( out_s )
		pctx.in_proc = FALSE
		irhlEmitProcEnd( )
		exit sub
	end if

	'' Ensure final block is terminated
	if( pctx.block_term = FALSE ) then
		if( pctx.cur_ret_ty = "void" ) then
			hEmitTerm( "ret" )
		elseif( pctx.cur_ret_ty = "ptr" ) then
			hEmitTerm( "ret null" )
		elseif( pctx.cur_ret_ty = "f32" ) then
			hEmitTerm( "ret f32:0x00000000" )
		elseif( pctx.cur_ret_ty = "f64" ) then
			hEmitTerm( "ret f64:0x0000000000000000" )
		else
			hEmitTerm( "ret 0" )
		end if
	end if

	'' If any _emitJumpPtr was emitted in this proc, append the label-token switch dispatcher
	if( pctx.used_jumpptr ) then
		dim as string ipt = pirIntPtrType( )
		pctx.proc_body += "__fb_jumpptr_dispatch (%__jp_id: " + ipt + "):" + !"\n"
		if( pctx.addr_label_count > 0 ) then
			pctx.proc_body += "    switch." + ipt + " %__jp_id, __fb_jumpptr_trap" + !"\n"
			for i as integer = 0 to pctx.addr_label_count - 1
				dim as string lbl_name = pirSanitizeLabel( symbGetMangledName( pctx.addr_labels(i) ) )
				pctx.proc_body += "        .case " + str( i + 1 ) + ", " + lbl_name + !"\n"
			next
			pctx.proc_body += "    .endswitch" + !"\n"
			pctx.proc_body += "__fb_jumpptr_trap:" + !"\n"
			pctx.proc_body += "    trap" + !"\n"
		else
			pctx.proc_body += "    trap" + !"\n"
		end if
	end if

	'' Assemble full procedure
	dim as string full_p = pctx.proc_header + !"\n"
	full_p += "entry:" + !"\n"
	full_p += pctx.proc_entry
	full_p += pctx.proc_body
	full_p += ".endproc" + !"\n\n"
	pirEmitProcText( full_p )

	pctx.in_proc = FALSE
	pctx.cur_proc = NULL
	irhlEmitProcEnd( )
end sub

private sub _emitLabel( byval label as FBSYMBOL ptr )
	if( pctx.in_proc = FALSE or pctx.cur_is_naked ) then
		exit sub
	end if
	dim as string lname = pirSanitizeLabel( symbGetMangledName( label ) )
	if( pctx.block_term = FALSE ) then
		pctx.proc_body += "    jmp " + lname + !"\n"
	end if
	pctx.proc_body += lname + ":" + !"\n"
	pctx.block_term = FALSE
end sub

private sub _emitDECL( byval sym as FBSYMBOL ptr )
	assert( symbIsLocal( sym ) )

	if( hIsStaticWithDtor( sym ) ) then
		exit sub
	end if
	dim as FBSYMBOL ptr arr = sym->var_.desc.array
	if( arr <> NULL ) then
		if( hIsStaticWithDtor( arr ) ) then
			exit sub
		end if
	end if
	if( symbGetIsDynamic( sym ) ) then
		exit sub
	end if

	if( symbIsStatic( sym ) ) then
		hEmitLocalStaticVar( sym )
		'' Also ensure it's registered in pctx.locals
		hAllocLocalSlot( sym )
	else
		hAllocLocalSlot( sym )
	end if
end sub

private sub _emitStore( byval v1 as IRVREG ptr, byval v2 as IRVREG ptr )
	dim as string sty = ""
	dim as integer sagg = FALSE
	dim as string sv = hEvalVreg( v2, sty, sagg )
	hStoreVal( v1, sv, sty, sagg, typeIsSigned( v2->dtype ) )
end sub

private sub _emitSpillRegs( )
end sub

private sub _emitLoad( byval v1 as IRVREG ptr )
	'' Force evaluation if v1 has side effects (already evaluated when produced)
end sub

private sub _emitLoadRes( byval v1 as IRVREG ptr, byval vr as IRVREG ptr )
	dim as string sty = ""
	dim as integer sagg = FALSE
	dim as string sv = hEvalVreg( v1, sty, sagg )

	if( pctx.cur_ret_agg ) then
		if( pctx.cur_ret_agg_sz > 0 ) then
			if( sagg ) then
				hEmitInst( "memcpy %__retbuf, " + sv + ", " + str( pctx.cur_ret_agg_sz ) + ", align 1" )
			else
				hEmitInst( "store." + sty + " " + sv + ", %__retbuf, align 1" )
			end if
		end if
		hEmitTerm( "ret" )
	elseif( pctx.cur_ret_ty = "void" ) then
		hEmitTerm( "ret" )
	else
		dim as string cv
		if( sagg ) then
			cv = hNextSsa( )
			hEmitInst( cv + " = load." + pctx.cur_ret_ty + " " + sv + ", align 1" )
		else
			cv = hCoerceScalar( sv, sty, pctx.cur_ret_ty, typeIsSigned( v1->dtype ) )
		end if
		hEmitTerm( "ret " + cv )
	end if
end sub

private sub _emitAddr _
	( _
		byval op as integer, _
		byval v1 as IRVREG ptr, _
		byval vr as IRVREG ptr _
	)
	select case op
	case AST_OP_ADDROF
		dim as string p
		dim as integer is_vl = FALSE
		if( v1->typ = IR_VREGTYPE_VAR and v1->sym <> NULL andalso symbIsLabel( v1->sym ) ) then
			p = hAddrOfSym( v1->sym )
		else
			if( v1->sym <> NULL andalso pirIsVaListType( symbGetFullType( v1->sym ), symbGetSubtype( v1->sym ) ) ) then
				is_vl = TRUE
			end if
			p = hAddrOfVreg( v1 )
		end if
		hStoreVal( vr, p, "ptr", FALSE, FALSE )
		if( is_vl and vr->typ = IR_VREGTYPE_REG ) then
			pctx.regs(vr->reg).is_valist_ptr = TRUE
		end if

	case AST_OP_DEREF
		dim as string sty = ""
		dim as integer sagg = FALSE
		dim as string sv = hEvalVreg( v1, sty, sagg )
		hStoreVal( vr, sv, sty, sagg, typeIsSigned( v1->dtype ) )
	end select
end sub

'' Emit comparison returning i8 (0 or 1)
private function hEmitCompare _
	( _
		byval op as integer, _
		byval v1 as IRVREG ptr, _
		byval v2 as IRVREG ptr _
	) as string

	dim as string t1 = "", t2 = ""
	dim as integer a1 = FALSE, a2 = FALSE
	dim as string s1 = hEvalVreg( v1, t1, a1 )
	dim as string s2 = hEvalVreg( v2, t2, a2 )

	dim as string cmp_ty
	dim as integer is_fp = FALSE
	dim as integer is_ptr = FALSE
	dim as integer is_signed = TRUE

	if( t1 = "f64" or t2 = "f64" ) then
		cmp_ty = "f64"
		is_fp = TRUE
	elseif( t1 = "f32" or t2 = "f32" ) then
		cmp_ty = "f32"
		is_fp = TRUE
	elseif( t1 = "ptr" and t2 = "ptr" ) then
		cmp_ty = "ptr"
		is_ptr = TRUE
		is_signed = FALSE
	elseif( t1 = "ptr" or t2 = "ptr" ) then
		cmp_ty = "ptr"
		is_ptr = TRUE
		is_signed = FALSE
	else
		'' Pick wider integer type matching both operands
		dim as integer b1 = hIntBitsOfPirTy( t1 )
		dim as integer b2 = hIntBitsOfPirTy( t2 )
		if( b1 >= b2 ) then
			cmp_ty = t1
		else
			cmp_ty = t2
		end if
		is_signed = (typeIsSigned( v1->dtype ) and typeIsSigned( v2->dtype ))
	end if

	s1 = hCoerceScalar( s1, t1, cmp_ty, typeIsSigned( v1->dtype ) )
	s2 = hCoerceScalar( s2, t2, cmp_ty, typeIsSigned( v2->dtype ) )

	dim as string opc
	if( is_fp ) then
		select case as const op
		case AST_OP_EQ : opc = "fcmp_oeq." + cmp_ty
		case AST_OP_NE : opc = "fcmp_une." + cmp_ty
		case AST_OP_LT : opc = "fcmp_olt." + cmp_ty
		case AST_OP_LE : opc = "fcmp_ole." + cmp_ty
		case AST_OP_GT : opc = "fcmp_ogt." + cmp_ty
		case AST_OP_GE : opc = "fcmp_oge." + cmp_ty
		case else      : opc = "fcmp_oeq." + cmp_ty
		end select
	elseif( is_ptr ) then
		select case as const op
		case AST_OP_EQ : opc = "cmp_eq.ptr"
		case AST_OP_NE : opc = "cmp_ne.ptr"
		case AST_OP_LT : opc = "cmp_lt_u.ptr"
		case AST_OP_LE : opc = "cmp_le_u.ptr"
		case AST_OP_GT : opc = "cmp_gt_u.ptr"
		case AST_OP_GE : opc = "cmp_ge_u.ptr"
		case else      : opc = "cmp_eq.ptr"
		end select
	else
		dim as string sfx = iif( is_signed, "_s", "_u" )
		select case as const op
		case AST_OP_EQ : opc = "cmp_eq." + cmp_ty
		case AST_OP_NE : opc = "cmp_ne." + cmp_ty
		case AST_OP_LT : opc = "cmp_lt" + sfx + "." + cmp_ty
		case AST_OP_LE : opc = "cmp_le" + sfx + "." + cmp_ty
		case AST_OP_GT : opc = "cmp_gt" + sfx + "." + cmp_ty
		case AST_OP_GE : opc = "cmp_ge" + sfx + "." + cmp_ty
		case else      : opc = "cmp_eq." + cmp_ty
		end select
	end if

	dim as string r = hNextSsa( )
	hEmitInst( r + " = " + opc + " " + s1 + ", " + s2 )
	return r
end function

private sub _emitBop _
	( _
		byval op as integer, _
		byval v1 as IRVREG ptr, _
		byval v2 as IRVREG ptr, _
		byval vr as IRVREG ptr, _
		byval label as FBSYMBOL ptr _
	)

	'' Conditional branch: if (v1 <op> v2) goto label
	if( label <> NULL ) then
		dim as string cond = hEmitCompare( op, v1, v2 )
		dim as string target_lbl = pirSanitizeLabel( symbGetMangledName( label ) )
		dim as string ft_lbl = hNextBlk( "ft" )
		hEmitTerm( "br " + cond + ", " + target_lbl + ", " + ft_lbl )
		pctx.proc_body += ft_lbl + ":" + !"\n"
		pctx.block_term = FALSE
		exit sub
	end if

	if( vr = NULL ) then
		vr = v1
	end if

	'' Relational comparison producing value (0/1 for BOOLEAN, 0/-1 for integer)
	select case as const op
	case AST_OP_EQ, AST_OP_NE, AST_OP_GT, AST_OP_LT, AST_OP_GE, AST_OP_LE
		dim as string c = hEmitCompare( op, v1, v2 )
		if( typeGetDtOnly( vr->dtype ) = FB_DATATYPE_BOOLEAN ) then
			hStoreVal( vr, c, "i8", FALSE, FALSE )
		else
			dim as string negc = hNextSsa( )
			hEmitInst( negc + " = neg.i8 " + c )
			hStoreVal( vr, negc, "i8", FALSE, TRUE )
		end if
		exit sub
	end select

	dim as string t1 = "", t2 = ""
	dim as integer a1 = FALSE, a2 = FALSE
	dim as string s1 = hEvalVreg( v1, t1, a1 )
	dim as string s2 = hEvalVreg( v2, t2, a2 )
	dim as string dst_ty = pirScalarType( vr->dtype )

	'' Pointer arithmetic (ADD/SUB with pointer operand)
	if( (op = AST_OP_ADD or op = AST_OP_SUB) and (t1 = "ptr" or t2 = "ptr") ) then
		dim as string ipt = pirIntPtrType( )
		if( op = AST_OP_SUB and t1 = "ptr" and t2 = "ptr" ) then
			dim as string i1 = hCoerceScalar( s1, "ptr", ipt, FALSE )
			dim as string i2 = hCoerceScalar( s2, "ptr", ipt, FALSE )
			dim as string r = hNextSsa( )
			hEmitInst( r + " = sub." + ipt + " " + i1 + ", " + i2 )
			hStoreVal( vr, r, ipt, FALSE, TRUE )
			exit sub
		elseif( t1 = "ptr" ) then
			dim as string off = hCoerceScalar( s2, t2, ipt, typeIsSigned( v2->dtype ) )
			if( op = AST_OP_SUB ) then
				dim as string noff = hNextSsa( )
				hEmitInst( noff + " = neg." + ipt + " " + off )
				off = noff
			end if
			dim as string r = hNextSsa( )
			hEmitInst( r + " = ptr_add." + ipt + " " + s1 + ", " + off )
			hStoreVal( vr, r, "ptr", FALSE, FALSE )
			exit sub
		else
			'' int + ptr
			dim as string off = hCoerceScalar( s1, t1, ipt, typeIsSigned( v1->dtype ) )
			dim as string r = hNextSsa( )
			hEmitInst( r + " = ptr_add." + ipt + " " + s2 + ", " + off )
			hStoreVal( vr, r, "ptr", FALSE, FALSE )
			exit sub
		end if
	end if

	'' Floating-point ATAN2
	if( op = AST_OP_ATAN2 ) then
		dim as string fty = iif( dst_ty = "f32", "f32", "f64" )
		s1 = hCoerceScalar( s1, t1, fty, typeIsSigned( v1->dtype ) )
		s2 = hCoerceScalar( s2, t2, fty, typeIsSigned( v2->dtype ) )
		dim as string fn = iif( fty = "f32", "atan2f", "atan2" )
		dim as string r = hCallLibm2( fn, fty, s1, s2 )
		hStoreVal( vr, r, fty, FALSE, TRUE )
		exit sub
	end if

	'' Floating-point division ('/' is always FP divide)
	if( op = AST_OP_DIV ) then
		dim as string fty = iif( dst_ty = "f32" and t1 = "f32" and t2 = "f32", "f32", "f64" )
		s1 = hCoerceScalar( s1, t1, fty, typeIsSigned( v1->dtype ) )
		s2 = hCoerceScalar( s2, t2, fty, typeIsSigned( v2->dtype ) )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = fdiv." + fty + " " + s1 + ", " + s2 )
		hStoreVal( vr, r, fty, FALSE, TRUE )
		exit sub
	end if

	'' Determine common computation type
	dim as string op_ty
	if( hIsFloatPirTy( dst_ty ) or hIsFloatPirTy( t1 ) or hIsFloatPirTy( t2 ) ) then
		if( dst_ty = "f64" or t1 = "f64" or t2 = "f64" ) then
			op_ty = "f64"
		else
			op_ty = "f32"
		end if
	else
		op_ty = iif( hIsIntPirTy( dst_ty ), dst_ty, pirIntPtrType( ) )
		dim as integer b1 = hIntBitsOfPirTy( t1 )
		dim as integer b2 = hIntBitsOfPirTy( t2 )
		dim as integer bd = hIntBitsOfPirTy( op_ty )
		if( op = AST_OP_SHL or op = AST_OP_SHR ) then
			if( b1 > bd ) then op_ty = t1
		else
			if( b1 > bd ) then op_ty = t1 : bd = b1
			if( b2 > bd ) then op_ty = t2
		end if
	end if

	dim as integer op_signed = (typeIsSigned( v1->dtype ) and typeIsSigned( v2->dtype ))
	if( op = AST_OP_SHL or op = AST_OP_SHR ) then
		op_signed = typeIsSigned( v1->dtype )
	end if

	s1 = hCoerceScalar( s1, t1, op_ty, typeIsSigned( v1->dtype ) )
	s2 = hCoerceScalar( s2, t2, op_ty, typeIsSigned( v2->dtype ) )

	dim as string r = hNextSsa( )
	if( hIsFloatPirTy( op_ty ) ) then
		select case as const op
		case AST_OP_ADD : hEmitInst( r + " = fadd." + op_ty + " " + s1 + ", " + s2 )
		case AST_OP_SUB : hEmitInst( r + " = fsub." + op_ty + " " + s1 + ", " + s2 )
		case AST_OP_MUL : hEmitInst( r + " = fmul." + op_ty + " " + s1 + ", " + s2 )
		case else       : hEmitInst( r + " = fadd." + op_ty + " " + s1 + ", " + s2 )
		end select
		hStoreVal( vr, r, op_ty, FALSE, TRUE )
		exit sub
	end if

	select case as const op
	case AST_OP_ADD
		hEmitInst( r + " = add." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_SUB
		hEmitInst( r + " = sub." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_MUL
		hEmitInst( r + " = mul." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_INTDIV
		if( op_signed ) then
			hEmitInst( r + " = div_s." + op_ty + " " + s1 + ", " + s2 )
		else
			hEmitInst( r + " = div_u." + op_ty + " " + s1 + ", " + s2 )
		end if
	case AST_OP_MOD
		if( op_signed ) then
			hEmitInst( r + " = rem_s." + op_ty + " " + s1 + ", " + s2 )
		else
			hEmitInst( r + " = rem_u." + op_ty + " " + s1 + ", " + s2 )
		end if
	case AST_OP_AND
		hEmitInst( r + " = and." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_OR
		hEmitInst( r + " = or." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_XOR
		hEmitInst( r + " = xor." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_SHL
		'' PIR shl masks shift count modulo bit-width by default (matches FB)
		hEmitInst( r + " = shl." + op_ty + " " + s1 + ", " + s2 )
	case AST_OP_SHR
		if( op_signed ) then
			hEmitInst( r + " = sar." + op_ty + " " + s1 + ", " + s2 )
		else
			hEmitInst( r + " = shr." + op_ty + " " + s1 + ", " + s2 )
		end if
	case AST_OP_EQV
		dim as string xv = hNextSsa( )
		hEmitInst( xv + " = xor." + op_ty + " " + s1 + ", " + s2 )
		if( typeGetDtOnly( vr->dtype ) = FB_DATATYPE_BOOLEAN ) then
			hEmitInst( r + " = xor." + op_ty + " " + xv + ", 1" )
		else
			hEmitInst( r + " = not." + op_ty + " " + xv )
		end if
	case AST_OP_IMP
		dim as string nv = hNextSsa( )
		if( typeGetDtOnly( vr->dtype ) = FB_DATATYPE_BOOLEAN ) then
			hEmitInst( nv + " = xor." + op_ty + " " + s1 + ", 1" )
		else
			hEmitInst( nv + " = not." + op_ty + " " + s1 )
		end if
		hEmitInst( r + " = or." + op_ty + " " + nv + ", " + s2 )
	case else
		hEmitInst( r + " = add." + op_ty + " " + s1 + ", " + s2 )
	end select

	hStoreVal( vr, r, op_ty, FALSE, op_signed )
end sub

private sub _emitUop _
	( _
		byval op as integer, _
		byval v1 as IRVREG ptr, _
		byval vr as IRVREG ptr _
	)
	if( vr = NULL ) then
		vr = v1
	end if

	dim as string t1 = ""
	dim as integer a1 = FALSE
	dim as string s1 = hEvalVreg( v1, t1, a1 )
	dim as string dst_ty = pirScalarType( vr->dtype )

	select case as const op
	case AST_OP_NEG
		dim as string r = hNextSsa( )
		if( hIsFloatPirTy( t1 ) ) then
			hEmitInst( r + " = fneg." + t1 + " " + s1 )
			hStoreVal( vr, r, t1, FALSE, TRUE )
		else
			hEmitInst( r + " = neg." + t1 + " " + s1 )
			hStoreVal( vr, r, t1, FALSE, typeIsSigned( v1->dtype ) )
		end if

	case AST_OP_NOT
		dim as string r = hNextSsa( )
		if( typeGetDtOnly( vr->dtype ) = FB_DATATYPE_BOOLEAN ) then
			hEmitInst( r + " = cmp_eq." + t1 + " " + s1 + ", 0" )
			hStoreVal( vr, r, "i8", FALSE, FALSE )
		else
			hEmitInst( r + " = not." + t1 + " " + s1 )
			hStoreVal( vr, r, t1, FALSE, typeIsSigned( v1->dtype ) )
		end if

	case AST_OP_ABS
		dim as string r = hNextSsa( )
		if( hIsFloatPirTy( t1 ) ) then
			hEmitInst( r + " = fabs." + t1 + " " + s1 )
			hStoreVal( vr, r, t1, FALSE, TRUE )
		else
			hEmitInst( r + " = abs." + t1 + " " + s1 )
			hStoreVal( vr, r, t1, FALSE, TRUE )
		end if

	case AST_OP_SQRT
		dim as string fty = iif( t1 = "f32", "f32", "f64" )
		s1 = hCoerceScalar( s1, t1, fty, TRUE )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = fsqrt." + fty + " " + s1 )
		hStoreVal( vr, r, fty, FALSE, TRUE )

	case AST_OP_FLOOR
		dim as string fty = iif( t1 = "f32", "f32", "f64" )
		s1 = hCoerceScalar( s1, t1, fty, TRUE )
		dim as string r = hNextSsa( )
		hEmitInst( r + " = floor." + fty + " " + s1 )
		hStoreVal( vr, r, fty, FALSE, TRUE )

	case AST_OP_SIN, AST_OP_ASIN, AST_OP_COS, AST_OP_ACOS, _
	     AST_OP_TAN, AST_OP_ATAN, AST_OP_LOG, AST_OP_EXP
		dim as string fty = iif( t1 = "f32", "f32", "f64" )
		s1 = hCoerceScalar( s1, t1, fty, TRUE )
		dim as string fn
		select case as const op
		case AST_OP_SIN  : fn = iif( fty = "f32", "sinf",  "sin"  )
		case AST_OP_ASIN : fn = iif( fty = "f32", "asinf", "asin" )
		case AST_OP_COS  : fn = iif( fty = "f32", "cosf",  "cos"  )
		case AST_OP_ACOS : fn = iif( fty = "f32", "acosf", "acos" )
		case AST_OP_TAN  : fn = iif( fty = "f32", "tanf",  "tan"  )
		case AST_OP_ATAN : fn = iif( fty = "f32", "atanf", "atan" )
		case AST_OP_LOG  : fn = iif( fty = "f32", "logf",  "log"  )
		case AST_OP_EXP  : fn = iif( fty = "f32", "expf",  "exp"  )
		end select
		dim as string r = hCallLibm1( fn, fty, s1 )
		hStoreVal( vr, r, fty, FALSE, TRUE )

	case else
		hStoreVal( vr, s1, t1, a1, typeIsSigned( v1->dtype ) )
	end select
end sub

'' v1 = cast( <v1's dtype>, v2 )
private sub _emitConvert( byval v1 as IRVREG ptr, byval v2 as IRVREG ptr )
	dim as string s_ty = ""
	dim as integer s_agg = FALSE
	dim as string sv = hEvalVreg( v2, s_ty, s_agg )

	dim as integer dt1 = typeGetDtOnly( v1->dtype )
	dim as integer dt2 = typeGetDtOnly( v2->dtype )
	dim as integer p1 = typeGetPtrCnt( v1->dtype )
	dim as integer p2 = typeGetPtrCnt( v2->dtype )
	dim as string d_ty = pirScalarType( v1->dtype )

	'' bool -> int/float/ptr: FB boolean (0/1) converts to 0/-1 (not 0/+1)
	if( p2 = 0 and dt2 = FB_DATATYPE_BOOLEAN and (p1 > 0 or dt1 <> FB_DATATYPE_BOOLEAN) ) then
		dim as string negb = hNextSsa( )
		hEmitInst( negb + " = neg.i8 " + sv )
		if( hIsFloatPirTy( d_ty ) ) then
			dim as string f = hNextSsa( )
			hEmitInst( f + " = sitofp." + d_ty + " " + negb )
			hStoreVal( v1, f, d_ty, FALSE, TRUE )
		else
			hStoreVal( v1, negb, "i8", FALSE, TRUE )
		end if
		exit sub
	end if

	'' int/float/ptr -> bool: produces 0 or 1
	if( p1 = 0 and dt1 = FB_DATATYPE_BOOLEAN and (p2 > 0 or dt2 <> FB_DATATYPE_BOOLEAN) ) then
		dim as string b = hNextSsa( )
		if( hIsFloatPirTy( s_ty ) ) then
			dim as string z = iif( s_ty = "f32", "f32:0x00000000", "f64:0x0000000000000000" )
			hEmitInst( b + " = fcmp_une." + s_ty + " " + sv + ", " + z )
		elseif( s_ty = "ptr" ) then
			hEmitInst( b + " = cmp_ne.ptr " + sv + ", null" )
		else
			hEmitInst( b + " = cmp_ne." + s_ty + " " + sv + ", 0" )
		end if
		hStoreVal( v1, b, "i8", FALSE, FALSE )
		exit sub
	end if

	'' float -> int: FreeBASIC rounds to nearest-even (nearbyint/nearbyintf) before conversion!
	if( p1 = 0 and typeGetClass( v1->dtype ) = FB_DATACLASS_INTEGER and _
	    p2 = 0 and typeGetClass( v2->dtype ) = FB_DATACLASS_FPOINT ) then
		dim as string fty = iif( s_ty = "f32", "f32", "f64" )
		dim as string fn = iif( fty = "f32", "nearbyintf", "nearbyint" )
		dim as string rounded = hCallLibm1( fn, fty, sv )
		dim as string r = hNextSsa( )
		dim as integer dst_signed = typeIsSigned( v1->dtype )
		'' Match ir-hlc.bas: convert via i32/i64/u64 to avoid narrow saturation edge cases
		select case typeGetSizeType( v1->dtype )
		case is <= FB_SIZETYPE_INT32
			hEmitInst( r + " = fptosi.i32 " + rounded )
			hStoreVal( v1, r, "i32", FALSE, TRUE )
		case is <= FB_SIZETYPE_INT64
			hEmitInst( r + " = fptosi.i64 " + rounded )
			hStoreVal( v1, r, "i64", FALSE, TRUE )
		case else
			hEmitInst( r + " = fptoui.i64 " + rounded )
			hStoreVal( v1, r, "i64", FALSE, FALSE )
		end select
		exit sub
	end if

	'' int -> float
	if( p1 = 0 and typeGetClass( v1->dtype ) = FB_DATACLASS_FPOINT and _
	    p2 = 0 and typeGetClass( v2->dtype ) = FB_DATACLASS_INTEGER ) then
		dim as string r = hNextSsa( )
		dim as integer src_signed = typeIsSigned( v2->dtype )
		if( dt2 = FB_DATATYPE_CHAR ) then src_signed = FALSE
		if( src_signed ) then
			hEmitInst( r + " = sitofp." + d_ty + " " + sv )
		else
			hEmitInst( r + " = uitofp." + d_ty + " " + sv )
		end if
		hStoreVal( v1, r, d_ty, FALSE, TRUE )
		exit sub
	end if

	'' float -> float
	if( hIsFloatPirTy( s_ty ) and hIsFloatPirTy( d_ty ) ) then
		dim as string cv = hCoerceScalar( sv, s_ty, d_ty, TRUE )
		hStoreVal( v1, cv, d_ty, FALSE, TRUE )
		exit sub
	end if

	'' int <-> int, ptr <-> int, ptr <-> ptr
	dim as integer src_signed = typeIsSigned( v2->dtype )
	if( p2 = 0 and dt2 = FB_DATATYPE_CHAR ) then src_signed = FALSE
	dim as string cv = hCoerceScalar( sv, s_ty, d_ty, src_signed )
	hStoreVal( v1, cv, d_ty, FALSE, src_signed )
end sub

'' Common call emission for direct and indirect calls
private sub hDoPirCall _
	( _
		byval proc as FBSYMBOL ptr, _
		byval is_indirect as integer, _
		byval fn_ptr_vr as IRVREG ptr, _
		byval vr as IRVREG ptr, _
		byval level as integer _
	)

	'' Evaluate fn_ptr first if indirect
	dim as string fn_ptr_ssa = ""
	if( is_indirect ) then
		dim as string fpt = ""
		dim as integer fpa = FALSE
		fn_ptr_ssa = hEvalVreg( fn_ptr_vr, fpt, fpa )
		fn_ptr_ssa = hCoerceScalar( fn_ptr_ssa, fpt, "ptr", FALSE )
	end if

	dim as integer ret_agg = pirProcReturnsAggregate( proc )
	dim as string ret_agg_ty = ""
	dim as string ret_buf_ssa = ""
	if( ret_agg ) then
		ret_agg_ty = pirProcRetAggType( proc )
		dim as longint rsz = pirTypeByteSize( symbGetProcRealType( proc ), symbGetProcRealSubtype( proc ) )
		if( rsz <= 0 ) then rsz = 1
		dim as integer ral = pirTypeAlign( symbGetProcRealType( proc ), symbGetProcRealSubtype( proc ) )
		ret_buf_ssa = "%loc_" + str( pctx.loc_id )
		pctx.loc_id += 1
		hEmitEntry( ret_buf_ssa + " = alloca.ptr " + str( rsz ) + ", align " + str( ral ) )
	end if

	'' Collect arguments in reverse order (matching ir-hlc.bas!)
	dim as string args_str = ""
	dim as integer acnt = 0

	if( ret_agg ) then
		args_str += ret_buf_ssa
		acnt += 1
	end if

	dim as IRCALLARG ptr arg = listGetTail( @irhl.callargs )
	while( arg <> NULL andalso arg->level = level )
		dim as IRCALLARG ptr prev = listGetPrev( arg )
		if( acnt > 0 ) then args_str += ", "

		dim as integer is_vararg = FALSE
		dim as integer pdtype = FB_DATATYPE_INVALID
		dim as FBSYMBOL ptr psubtype = NULL
		if( arg->param <> NULL ) then
			if( arg->param->param.mode = FB_PARAMMODE_VARARG ) then
				is_vararg = TRUE
			else
				symbGetRealParamDtype( arg->param, pdtype, psubtype )
			end if
		end if

		dim as string av_ty = ""
		dim as integer av_agg = FALSE
		dim as string av = hEvalVreg( arg->vr, av_ty, av_agg )

		if( is_vararg ) then
			'' Variadic call arguments carry explicit PIR type annotations (+ signext/zeroext on i8/i16 only)
			if( pirIsAggregateType( arg->vr->dtype, arg->vr->subtype ) ) then
				dim as string aty = pirAggregateTypeName( arg->vr->dtype, arg->vr->subtype )
				args_str += av + ": byval(" + aty + ")"
			elseif( av_ty = "f32" ) then
				'' C default argument promotion: float -> double in varargs
				dim as string dv = hCoerceScalar( av, "f32", "f64", TRUE )
				args_str += dv + ": f64"
			else
				args_str += av + ": " + av_ty + pirExtAttr( arg->vr->dtype, TRUE )
			end if
		elseif( arg->param <> NULL ) then
			if( pirIsVaListType( pdtype, psubtype ) ) then
				args_str += av
			elseif( pirIsAggregateType( pdtype, psubtype ) ) then
				args_str += av
			else
				dim as string want_ty = pirScalarType( pdtype )
				dim as string cv = hCoerceScalar( av, av_ty, want_ty, typeIsSigned( arg->vr->dtype ) )
				args_str += cv
			end if
		else
			'' Hidden struct result pointer (arg->param = NULL)
			dim as string cv = hCoerceScalar( av, av_ty, "ptr", FALSE )
			args_str += cv
		end if

		acnt += 1
		listDelNode( @irhl.callargs, arg )
		arg = prev
	wend

	'' Emit the call instruction
	dim as string ret_ty = pirProcRetScalarType( proc )
	dim as string call_rhs
	if( is_indirect ) then
		dim as string sig_name = pirEnsureProcSig( proc )
		call_rhs = "call_indirect " + sig_name + ", " + fn_ptr_ssa + "(" + args_str + ")"
	else
		dim as string mname = *symbGetMangledName( proc )
		dim as string qname = pirQuoteSym( mname )
		dim as string call_body = pirFormatProcSigBody( proc )
		dim as string existing = pirGetSymSig( mname )
		if( len( existing ) = 0 ) then
			pirSetSymSig( mname, call_body, FALSE )
			call_rhs = "call " + qname + " (" + args_str + ")"
		elseif( existing <> call_body ) then
			dim as string sig_name = pirEnsureProcSig( proc )
			call_rhs = "call " + qname + " : " + sig_name + " (" + args_str + ")"
		else
			call_rhs = "call " + qname + " (" + args_str + ")"
		end if
	end if

	if( ret_agg ) then
		hEmitInst( call_rhs )
		if( vr <> NULL ) then
			hStoreVal( vr, ret_buf_ssa, ret_agg_ty, TRUE, FALSE )
		end if
	elseif( ret_ty = "void" or vr = NULL ) then
		hEmitInst( call_rhs )
	else
		dim as string r = hNextSsa( )
		hEmitInst( r + " = " + call_rhs )
		hStoreVal( vr, r, ret_ty, FALSE, typeIsSigned( symbGetProcRealType( proc ) ) )
	end if
end sub

private sub _emitCall _
	( _
		byval proc as FBSYMBOL ptr, _
		byval bytestopop as integer, _
		byval vr as IRVREG ptr, _
		byval level as integer _
	)
	hDoPirCall( proc, FALSE, NULL, vr, level )
end sub

private sub _emitCallPtr _
	( _
		byval proc as FBSYMBOL ptr, _
		byval v1 as IRVREG ptr, _
		byval vr as IRVREG ptr, _
		byval bytestopop as integer, _
		byval level as integer _
	)
	hDoPirCall( proc, TRUE, v1, vr, level )
end sub

private sub _emitJumpPtr( byval v1 as IRVREG ptr )
	dim as string ty = ""
	dim as integer is_agg = FALSE
	dim as string sv = hEvalVreg( v1, ty, is_agg )
	dim as string ipt = pirIntPtrType( )
	dim as string tok = hCoerceScalar( sv, ty, ipt, FALSE )
	pctx.used_jumpptr = TRUE
	hEmitTerm( "jmp __fb_jumpptr_dispatch(" + tok + ")" )
end sub

private sub _emitBranch( byval op as integer, byval label as FBSYMBOL ptr )
	assert( op = AST_OP_JMP )
	dim as string lname = pirSanitizeLabel( symbGetMangledName( label ) )
	hEmitTerm( "jmp " + lname )
end sub

private sub _emitJmpTb _
	( _
		byval v1 as IRVREG ptr, _
		byval tbsym as FBSYMBOL ptr, _
		byval values as ulongint ptr, _
		byval labels as FBSYMBOL ptr ptr, _
		byval labelcount as integer, _
		byval deflabel as FBSYMBOL ptr, _
		byval bias as ulongint, _
		byval span as ulongint _
	)

	dim as string def_name = pirSanitizeLabel( symbGetMangledName( deflabel ) )
	if( labelcount <= 0 ) then
		hEmitTerm( "jmp " + def_name )
		exit sub
	end if

	dim as string vty = ""
	dim as integer vagg = FALSE
	dim as string sv = hEvalVreg( v1, vty, vagg )

	'' Subtract bias using unsigned modular arithmetic (matches fbc's bias/values encoding!)
	dim as string adj = sv
	if( bias <> 0 ) then
		adj = hNextSsa( )
		hEmitInst( adj + " = sub." + vty + " " + sv + ", " + hFormatIntConst( vty, clngint( bias ), FALSE ) )
	end if

	hEnsureOpenBlock( )
	pctx.proc_body += "    switch." + vty + " " + adj + ", " + def_name + !"\n"
	for i as integer = 0 to labelcount - 1
		dim as string lbl = pirSanitizeLabel( symbGetMangledName( labels[i] ) )
		pctx.proc_body += "        .case " + hFormatIntConst( vty, clngint( values[i] ), FALSE ) + ", " + lbl + !"\n"
	next
	pctx.proc_body += "    .endswitch" + !"\n"
	pctx.block_term = TRUE
end sub

private sub _emitMem _
	( _
		byval op as integer, _
		byval v1 as IRVREG ptr, _
		byval v2 as IRVREG ptr, _
		byval bytes as longint _
	)
	select case op
	case AST_OP_MEMCLEAR
		'' Skip zero-initializing `alloca va_list` because fbc computes Linux AAPCS64
		'' va_list size (32B) even on Darwin ARM64 where va_list is 8B; va_start/va_copy
		'' initializes va_list properly on all targets.
		if( v1->typ = IR_VREGTYPE_REG ) then
			hEnsureRegCap( v1->reg )
			if( pctx.regs(v1->reg).is_valist_ptr ) then
				exit sub
			end if
		elseif( v1->sym <> NULL andalso pirIsVaListType( symbGetFullType( v1->sym ), symbGetSubtype( v1->sym ) ) ) then
			exit sub
		end if
		dim as string t1 = "", t2 = ""
		dim as integer a1 = FALSE, a2 = FALSE
		dim as string dst = hEvalVreg( v1, t1, a1 )
		dim as string cnt = hEvalVreg( v2, t2, a2 )
		dst = hCoerceScalar( dst, t1, "ptr", FALSE )
		cnt = hCoerceScalar( cnt, t2, pirIntPtrType( ), FALSE )
		hEmitInst( "memset " + dst + ", 0, " + cnt + ", align 1" )
	case AST_OP_MEMMOVE
		if( bytes > 0 ) then
			dim as string t1 = "", t2 = ""
			dim as integer a1 = FALSE, a2 = FALSE
			dim as string dst = hEvalVreg( v1, t1, a1 )
			dim as string src = hEvalVreg( v2, t2, a2 )
			dst = hCoerceScalar( dst, t1, "ptr", FALSE )
			src = hCoerceScalar( src, t2, "ptr", FALSE )
			hEmitInst( "memmove " + dst + ", " + src + ", " + str( culngint( bytes ) ) + ", align 1" )
		end if
	end select
end sub

private sub _emitMacro _
	( _
		byval op as integer, _
		byval v1 as IRVREG ptr, _
		byval v2 as IRVREG ptr, _
		byval vr as IRVREG ptr _
	)
	select case op
	case AST_OP_VA_START
		dim as string ap = hAddrOfVreg( v1 )
		hEmitInst( "va_start " + ap )

	case AST_OP_VA_END
		dim as string ap = hAddrOfVreg( v1 )
		hEmitInst( "va_end " + ap )

	case AST_OP_VA_COPY
		dim as string dst_ap = hAddrOfVreg( v1 )
		dim as string src_ap = hAddrOfVreg( v2 )
		hEmitInst( "va_copy " + dst_ap + ", " + src_ap )

	case AST_OP_VA_ARG
		dim as string ap = hAddrOfVreg( v1 )
		if( pirIsAggregateType( vr->dtype, vr->subtype ) ) then
			dim as string aty = pirAggregateTypeName( vr->dtype, vr->subtype )
			dim as longint sz = pirTypeByteSize( vr->dtype, vr->subtype )
			if( sz <= 0 ) then sz = 1
			dim as string slot = "%loc_" + str( pctx.loc_id )
			pctx.loc_id += 1
			hEmitEntry( slot + " = alloca.ptr " + str( sz ) + ", align " + str( pirTypeAlign( vr->dtype, vr->subtype ) ) )
			hEmitInst( "va_arg_buf " + aty + ", " + slot + ", " + ap )
			hStoreVal( vr, slot, aty, TRUE, FALSE )
		else
			dim as string ty = pirScalarType( vr->dtype )
			dim as string r = hNextSsa( )
			hEmitInst( r + " = va_arg." + ty + " " + ap )
			hStoreVal( vr, r, ty, FALSE, typeIsSigned( vr->dtype ) )
		end if
	end select
end sub

private sub _emitScopeBegin( byval s as FBSYMBOL ptr )
end sub

private sub _emitScopeEnd( byval s as FBSYMBOL ptr )
end sub

private sub _emitDBG _
	( _
		byval op as integer, _
		byval proc as FBSYMBOL ptr, _
		byval lnum as integer, _
		byval filename as zstring ptr _
	)
	if( pir_opt.emit_debug = FALSE ) then
		exit sub
	end if
	if( op = AST_OP_DBG_LINEINI ) then
		if( filename <> NULL andalso len( *filename ) > 0 ) then
			pctx.cur_file_id = pirInternFile( *filename )
		end if
		if( pctx.in_proc and pctx.cur_is_naked = FALSE and pctx.cur_file_id >= 0 and lnum > 0 ) then
			hEmitInst( ".loc " + str( pctx.cur_file_id ) + ", " + str( lnum ) + ", 1" )
		end if
	end if
end sub

private sub _emitComment( byval text as zstring ptr )
end sub

private sub _emitAsmLine( byval asmtokenhead as ASTASMTOK ptr )
	if( pctx.cur_is_naked ) then
		dim as ASTASMTOK ptr n = asmtokenhead
		while( n <> NULL )
			if( n->type = AST_ASMTOK_TEXT and n->text <> NULL ) then
				pctx.cur_naked_asm += *n->text
			elseif( n->type = AST_ASMTOK_SYMB and n->sym <> NULL ) then
				dim as string sname = *symbGetMangledName( n->sym )
				if( env.underscoreprefix ) then
					sname = "_" + sname
				end if
				pctx.cur_naked_asm += sname
			end if
			n = n->next
		wend
		pctx.cur_naked_asm += !"\n"
		exit sub
	end if

	'' PIR v1.0.0 omits GCC-style constraint inline assembly inside SSA blocks (docs/PIR.md §1.3)
	if( pctx.had_inline_asm = FALSE ) then
		pctx.had_inline_asm = TRUE
		errReportEx( FB_ERRMSG_STMTUNSUPPORTEDINGCC, "inline asm blocks are not supported by PIR v1.0.0 backend (use NAKED procedures or portable FreeBASIC)" )
	end if
end sub

'' ---------------------------------------------------------------------------
'' Static Variable Initializers (.data flat byte stream)
'' ---------------------------------------------------------------------------

private sub _emitVarIniBegin( byval sym as FBSYMBOL ptr )
	pctx.varini_sym = sym
	if( symbIsLocal( sym ) and symbIsStatic( sym ) ) then
		dim as integer dummy = FALSE
		pctx.varini_name = hGetLocalStaticGlobalName( sym, dummy )
		pctx.varini_export = FALSE
		pctx.varini_common = FALSE
	else
		pctx.varini_name = pirQuoteSym( *symbGetMangledName( sym ) )
		pctx.varini_export = ((symbGetAttrib( sym ) and FB_SYMBATTRIB_PUBLIC) <> 0)
		pctx.varini_common = ((symbGetAttrib( sym ) and FB_SYMBATTRIB_COMMON) <> 0)
	end if
	pctx.varini_align = pirSymAlign( sym )
	pctx.varini_total_sz = symbGetRealSize( sym )
	pctx.varini_bytes = 0
	pctx.varini_items = ""
end sub

private sub _emitVarIniEnd( byval sym as FBSYMBOL ptr )
	dim as string key = "glob:" + pctx.varini_name
	if( pirHasDeclKey( key ) ) then
		exit sub
	end if
	pirMarkDeclKey( key )

	if( pctx.varini_bytes < pctx.varini_total_sz ) then
		dim as longint rem_bytes = pctx.varini_total_sz - pctx.varini_bytes
		pctx.varini_items += "    .zero " + str( rem_bytes ) + !"\n"
		pctx.varini_bytes += rem_bytes
	end if
	if( pctx.varini_bytes = 0 ) then
		pctx.varini_items += "    .zero 1" + !"\n"
	end if

	dim as string hdr = ".data "
	if( pctx.varini_common ) then
		hdr += "weak "
	elseif( pctx.varini_export ) then
		hdr += "export "
	end if
	hdr += pctx.varini_name + ", align " + str( pctx.varini_align )
	pirEmitDataLine( hdr )
	pirEmitDataLine( left( pctx.varini_items, len( pctx.varini_items ) - 1 ) )
	pirEmitDataLine( ".enddata" )
	pctx.varini_items = ""
end sub

private sub _emitVarIniI( byval sym as FBSYMBOL ptr, byval value as longint )
	dim as integer dtype = symbGetFullType( sym )
	if( symbIsRef( sym ) ) then
		dtype = typeAddrOf( dtype )
	end if

	if( typeGetPtrCnt( dtype ) > 0 ) then
		if( value = 0 ) then
			pctx.varini_items += "    .ptr null" + !"\n"
		else
			pctx.varini_items += "    .ptr " + hFormatIntConst( pirIntPtrType( ), value, FALSE ) + !"\n"
		end if
		pctx.varini_bytes += pirPtrSize( )
		exit sub
	end if

	if( typeGetDtOnly( dtype ) = FB_DATATYPE_BOOLEAN and value <> 0 ) then
		value = 1
	end if

	dim as string ty = pirScalarType( dtype )
	dim as integer sz = hIntBitsOfPirTy( ty ) \ 8
	if( sz <= 0 ) then sz = pirPtrSize( ) : ty = pirIntPtrType( )
	pctx.varini_items += "    ." + ty + " " + hFormatIntConst( ty, value, typeIsSigned( dtype ) ) + !"\n"
	pctx.varini_bytes += sz
end sub

private sub _emitVarIniF( byval sym as FBSYMBOL ptr, byval value as double )
	dim as integer dtype = symbGetFullType( sym )
	if( typeGetDtOnly( dtype ) = FB_DATATYPE_SINGLE ) then
		pctx.varini_items += "    .f32 " + pirFormatF32( csng( value ) ) + !"\n"
		pctx.varini_bytes += 4
	else
		pctx.varini_items += "    .f64 " + pirFormatF64( value ) + !"\n"
		pctx.varini_bytes += 8
	end if
end sub

private sub _emitVarIniOfs _
	( _
		byval sym as FBSYMBOL ptr, _
		byval rhs as FBSYMBOL ptr, _
		byval ofs as longint _
	)
	if( symbIsVar( rhs ) and symbIsDynamic( rhs ) ) then
		rhs = rhs->var_.array.desc
	end if

	dim as string target_name
	if( symbGetIsLiteral( rhs ) ) then
		target_name = hInternFbLiteral( rhs )
	elseif( symbIsLocal( rhs ) and symbIsStatic( rhs ) ) then
		dim as integer dummy = FALSE
		target_name = hGetLocalStaticGlobalName( rhs, dummy )
	else
		target_name = pirQuoteSym( *symbGetMangledName( rhs ) )
	end if

	dim as string expr = target_name
	if( ofs > 0 ) then
		expr += " + " + str( ofs )
	elseif( ofs < 0 ) then
		expr += " - " + str( -ofs )
	end if
	pctx.varini_items += "    .ptr " + expr + !"\n"
	pctx.varini_bytes += pirPtrSize( )
end sub

private sub _emitVarIniStr _
	( _
		byval totlgt as longint, _
		byval litstr as zstring ptr, _
		byval litlgt as longint _
	)
	if( litlgt > totlgt ) then
		litlgt = totlgt
	end if
	dim as zstring ptr u = hUnescape( litstr )
	dim as longint total_bytes = totlgt + 1
	if( litlgt > 0 ) then
		pctx.varini_items += "    .bytes " + pirFormatBytesLiteral( cptr( ubyte ptr, u ), cint( litlgt ) ) + !"\n"
	end if
	dim as longint pad = total_bytes - litlgt
	if( pad > 0 ) then
		pctx.varini_items += "    .zero " + str( pad ) + !"\n"
	end if
	pctx.varini_bytes += total_bytes
end sub

private sub _emitVarIniWstr _
	( _
		byval totlgt as longint, _
		byval litstr as wstring ptr, _
		byval litlgt as longint _
	)
	if( litlgt > totlgt ) then
		litlgt = totlgt
	end if
	dim as wstring ptr w = hUnescapeW( litstr )
	dim as integer wcsz = typeGetSize( FB_DATATYPE_WCHAR )
	if( wcsz <= 0 ) then wcsz = 4
	dim as string wty = pirScalarType( typeGetRemapType( FB_DATATYPE_WCHAR ) )
	for i as integer = 0 to cint( litlgt ) - 1
		pctx.varini_items += "    ." + wty + " " + str( culng( (*w)[i] ) ) + !"\n"
	next
	dim as longint pad_bytes = (totlgt + 1 - litlgt) * wcsz
	if( pad_bytes > 0 ) then
		pctx.varini_items += "    .zero " + str( pad_bytes ) + !"\n"
	end if
	pctx.varini_bytes += (totlgt + 1) * wcsz
end sub

private sub _emitVarIniPad( byval bytes as longint )
	if( bytes > 0 ) then
		pctx.varini_items += "    .zero " + str( bytes ) + !"\n"
		pctx.varini_bytes += bytes
	end if
end sub

private sub _emitVarIniScopeBegin( byval sym as FBSYMBOL ptr, byval is_array as integer )
end sub

private sub _emitVarIniScopeEnd( )
end sub

private sub _emitFbctinfBegin( )
end sub

private sub _emitFbctinfString( byval s as const zstring ptr )
end sub

private sub _emitFbctinfEnd( )
end sub

'' ---------------------------------------------------------------------------
'' Exported IR_VTBL replacing upstream ir-hlc.bas (zero upstream edits!)
'' ---------------------------------------------------------------------------

dim shared as IR_VTBL irhlc_vtbl = _
( _
	@_init, _
	@_end, _
	@_emitBegin, _
	@_emitEnd, _
	@_getOptionValue, _
	@_supportsOp, _
	@_procBegin, _
	@_procEnd, _
	NULL, _
	NULL, _
	NULL, _
	@_scopeBegin, _
	@_scopeEnd, _
	@_procAllocStaticVars, _
	@_emitConvert, _
	@_emitLabel, _
	@_emitLabel, _
	NULL, _
	@_emitProcBegin, _
	@_emitProcEnd, _
	@irhlEmitPushArg, _
	@_emitAsmLine, _
	@_emitComment, _
	@_emitBop, _
	@_emitUop, _
	@_emitStore, _
	@_emitSpillRegs, _
	@_emitLoad, _
	@_emitLoadRes, _
	NULL, _
	@_emitAddr, _
	@_emitCall, _
	@_emitCallPtr, _
	NULL, _
	@_emitJumpPtr, _
	@_emitBranch, _
	@_emitJmpTb, _
	@_emitMem, _
	@_emitMacro, _
	@_emitScopeBegin, _
	@_emitScopeEnd, _
	@_emitDECL, _
	@_emitDBG, _
	@_emitVarIniBegin, _
	@_emitVarIniEnd, _
	@_emitVarIniI, _
	@_emitVarIniF, _
	@_emitVarIniOfs, _
	@_emitVarIniStr, _
	@_emitVarIniWstr, _
	@_emitVarIniPad, _
	@_emitVarIniScopeBegin, _
	@_emitVarIniScopeEnd, _
	@_emitFbctinfBegin, _
	@_emitFbctinfString, _
	@_emitFbctinfEnd, _
	@irhlAllocVreg, _
	@irhlAllocVrImm, _
	@irhlAllocVrImmF, _
	@irhlAllocVrVar, _
	@irhlAllocVrIdx, _
	@irhlAllocVrPtr, _
	@irhlAllocVrOfs, _
	@_setVregDataType, _
	NULL, _
	NULL, _
	NULL, _
	NULL _
)
