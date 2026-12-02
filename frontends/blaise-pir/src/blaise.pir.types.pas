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

{ Build a deterministic PIR signature identifier and type list for indirect calls. }
function BuildProcSigBody(AProcType: TProceduralTypeDesc; AHasHiddenFirstPtr: Boolean;
                          out ASigName: string): string;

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
    if (Owner <> '') and (Pos('<', AType.Name) = 0) then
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

function BuildProcSigBody(AProcType: TProceduralTypeDesc; AHasHiddenFirstPtr: Boolean;
                          out ASigName: string): string;
var
  SB, KeySB: TStringBuilder;
  I: Int;
  P: TProcParamInfo;
  RetIsAgg: Boolean;
  PTy: string;
  First: Boolean;
begin
  SB := TStringBuilder.Create();
  KeySB := TStringBuilder.Create();
  try
    KeySB.Append('__sig_');
    SB.Append('(');
    First := True;
    RetIsAgg := (AProcType <> nil) and (AProcType.ReturnType <> nil) and
                IsAggType(AProcType.ReturnType);
    if RetIsAgg then
    begin
      SB.Append('ptr');
      KeySB.Append('sret_');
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
        if (P.TypeDesc <> nil) and (P.TypeDesc.Kind = tyOpenArray) then
        begin
          SB.Append('ptr, i64');
          KeySB.Append('oa_');
        end
        else if P.IsVarParam or IsAggType(P.TypeDesc) then
        begin
          SB.Append('ptr');
          KeySB.Append('p_');
        end
        else
        begin
          PTy := PirScalarType(P.TypeDesc);
          SB.Append(PTy);
          KeySB.Append(PTy);
          KeySB.Append('_');
        end;
      end;
    end;
    SB.Append(') -> ');
    if (AProcType = nil) or (AProcType.ReturnType = nil) or RetIsAgg then
    begin
      SB.Append('void');
      KeySB.Append('r_void');
    end
    else
    begin
      PTy := PirScalarType(AProcType.ReturnType);
      SB.Append(PTy);
      KeySB.Append('r_');
      KeySB.Append(PTy);
    end;
    SB.Append(' cc "c"');
    ASigName := KeySB.ToString();
    Result := SB.ToString();
  finally
    SB.Free();
    KeySB.Free();
  end;
end;

end.
