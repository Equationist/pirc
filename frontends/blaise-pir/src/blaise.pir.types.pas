{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: BSD-3-Clause
}

unit blaise.pir.types;

{ Type classification, PIR scalar/aggregate mapping, ABI helpers, and
  canonical symbol mangling shared by blaise.codegen.pir. }

interface

uses
  SysUtils, Classes, strutils, uAST, uSymbolTable, blaise.codegen, blaise.pir.writer;

{ True when AType is represented in memory (alloca/slot) rather than as a
  single PIR scalar SSA value: records, static arrays, 16-byte interfaces,
  16-byte 'of object' / 'reference to' procedural values, and jumbo (>64) sets. }
function IsAggType(AType: TTypeDesc): Boolean;
function IsFatProcType(AType: TTypeDesc): Boolean;
function IsJumboSetType(AType: TTypeDesc): Boolean;
function IsIntType(AType: TTypeDesc): Boolean;
function IsUnsignedIntType(AType: TTypeDesc): Boolean;
function IsSignedIntType(AType: TTypeDesc): Boolean;
function IsFloatScalarType(AType: TTypeDesc): Boolean;
function IsPtrScalarType(AType: TTypeDesc): Boolean;

{ PIR scalar type string ('i8','i16','i32','i64','f32','f64','ptr','void').
  For aggregate types returns 'ptr' (pointer to memory representation). }
function PirScalarType(AType: TTypeDesc): string;
function PirTypeByteSize(AType: TTypeDesc): Int;
function PirTypeAlign(AType: TTypeDesc): Int;

{ Canonical mangled symbol helpers matching upstream Blaise conventions. }
function MethodEmitSym(ADecl: TMethodDecl): string;
function TypeSymBase(AType: TTypeDesc; const AFallbackName: string = ''): string;
function GlobalSymFor(const AName, AOwnerUnit, ACurrentUnit, AProgramName: string;
                      ASymTable: TSymbolTable;
                      AOwnModuleVars: TStringList): string;
function DynElemHookName(AElemType: TTypeDesc): string;

{ C ABI small-integer extension attributes (' signext' / ' zeroext' / '') and
  corresponding signature-key suffix ('s' / 'z' / '') for i8/i16 (and i32 on
  ppc64le/s390x/sparc64). }
function PirSmallIntExtAttr(AType: TTypeDesc; const ATargetTriple: string): string;
function PirSmallIntExtKey(AType: TTypeDesc; const ATargetTriple: string): string;

{ Register a PIR structural/layout C-ABI type (`type @T_... = layout(...)`)
  for an aggregate type and return its symbol name (without '@'). }
function RegisterCAbiType(AW: TPIRWriter; AType: TTypeDesc): string;

{ Unified PIR function/signature builders (used by both EmitExternalDecls and
  indirect procedural-variable calls). }
function BuildExternalFuncSig(ADecl: TMethodDecl; const ASym, ATargetTriple: string;
                              AW: TPIRWriter): string;
function BuildProcSigBody(AProcType: TProceduralTypeDesc; AHasHiddenFirstPtr: Boolean;
                          const ATargetTriple: string; out ASigName: string): string;

implementation

function IsFatProcType(AType: TTypeDesc): Boolean;
var
  PT: TProceduralTypeDesc;
begin
  Result := False;
  if (AType <> nil) and (AType.Kind = tyProcedural) then
  begin
    PT := TProceduralTypeDesc(AType);
    Result := PT.IsMethodPtr or PT.IsReference;
  end;
end;

function IsJumboSetType(AType: TTypeDesc): Boolean;
begin
  Result := (AType <> nil) and (AType.Kind = tySet) and TSetTypeDesc(AType).IsJumbo();
end;

function IsAggType(AType: TTypeDesc): Boolean;
begin
  if AType = nil then Exit(False);
  case AType.Kind of
    tyRecord, tyStaticArray, tyInterface:
      Result := True;
    tyProcedural:
      Result := IsFatProcType(AType);
    tySet:
      Result := IsJumboSetType(AType);
  else
    Result := False;
  end;
end;

function IsIntType(AType: TTypeDesc): Boolean;
begin
  if AType = nil then Exit(False);
  case AType.Kind of
    tyInt8, tyByte, tyBoolean, tySmallInt, tyWord,
    tyInteger, tyUInt32, tyInt64, tyUInt64, tyEnum:
      Result := True;
    tySet:
      Result := not TSetTypeDesc(AType).IsJumbo();
  else
    Result := False;
  end;
end;

function IsUnsignedIntType(AType: TTypeDesc): Boolean;
begin
  if AType = nil then Exit(False);
  case AType.Kind of
    tyByte, tyBoolean, tyWord, tyUInt32, tyUInt64:
      Result := True;
    tySet:
      Result := not TSetTypeDesc(AType).IsJumbo();
  else
    Result := False;
  end;
end;

function IsSignedIntType(AType: TTypeDesc): Boolean;
begin
  if AType = nil then Exit(False);
  case AType.Kind of
    tyInt8, tySmallInt, tyInteger, tyInt64, tyEnum:
      Result := True;
  else
    Result := False;
  end;
end;

function IsFloatScalarType(AType: TTypeDesc): Boolean;
begin
  Result := (AType <> nil) and ((AType.Kind = tySingle) or (AType.Kind = tyDouble));
end;

function IsPtrScalarType(AType: TTypeDesc): Boolean;
begin
  if AType = nil then Exit(False);
  case AType.Kind of
    tyString, tyClass, tyDynArray, tyPointer, tyPChar, tyMetaClass, tyNil:
      Result := True;
    tyProcedural:
      Result := not IsFatProcType(AType);
  else
    Result := False;
  end;
end;

function PirScalarType(AType: TTypeDesc): string;
begin
  if AType = nil then Exit('void');
  case AType.Kind of
    tyVoid:                    Result := 'void';
    tyInt8, tyByte, tyBoolean: Result := 'i8';
    tySmallInt, tyWord:        Result := 'i16';
    tyInteger, tyUInt32, tyEnum: Result := 'i32';
    tyInt64, tyUInt64:         Result := 'i64';
    tySingle:                  Result := 'f32';
    tyDouble:                  Result := 'f64';
    tySet:
      if TSetTypeDesc(AType).IsJumbo() then
        Result := 'ptr'
      else if TSetTypeDesc(AType).BitCount <= 32 then
        Result := 'i32'
      else
        Result := 'i64';
  else
    Result := 'ptr';
  end;
end;

function PirTypeByteSize(AType: TTypeDesc): Int;
begin
  if AType = nil then Exit(8);
  case AType.Kind of
    tyVoid:                    Result := 0;
    tyInt8, tyByte, tyBoolean: Result := 1;
    tySmallInt, tyWord:        Result := 2;
    tyInteger, tyUInt32, tyEnum, tySingle: Result := 4;
    tyInt64, tyUInt64, tyDouble,
    tyString, tyClass, tyDynArray, tyPointer, tyPChar, tyMetaClass, tyNil:
      Result := 8;
    tyInterface:               Result := 16;
    tyProcedural:
      if IsFatProcType(AType) then Result := 16 else Result := 8;
    tySet:
      if TSetTypeDesc(AType).IsJumbo() then
        Result := TSetTypeDesc(AType).RawByteSize()
      else if TSetTypeDesc(AType).BitCount <= 32 then
        Result := 4
      else
        Result := 8;
    tyRecord:
      begin
        Result := TRecordTypeDesc(AType).TotalSize();
        if Result < 1 then Result := 1;
      end;
    tyStaticArray:
      begin
        Result := AType.ByteSize();
        if Result < 1 then Result := 1;
      end;
  else
    Result := AType.ByteSize();
    if Result < 1 then Result := 8;
  end;
end;

function PirTypeAlign(AType: TTypeDesc): Int;
begin
  if AType = nil then Exit(8);
  case AType.Kind of
    tyInt8, tyByte, tyBoolean: Result := 1;
    tySmallInt, tyWord:        Result := 2;
    tyInteger, tyUInt32, tyEnum, tySingle: Result := 4;
    tyInt64, tyUInt64, tyDouble,
    tyString, tyClass, tyDynArray, tyPointer, tyPChar, tyMetaClass, tyNil,
    tyInterface, tyProcedural:
      Result := 8;
    tySet:
      if TSetTypeDesc(AType).IsJumbo() then Result := 1
      else if TSetTypeDesc(AType).BitCount <= 32 then Result := 4
      else Result := 8;
    tyRecord:
      begin
        Result := TRecordTypeDesc(AType).MaxAlign();
        if Result < 1 then Result := 1;
      end;
    tyStaticArray:
      begin
        Result := PirTypeAlign(TStaticArrayTypeDesc(AType).ElementType);
        if Result < 1 then Result := 1;
      end;
  else
    Result := 8;
  end;
end;

function MethodEmitSym(ADecl: TMethodDecl): string;
begin
  if ADecl = nil then Exit('');
  if ADecl.IsExternal and (ADecl.ExternalName <> '') then
    Result := RawSymName(ADecl.ExternalName)
  else if ADecl.ResolvedEmitName <> '' then
    Result := CodegenMangle(RawSymName(ADecl.ResolvedEmitName))
  else
    Result := CodegenMangle(RawSymName(ADecl.Name));
end;

function TypeSymBase(AType: TTypeDesc; const AFallbackName: string): string;
var
  Base, Owner: string;
begin
  if AType <> nil then
  begin
    Base := CodegenMangle(AType.Name);
    Owner := AType.OwningUnit;
    if (Owner <> '') and (Pos('<', AType.Name) < 0) then
      Result := MangleUnitPrefix(Owner) + Base
    else
      Result := Base;
  end
  else
    Result := CodegenMangle(AFallbackName);
end;

function GlobalSymFor(const AName, AOwnerUnit, ACurrentUnit, AProgramName: string;
                      ASymTable: TSymbolTable;
                      AOwnModuleVars: TStringList): string;
var
  Sym: TSymbol;
  Owner: string;
begin
  Result := CodegenMangle(RawSymName(AName));
  if AOwnerUnit = PreMangledGlobalOwner then
    Exit;
  if AOwnerUnit <> '' then
  begin
    if (AProgramName <> '') and SameText(AOwnerUnit, AProgramName) then
      Exit;
    Result := MangleUnitPrefix(AOwnerUnit) + Result;
    Exit;
  end;
  if (AOwnModuleVars <> nil) and (ACurrentUnit <> '') and
     (AOwnModuleVars.IndexOf(ACurrentUnit + '|' + AName) >= 0) then
  begin
    if (AProgramName <> '') and SameText(ACurrentUnit, AProgramName) then
      Exit;
    Result := MangleUnitPrefix(ACurrentUnit) + Result;
    Exit;
  end;
  if ASymTable <> nil then
  begin
    Sym := ASymTable.Lookup(AName);
    if Sym <> nil then
    begin
      if Sym.GlobalEmitName <> '' then
      begin
        Result := CodegenMangle(RawSymName(Sym.GlobalEmitName));
        Exit;
      end;
      Owner := Sym.OwningUnit;
      if (Owner <> '') and ((AProgramName = '') or not SameText(Owner, AProgramName)) then
      begin
        Result := MangleUnitPrefix(Owner) + Result;
        Exit;
      end;
    end;
  end;
end;

function DynElemHookName(AElemType: TTypeDesc): string;
begin
  Result := '';
  if AElemType = nil then Exit;
  if AElemType.IsString() then Result := '_DynElemsString'
  else if AElemType.Kind = tyClass then Result := '_DynElemsClass'
  else if AElemType.Kind = tyDynArray then Result := '_DynElemsDynArray'
  else if AElemType.Kind = tyInterface then Result := '_DynElemsIntf'
  else if ArcTypeIsRefClosure(AElemType) then Result := '_DynElemsRefEnv';
end;

function StartsWithPrefix(const S, Prefix: string): Boolean;
begin
  Result := (Length(S) >= Length(Prefix)) and (Copy(S, 0, Length(Prefix)) = Prefix);
end;

function TargetNeedsI32Ext(const ATargetTriple: string): Boolean;
var
  L: string;
begin
  L := LowerCase(ATargetTriple);
  Result := StartsWithPrefix(L, 'powerpc64')
         or StartsWithPrefix(L, 'ppc64')
         or StartsWithPrefix(L, 's390x')
         or StartsWithPrefix(L, 'sparc64');
end;

function PirSmallIntExtAttr(AType: TTypeDesc; const ATargetTriple: string): string;
var
  PT: string;
begin
  Result := '';
  if (AType = nil) or IsAggType(AType) then Exit;
  PT := PirScalarType(AType);
  if (PT = 'i8') or (PT = 'i16') or ((PT = 'i32') and TargetNeedsI32Ext(ATargetTriple)) then
  begin
    if IsSignedIntType(AType) then
      Result := ' signext'
    else
      Result := ' zeroext';
  end;
end;

function PirSmallIntExtKey(AType: TTypeDesc; const ATargetTriple: string): string;
var
  Attr: string;
begin
  Attr := PirSmallIntExtAttr(AType, ATargetTriple);
  if Attr = ' signext' then Result := 's'
  else if Attr = ' zeroext' then Result := 'z'
  else Result := '';
end;

function PirCAbiFieldType(AW: TPIRWriter; AType: TTypeDesc; out AKey: string): string;
var
  SubName: string;
begin
  if (AType = nil) or (AType.Kind = tyVoid) then
  begin
    AKey := 'i8';
    Exit('i8');
  end;
  if IsAggType(AType) then
  begin
    SubName := RegisterCAbiType(AW, AType);
    AKey := SubName;
    Exit(PirSym(SubName));
  end;
  Result := PirScalarType(AType);
  AKey := Result;
end;

function RegisterCAbiType(AW: TPIRWriter; AType: TTypeDesc): string;
var
  Rec: TRecordTypeDesc;
  SAT: TStaticArrayTypeDesc;
  FI: TFieldInfo;
  DefSB, KeySB: TStringBuilder;
  I, Sz, Al, Cnt: Int;
  FTyStr, FKey, ElemStr, EKey: string;
begin
  if AType = nil then
  begin
    Result := 'T_bytes_1';
    if AW <> nil then
      AW.DeclareType(Result, 'type @T_bytes_1 = [1 x i8]');
    Exit;
  end;

  if AType.Kind = tyRecord then
  begin
    Rec := TRecordTypeDesc(AType);
    Sz := Rec.TotalSize();
    if Sz < 1 then Sz := 1;
    Al := Rec.MaxAlign();
    if Al < 1 then Al := 1;
    if Al > 4096 then Al := 4096;

    DefSB := TStringBuilder.Create();
    KeySB := TStringBuilder.Create();
    try
      if Rec.Fields.Count = 0 then
      begin
        DefSB.Append('@0: i8');
        KeySB.Append('_0_i8');
      end
      else
      begin
        for I := 0 to Rec.Fields.Count - 1 do
        begin
          FI := TFieldInfo(Rec.Fields.Items[I]);
          if I > 0 then DefSB.Append(', ');
          FTyStr := PirCAbiFieldType(AW, FI.TypeDesc, FKey);
          DefSB.Append('@');
          DefSB.Append(IntToStr(FI.Offset));
          DefSB.Append(': ');
          DefSB.Append(FTyStr);
          KeySB.Append('_');
          KeySB.Append(IntToStr(FI.Offset));
          KeySB.Append('_');
          KeySB.Append(FKey);
        end;
      end;

      if AType.Name <> '' then
        Result := 'T_' + TypeSymBase(AType, 'rec')
      else
        Result := 'T_rec_' + IntToStr(Sz) + '_' + IntToStr(Al) + KeySB.ToString();

      if AW <> nil then
        AW.DeclareType(Result,
          'type ' + PirSym(Result) + ' = layout(size ' + IntToStr(Sz) +
          ', align ' + IntToStr(Al) + ') { ' + DefSB.ToString() + ' }');
    finally
      DefSB.Free();
      KeySB.Free();
    end;
    Exit;
  end;

  if AType.Kind = tyStaticArray then
  begin
    SAT := TStaticArrayTypeDesc(AType);
    Cnt := SAT.HighBound - SAT.LowBound + 1;
    if Cnt < 1 then Cnt := 1;
    ElemStr := PirCAbiFieldType(AW, SAT.ElementType, EKey);
    Result := 'T_arr_' + IntToStr(Cnt) + '_' + EKey;
    if AW <> nil then
      AW.DeclareType(Result, 'type ' + PirSym(Result) + ' = [' + IntToStr(Cnt) + ' x ' + ElemStr + ']');
    Exit;
  end;

  if (AType.Kind = tyInterface) or IsFatProcType(AType) then
  begin
    Result := 'T_pair_ptr';
    if AW <> nil then
      AW.DeclareType(Result, 'type @T_pair_ptr = layout(size 16, align 8) { @0: ptr, @8: ptr }');
    Exit;
  end;

  Sz := PirTypeByteSize(AType);
  if Sz < 1 then Sz := 1;
  Result := 'T_bytes_' + IntToStr(Sz);
  if AW <> nil then
    AW.DeclareType(Result, 'type ' + PirSym(Result) + ' = [' + IntToStr(Sz) + ' x i8]');
end;

procedure AppendPirSigRetBufParam(ASB, AKeySB: TStringBuilder; ARetType: TTypeDesc;
                                  ANamed, AUseCAbiAgg: Boolean; AW: TPIRWriter);
var
  TName: string;
begin
  if ANamed then ASB.Append('%sret: ');
  if AUseCAbiAgg then
  begin
    TName := RegisterCAbiType(AW, ARetType);
    ASB.Append('retbuf(');
    ASB.Append(PirSym(TName));
    ASB.Append(')');
    if AKeySB <> nil then AKeySB.Append('rb_' + TName + '_');
  end
  else
  begin
    ASB.Append('ptr');
    if AKeySB <> nil then AKeySB.Append('sret_');
  end;
end;

procedure AppendPirSigParam(ASB, AKeySB: TStringBuilder; AIdx: Int;
                            AType: TTypeDesc; AIsVar, AIsOpenArray, ANamed, AUseCAbiAgg: Boolean;
                            const ATargetTriple: string; AW: TPIRWriter);
var
  PTy, ExtAttr, ExtKey, TName: string;
begin
  if AIsOpenArray then
  begin
    if ANamed then
      ASB.Append('%p' + IntToStr(AIdx) + ': ptr, %p' + IntToStr(AIdx) + '_hi: i64')
    else
      ASB.Append('ptr, i64');
    if AKeySB <> nil then AKeySB.Append('oa_');
  end
  else if AIsVar then
  begin
    if ANamed then ASB.Append('%p' + IntToStr(AIdx) + ': ');
    ASB.Append('ptr');
    if AKeySB <> nil then AKeySB.Append('p_');
  end
  else if IsAggType(AType) then
  begin
    if ANamed then ASB.Append('%p' + IntToStr(AIdx) + ': ');
    if AUseCAbiAgg then
    begin
      TName := RegisterCAbiType(AW, AType);
      ASB.Append('byval(');
      ASB.Append(PirSym(TName));
      ASB.Append(')');
      if AKeySB <> nil then AKeySB.Append('bv_' + TName + '_');
    end
    else
    begin
      ASB.Append('ptr');
      if AKeySB <> nil then AKeySB.Append('p_');
    end;
  end
  else
  begin
    PTy := PirScalarType(AType);
    ExtAttr := PirSmallIntExtAttr(AType, ATargetTriple);
    if ANamed then ASB.Append('%p' + IntToStr(AIdx) + ': ');
    ASB.Append(PTy);
    ASB.Append(ExtAttr);
    if AKeySB <> nil then
    begin
      ExtKey := PirSmallIntExtKey(AType, ATargetTriple);
      AKeySB.Append(PTy);
      AKeySB.Append(ExtKey);
      AKeySB.Append('_');
    end;
  end;
end;

procedure AppendPirSigTail(ASB, AKeySB: TStringBuilder; ARetType: TTypeDesc;
                           ARetIsAgg, AIsVarArgs, AForcePtrRet: Boolean;
                           var AFirst: Boolean; const ATargetTriple: string);
var
  RetTy, ExtAttr, ExtKey: string;
begin
  if AIsVarArgs then
  begin
    if not AFirst then ASB.Append(', ');
    ASB.Append('...');
    if AKeySB <> nil then AKeySB.Append('va_');
  end;
  ASB.Append(') -> ');
  if AForcePtrRet then
  begin
    RetTy := 'ptr';
    ExtAttr := '';
    ExtKey := '';
  end
  else if (ARetType = nil) or (ARetType.Kind = tyVoid) or ARetIsAgg then
  begin
    RetTy := 'void';
    ExtAttr := '';
    ExtKey := '';
  end
  else
  begin
    RetTy := PirScalarType(ARetType);
    ExtAttr := PirSmallIntExtAttr(ARetType, ATargetTriple);
    ExtKey := PirSmallIntExtKey(ARetType, ATargetTriple);
  end;
  ASB.Append(RetTy);
  ASB.Append(' cc "c"');
  ASB.Append(ExtAttr);
  if AKeySB <> nil then
  begin
    AKeySB.Append('r_');
    AKeySB.Append(RetTy);
    AKeySB.Append(ExtKey);
  end;
end;

function BuildExternalFuncSig(ADecl: TMethodDecl; const ASym, ATargetTriple: string;
                              AW: TPIRWriter): string;
var
  SB: TStringBuilder;
  J: Int;
  P: TMethodParam;
  First, RetIsAgg, ForcePtrRet: Boolean;
begin
  SB := TStringBuilder.Create();
  try
    SB.Append('(');
    First := True;
    RetIsAgg := (ADecl.ResolvedReturnType <> nil) and IsAggType(ADecl.ResolvedReturnType);
    if RetIsAgg then
    begin
      AppendPirSigRetBufParam(SB, nil, ADecl.ResolvedReturnType, True, True, AW);
      First := False;
    end;
    for J := 0 to ADecl.Params.Count - 1 do
    begin
      P := TMethodParam(ADecl.Params.Items[J]);
      if not First then SB.Append(', ');
      First := False;
      AppendPirSigParam(SB, nil, J, P.ResolvedType, P.IsVarParam, P.IsOpenArray,
                        True, True, ATargetTriple, AW);
    end;
    ForcePtrRet := (ASym = 'memcpy') or (ASym = 'memset');
    AppendPirSigTail(SB, nil, ADecl.ResolvedReturnType, RetIsAgg, ADecl.IsVarArgs,
                     ForcePtrRet, First, ATargetTriple);
    Result := SB.ToString();
  finally
    SB.Free();
  end;
end;

function BuildProcSigBody(AProcType: TProceduralTypeDesc; AHasHiddenFirstPtr: Boolean;
                          const ATargetTriple: string; out ASigName: string): string;
var
  SB, KeySB: TStringBuilder;
  I: Int;
  P: TProcParamInfo;
  RetIsAgg, First, IsOA: Boolean;
  RetType: TTypeDesc;
begin
  SB := TStringBuilder.Create();
  KeySB := TStringBuilder.Create();
  try
    KeySB.Append('__sig_');
    SB.Append('(');
    First := True;
    if AProcType <> nil then RetType := AProcType.ReturnType else RetType := nil;
    RetIsAgg := (RetType <> nil) and IsAggType(RetType);
    if RetIsAgg then
    begin
      AppendPirSigRetBufParam(SB, KeySB, RetType, False, False, nil);
      First := False;
    end;
    if AHasHiddenFirstPtr then
    begin
      if not First then SB.Append(', ');
      SB.Append('ptr');
      KeySB.Append('p_');
      First := False;
    end;
    if AProcType <> nil then
    begin
      for I := 0 to AProcType.Params.Count - 1 do
      begin
        P := TProcParamInfo(AProcType.Params.Items[I]);
        if not First then SB.Append(', ');
        First := False;
        IsOA := (P.TypeDesc <> nil) and (P.TypeDesc.Kind = tyOpenArray);
        AppendPirSigParam(SB, KeySB, I, P.TypeDesc, P.IsVarParam, IsOA,
                          False, False, ATargetTriple, nil);
      end;
    end;
    AppendPirSigTail(SB, KeySB, RetType, RetIsAgg, False, False, First, ATargetTriple);
    ASigName := KeySB.ToString();
    Result := SB.ToString();
  finally
    SB.Free();
    KeySB.Free();
  end;
end;

end.
