{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit fpc_pir_types;

{$mode objfpc}
{$H+}

{ FPC tdef -> PIR v1.0.0 type, ABI, parameter classification, and deterministic
  symbol mangling helpers shared by fpc_pir_codegen. }

interface

uses
  SysUtils,
  globtype, symconst, symtype, symbase, symdef, symsym, symtable, defutil,
  fpc_pir_writer;

{ True if Def is passed/stored in memory (alloca/slot) rather than as a single
  PIR scalar SSA register: records, static arrays, ShortStrings, TP objects,
  jumbo (>8B) sets, method pointers (16B), files, variants, untyped formals. }
function PirIsAggDef(Def: tdef): Boolean;
function PirIsIntDef(Def: tdef): Boolean;
function PirIsSignedDef(Def: tdef): Boolean;
function PirIsBoolDef(Def: tdef): Boolean;
function PirIsFloatDef(Def: tdef): Boolean;
function PirIsPtrDef(Def: tdef): Boolean;
function PirIsSmallSetDef(Def: tdef): Boolean;
function PirIsJumboSetDef(Def: tdef): Boolean;
function PirIsMethodPtrDef(Def: tdef): Boolean;
function PirIsShortStrDef(Def: tdef): Boolean;
function PirIsAnsiStrDef(Def: tdef): Boolean;
function PirIsUnicodeStrDef(Def: tdef): Boolean;
function PirIsDynArrDef(Def: tdef): Boolean;
function PirIsOpenArrDef(Def: tdef): Boolean;

{ PIR scalar type name: 'i8', 'i16', 'i32', 'i64', 'f32', 'f64', 'ptr', 'void'.
  For aggregates returns 'ptr' (address of aggregate storage). }
function PirScalarType(Def: tdef): AnsiString;
function PirDefSize(Def: tdef): Int64;
function PirDefAlign(Def: tdef): Int64;

{ C-ABI small-integer sign/zero-extension attributes for params & returns. }
function PirSmallIntParamAttr(Def: tdef): AnsiString;
function PirSmallIntRetAttr(Def: tdef): AnsiString;
function PirSmallIntExtKey(Def: tdef): AnsiString;

{ True if parameter VS is passed by pointer (var/out/constref, aggregate,
  ShortString, open array, untyped formal). }
function PirParamIsByRef(VS: tparavarsym): Boolean;

{ True if procdef PD returns its value via hidden first sret pointer (%__ret). }
function PirProcHasSret(PD: tabstractprocdef): Boolean;

{ Deterministic PIR symbol names (without leading '@'). }
function PirStripLeadingUnderscore(const S: AnsiString): AnsiString;
function PirMangledProcName(PD: tprocdef): AnsiString;
function PirMangledVarName(VS: tstaticvarsym): AnsiString;
function PirVmtSymName(OD: tobjectdef): AnsiString;

{ Register a PIR `.type` layout descriptor for a C ABI recorddef and return its
  symbol name (without leading '@'). }
function PirRegisterCType(W: TPirWriter; Def: tdef): AnsiString;

{ Build a PIR extern `.proc extern ...` declaration line for PD. }
function PirBuildExternProcDecl(W: TPirWriter; PD: tprocdef; const SymName: AnsiString): AnsiString;

{ Build and register a PIR `.sig` for an indirect call through PD (or a
  tprocvardef), returning the registered sig name (without '@'). }
function PirRegisterProcSig(W: TPirWriter; PD: tabstractprocdef;
                            AHasHiddenSelf: Boolean;
                            AHasParentFp: Boolean): AnsiString;

implementation

function PirStripLeadingUnderscore(const S: AnsiString): AnsiString;
begin
  if (Length(S) > 1) and (S[1] = '_') then
    Result := Copy(S, 2, Length(S) - 1)
  else
    Result := S;
end;

function PirIsShortStrDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = stringdef) and
            (tstringdef(Def).stringtype = st_shortstring);
end;

function PirIsAnsiStrDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = stringdef) and
            ((tstringdef(Def).stringtype = st_ansistring) or
             (tstringdef(Def).stringtype = st_longstring));
end;

function PirIsUnicodeStrDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = stringdef) and
            ((tstringdef(Def).stringtype = st_unicodestring) or
             (tstringdef(Def).stringtype = st_widestring));
end;

function PirIsDynArrDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = arraydef) and is_dynamic_array(Def);
end;

function PirIsOpenArrDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = arraydef) and
            (is_open_array(Def) or is_array_of_const(Def));
end;

function PirIsSmallSetDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = setdef) and (Def.size <= 8);
end;

function PirIsJumboSetDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = setdef) and (Def.size > 8);
end;

function PirIsMethodPtrDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = procvardef) and is_methodpointer(Def);
end;

function PirIsBoolDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = orddef) and
            (torddef(Def).ordtype in [pasbool1, pasbool8, pasbool16, pasbool32, pasbool64,
                                      bool8bit, bool16bit, bool32bit, bool64bit]);
end;

function PirIsIntDef(Def: tdef): Boolean;
begin
  if Def = nil then Exit(False);
  case Def.typ of
    orddef:
      Result := torddef(Def).ordtype <> uvoid;
    enumdef:
      Result := True;
    setdef:
      Result := Def.size <= 8;
  else
    Result := False;
  end;
end;

function PirIsSignedDef(Def: tdef): Boolean;
begin
  if Def = nil then Exit(False);
  case Def.typ of
    orddef:
      Result := torddef(Def).ordtype in [s8bit, s16bit, s32bit, s64bit, s128bit, scurrency];
    enumdef:
      Result := tenumdef(Def).min < 0;
  else
    Result := False;
  end;
end;

function PirIsFloatDef(Def: tdef): Boolean;
begin
  Result := (Def <> nil) and (Def.typ = floatdef);
end;

function PirIsPtrDef(Def: tdef): Boolean;
begin
  if Def = nil then Exit(False);
  case Def.typ of
    pointerdef, classrefdef:
      Result := True;
    objectdef:
      Result := is_class(Def) or is_interface(Def);
    stringdef:
      Result := not PirIsShortStrDef(Def);
    arraydef:
      Result := is_dynamic_array(Def);
    procvardef:
      Result := not is_methodpointer(Def);
  else
    Result := False;
  end;
end;

function PirIsAggDef(Def: tdef): Boolean;
begin
  if Def = nil then Exit(False);
  case Def.typ of
    recorddef, filedef, formaldef, variantdef:
      Result := True;
    stringdef:
      Result := PirIsShortStrDef(Def);
    arraydef:
      Result := not is_dynamic_array(Def);
    objectdef:
      Result := not (is_class(Def) or is_interface(Def));
    setdef:
      Result := Def.size > 8;
    procvardef:
      Result := is_methodpointer(Def);
  else
    Result := False;
  end;
end;

function PirDefSize(Def: tdef): Int64;
begin
  if Def = nil then Exit(0);
  if (Def.typ = orddef) and (torddef(Def).ordtype = uvoid) then Exit(0);
  if Def.typ = filedef then Exit(64);
  if Def.typ = formaldef then Exit(8);
  if PirIsMethodPtrDef(Def) then Exit(16);
  if PirIsPtrDef(Def) then Exit(8);
  Result := Def.size;
  if Result < 0 then Result := 0;
end;

function PirDefAlign(Def: tdef): Int64;
var
  Sz: Int64;
begin
  if Def = nil then Exit(1);
  if Def.typ = filedef then Exit(8);
  if PirIsPtrDef(Def) or PirIsMethodPtrDef(Def) then Exit(8);
  if PirIsShortStrDef(Def) then Exit(1);
  if Def.typ = setdef then
  begin
    if Def.size >= 8 then Exit(8)
    else if Def.size >= 4 then Exit(4)
    else if Def.size >= 2 then Exit(2)
    else Exit(1);
  end;
  Result := Def.alignment;
  if Result < 1 then
  begin
    Sz := PirDefSize(Def);
    if Sz >= 8 then Result := 8
    else if Sz >= 4 then Result := 4
    else if Sz >= 2 then Result := 2
    else Result := 1;
  end;
  if Result > 8 then Result := 8;
end;

function PirScalarType(Def: tdef): AnsiString;
var
  Sz: Int64;
begin
  if Def = nil then Exit('void');
  if (Def.typ = orddef) and (torddef(Def).ordtype = uvoid) then Exit('void');
  if PirIsAggDef(Def) then Exit('ptr');
  if PirIsPtrDef(Def) then Exit('ptr');
  if Def.typ = floatdef then
  begin
    if tfloatdef(Def).floattype = s32real then Exit('f32')
    else Exit('f64');
  end;
  Sz := PirDefSize(Def);
  if Sz <= 1 then Exit('i8')
  else if Sz = 2 then Exit('i16')
  else if Sz <= 4 then Exit('i32')
  else Exit('i64');
end;

function PirSmallIntParamAttr(Def: tdef): AnsiString;
var
  PT: AnsiString;
begin
  Result := '';
  if (Def = nil) or PirIsAggDef(Def) or PirIsPtrDef(Def) or PirIsFloatDef(Def) then Exit;
  PT := PirScalarType(Def);
  if (PT = 'i8') or (PT = 'i16') or (PT = 'i32') then
  begin
    if PirIsSignedDef(Def) then Result := ' signext'
    else Result := ' zeroext';
  end;
end;

function PirSmallIntRetAttr(Def: tdef): AnsiString;
var
  PT: AnsiString;
begin
  Result := '';
  if (Def = nil) or PirIsAggDef(Def) or PirIsPtrDef(Def) or PirIsFloatDef(Def) then Exit;
  PT := PirScalarType(Def);
  if (PT = 'i8') or (PT = 'i16') or (PT = 'i32') then
  begin
    if PirIsSignedDef(Def) then Result := ', signext'
    else Result := ', zeroext';
  end;
end;

function PirSmallIntExtKey(Def: tdef): AnsiString;
var
  PT: AnsiString;
begin
  Result := '';
  if (Def = nil) or PirIsAggDef(Def) or PirIsPtrDef(Def) or PirIsFloatDef(Def) then Exit;
  PT := PirScalarType(Def);
  if (PT = 'i8') or (PT = 'i16') or (PT = 'i32') then
  begin
    if PirIsSignedDef(Def) then Result := 's'
    else Result := 'z';
  end;
end;

function PirParamIsByRef(VS: tparavarsym): Boolean;
begin
  if VS = nil then Exit(False);
  if (vo_is_funcret in VS.varoptions) or (vo_is_vmt in VS.varoptions) or
     (vo_is_parentfp in VS.varoptions) then Exit(True);
  if (vo_is_self in VS.varoptions) then
    Exit(PirIsAggDef(VS.vardef));
  if (vo_is_high_para in VS.varoptions) then Exit(False);
  if VS.varspez in [vs_var, vs_out, vs_constref] then Exit(True);
  if PirIsOpenArrDef(VS.vardef) then Exit(True);
  if PirIsAggDef(VS.vardef) then Exit(True);
  Result := False;
end;

function PirProcHasSret(PD: tabstractprocdef): Boolean;
begin
  if (PD = nil) or (PD.returndef = nil) then Exit(False);
  if (PD.returndef.typ = orddef) and (torddef(PD.returndef).ordtype = uvoid) then Exit(False);
  Result := PirIsAggDef(PD.returndef);
end;

function PirMangledProcName(PD: tprocdef): AnsiString;
var
  Raw: AnsiString;
begin
  if PD = nil then Exit('__fpc_null_proc');
  if (po_external in PD.procoptions) then
  begin
    if assigned(PD.import_name) and (PD.import_name^ <> '') then
      Exit(PD.import_name^);
    Exit(PirStripLeadingUnderscore(PD.mangledname));
  end;
  Raw := PD.mangledname;
  if Raw = '' then
    Raw := 'fpc_proc_' + IntToStr(PD.defid);
  Result := PirSanitizeName(PirStripLeadingUnderscore(Raw));
end;

function PirMangledVarName(VS: tstaticvarsym): AnsiString;
var
  Raw: AnsiString;
begin
  if VS = nil then Exit('__fpc_null_var');
  Raw := VS.mangledname;
  if Raw = '' then Raw := 'fpc_var_' + VS.realname;
  Result := PirSanitizeName(PirStripLeadingUnderscore(Raw));
end;

function PirVmtSymName(OD: tobjectdef): AnsiString;
var
  Raw: AnsiString;
begin
  if OD = nil then Exit('__fpc_vmt_null');
  Raw := OD.vmt_mangledname;
  if Raw = '' then Raw := 'VMT_' + OD.objrealname^;
  Result := PirSanitizeName(PirStripLeadingUnderscore(Raw));
end;

function PirCTypeRef(W: TPirWriter; Def: tdef): AnsiString;
var
  Sz: Int64;
  AD: tarraydef;
  ElemCount: Int64;
begin
  if Def = nil then Exit('i8');
  if Def.typ = recorddef then
    Exit(PirSym(PirRegisterCType(W, Def)));
  if (Def.typ = arraydef) and (not is_dynamic_array(Def)) then
  begin
    AD := tarraydef(Def);
    ElemCount := AD.elecount;
    if ElemCount < 0 then ElemCount := 0;
    Exit('array(' + IntToStr(ElemCount) + ', ' + PirCTypeRef(W, AD.elementdef) + ')');
  end;
  if PirIsAggDef(Def) then
  begin
    Sz := PirDefSize(Def);
    if Sz < 0 then Sz := 0;
    Exit('array(' + IntToStr(Sz) + ', i8)');
  end;
  Result := PirScalarType(Def);
  if Result = 'void' then Result := 'i8';
end;

function PirRegisterCType(W: TPirWriter; Def: tdef): AnsiString;
var
  RD: trecorddef;
  TypeName, Decl, FieldTy: AnsiString;
  Sz, Al, FSz: Int64;
  I: LongInt;
  Sym: tsym;
  FVS: tfieldvarsym;
begin
  if (Def = nil) or (Def.typ <> recorddef) then Exit('__cstruct_empty');
  RD := trecorddef(Def);
  TypeName := '__cstruct_' + IntToStr(RD.defid);
  Sz := PirDefSize(RD);
  if Sz < 0 then Sz := 0;
  Al := PirDefAlign(RD);
  if Al < 1 then Al := 1;
  Decl := '.type ' + PirSym(TypeName) + ', layout, size ' + IntToStr(Sz) + ', align ' + IntToStr(Al);
  if (RD.symtable <> nil) and (RD.symtable.SymList <> nil) then
  begin
    for I := 0 to RD.symtable.SymList.Count - 1 do
    begin
      Sym := tsym(RD.symtable.SymList[I]);
      if Sym.typ = fieldvarsym then
      begin
        FVS := tfieldvarsym(Sym);
        FSz := PirDefSize(FVS.vardef);
        if (FVS.fieldoffset >= 0) and (FSz > 0) and (FVS.fieldoffset + FSz <= Sz) then
        begin
          FieldTy := PirCTypeRef(W, FVS.vardef);
          Decl := Decl + #10 + '    .at ' + IntToStr(FVS.fieldoffset) + ', ' + FieldTy;
        end;
      end;
    end;
  end;
  Decl := Decl + #10 + '.endtype';
  if W <> nil then
    W.DeclareType(TypeName, Decl);
  Result := TypeName;
end;

function PirIsExtCAbiProc(PD: tprocdef): Boolean;
begin
  Result := (PD <> nil) and (po_external in PD.procoptions) and
            (PD.proccalloption in [pocall_cdecl, pocall_cppdecl, pocall_sysv_abi_cdecl, pocall_ms_abi_cdecl]);
end;

function PirBuildExternProcDecl(W: TPirWriter; PD: tprocdef; const SymName: AnsiString): AnsiString;
var
  ParamsStr, RetStr, RetAttr, PT, CTypeName: AnsiString;
  HasSret, IsExtC: Boolean;
  I, ArgIdx: LongInt;
  VS: tparavarsym;
  First: Boolean;
begin
  HasSret := PirProcHasSret(PD);
  IsExtC := PirIsExtCAbiProc(PD);
  ParamsStr := '';
  First := True;
  ArgIdx := 0;
  if HasSret then
  begin
    if IsExtC and (PD.returndef <> nil) and (PD.returndef.typ = recorddef) then
    begin
      CTypeName := PirRegisterCType(W, PD.returndef);
      ParamsStr := '%__ret: retbuf(' + PirSym(CTypeName) + ')';
    end
    else
      ParamsStr := '%__ret: ptr';
    First := False;
  end;
  if (PD.paras <> nil) then
  begin
    for I := 0 to PD.paras.Count - 1 do
    begin
      VS := tparavarsym(PD.paras[I]);
      if (vo_is_funcret in VS.varoptions) then Continue;
      if not First then ParamsStr := ParamsStr + ', ';
      First := False;
      if IsExtC and (VS.varspez = vs_value) and (VS.vardef <> nil) and (VS.vardef.typ = recorddef) then
      begin
        CTypeName := PirRegisterCType(W, VS.vardef);
        PT := 'byval(' + PirSym(CTypeName) + ')';
      end
      else if PirParamIsByRef(VS) then
        PT := 'ptr'
      else
        PT := PirScalarType(VS.vardef) + PirSmallIntParamAttr(VS.vardef);
      ParamsStr := ParamsStr + '%p' + IntToStr(ArgIdx) + ': ' + PT;
      ArgIdx := ArgIdx + 1;
    end;
  end;
  if (po_varargs in PD.procoptions) then
  begin
    if not First then ParamsStr := ParamsStr + ', ';
    ParamsStr := ParamsStr + '...';
  end;
  if HasSret then
  begin
    RetStr := 'void';
    RetAttr := '';
  end
  else
  begin
    RetStr := PirScalarType(PD.returndef);
    RetAttr := PirSmallIntRetAttr(PD.returndef);
  end;
  Result := '.proc extern ' + PirSym(SymName) + ' (' + ParamsStr + ') : ' + RetStr + ', cc "c"' + RetAttr;
end;

function PirRegisterProcSig(W: TPirWriter; PD: tabstractprocdef;
                            AHasHiddenSelf: Boolean;
                            AHasParentFp: Boolean): AnsiString;
var
  SigKey, ParamsStr, RetStr, RetAttr, PT: AnsiString;
  HasSret, SawSelf, SawParentFp: Boolean;
  I: LongInt;
  VS: tparavarsym;
  First: Boolean;
begin
  HasSret := PirProcHasSret(PD);
  SigKey := '__fsig';
  ParamsStr := '';
  First := True;
  SawSelf := False;
  SawParentFp := False;

  if HasSret then
  begin
    SigKey := SigKey + '_p';
    ParamsStr := 'ptr';
    First := False;
  end;
  if (PD <> nil) and (PD.paras <> nil) then
  begin
    for I := 0 to PD.paras.Count - 1 do
    begin
      VS := tparavarsym(PD.paras[I]);
      if (vo_is_funcret in VS.varoptions) then Continue;
      if (vo_is_self in VS.varoptions) then SawSelf := True;
      if (vo_is_parentfp in VS.varoptions) then SawParentFp := True;
      if not First then ParamsStr := ParamsStr + ', ';
      First := False;
      if PirParamIsByRef(VS) then
      begin
        SigKey := SigKey + '_p';
        ParamsStr := ParamsStr + 'ptr';
      end
      else
      begin
        PT := PirScalarType(VS.vardef);
        SigKey := SigKey + '_' + PT + PirSmallIntExtKey(VS.vardef);
        ParamsStr := ParamsStr + PT + PirSmallIntParamAttr(VS.vardef);
      end;
    end;
  end;
  if AHasHiddenSelf and (not SawSelf) then
  begin
    SigKey := SigKey + '_p';
    if not First then ParamsStr := ParamsStr + ', ';
    ParamsStr := ParamsStr + 'ptr';
    First := False;
  end;
  if AHasParentFp and (not SawParentFp) then
  begin
    SigKey := SigKey + '_p';
    if not First then ParamsStr := ParamsStr + ', ';
    ParamsStr := ParamsStr + 'ptr';
    First := False;
  end;
  if (PD <> nil) and (po_varargs in PD.procoptions) then
  begin
    SigKey := SigKey + '_va';
    if not First then ParamsStr := ParamsStr + ', ';
    ParamsStr := ParamsStr + '...';
  end;
  if HasSret or (PD = nil) then
  begin
    RetStr := 'void';
    RetAttr := '';
    SigKey := SigKey + '_r_void';
  end
  else
  begin
    RetStr := PirScalarType(PD.returndef);
    RetAttr := PirSmallIntRetAttr(PD.returndef);
    SigKey := SigKey + '_r_' + RetStr + PirSmallIntExtKey(PD.returndef);
  end;
  W.DeclareSig(SigKey, '(' + ParamsStr + ') : ' + RetStr + ', cc "c"' + RetAttr);
  Result := SigKey;
end;

end.
