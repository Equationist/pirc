{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}

unit blaise.codegen.pir;

{ Blaise ICodeGen -> PIR v1.0.0 HIR backend adapter.

  Implements upstream Blaise's blaise.codegen.ICodeGen interface directly
  against the unmodified upstream Blaise AST and symbol table (uAST,
  uSymbolTable, blaise.codegen), lowering typed Blaise programs and units
  into portable PIR v1.0.0 HIR text consumable by pirc. }

interface

uses
  SysUtils, Classes, contnrs, strutils,
  uAST, uSymbolTable, uDebugFacts, uStrCompat,
  blaise.codegen, blaise.codegen.target,
  blaise.pir.writer, blaise.pir.types;

type
  EPIRCodeGenError = class(Exception);

  TLocalSlot = class
  public
    Name:            string;
    SlotReg:         string;   { PIR %reg of alloca.ptr in .entry }
    [Unretained] TypeDesc: TTypeDesc;
    IsIndirect:      Boolean;  { slot holds a ptr to the real storage }
    IsWeak:          Boolean;
    IsUnretained:    Boolean;
    IsParam:         Boolean;
    IsVarParam:      Boolean;
    IsConstParam:    Boolean;
    IsOpenArrayHigh: Boolean;
    SkipRelease:     Boolean;
  end;

  TLoopFrame = class
  public
    ContinueLabel: string;
    BreakLabel:    string;
    TryDepth:      Int;
  end;

  TSwitchArm = class
  public
    LoVal:     Int64;
    HiVal:     Int64;
    IsRange:   Boolean;
    TargetLbl: string;
  end;

  TCodeGenPIR = class(TObject, ICodeGen)
  private
    FW:             TPIRWriter;
    FSymTable:      TSymbolTable;  { not owned }
    FDebugMode:     Boolean;
    FSeparateCompile: Boolean;
    FEmitLocs:      Boolean;
    FSourceFilePath: string;
    FSourceFileId:  Int;
    FLastLocLine:   Int;
    FRequiredLibs:  TStringList;

    { Whole-program / multi-unit tracking }
    FCurrentUnitName:    string;
    FProgramName:        string;
    FEmittedSystemDefs:  Boolean;
    FEmittedGenericFuncs: TStringList;
    FEmittedGenericTypes: TStringList;
    FEmittedClassMeta:    TStringList;
    FEmittedIntfMeta:     TStringList;
    FEmittedFuncSyms:     TStringList;
    FOwnModuleVars:       TStringList;
    FUnitInits:           TStringList;
    FUnitFinis:           TStringList;

    { Per-function emission state }
    FCurDecl:         TMethodDecl;
    FCurOwnerClass:   TRecordTypeDesc;
    FCurRetType:      TTypeDesc;
    FCurRetIsAgg:     Boolean;
    FCurSretParam:    string;
    FCurSelfSlot:     string;
    FCurEnvSlot:      string;
    FCurEpilogueLbl:  string;
    FCurDbgScope:     string;
    FEntryAllocas:    TStringBuilder;
    FFuncBody:        TStringBuilder;
    FBlockTerminated: Boolean;
    FLocals:          TObjectList;  { owned TLocalSlot }
    FLoops:           TObjectList;  { owned TLoopFrame }
    FFinallyBodies:   TObjectList;  { non-owning stack of active try regions (TCompoundStmt or nil) }
    FActiveExcSlots:  TStringList;  { stack of per-except-handler saved exception slot regs }

    { ---- low-level PIR instruction helpers ---- }
    procedure EmitI(const AInst: string);
    procedure EmitL(const ALabel: string);
    procedure EmitLoc(ALine, ACol: Int);
    function  EnsureDbgCU: string;
    function  EnsureDbgType(AType: TTypeDesc): string;
    procedure EmitDbgVarDeclare(const AName: string; AType: TTypeDesc; const ASlotReg: string;
                                ALine, AArgIdx: Int; AIsIndirect: Boolean);
    function  EmitCopy(const APirTy, AVal: string): string;
    procedure EnsureOpenBlock;
    function  AllocSlot(ASize, AAlign: Int; const APrefix: string = 's'): string;
    procedure EmitZeroMem(const APtrReg: string; ASize, AAlign: Int);
    procedure EmitCopyMem(const ADstReg, ASrcReg: string; ASize, AAlign: Int);

    { ---- local variable / env / global address resolution ---- }
    function  FindLocal(const AName: string): TLocalSlot;
    function  AddLocal(const AName: string; AType: TTypeDesc; AIndirect: Boolean = False): TLocalSlot;
    function  FindEnvField(const AName: string; out AEnvSlotReg: string; out AField: TFieldInfo): Boolean;
    function  HasSelfPtr: Boolean;
    function  LoadSelfPtr: string;
    function  CurSelfAlign: Int;
    function  LocalAddr(ASlot: TLocalSlot): string;
    function  GlobalAddr(const AName, AOwnerUnit: string): string;
    function  VarAddr(const AName: string; AIsGlobal: Boolean; const AOwnerUnit: string): string;
    function  CoerceScalar(const AVal: string; ASrcTy, ADstTy: TTypeDesc): string;
    function  CoerceToI8Bool(const AVal: string; ASrcTy: TTypeDesc): string;
    function  CoerceIntWidth(const AVal, ASrcPirTy, ADstPirTy: string; AUnsigned: Boolean): string;
    function  LoadScalar(const APtr: string; AType: TTypeDesc): string;
    function  LoadScalarAlign(const APtr: string; AType: TTypeDesc; AAlign: Int): string;
    procedure StoreScalar(const AVal, APtr: string; AType: TTypeDesc);
    procedure StoreScalarAlign(const AVal, APtr: string; AType: TTypeDesc; AAlign: Int);
    function  EmitStringLitPtr(const AText: string): string;

    { ---- runtime extern declarations ---- }
    procedure DeclRt(const ASym, ASig: string);
    procedure EmitCallVoid(const ASym, ASig, AArgs: string);
    function  EmitCallVal(const ASym, ASig, ARetTy, AArgs: string): string;

    { ---- ARC helpers ---- }
    procedure EmitRetainVal(const AVal: string; AType: TTypeDesc);
    procedure EmitReleaseVal(const AVal: string; AType: TTypeDesc);
    procedure EmitRetainAt(const AAddr: string; AType: TTypeDesc; AAlign: Int = 0);
    procedure EmitReleaseAt(const AAddr: string; AType: TTypeDesc; AZero: Boolean = True; AAlign: Int = 0);
    procedure EmitRecordFieldRetains(ARec: TRecordTypeDesc; const ABasePtr: string; ABaseAlign: Int = 0);
    procedure EmitRecordFieldReleases(ARec: TRecordTypeDesc; const ABasePtr: string; AZero: Boolean; ABaseAlign: Int = 0);
    procedure EmitStaticArrayArcLoop(AArr: TStaticArrayTypeDesc; const ABasePtr: string;
                                     ARetain, AZero: Boolean; ABaseAlign: Int = 0);
    procedure EmitManagedCopy(const ADstPtr, ASrcPtr: string; AType: TTypeDesc; AReleaseOldDst: Boolean;
                              ADstAlign: Int = 0; ASrcAlign: Int = 0);
    procedure EmitStoreManagedScalar(const ADstPtr, ANewVal: string; AType: TTypeDesc;
                                     ANewIsOwned, AIsWeak, AIsUnretained: Boolean; AAlign: Int = 8);
    function  AggExprOwnsRef(AExpr: TASTExpr; ADstType: TTypeDesc): Boolean;
    procedure EmitAssignAgg(const ADstPtr: string; ADstType: TTypeDesc; AExpr: TASTExpr;
                            ADstAlign: Int; AIsUnretained: Boolean);
    procedure FlushTempReleases(ARelRegs: TStringList; ARelTypes: TObjectList; ARelKinds: TStringList);
    procedure EmitScopeExitReleases;
    procedure EmitGlobalZeroDecl(const ALinkKw, ASegKw, ASym: string; AType: TTypeDesc);
    procedure EmitGlobalRecordInitDecl(const ALinkKw, ASegKw, ASym: string; AType: TTypeDesc;
                                       AImage: TStringList);
    procedure EmitDynAggElemHook(AElemType: TTypeDesc; const AHookSym: string);
    function  EmitDynElemHookArg(AElemType: TTypeDesc): string;
    procedure EmitDiscardCallResult(const ASretBuf, ARetVal: string; ARetType: TTypeDesc);
    procedure PushLoop(const AContinueLbl, ABreakLbl: string);
    procedure EmitExcUnwindTo(ATargetDepth: Int);
    procedure ResetModuleState;

    { ---- type metadata / vtable / typeinfo / itab / cleanup emission ---- }
    procedure EmitSystemClassDefs;
    procedure EmitFieldCleanupFunc(ART: TRecordTypeDesc; const ABaseSym: string; AWeak: Boolean);
    procedure EmitItabVirtualThunk(const AThunkSym: string; AIntf: TInterfaceTypeDesc;
                                   AMethIdx, AVSlot: Int; ARetType: TTypeDesc; AWeak: Boolean);
    procedure EmitClassMetadata(ART: TRecordTypeDesc; ACD: TClassTypeDef; AWeak: Boolean);
    procedure EmitInterfaceMetadata(AIT: TInterfaceTypeDesc; AWeak: Boolean);
    procedure EmitBlockTypesAndData(ABlock: TBlock; AWeak: Boolean);
    procedure EmitArrayConstData(ACD: TConstDecl; AResolvedArrType: TTypeDesc = nil);
    procedure EmitJumboSetConstData(ACD: TConstDecl);
    procedure EmitGlobalVars(ABlock: TBlock; AExport: Boolean);
    procedure EmitExternalDecls(ABlock: TBlock);
    procedure EmitGenericInstances(AGenClasses, AGenRecs, AGenIntfs, AGenFuncs, AGenMeths: TObjectList);
    procedure EmitClassMethods(ART: TRecordTypeDesc; ACD: TClassTypeDef; AWeak: Boolean);
    procedure EmitRecordMethods(ART: TRecordTypeDesc; ARD: TRecordTypeDef; AWeak: Boolean);
    procedure EmitGlobalInitAssigns(ABlock: TBlock);
    procedure EmitGlobalReleases(ABlock: TBlock);

    { ---- function emission ---- }
    procedure EmitFunctionDef(ADecl: TMethodDecl; AOwnerClass: TRecordTypeDesc; AWeak: Boolean);
    procedure EmitProgramTeardown(AProg: TProgram);
    procedure EmitMainFunction(AProg: TProgram);
    procedure EmitUnitInitFini(AUnit: TUnit);

    { ---- l-value / address & expression emission ---- }
    function  EmitLValueAddr(AExpr: TASTExpr; out AOutType: TTypeDesc): string;
    function  EmitLValueAddrAlign(AExpr: TASTExpr; out AOutType: TTypeDesc; out AOutAlign: Int): string;
    function  EmitRawMemPtr(AExpr: TASTExpr): string;
    function  EmitExpr(AExpr: TASTExpr): string;
    procedure EmitExprInto(AExpr: TASTExpr; const ADstPtr: string; ADstType: TTypeDesc);
    function  EmitIdentExpr(AE: TIdentExpr): string;
    function  EmitFieldAccessExpr(AE: TFieldAccessExpr): string;
    function  EmitBinaryExpr(AE: TBinaryExpr): string;
    function  EmitStringSubscriptExpr(AE: TStringSubscriptExpr): string;
    function  EmitFuncCallExpr(AE: TFuncCallExpr; const ASretPtr: string = ''): string;
    function  EmitMethodCallExpr(AE: TMethodCallExpr; const ASretPtr: string = ''): string;
    function  EmitIndirectCallExpr(AE: TIndirectFuncCallExpr; const ASretPtr: string = ''): string;
    function  EmitInheritedCallExpr(AE: TInheritedCallExpr; const ASretPtr: string = ''): string;
    function  EmitAnonMethodExpr(AE: TAnonMethodExpr; const ADstPtr: string): string;
    function  EmitArrayLiteralExpr(AE: TArrayLiteralExpr; const ADstPtr: string): string;
    function  EmitBuiltinFuncExpr(AE: TFuncCallExpr; out AHandled: Boolean): string;
    procedure EmitOpenArrayArg(AArgExpr: TASTExpr; AParamType: TTypeDesc;
                               out APtrVal, AHiVal: string;
                               ARelRegs: TStringList = nil; ARelTypes: TObjectList = nil;
                               ARelKinds: TStringList = nil);
    function  EmitDirectCall(ADecl: TMethodDecl; const ASelfPtr, AEnvPtr, ASretPtr: string;
                             AArgs: TObjectList; AIsVirtual: Boolean = False;
                             AVSlot: Int = -1; AIntfItabPtr: string = '';
                             AIntfSlot: Int = -1; AIntfDesc: TInterfaceTypeDesc = nil;
                             AIntfMethIdx: Int = -1): string;
    function  EmitProcVarCall(const ACalleePtr: string; AProcType: TProceduralTypeDesc;
                              const ASretPtr: string; AArgs: TObjectList): string;
    function  EmitReceiverPtr(const AObjName: string; AObjExpr: TASTExpr;
                              AIsGlobal, AIsVarParam, AIsImplicitSelf: Boolean;
                              AImplBase: TFieldInfo; AClassType: TTypeDesc): string;
    procedure EmitClassToIntf(const AObjPtr: string; ATargetIntf: TInterfaceTypeDesc;
                              const ADstPtr: string; AAddRef: Boolean);

    { ---- statement emission ---- }
    procedure EmitStmt(AStmt: TASTStmt);
    procedure EmitCompoundStmt(AStmt: TCompoundStmt);
    procedure EmitAssignment(AStmt: TAssignment);
    procedure EmitSubscriptStoreAt(const ABasePtr: string; AContainerTy: TTypeDesc;
                                   AIdxExpr, AValExpr: TASTExpr);
    procedure EmitFieldAssignment(AStmt: TFieldAssignment);
    procedure EmitStaticSubscriptAssign(AStmt: TStaticSubscriptAssign);
    procedure EmitPointerWriteStmt(AStmt: TPointerWriteStmt);
    procedure EmitIfStmt(AStmt: TIfStmt);
    procedure EmitWhileStmt(AStmt: TWhileStmt);
    procedure EmitRepeatStmt(AStmt: TRepeatStmt);
    procedure EmitForStmt(AStmt: TForStmt);
    procedure EmitForInStmt(AStmt: TForInStmt);
    procedure EmitCaseStmt(AStmt: TCaseStmt);
    procedure EmitTryFinallyStmt(AStmt: TTryFinallyStmt);
    procedure EmitTryExceptStmt(AStmt: TTryExceptStmt);
    procedure EmitRaiseStmt(AStmt: TRaiseStmt);
    procedure EmitExitStmt(AStmt: TExitStmt);
    procedure EmitVarDeclStmt(AStmt: TVarDeclStmt);
    procedure EmitProcCallStmt(AStmt: TProcCall);
    procedure EmitMethodCallStmt(AStmt: TMethodCallStmt);
    procedure EmitInheritedCallStmt(AStmt: TInheritedCallStmt);
    procedure EmitWriteCall(ACall: TProcCall; ANewline: Boolean);
    function  EmitBuiltinProcStmt(ACall: TProcCall): Boolean;
  public
    constructor Create;
    destructor Destroy; override;

    { PIR-specific configuration }
    procedure SetTargetTriple(const ATriple: string);
    procedure SetSourceFile(const APath: string);
    procedure SetEmitLocs(AEnabled: Boolean);
    procedure SetSeparateCompile(AEnabled: Boolean);

    { ICodeGen implementation }
    procedure Generate(AProg: TProgram);
    procedure GenerateUnit(AUnit: TUnit);
    procedure SetSymbolTable(ASymTable: TSymbolTable);
    procedure SetDebugMode(AEnabled: Boolean);
    procedure SetOpdfMode(AEnabled: Boolean);
    function  GetDebugFacts: TDbgFacts;
    procedure AppendUnit(AUnit: TUnit);
    procedure AppendProgram(AProg: TProgram);
    procedure NoteDepInitUnit(const AUnitName: string; AHasInit: Boolean);
    procedure NoteDepFiniUnit(const AUnitName: string; AHasFini: Boolean);
    function  GetOutput: string;
    function  GetRequiredLibs: TStringList;
  end;

implementation

{ ------------------------------------------------------------------ }
{ Constructor / Destructor / Configuration                            }
{ ------------------------------------------------------------------ }

constructor TCodeGenPIR.Create;
begin
  inherited Create();
  FW := TPIRWriter.Create();
  FSymTable := nil;
  FDebugMode := False;
  FSeparateCompile := False;
  FEmitLocs := False;
  FSourceFileId := -1;
  FLastLocLine := -1;
  FRequiredLibs := TStringList.Create();
  FEmittedSystemDefs := False;
  FEmittedGenericFuncs := TStringList.Create();
  FEmittedGenericFuncs.CaseSensitive := True;
  FEmittedGenericTypes := TStringList.Create();
  FEmittedGenericTypes.CaseSensitive := True;
  FEmittedClassMeta := TStringList.Create();
  FEmittedClassMeta.CaseSensitive := True;
  FEmittedIntfMeta := TStringList.Create();
  FEmittedIntfMeta.CaseSensitive := True;
  FEmittedFuncSyms := TStringList.Create();
  FEmittedFuncSyms.CaseSensitive := True;
  FOwnModuleVars := TStringList.Create();
  FOwnModuleVars.CaseSensitive := False;
  FUnitInits := TStringList.Create();
  FUnitFinis := TStringList.Create();
  FCurDbgScope := '';
  FEntryAllocas := nil;
  FFuncBody := nil;
  FLocals := nil;
  FLoops := nil;
  FFinallyBodies := nil;
  FActiveExcSlots := nil;
end;

destructor TCodeGenPIR.Destroy;
begin
  FW.Free();
  FRequiredLibs.Free();
  FEmittedGenericFuncs.Free();
  FEmittedGenericTypes.Free();
  FEmittedClassMeta.Free();
  FEmittedIntfMeta.Free();
  FEmittedFuncSyms.Free();
  FOwnModuleVars.Free();
  FUnitInits.Free();
  FUnitFinis.Free();
  if FEntryAllocas <> nil then FEntryAllocas.Free();
  if FFuncBody <> nil then FFuncBody.Free();
  if FLocals <> nil then FLocals.Free();
  if FLoops <> nil then FLoops.Free();
  if FFinallyBodies <> nil then FFinallyBodies.Free();
  if FActiveExcSlots <> nil then FActiveExcSlots.Free();
  inherited Destroy();
end;

procedure TCodeGenPIR.SetTargetTriple(const ATriple: string);
begin
  FW.SetTargetTriple(ATriple);
end;

procedure TCodeGenPIR.SetSourceFile(const APath: string);
begin
  FSourceFilePath := APath;
  if APath <> '' then
    FSourceFileId := FW.AddSourceFile(APath)
  else
    FSourceFileId := -1;
end;

procedure TCodeGenPIR.SetEmitLocs(AEnabled: Boolean);
begin
  FEmitLocs := AEnabled;
end;

procedure TCodeGenPIR.SetSeparateCompile(AEnabled: Boolean);
begin
  FSeparateCompile := AEnabled;
end;

procedure TCodeGenPIR.SetSymbolTable(ASymTable: TSymbolTable);
begin
  FSymTable := ASymTable;
end;

procedure TCodeGenPIR.SetDebugMode(AEnabled: Boolean);
begin
  FDebugMode := AEnabled;
end;

procedure TCodeGenPIR.SetOpdfMode(AEnabled: Boolean);
begin
  { PIR uses structured `loc` directives rather than OPDF assembly sections. }
  if AEnabled then
    FEmitLocs := True;
end;

function TCodeGenPIR.GetDebugFacts: TDbgFacts;
begin
  Result := nil;
end;

function TCodeGenPIR.GetRequiredLibs: TStringList;
begin
  Result := FRequiredLibs;
end;

procedure TCodeGenPIR.NoteDepInitUnit(const AUnitName: string; AHasInit: Boolean);
var
  Sym: string;
begin
  if AHasInit then
  begin
    Sym := CodegenMangle(AUnitName) + '_init';
    if FUnitInits.IndexOf(Sym) < 0 then
    begin
      FUnitInits.Add(Sym);
      DeclRt(Sym, '() : void, cc "c"');
    end;
  end;
end;

procedure TCodeGenPIR.NoteDepFiniUnit(const AUnitName: string; AHasFini: Boolean);
var
  Sym: string;
begin
  if AHasFini then
  begin
    Sym := CodegenMangle(AUnitName) + '_fini';
    if FUnitFinis.IndexOf(Sym) < 0 then
    begin
      FUnitFinis.Add(Sym);
      DeclRt(Sym, '() : void, cc "c"');
    end;
  end;
end;

function TCodeGenPIR.GetOutput: string;
begin
  Result := FW.BuildOutput();
end;

{ ------------------------------------------------------------------ }
{ Low-level PIR emitter helpers                                       }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitI(const AInst: string);
begin
  if FBlockTerminated then
    EnsureOpenBlock();
  FFuncBody.Append('    ');
  FFuncBody.Append(AInst);
  FFuncBody.Append(#10);
end;

procedure TCodeGenPIR.EmitL(const ALabel: string);
begin
  FFuncBody.Append(ALabel);
  FFuncBody.Append(':'#10);
  FBlockTerminated := False;
  FLastLocLine := -1;
end;

procedure TCodeGenPIR.EmitLoc(ALine, ACol: Int);
var
  C: Int;
begin
  if (not FEmitLocs) or (FSourceFileId < 0) or (ALine <= 0) then Exit;
  if ALine = FLastLocLine then Exit;
  FLastLocLine := ALine;
  C := ACol;
  if C <= 0 then C := 1;
  if FCurDbgScope <> '' then
    EmitI('.loc ' + IntToStr(FSourceFileId) + ', ' + IntToStr(ALine) + ', ' + IntToStr(C) +
          ', scope ' + FCurDbgScope)
  else
    EmitI('.loc ' + IntToStr(FSourceFileId) + ', ' + IntToStr(ALine) + ', ' + IntToStr(C));
end;

function DirNameOfPath(const APath: string): string;
var
  I: Int;
begin
  Result := '.';
  for I := Length(APath) - 1 downto 0 do
    if (StrAt(APath, I) = Ord('/')) or (StrAt(APath, I) = Ord('\')) then
    begin
      if I = 0 then Result := '/'
      else Result := Copy(APath, 0, I);
      Exit;
    end;
end;

function TCodeGenPIR.EnsureDbgCU: string;
var
  DirPath: string;
begin
  if (not FEmitLocs) or (FSourceFileId < 0) then Exit('');
  Result := '!cu0';
  DirPath := DirNameOfPath(FSourceFilePath);
  FW.DeclareDbg(Result,
    '.dbg_cu !cu0, producer="blaise-pir 1.0", lang="pascal", dir="' +
    PirEscapeStr(DirPath) + '", opt=0');
end;

function TCodeGenPIR.EnsureDbgType(AType: TTypeDesc): string;
var
  NameStr, EncStr: string;
  Bits: Int;
begin
  Result := '!dt_ptr';
  NameStr := 'Pointer';
  Bits := 64;
  EncStr := 'address';
  if AType <> nil then
  begin
    case AType.Kind of
      tyInt8:     begin Result := '!dt_i8';   NameStr := 'Int8';    Bits := 8;  EncStr := 'signed';   end;
      tyByte:     begin Result := '!dt_u8';   NameStr := 'Byte';    Bits := 8;  EncStr := 'unsigned'; end;
      tyBoolean:  begin Result := '!dt_bool'; NameStr := 'Boolean'; Bits := 8;  EncStr := 'bool';     end;
      tySmallInt: begin Result := '!dt_i16';  NameStr := 'Int16';   Bits := 16; EncStr := 'signed';   end;
      tyWord:     begin Result := '!dt_u16';  NameStr := 'UInt16';  Bits := 16; EncStr := 'unsigned'; end;
      tyInteger,
      tyEnum:     begin Result := '!dt_i32';  NameStr := 'Int32';   Bits := 32; EncStr := 'signed';   end;
      tyUInt32:   begin Result := '!dt_u32';  NameStr := 'UInt32';  Bits := 32; EncStr := 'unsigned'; end;
      tyInt64:    begin Result := '!dt_i64';  NameStr := 'Int64';   Bits := 64; EncStr := 'signed';   end;
      tyUInt64:   begin Result := '!dt_u64';  NameStr := 'UInt64';  Bits := 64; EncStr := 'unsigned'; end;
      tySingle:   begin Result := '!dt_f32';  NameStr := 'Single';  Bits := 32; EncStr := 'float';    end;
      tyDouble:   begin Result := '!dt_f64';  NameStr := 'Double';  Bits := 64; EncStr := 'float';    end;
      tySet:
        if not TSetTypeDesc(AType).IsJumbo() then
        begin
          if TSetTypeDesc(AType).BitCount <= 32 then
          begin Result := '!dt_u32'; NameStr := 'UInt32'; Bits := 32; EncStr := 'unsigned'; end
          else
          begin Result := '!dt_u64'; NameStr := 'UInt64'; Bits := 64; EncStr := 'unsigned'; end;
        end;
    end;
  end;
  FW.DeclareDbg(Result,
    '.dbg_base ' + Result + ', name="' + NameStr + '", bits=' + IntToStr(Bits) + ', enc=' + EncStr);
end;

procedure TCodeGenPIR.EmitDbgVarDeclare(const AName: string; AType: TTypeDesc; const ASlotReg: string;
                                        ALine, AArgIdx: Int; AIsIndirect: Boolean);
var
  VarId, TyId, DeclLine: string;
  Ln: Int;
begin
  if (not FEmitLocs) or (FSourceFileId < 0) or (FCurDbgScope = '') or (AName = '') or (ASlotReg = '') then
    Exit;
  Ln := ALine;
  if Ln <= 0 then Ln := 1;
  TyId := EnsureDbgType(AType);
  VarId := FW.FreshDbgId('v');
  DeclLine := '.dbg_var ' + VarId + ', name="' + PirEscapeStr(AName) + '", type=' + TyId +
              ', file=' + IntToStr(FSourceFileId) + ', line=' + IntToStr(Ln) +
              ', scope=' + FCurDbgScope;
  if AArgIdx > 0 then
    DeclLine := DeclLine + ', arg=' + IntToStr(AArgIdx);
  FW.DeclareDbg(VarId, DeclLine);

  FEntryAllocas.Append('    .dbg_declare ');
  FEntryAllocas.Append(VarId);
  FEntryAllocas.Append(', ');
  FEntryAllocas.Append(ASlotReg);
  if AIsIndirect then
    FEntryAllocas.Append(', deref');
  FEntryAllocas.Append(#10);
end;

function TCodeGenPIR.EmitCopy(const APirTy, AVal: string): string;
begin
  Result := FW.FreshTmp('cp');
  EmitI(Result + ' = copy.' + APirTy + ' ' + AVal);
end;

procedure TCodeGenPIR.EnsureOpenBlock;
begin
  if FBlockTerminated then
    EmitL(FW.FreshLabel('dead'));
end;

function TCodeGenPIR.AllocSlot(ASize, AAlign: Int; const APrefix: string): string;
var
  Sz, Al: Int;
begin
  Sz := ASize;
  if Sz < 1 then Sz := 1;
  Al := AAlign;
  if Al < 1 then Al := 1;
  Result := FW.FreshTmp(APrefix);
  FEntryAllocas.Append('    ');
  FEntryAllocas.Append(Result);
  FEntryAllocas.Append(' = alloca.ptr ');
  FEntryAllocas.Append(IntToStr(Sz));
  FEntryAllocas.Append(', align ');
  FEntryAllocas.Append(IntToStr(Al));
  FEntryAllocas.Append(#10);
end;

procedure TCodeGenPIR.EmitZeroMem(const APtrReg: string; ASize, AAlign: Int);
var
  Al: Int;
begin
  if ASize <= 0 then Exit;
  Al := AAlign;
  if Al < 1 then Al := 1;
  if (ASize = 8) and (Al >= 8) then
    EmitI('store.i64 0, ' + APtrReg + ', align 8')
  else if (ASize = 4) and (Al >= 4) then
    EmitI('store.i32 0, ' + APtrReg + ', align 4')
  else if (ASize = 2) and (Al >= 2) then
    EmitI('store.i16 0, ' + APtrReg + ', align 2')
  else if ASize = 1 then
    EmitI('store.i8 0, ' + APtrReg + ', align 1')
  else
    EmitI('memset ' + APtrReg + ', 0, ' + IntToStr(ASize) + ', align ' + IntToStr(Al));
end;

procedure TCodeGenPIR.EmitCopyMem(const ADstReg, ASrcReg: string; ASize, AAlign: Int);
var
  Al: Int;
begin
  if ASize <= 0 then Exit;
  Al := AAlign;
  if Al < 1 then Al := 1;
  EmitI('memcpy ' + ADstReg + ', ' + ASrcReg + ', ' + IntToStr(ASize) + ', align ' + IntToStr(Al));
end;

procedure TCodeGenPIR.DeclRt(const ASym, ASig: string);
begin
  FW.DeclareExternFunc(ASym, ASig);
end;

procedure TCodeGenPIR.EmitCallVoid(const ASym, ASig, AArgs: string);
begin
  DeclRt(ASym, ASig);
  EmitI('call ' + PirSym(ASym) + '(' + AArgs + ')');
end;

function TCodeGenPIR.EmitCallVal(const ASym, ASig, ARetTy, AArgs: string): string;
begin
  DeclRt(ASym, ASig);
  Result := FW.FreshTmp('r');
  EmitI(Result + ' = call ' + PirSym(ASym) + '(' + AArgs + ')');
end;

{ ------------------------------------------------------------------ }
{ Local slots, environments, globals, scalar conversions              }
{ ------------------------------------------------------------------ }

function TCodeGenPIR.FindLocal(const AName: string): TLocalSlot;
var
  I: Int;
  S: TLocalSlot;
begin
  Result := nil;
  if FLocals = nil then Exit;
  for I := FLocals.Count - 1 downto 0 do
  begin
    S := TLocalSlot(FLocals.Items[I]);
    if SameText(S.Name, AName) then
      Exit(S);
  end;
end;

function TCodeGenPIR.AddLocal(const AName: string; AType: TTypeDesc; AIndirect: Boolean): TLocalSlot;
begin
  Result := TLocalSlot.Create();
  Result.Name := AName;
  Result.TypeDesc := AType;
  Result.IsIndirect := AIndirect;
  if AIndirect then
    Result.SlotReg := AllocSlot(8, 8, 'v')
  else
    Result.SlotReg := AllocSlot(PirTypeByteSize(AType), PirTypeAlign(AType), 'v');
  FLocals.Add(Result);
end;

function TCodeGenPIR.FindEnvField(const AName: string; out AEnvSlotReg: string;
                                  out AField: TFieldInfo): Boolean;
var
  ERec: TRecordTypeDesc;
  I: Int;
  BRec: TRecordTypeDesc;
  Slot: TLocalSlot;
begin
  Result := False;
  AEnvSlotReg := '';
  AField := nil;
  if FCurDecl = nil then Exit;
  if (FCurDecl.EnvType <> nil) and (FCurEnvSlot <> '') then
  begin
    ERec := TRecordTypeDesc(FCurDecl.EnvType);
    AField := ERec.FindField(AName);
    if AField <> nil then
    begin
      AEnvSlotReg := FCurEnvSlot;
      Exit(True);
    end;
  end;
  if FCurDecl.BlockEnvTypes <> nil then
  begin
    for I := 0 to FCurDecl.BlockEnvTypes.Count - 1 do
    begin
      BRec := TRecordTypeDesc(FCurDecl.BlockEnvTypes.Items[I]);
      if BRec <> nil then
      begin
        AField := BRec.FindField(AName);
        if AField <> nil then
        begin
          Slot := FindLocal('__envp_b' + IntToStr(I));
          if Slot <> nil then
          begin
            AEnvSlotReg := Slot.SlotReg;
            Exit(True);
          end;
        end;
      end;
    end;
  end;
end;

function TCodeGenPIR.HasSelfPtr: Boolean;
var
  EnvSlot: string;
  FInfo: TFieldInfo;
begin
  Result := (FCurSelfSlot <> '') or FindEnvField('Self', EnvSlot, FInfo);
end;

function TCodeGenPIR.LoadSelfPtr: string;
var
  EnvSlot, EnvPtr, FieldPtr: string;
  FInfo: TFieldInfo;
begin
  if FCurSelfSlot <> '' then
  begin
    Result := FW.FreshTmp('sp');
    EmitI(Result + ' = load.ptr ' + FCurSelfSlot + ', align 8');
    Exit;
  end;
  if FindEnvField('Self', EnvSlot, FInfo) then
  begin
    EnvPtr := FW.FreshTmp('ep');
    EmitI(EnvPtr + ' = load.ptr ' + EnvSlot + ', align 8');
    if FInfo.Offset = 0 then
      FieldPtr := EnvPtr
    else
    begin
      FieldPtr := FW.FreshTmp('ef');
      EmitI(FieldPtr + ' = ptr_add.i64 ' + EnvPtr + ', ' + IntToStr(FInfo.Offset) + ' [inbounds]');
    end;
    if (FInfo.TypeDesc <> nil) and IsAggType(FInfo.TypeDesc) then
      Exit(FieldPtr);
    Result := FW.FreshTmp('sp');
    EmitI(Result + ' = load.ptr ' + FieldPtr + ', align 8');
    Exit;
  end;
  raise EPIRCodeGenError.Create('Implicit Self referenced outside method or Self-capturing closure');
end;

function TCodeGenPIR.CurSelfAlign: Int;
var
  EnvSlot: string;
  FInfo: TFieldInfo;
  Slot: TLocalSlot;
begin
  if FCurOwnerClass <> nil then
  begin
    if FCurOwnerClass.Kind = tyClass then Exit(8);
    Exit(PirTypeAlign(FCurOwnerClass));
  end;
  Slot := FindLocal('Self');
  if (Slot <> nil) and (Slot.TypeDesc <> nil) then
  begin
    if Slot.TypeDesc.Kind = tyClass then Exit(8);
    Exit(PirTypeAlign(Slot.TypeDesc));
  end;
  if FindEnvField('Self', EnvSlot, FInfo) and (FInfo.TypeDesc <> nil) then
  begin
    if FInfo.TypeDesc.Kind = tyClass then Exit(8);
    Exit(PirTypeAlign(FInfo.TypeDesc));
  end;
  Result := 8;
end;

function TCodeGenPIR.LocalAddr(ASlot: TLocalSlot): string;
begin
  if ASlot.IsIndirect then
  begin
    Result := FW.FreshTmp('vp');
    EmitI(Result + ' = load.ptr ' + ASlot.SlotReg + ', align 8');
  end
  else
    Result := ASlot.SlotReg;
end;

function TCodeGenPIR.GlobalAddr(const AName, AOwnerUnit: string): string;
var
  Sym: string;
begin
  Sym := GlobalSymFor(AName, AOwnerUnit, FCurrentUnitName, FProgramName, FSymTable, FOwnModuleVars);
  Result := FW.FreshTmp('ga');
  EmitI(Result + ' = addr ' + PirSym(Sym));
end;

function TCodeGenPIR.VarAddr(const AName: string; AIsGlobal: Boolean; const AOwnerUnit: string): string;
var
  Slot: TLocalSlot;
  EnvSlot: string;
  FInfo: TFieldInfo;
  EnvPtr: string;
begin
  if not AIsGlobal then
  begin
    if FindEnvField(AName, EnvSlot, FInfo) then
    begin
      EnvPtr := FW.FreshTmp('ep');
      EmitI(EnvPtr + ' = load.ptr ' + EnvSlot + ', align 8');
      if FInfo.Offset = 0 then
        Exit(EnvPtr);
      Result := FW.FreshTmp('ef');
      EmitI(Result + ' = ptr_add.i64 ' + EnvPtr + ', ' + IntToStr(FInfo.Offset) + ' [inbounds]');
      Exit;
    end;
    Slot := FindLocal(AName);
    if Slot <> nil then
      Exit(LocalAddr(Slot));
  end;
  Result := GlobalAddr(AName, AOwnerUnit);
end;

function IntWidthBits(const APirTy: string): Int;
begin
  if APirTy = 'i8' then Result := 8
  else if APirTy = 'i16' then Result := 16
  else if APirTy = 'i32' then Result := 32
  else if APirTy = 'i64' then Result := 64
  else Result := 64;
end;

function FormatCastOperand(const AVal, ASrcPirTy: string): string;
begin
  if (Length(AVal) > 0) and (StrAt(AVal, 0) = Ord('%')) then
    Result := AVal
  else if Pos(':', AVal) >= 0 then
    Result := AVal
  else
    Result := AVal + ': ' + ASrcPirTy;
end;

function FitsInSwitchType(AVal: Int64; const APirTy: string; AUnsigned: Boolean): Boolean;
begin
  if AUnsigned then
  begin
    if AVal < 0 then Exit(False);
    if APirTy = 'i8' then Exit(AVal <= 255);
    if APirTy = 'i16' then Exit(AVal <= 65535);
    if APirTy = 'i32' then Exit(AVal <= Int64(2147483647) * 2 + 1);
    if APirTy = 'i64' then Exit(True);
    Exit(False);
  end
  else
  begin
    if APirTy = 'i8' then Exit((AVal >= -128) and (AVal <= 127));
    if APirTy = 'i16' then Exit((AVal >= -32768) and (AVal <= 32767));
    if APirTy = 'i32' then Exit((AVal >= Int64(-2147483647) - 1) and (AVal <= 2147483647));
    if APirTy = 'i64' then Exit(True);
    Exit(False);
  end;
end;

function TryEvalConstIntExpr(AExpr: TASTExpr; out AVal: Int64): Boolean;
var
  IL: TIntLiteral;
  SL: TStringLiteral;
  ID: TIdentExpr;
  FA: TFieldAccessExpr;
  NG: TNegExpr;
  SubVal: Int64;
begin
  AVal := 0;
  if AExpr = nil then Exit(False);
  if AExpr is TIntLiteral then
  begin
    IL := TIntLiteral(AExpr);
    if IL.IsUInt64 then Exit(False);
    AVal := IL.Value;
    Exit(True);
  end;
  if AExpr is TStringLiteral then
  begin
    SL := TStringLiteral(AExpr);
    if SL.IsCharCoerce then
    begin
      AVal := SL.CharOrdValue;
      Exit(True);
    end;
    Exit(False);
  end;
  if AExpr is TIdentExpr then
  begin
    ID := TIdentExpr(AExpr);
    if ID.IsConstant and (ID.LoweredExpr = nil) then
    begin
      if (ID.ResolvedType <> nil) and
         (ID.ResolvedType.IsString() or IsFloatScalarType(ID.ResolvedType) or IsJumboSetType(ID.ResolvedType)) then
        Exit(False);
      AVal := ID.ConstValue;
      Exit(True);
    end;
    Exit(False);
  end;
  if AExpr is TFieldAccessExpr then
  begin
    FA := TFieldAccessExpr(AExpr);
    if FA.IsConstant and (FA.LoweredSubscript = nil) then
    begin
      if (FA.ResolvedType <> nil) and
         (FA.ResolvedType.IsString() or IsFloatScalarType(FA.ResolvedType) or IsJumboSetType(FA.ResolvedType)) then
        Exit(False);
      AVal := FA.ConstValue;
      Exit(True);
    end;
    Exit(False);
  end;
  if AExpr is TNegExpr then
  begin
    NG := TNegExpr(AExpr);
    if (NG.LoweredCall = nil) and TryEvalConstIntExpr(NG.Expr, SubVal) then
    begin
      if SubVal >= Int64(-9223372036854775807) then
      begin
        AVal := -SubVal;
        Exit(True);
      end;
    end;
    Exit(False);
  end;
  Result := False;
end;

function TryLiteralImm(AExpr: TASTExpr; out AImm, APirTy: string): Boolean;
var
  IL: TIntLiteral;
  FL: TFloatLiteral;
  SL: TStringLiteral;
begin
  AImm := '';
  APirTy := '';
  if (AExpr = nil) or (AExpr.ResolvedType = nil) then Exit(False);
  APirTy := PirScalarType(AExpr.ResolvedType);
  if AExpr is TIntLiteral then
  begin
    IL := TIntLiteral(AExpr);
    if IL.IsUInt64 then Exit(False);
    if not FitsInSwitchType(IL.Value, APirTy, IsUnsignedIntType(AExpr.ResolvedType)) then
      Exit(False);
    AImm := IntToStr(IL.Value);
    Exit(True);
  end;
  if AExpr is TFloatLiteral then
  begin
    FL := TFloatLiteral(AExpr);
    AImm := FormatPirFloatLit(FL.Value);
    Exit(True);
  end;
  if AExpr is TStringLiteral then
  begin
    SL := TStringLiteral(AExpr);
    if SL.IsCharCoerce and FitsInSwitchType(SL.CharOrdValue, APirTy, IsUnsignedIntType(AExpr.ResolvedType)) then
    begin
      AImm := IntToStr(SL.CharOrdValue);
      Exit(True);
    end;
  end;
  Result := False;
end;

function TCodeGenPIR.CoerceIntWidth(const AVal, ASrcPirTy, ADstPirTy: string; AUnsigned: Boolean): string;
var
  Opnd: string;
begin
  if ASrcPirTy = ADstPirTy then Exit(AVal);
  Opnd := FormatCastOperand(AVal, ASrcPirTy);
  Result := FW.FreshTmp('c');
  if AUnsigned then
    EmitI(Result + ' = icvt_u.' + ADstPirTy + ' ' + Opnd)
  else
    EmitI(Result + ' = icvt_s.' + ADstPirTy + ' ' + Opnd);
end;

function TCodeGenPIR.CoerceToI8Bool(const AVal: string; ASrcTy: TTypeDesc): string;
var
  ST: string;
begin
  if (ASrcTy <> nil) and (ASrcTy.Kind = tyBoolean) then Exit(AVal);
  ST := PirScalarType(ASrcTy);
  Result := FW.FreshTmp('b');
  if ST = 'ptr' then
    EmitI(Result + ' = cmp_ne.ptr ' + AVal + ', null')
  else if (ST = 'f32') or (ST = 'f64') then
    EmitI(Result + ' = fcmp_une.' + ST + ' ' + AVal + ', 0.0')
  else
    EmitI(Result + ' = cmp_ne.' + ST + ' ' + AVal + ', 0');
end;

function TCodeGenPIR.CoerceScalar(const AVal: string; ASrcTy, ADstTy: TTypeDesc): string;
var
  ST, DT, WVal: string;
begin
  if (ASrcTy = nil) or (ADstTy = nil) then Exit(AVal);
  if IsAggType(ADstTy) then Exit(AVal);
  ST := PirScalarType(ASrcTy);
  DT := PirScalarType(ADstTy);
  if (ADstTy.Kind = tyBoolean) and (ASrcTy.Kind <> tyBoolean) then
    Exit(CoerceToI8Bool(AVal, ASrcTy));
  if ST = DT then Exit(AVal);
  { Float <-> Float }
  if ((ST = 'f32') or (ST = 'f64')) and ((DT = 'f32') or (DT = 'f64')) then
  begin
    Result := FW.FreshTmp('fc');
    if DT = 'f64' then EmitI(Result + ' = fpext.f64 ' + FormatCastOperand(AVal, ST))
    else EmitI(Result + ' = fptrunc.f32 ' + FormatCastOperand(AVal, ST));
    Exit;
  end;
  { Int -> Float }
  if ((DT = 'f32') or (DT = 'f64')) and ((ST = 'i8') or (ST = 'i16') or (ST = 'i32') or (ST = 'i64')) then
  begin
    Result := FW.FreshTmp('itf');
    if IsUnsignedIntType(ASrcTy) then
      EmitI(Result + ' = uitofp.' + DT + ' ' + FormatCastOperand(AVal, ST))
    else
      EmitI(Result + ' = sitofp.' + DT + ' ' + FormatCastOperand(AVal, ST));
    Exit;
  end;
  { Float -> Int }
  if ((ST = 'f32') or (ST = 'f64')) and ((DT = 'i8') or (DT = 'i16') or (DT = 'i32') or (DT = 'i64')) then
  begin
    Result := FW.FreshTmp('fti');
    if IsUnsignedIntType(ADstTy) then
      EmitI(Result + ' = fptoui.' + DT + ' ' + FormatCastOperand(AVal, ST))
    else
      EmitI(Result + ' = fptosi.' + DT + ' ' + FormatCastOperand(AVal, ST));
    Exit;
  end;
  { String -> Byte/Int (e.g. PChar[i] := Chr(0)) }
  if (ASrcTy <> nil) and ASrcTy.IsString() and ((DT = 'i8') or (DT = 'i16') or (DT = 'i32') or (DT = 'i64')) then
  begin
    Result := EmitCallVal('_OrdAt', '(%s: ptr, %i: i64) : i32, cc "c", signext', 'i32', AVal + ', 0');
    Exit(CoerceIntWidth(Result, 'i32', DT, IsUnsignedIntType(ADstTy)));
  end;
  { Ptr <-> Int }
  if (ST = 'ptr') and ((DT = 'i8') or (DT = 'i16') or (DT = 'i32') or (DT = 'i64')) then
  begin
    Result := FW.FreshTmp('pti');
    if (DT = 'i8') or (DT = 'i16') then
    begin
      EmitI(Result + ' = ptrtoint.i64 ' + FormatCastOperand(AVal, ST));
      Exit(CoerceIntWidth(Result, 'i64', DT, True));
    end;
    EmitI(Result + ' = ptrtoint.' + DT + ' ' + FormatCastOperand(AVal, ST));
    Exit;
  end;
  if (DT = 'ptr') and ((ST = 'i8') or (ST = 'i16') or (ST = 'i32') or (ST = 'i64')) then
  begin
    if (ST = 'i8') or (ST = 'i16') then
      WVal := CoerceIntWidth(AVal, ST, 'i64', IsUnsignedIntType(ASrcTy))
    else
      WVal := FormatCastOperand(AVal, ST);
    Result := FW.FreshTmp('itp');
    EmitI(Result + ' = inttoptr.ptr ' + WVal);
    Exit;
  end;
  { Int <-> Int }
  Result := CoerceIntWidth(AVal, ST, DT, IsUnsignedIntType(ASrcTy));
end;

function GcdAlign(ABaseAlign, AOffset, ATypeAlign: Int): Int;
begin
  Result := ABaseAlign;
  if Result < 1 then Result := 1;
  if (ATypeAlign > 0) and (ATypeAlign < Result) then
    Result := ATypeAlign;
  while (Result > 1) and ((AOffset mod Result) <> 0) do
    Result := Result div 2;
end;

function EffectiveFieldAlign(AType: TTypeDesc; AOffset: Int): Int;
begin
  Result := GcdAlign(PirTypeAlign(AType), AOffset, PirTypeAlign(AType));
end;

function TCodeGenPIR.LoadScalarAlign(const APtr: string; AType: TTypeDesc; AAlign: Int): string;
var
  PT: string;
  Al: Int;
begin
  PT := PirScalarType(AType);
  Al := AAlign;
  if Al < 1 then Al := 1;
  Result := FW.FreshTmp('ld');
  EmitI(Result + ' = load.' + PT + ' ' + APtr + ', align ' + IntToStr(Al));
end;

function TCodeGenPIR.LoadScalar(const APtr: string; AType: TTypeDesc): string;
begin
  Result := LoadScalarAlign(APtr, AType, PirTypeAlign(AType));
end;

procedure TCodeGenPIR.StoreScalarAlign(const AVal, APtr: string; AType: TTypeDesc; AAlign: Int);
var
  PT: string;
  Al: Int;
begin
  PT := PirScalarType(AType);
  Al := AAlign;
  if Al < 1 then Al := 1;
  EmitI('store.' + PT + ' ' + AVal + ', ' + APtr + ', align ' + IntToStr(Al));
end;

procedure TCodeGenPIR.StoreScalar(const AVal, APtr: string; AType: TTypeDesc);
begin
  StoreScalarAlign(AVal, APtr, AType, PirTypeAlign(AType));
end;

function TCodeGenPIR.EmitStringLitPtr(const AText: string): string;
var
  Sym, Base: string;
begin
  if Length(AText) = 0 then
    Exit('null');
  Sym := FW.InternBlaiseString(AText);
  Base := FW.FreshTmp('sb');
  EmitI(Base + ' = addr ' + PirSym(Sym));
  Result := FW.FreshTmp('sp');
  EmitI(Result + ' = ptr_add.i64 ' + Base + ', 24 [inbounds]');
end;

{ ------------------------------------------------------------------ }
{ ARC retain / release helpers                                        }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitRetainVal(const AVal: string; AType: TTypeDesc);
begin
  if AType = nil then Exit;
  if AType.IsString() then
    EmitCallVoid('_StringAddRef', '(%p: ptr) : void, cc "c"', AVal)
  else if AType.Kind = tyClass then
    EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', AVal)
  else if AType.Kind = tyDynArray then
    EmitCallVoid('_DynArrayAddRef', '(%p: ptr) : void, cc "c"', AVal);
end;

procedure TCodeGenPIR.EmitReleaseVal(const AVal: string; AType: TTypeDesc);
begin
  if AType = nil then Exit;
  if AType.IsString() then
    EmitCallVoid('_StringRelease', '(%p: ptr) : void, cc "c"', AVal)
  else if AType.Kind = tyClass then
    EmitCallVoid('_ClassRelease', '(%p: ptr) : void, cc "c"', AVal)
  else if AType.Kind = tyDynArray then
    EmitCallVoid('_DynArrayRelease', '(%p: ptr) : void, cc "c"', AVal);
end;

procedure TCodeGenPIR.EmitRetainAt(const AAddr: string; AType: TTypeDesc; AAlign: Int);
var
  V, EnvPtr: string;
  Al, PtrAl: Int;
begin
  if AType = nil then Exit;
  Al := AAlign;
  if Al <= 0 then Al := PirTypeAlign(AType);
  PtrAl := GcdAlign(Al, 0, 8);
  case ArcScopeExitReleaseKind(AType) of
    arkNone: Exit;
    arkString, arkClass, arkDynArray:
      begin
        V := FW.FreshTmp('rv');
        EmitI(V + ' = load.ptr ' + AAddr + ', align ' + IntToStr(PtrAl));
        EmitRetainVal(V, AType);
      end;
    arkIntf:
      begin
        V := FW.FreshTmp('io');
        EmitI(V + ' = load.ptr ' + AAddr + ', align ' + IntToStr(PtrAl));
        EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', V);
      end;
    arkRefEnv:
      begin
        EnvPtr := FW.FreshTmp('ep');
        EmitI(EnvPtr + ' = ptr_add.i64 ' + AAddr + ', 8 [inbounds]');
        V := FW.FreshTmp('ev');
        EmitI(V + ' = load.ptr ' + EnvPtr + ', align ' + IntToStr(GcdAlign(Al, 8, 8)));
        EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', V);
      end;
    arkAggregate:
      if AType.Kind = tyRecord then
        EmitRecordFieldRetains(TRecordTypeDesc(AType), AAddr, Al)
      else if AType.Kind = tyStaticArray then
        EmitStaticArrayArcLoop(TStaticArrayTypeDesc(AType), AAddr, True, False, Al);
  end;
end;

procedure TCodeGenPIR.EmitReleaseAt(const AAddr: string; AType: TTypeDesc; AZero: Boolean; AAlign: Int);
var
  V, EnvPtr: string;
  Al, PtrAl, PtrAl8: Int;
begin
  if AType = nil then Exit;
  Al := AAlign;
  if Al <= 0 then Al := PirTypeAlign(AType);
  PtrAl := GcdAlign(Al, 0, 8);
  case ArcScopeExitReleaseKind(AType) of
    arkNone: Exit;
    arkString, arkClass, arkDynArray:
      begin
        V := FW.FreshTmp('rv');
        EmitI(V + ' = load.ptr ' + AAddr + ', align ' + IntToStr(PtrAl));
        if AZero then
          EmitI('store.ptr null, ' + AAddr + ', align ' + IntToStr(PtrAl));
        EmitReleaseVal(V, AType);
      end;
    arkIntf:
      begin
        V := FW.FreshTmp('io');
        EmitI(V + ' = load.ptr ' + AAddr + ', align ' + IntToStr(PtrAl));
        if AZero then
        begin
          PtrAl8 := GcdAlign(Al, 8, 8);
          EmitI('store.ptr null, ' + AAddr + ', align ' + IntToStr(PtrAl));
          EnvPtr := FW.FreshTmp('it');
          EmitI(EnvPtr + ' = ptr_add.i64 ' + AAddr + ', 8 [inbounds]');
          EmitI('store.ptr null, ' + EnvPtr + ', align ' + IntToStr(PtrAl8));
        end;
        EmitCallVoid('_ClassRelease', '(%p: ptr) : void, cc "c"', V);
      end;
    arkRefEnv:
      begin
        PtrAl8 := GcdAlign(Al, 8, 8);
        EnvPtr := FW.FreshTmp('ep');
        EmitI(EnvPtr + ' = ptr_add.i64 ' + AAddr + ', 8 [inbounds]');
        V := FW.FreshTmp('ev');
        EmitI(V + ' = load.ptr ' + EnvPtr + ', align ' + IntToStr(PtrAl8));
        if AZero then
          EmitI('store.ptr null, ' + EnvPtr + ', align ' + IntToStr(PtrAl8));
        EmitCallVoid('_ClassRelease', '(%p: ptr) : void, cc "c"', V);
      end;
    arkAggregate:
      if AType.Kind = tyRecord then
        EmitRecordFieldReleases(TRecordTypeDesc(AType), AAddr, AZero, Al)
      else if AType.Kind = tyStaticArray then
        EmitStaticArrayArcLoop(TStaticArrayTypeDesc(AType), AAddr, False, AZero, Al);
  end;
end;

procedure TCodeGenPIR.EmitRecordFieldRetains(ARec: TRecordTypeDesc; const ABasePtr: string;
                                             ABaseAlign: Int);
var
  I, BaseAl, FAl: Int;
  F: TFieldInfo;
  FP: string;
begin
  if ARec = nil then Exit;
  BaseAl := ABaseAlign;
  if BaseAl <= 0 then BaseAl := PirTypeAlign(ARec);
  for I := 0 to ARec.Fields.Count - 1 do
  begin
    F := TFieldInfo(ARec.Fields.Items[I]);
    if F.IsWeak or F.IsUnretained then Continue;
    if ArcScopeExitReleaseKind(F.TypeDesc) = arkNone then Continue;
    if F.Offset = 0 then FP := ABasePtr
    else
    begin
      FP := FW.FreshTmp('fp');
      EmitI(FP + ' = ptr_add.i64 ' + ABasePtr + ', ' + IntToStr(F.Offset) + ' [inbounds]');
    end;
    FAl := GcdAlign(BaseAl, F.Offset, PirTypeAlign(F.TypeDesc));
    EmitRetainAt(FP, F.TypeDesc, FAl);
  end;
end;

procedure TCodeGenPIR.EmitRecordFieldReleases(ARec: TRecordTypeDesc; const ABasePtr: string;
                                              AZero: Boolean; ABaseAlign: Int);
var
  I, BaseAl, FAl: Int;
  F: TFieldInfo;
  FP: string;
begin
  if ARec = nil then Exit;
  BaseAl := ABaseAlign;
  if BaseAl <= 0 then BaseAl := PirTypeAlign(ARec);
  for I := 0 to ARec.Fields.Count - 1 do
  begin
    F := TFieldInfo(ARec.Fields.Items[I]);
    if F.IsUnretained then Continue;
    if F.IsWeak then
    begin
      if F.Offset = 0 then FP := ABasePtr
      else
      begin
        FP := FW.FreshTmp('wp');
        EmitI(FP + ' = ptr_add.i64 ' + ABasePtr + ', ' + IntToStr(F.Offset) + ' [inbounds]');
      end;
      EmitCallVoid('_WeakClear', '(%s: ptr) : void, cc "c"', FP);
      Continue;
    end;
    if ArcScopeExitReleaseKind(F.TypeDesc) = arkNone then Continue;
    if F.Offset = 0 then FP := ABasePtr
    else
    begin
      FP := FW.FreshTmp('fp');
      EmitI(FP + ' = ptr_add.i64 ' + ABasePtr + ', ' + IntToStr(F.Offset) + ' [inbounds]');
    end;
    FAl := GcdAlign(BaseAl, F.Offset, PirTypeAlign(F.TypeDesc));
    EmitReleaseAt(FP, F.TypeDesc, AZero, FAl);
  end;
end;

procedure TCodeGenPIR.EmitStaticArrayArcLoop(AArr: TStaticArrayTypeDesc; const ABasePtr: string;
                                             ARetain, AZero: Boolean; ABaseAlign: Int);
var
  Cnt, ElemSz, ElemAl: Int;
  Pfx, IdxSlot, LCond, LBody, LEnd, IVal, Cond, Off, ElemPtr, NextI: string;
begin
  if (AArr = nil) or (not ArcTypeHasManagedContent(AArr.ElementType)) then Exit;
  Cnt := AArr.HighBound - AArr.LowBound + 1;
  if Cnt <= 0 then Exit;
  ElemSz := PirTypeByteSize(AArr.ElementType);
  if ABaseAlign > 0 then
    ElemAl := GcdAlign(ABaseAlign, ElemSz, PirTypeAlign(AArr.ElementType))
  else
    ElemAl := GcdAlign(PirTypeAlign(AArr.ElementType), ElemSz, PirTypeAlign(AArr.ElementType));
  if ARetain then Pfx := 'ar' else Pfx := 'ad';
  IdxSlot := AllocSlot(8, 8, 'ai');
  EmitI('store.i64 0, ' + IdxSlot + ', align 8');
  LCond := FW.FreshLabel(Pfx + '_c');
  LBody := FW.FreshLabel(Pfx + '_b');
  LEnd  := FW.FreshLabel(Pfx + '_e');
  EmitI('jmp ' + LCond);
  FBlockTerminated := True;
  EmitL(LCond);
  IVal := FW.FreshTmp('i');
  EmitI(IVal + ' = load.i64 ' + IdxSlot + ', align 8');
  Cond := FW.FreshTmp('lt');
  EmitI(Cond + ' = cmp_lt_s.i64 ' + IVal + ', ' + IntToStr(Cnt));
  EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
  FBlockTerminated := True;
  EmitL(LBody);
  Off := FW.FreshTmp('off');
  EmitI(Off + ' = mul.i64 ' + IVal + ', ' + IntToStr(ElemSz));
  ElemPtr := FW.FreshTmp('ep');
  EmitI(ElemPtr + ' = ptr_add.i64 ' + ABasePtr + ', ' + Off + ' [inbounds]');
  if ARetain then
    EmitRetainAt(ElemPtr, AArr.ElementType, ElemAl)
  else
    EmitReleaseAt(ElemPtr, AArr.ElementType, AZero, ElemAl);
  NextI := FW.FreshTmp('ni');
  EmitI(NextI + ' = add.i64 ' + IVal + ', 1');
  EmitI('store.i64 ' + NextI + ', ' + IdxSlot + ', align 8');
  EmitI('jmp ' + LCond);
  FBlockTerminated := True;
  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitManagedCopy(const ADstPtr, ASrcPtr: string; AType: TTypeDesc;
                                      AReleaseOldDst: Boolean; ADstAlign, ASrcAlign: Int);
var
  Sz, Al, DAl, SAl, CpAl: Int;
  TmpBuf: string;
begin
  Sz := PirTypeByteSize(AType);
  Al := PirTypeAlign(AType);
  DAl := ADstAlign;
  if DAl <= 0 then DAl := Al;
  if DAl > Al then DAl := Al;
  SAl := ASrcAlign;
  if SAl <= 0 then SAl := Al;
  if SAl > Al then SAl := Al;
  if DAl < SAl then CpAl := DAl else CpAl := SAl;
  if ArcScopeExitReleaseKind(AType) = arkNone then
  begin
    EmitCopyMem(ADstPtr, ASrcPtr, Sz, CpAl);
    Exit;
  end;
  { Retain-new-before-release-old prevents self-assignment use-after-free. }
  TmpBuf := AllocSlot(Sz, Al, 'mc');
  EmitCopyMem(TmpBuf, ASrcPtr, Sz, SAl);
  EmitRetainAt(TmpBuf, AType, Al);
  if AReleaseOldDst then
    EmitReleaseAt(ADstPtr, AType, False, DAl);
  EmitCopyMem(ADstPtr, TmpBuf, Sz, DAl);
end;

procedure TCodeGenPIR.EmitStoreManagedScalar(const ADstPtr, ANewVal: string; AType: TTypeDesc;
                                             ANewIsOwned, AIsWeak, AIsUnretained: Boolean;
                                             AAlign: Int);
var
  OldVal: string;
  PtrAl: Int;
begin
  PtrAl := AAlign;
  if PtrAl <= 0 then PtrAl := 8;
  if PtrAl > 8 then PtrAl := 8;
  if AIsWeak then
  begin
    EmitCallVoid('_WeakAssign', '(%slot: ptr, %val: ptr) : void, cc "c"', ADstPtr + ', ' + ANewVal);
    if ANewIsOwned then
      EmitReleaseVal(ANewVal, AType);
    Exit;
  end;
  if AIsUnretained then
  begin
    EmitI('store.ptr ' + ANewVal + ', ' + ADstPtr + ', align ' + IntToStr(PtrAl));
    if ANewIsOwned then
      EmitReleaseVal(ANewVal, AType);
    Exit;
  end;
  if not ANewIsOwned then
    EmitRetainVal(ANewVal, AType);
  OldVal := FW.FreshTmp('old');
  EmitI(OldVal + ' = load.ptr ' + ADstPtr + ', align ' + IntToStr(PtrAl));
  EmitI('store.ptr ' + ANewVal + ', ' + ADstPtr + ', align ' + IntToStr(PtrAl));
  EmitReleaseVal(OldVal, AType);
end;

function TCodeGenPIR.AggExprOwnsRef(AExpr: TASTExpr; ADstType: TTypeDesc): Boolean;
begin
  Result := False;
  if AExpr = nil then Exit;
  if ArcExprOwnsRef(AExpr) or IsAggCallValue(AExpr) or
     (AExpr is TAnonMethodExpr) or (AExpr is TArrayLiteralExpr) then
    Exit(True);
  if (AExpr is TBinaryExpr) and (TBinaryExpr(AExpr).LoweredCall <> nil) then
    Exit(True);
  if (AExpr is TNegExpr) and (TNegExpr(AExpr).LoweredCall <> nil) then
    Exit(True);
  if (ADstType <> nil) and (ADstType.Kind = tyInterface) then
  begin
    if AExpr is TAsExpr then
      Exit(True);
    if (AExpr is TFuncCallExpr) and TFuncCallExpr(AExpr).IsTypeCast then
      Exit(True);
    if (AExpr.ResolvedType = nil) or (AExpr.ResolvedType.Kind <> tyInterface) or
       (AExpr.ResolvedType <> ADstType) then
      Exit(True);
  end;
end;

procedure TCodeGenPIR.EmitAssignAgg(const ADstPtr: string; ADstType: TTypeDesc; AExpr: TASTExpr;
                                    ADstAlign: Int; AIsUnretained: Boolean);
var
  TmpBuf: string;
  Sz, Al, DstAl: Int;
begin
  Sz := PirTypeByteSize(ADstType);
  Al := PirTypeAlign(ADstType);
  DstAl := ADstAlign;
  if DstAl <= 0 then DstAl := Al;
  if DstAl > Al then DstAl := Al;
  TmpBuf := AllocSlot(Sz, Al, 'asg');
  EmitExprInto(AExpr, TmpBuf, ADstType);
  if not AggExprOwnsRef(AExpr, ADstType) then
    EmitRetainAt(TmpBuf, ADstType, Al);
  if not AIsUnretained then
    EmitReleaseAt(ADstPtr, ADstType, False, DstAl);
  EmitCopyMem(ADstPtr, TmpBuf, Sz, DstAl);
end;

procedure TCodeGenPIR.FlushTempReleases(ARelRegs: TStringList; ARelTypes: TObjectList;
                                        ARelKinds: TStringList);
var
  I: Int;
  Ty: TTypeDesc;
begin
  if (ARelRegs = nil) or (ARelRegs.Count = 0) then Exit;
  for I := ARelRegs.Count - 1 downto 0 do
  begin
    Ty := TTypeDesc(ARelTypes.Items[I]);
    if ARelKinds.Strings[I] = 'A' then
      EmitReleaseAt(ARelRegs.Strings[I], Ty, False)
    else
      EmitReleaseVal(ARelRegs.Strings[I], Ty);
  end;
end;

procedure TCodeGenPIR.EmitScopeExitReleases;
var
  I: Int;
  S: TLocalSlot;
  Addr: string;
begin
  if FLocals = nil then Exit;
  for I := FLocals.Count - 1 downto 0 do
  begin
    S := TLocalSlot(FLocals.Items[I]);
    if S.SkipRelease or S.IsIndirect or S.IsUnretained or S.IsOpenArrayHigh then Continue;
    if SameText(S.Name, 'Result') then Continue;
    if SameText(S.Name, 'Self') then Continue;
    if S.IsWeak then
    begin
      EmitCallVoid('_WeakClear', '(%s: ptr) : void, cc "c"', S.SlotReg);
      Continue;
    end;
    if ArcScopeExitReleaseKind(S.TypeDesc) <> arkNone then
    begin
      Addr := S.SlotReg;
      EmitReleaseAt(Addr, S.TypeDesc, True);
    end;
  end;
end;

procedure TCodeGenPIR.EmitGlobalZeroDecl(const ALinkKw, ASegKw, ASym: string; AType: TTypeDesc);
var
  Sz, Al: Int;
  PirTy: string;
begin
  if FW.HasGlobal(ASym) then Exit;
  FW.NoteGlobal(ASym);
  Sz := PirTypeByteSize(AType);
  Al := PirTypeAlign(AType);
  if IsAggType(AType) then
    FW.EmitGlobalLine(ASegKw + ' ' + ALinkKw + PirSym(ASym) + ', array(' + IntToStr(Sz) +
                      ', i8), align ' + IntToStr(Al) + #10'    .zero'#10'.enddata')
  else
  begin
    PirTy := PirScalarType(AType);
    if PirTy = 'ptr' then
      FW.EmitGlobalLine(ASegKw + ' ' + ALinkKw + PirSym(ASym) + ', ptr, align 8'#10'    .ptr null'#10'.enddata')
    else if (PirTy = 'f32') or (PirTy = 'f64') then
      FW.EmitGlobalLine(ASegKw + ' ' + ALinkKw + PirSym(ASym) + ', ' + PirTy + ', align ' + IntToStr(Al) +
                        #10'    .' + PirTy + ' 0.0'#10'.enddata')
    else
      FW.EmitGlobalLine(ASegKw + ' ' + ALinkKw + PirSym(ASym) + ', ' + PirTy + ', align ' + IntToStr(Al) +
                        #10'    .' + PirTy + ' 0'#10'.enddata');
  end;
end;

procedure TCodeGenPIR.EmitGlobalRecordInitDecl(const ALinkKw, ASegKw, ASym: string;
                                               AType: TTypeDesc; AImage: TStringList);
var
  SB: TStringBuilder;
  J, At, Off, Kind, Size, TotalSz, Al: Int;
  Val, StrSym: string;
begin
  if FW.HasGlobal(ASym) then Exit;
  FW.NoteGlobal(ASym);
  TotalSz := PirTypeByteSize(AType);
  Al := PirTypeAlign(AType);
  SB := TStringBuilder.Create();
  try
    SB.Append(ASegKw + ' ' + ALinkKw + PirSym(ASym) + ', align ' + IntToStr(Al) + #10);
    At := 0;
    for J := 0 to AImage.Count - 1 do
    begin
      DecodeRecordImageEntry(AImage.Strings[J], Off, Kind, Size, Val);
      if Off > At then
        SB.Append('    .zero ' + IntToStr(Off - At) + #10);
      if Kind = Ord('s') then
      begin
        if Length(Val) = 0 then
          SB.Append('    .ptr null'#10)
        else
        begin
          StrSym := FW.InternBlaiseString(Val);
          SB.Append('    .ptr ' + PirSym(StrSym) + ' + 24'#10);
        end;
      end
      else if Kind = Ord('b') then
        SB.Append('    .i8 ' + Val + #10)
      else if Kind = Ord('h') then
        SB.Append('    .i16 ' + Val + #10)
      else if Kind = Ord('w') then
        SB.Append('    .i32 ' + Val + #10)
      else if Kind = Ord('f') then
        SB.Append('    .f32 ' + FormatPirFloatLit(Val) + #10)
      else if Kind = Ord('d') then
        SB.Append('    .f64 ' + FormatPirFloatLit(Val) + #10)
      else
        SB.Append('    .i64 ' + Val + #10);
      At := Off + Size;
    end;
    if TotalSz > At then
      SB.Append('    .zero ' + IntToStr(TotalSz - At) + #10)
    else if At = 0 then
      SB.Append('    .zero 1'#10);
    SB.Append('.enddata');
    FW.EmitGlobalLine(SB.ToString());
  finally
    SB.Free();
  end;
end;

function DynAggHookKey(AType: TTypeDesc): string;
var
  SAT: TStaticArrayTypeDesc;
begin
  if AType = nil then Exit('anon');
  if AType.Kind = tyStaticArray then
  begin
    SAT := TStaticArrayTypeDesc(AType);
    Result := 'arr_' + IntToStr(SAT.HighBound - SAT.LowBound + 1) + '_' + DynAggHookKey(SAT.ElementType);
    Exit;
  end;
  Result := TypeSymBase(AType, 'rec');
end;

procedure TCodeGenPIR.EmitDynAggElemHook(AElemType: TTypeDesc; const AHookSym: string);
var
  SavedBody, SavedAllocas: TStringBuilder;
  SavedTerm: Boolean;
  SavedDbgScope: string;
  SavedTmp, SavedLbl: Int;
  ElemSz, ElemAl: Int;
  IdxSlot, LCond, LBody, LRet, LRel, LStep, LEnd: string;
  IVal, Cond, Off, ElemPtr, IsRet, NextI: string;
begin
  if FEmittedFuncSyms.IndexOf(AHookSym) >= 0 then Exit;
  FEmittedFuncSyms.Add(AHookSym);

  SavedBody := FFuncBody;
  SavedAllocas := FEntryAllocas;
  SavedTerm := FBlockTerminated;
  SavedDbgScope := FCurDbgScope;
  FW.SaveFuncCounters(SavedTmp, SavedLbl);
  FEntryAllocas := TStringBuilder.Create();
  FFuncBody := TStringBuilder.Create();
  FBlockTerminated := False;
  FCurDbgScope := '';
  try
    FW.ResetFuncCounters();
    ElemSz := PirTypeByteSize(AElemType);
    ElemAl := GcdAlign(PirTypeAlign(AElemType), ElemSz, PirTypeAlign(AElemType));
    IdxSlot := AllocSlot(8, 8, 'i');
    EmitI('store.i64 0, ' + IdxSlot + ', align 8');
    LCond := FW.FreshLabel('dc_c');
    LBody := FW.FreshLabel('dc_b');
    LRet  := FW.FreshLabel('dc_ret');
    LRel  := FW.FreshLabel('dc_rel');
    LStep := FW.FreshLabel('dc_s');
    LEnd  := FW.FreshLabel('dc_e');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;

    EmitL(LCond);
    IVal := FW.FreshTmp('i');
    EmitI(IVal + ' = load.i64 ' + IdxSlot + ', align 8');
    Cond := FW.FreshTmp('lt');
    EmitI(Cond + ' = cmp_lt_s.i64 ' + IVal + ', %count');
    EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
    FBlockTerminated := True;

    EmitL(LBody);
    Off := FW.FreshTmp('off');
    EmitI(Off + ' = mul.i64 ' + IVal + ', ' + IntToStr(ElemSz));
    ElemPtr := FW.FreshTmp('ep');
    EmitI(ElemPtr + ' = ptr_add.i64 %data, ' + Off + ' [inbounds]');
    IsRet := FW.FreshTmp('ir');
    EmitI(IsRet + ' = cmp_ne.i32 %retain, 0');
    EmitI('br ' + IsRet + ', ' + LRet + ', ' + LRel);
    FBlockTerminated := True;

    EmitL(LRet);
    EmitRetainAt(ElemPtr, AElemType, ElemAl);
    EmitI('jmp ' + LStep);
    FBlockTerminated := True;

    EmitL(LRel);
    EmitReleaseAt(ElemPtr, AElemType, True, ElemAl);
    EmitI('jmp ' + LStep);
    FBlockTerminated := True;

    EmitL(LStep);
    NextI := FW.FreshTmp('ni');
    EmitI(NextI + ' = add.i64 ' + IVal + ', 1');
    EmitI('store.i64 ' + NextI + ', ' + IdxSlot + ', align 8');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;

    EmitL(LEnd);
    EmitI('ret');

    FW.EmitFuncLine('.proc weak ' + PirSym(AHookSym) +
                    ' (%data: ptr, %count: i64, %retain: i32 signext) : void, cc "c"');
    FW.EmitFuncLine('entry:');
    if FEntryAllocas.Length > 0 then
      FW.EmitFuncRaw(FEntryAllocas.ToString());
    FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
    FW.EmitFuncBlank();
  finally
    FEntryAllocas.Free();
    FFuncBody.Free();
    FFuncBody := SavedBody;
    FEntryAllocas := SavedAllocas;
    FBlockTerminated := SavedTerm;
    FCurDbgScope := SavedDbgScope;
    FW.RestoreFuncCounters(SavedTmp, SavedLbl);
  end;
end;

function TCodeGenPIR.EmitDynElemHookArg(AElemType: TTypeDesc): string;
var
  HookNm: string;
begin
  HookNm := DynElemHookName(AElemType);
  if HookNm <> '' then
  begin
    DeclRt(HookNm, '(%d: ptr, %n: i64, %r: i32 signext) : void, cc "c"');
    Result := FW.FreshTmp('hk');
    EmitI(Result + ' = addr ' + PirSym(HookNm));
    Exit;
  end;
  if (AElemType <> nil) and (ArcScopeExitReleaseKind(AElemType) = arkAggregate) then
  begin
    HookNm := '_DynElems_' + DynAggHookKey(AElemType);
    EmitDynAggElemHook(AElemType, HookNm);
    Result := FW.FreshTmp('hk');
    EmitI(Result + ' = addr ' + PirSym(HookNm));
    Exit;
  end;
  Result := 'null';
end;

procedure TCodeGenPIR.EmitDiscardCallResult(const ASretBuf, ARetVal: string; ARetType: TTypeDesc);
begin
  if ARetType = nil then Exit;
  if ASretBuf <> '' then
    EmitReleaseAt(ASretBuf, ARetType, False)
  else if (ARetVal <> '') and (ArcScopeExitReleaseKind(ARetType) <> arkNone) then
    EmitReleaseVal(ARetVal, ARetType);
end;

procedure TCodeGenPIR.PushLoop(const AContinueLbl, ABreakLbl: string);
var
  LF: TLoopFrame;
begin
  LF := TLoopFrame.Create();
  LF.ContinueLabel := AContinueLbl;
  LF.BreakLabel := ABreakLbl;
  if FFinallyBodies <> nil then
    LF.TryDepth := FFinallyBodies.Count
  else
    LF.TryDepth := 0;
  FLoops.Add(LF);
end;

procedure TCodeGenPIR.EmitExcUnwindTo(ATargetDepth: Int);
var
  Popped: TObjectList;
  FinBody: TCompoundStmt;
  I: Int;
begin
  if (FFinallyBodies = nil) or (FFinallyBodies.Count <= ATargetDepth) then Exit;
  Popped := TObjectList.Create(False);
  try
    while FFinallyBodies.Count > ATargetDepth do
    begin
      if FBlockTerminated then Break;
      FinBody := TCompoundStmt(FFinallyBodies.Items[FFinallyBodies.Count - 1]);
      FFinallyBodies.Delete(FFinallyBodies.Count - 1);
      Popped.Add(FinBody);
      EmitCallVoid('_PopExcFrame', '() : void, cc "c"', '');
      if FinBody <> nil then
        EmitCompoundStmt(FinBody);
    end;
  finally
    for I := Popped.Count - 1 downto 0 do
      FFinallyBodies.Add(Popped.Items[I]);
    Popped.Free();
  end;
end;

procedure TCodeGenPIR.ResetModuleState;
begin
  FW.Reset();
  if FSourceFilePath <> '' then
    FSourceFileId := FW.AddSourceFile(FSourceFilePath)
  else
    FSourceFileId := -1;
  FEmittedSystemDefs := False;
  FEmittedGenericFuncs.Clear();
  FEmittedGenericTypes.Clear();
  FEmittedClassMeta.Clear();
  FEmittedIntfMeta.Clear();
  FEmittedFuncSyms.Clear();
  FOwnModuleVars.Clear();
  FUnitInits.Clear();
  FUnitFinis.Clear();
end;

{ ------------------------------------------------------------------ }
{ Type metadata (TypeInfo, VTable, Itab, FieldCleanup)                }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitFieldCleanupFunc(ART: TRecordTypeDesc; const ABaseSym: string; AWeak: Boolean);
var
  FnSym, LinkKw: string;
  Walk: TRecordTypeDesc;
  DestroySym, SavedDbgScope: string;
  SavedBody, SavedAllocas: TStringBuilder;
  SavedTerm: Boolean;
begin
  FnSym := '_FieldCleanup_' + ABaseSym;
  if FEmittedFuncSyms.IndexOf(FnSym) >= 0 then Exit;
  FEmittedFuncSyms.Add(FnSym);
  if AWeak then LinkKw := 'weak ' else LinkKw := 'export ';

  SavedBody := FFuncBody;
  SavedAllocas := FEntryAllocas;
  SavedTerm := FBlockTerminated;
  SavedDbgScope := FCurDbgScope;
  FEntryAllocas := TStringBuilder.Create();
  FFuncBody := TStringBuilder.Create();
  FBlockTerminated := False;
  FCurDbgScope := '';
  try
    FW.ResetFuncCounters();
    { Call nearest Destroy method in the inheritance chain (if any). }
    Walk := ART;
    while Walk <> nil do
    begin
      if Walk.HasDestroyMethod then
      begin
        if Walk.DestroyResolvedEmitName <> '' then
          DestroySym := CodegenMangle(RawSymName(Walk.DestroyResolvedEmitName))
        else
          DestroySym := TypeSymBase(Walk) + '_Destroy';
        EmitCallVoid(DestroySym, '(%self: ptr) : void, cc "c"', '%self');
        Break;
      end;
      Walk := Walk.Parent;
    end;
    { Release all managed fields of this class (and inherited fields). }
    EmitRecordFieldReleases(ART, '%self', True);
    EmitI('ret');

    FW.EmitFuncLine('.proc ' + LinkKw + PirSym(FnSym) + ' (%self: ptr) : void, cc "c"');
    FW.EmitFuncLine('entry:');
    if FEntryAllocas.Length > 0 then
      FW.EmitFuncRaw(FEntryAllocas.ToString());
    FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
    FW.EmitFuncBlank();
  finally
    FEntryAllocas.Free();
    FFuncBody.Free();
    FFuncBody := SavedBody;
    FEntryAllocas := SavedAllocas;
    FBlockTerminated := SavedTerm;
    FCurDbgScope := SavedDbgScope;
  end;
end;

function ClassDeclaresIntf(ART: TRecordTypeDesc; AIntf: TInterfaceTypeDesc): Boolean;
var
  J: Int;
  Walk: TInterfaceTypeDesc;
begin
  Result := False;
  if (ART = nil) or (AIntf = nil) then Exit;
  for J := 0 to ART.ImplementsCount() - 1 do
  begin
    Walk := ART.ImplementsIntfAt(J);
    while Walk <> nil do
    begin
      if Walk = AIntf then Exit(True);
      Walk := Walk.Parent;
    end;
  end;
end;

function ResolveItabEntry(AClassRT: TRecordTypeDesc; AIntf: TInterfaceTypeDesc;
                          const AMethName: string; out AVSlot: Int;
                          out ASym: string; out ARetType: TTypeDesc): Boolean;
var
  Scope, Walk: TRecordTypeDesc;
  E: TVTableEntry;
  Impl: string;
  I: Int;
begin
  Result := False;
  AVSlot := -1;
  ASym := '';
  ARetType := nil;
  if AClassRT = nil then Exit;
  Scope := AClassRT;
  while (Scope <> nil) and (not ClassDeclaresIntf(Scope, AIntf)) do
    Scope := Scope.Parent;
  if Scope = nil then
    Scope := AClassRT;
  Walk := Scope;
  while Walk <> nil do
  begin
    ASym := Walk.FindMethodSym(AMethName);
    if ASym <> '' then Break;
    Walk := Walk.Parent;
  end;
  if ASym = '' then
  begin
    I := Scope.FindVTableSlot(AMethName);
    if I >= 0 then
    begin
      E := Scope.VTableEntryAt(I);
      AVSlot := I;
      ARetType := E.RetType;
      ASym := RawSymName(E.ImplName);
      Exit(True);
    end;
    Exit;
  end;
  Result := True;
  for I := Walk.VTableCount() - 1 downto 0 do
  begin
    E := Walk.VTableEntryAt(I);
    Impl := RawSymName(E.ImplName);
    if SameText(Impl, RawSymName(ASym)) then
    begin
      AVSlot := I;
      ARetType := E.RetType;
      Exit;
    end;
  end;
end;

procedure TCodeGenPIR.EmitItabVirtualThunk(const AThunkSym: string; AIntf: TInterfaceTypeDesc;
                                           AMethIdx, AVSlot: Int; ARetType: TTypeDesc; AWeak: Boolean);
var
  LinkKw, RetPirTy, SigName, RetExt, RetKey: string;
  HdrSB, SigSB, KeySB, CallSB: TStringBuilder;
  IntfParams: TObjectList;
  IP: TIntfParamInfo;
  RetDesc: TTypeDesc;
  RetIsAgg: Boolean;
  I: Int;
  PTy: string;
begin
  if FEmittedFuncSyms.IndexOf(AThunkSym) >= 0 then Exit;
  FEmittedFuncSyms.Add(AThunkSym);
  if AWeak then LinkKw := 'weak ' else LinkKw := 'export ';

  RetDesc := ARetType;
  if (RetDesc = nil) and (AIntf <> nil) and (AMethIdx >= 0) and
     (AIntf.MethodReturnTypeName(AMethIdx) <> '') and (FSymTable <> nil) then
    RetDesc := FSymTable.FindType(AIntf.MethodReturnTypeName(AMethIdx));
  if (RetDesc <> nil) and (RetDesc.Kind = tyVoid) then
    RetDesc := nil;
  RetIsAgg := (RetDesc <> nil) and IsAggType(RetDesc);

  HdrSB := TStringBuilder.Create();
  SigSB := TStringBuilder.Create();
  KeySB := TStringBuilder.Create();
  CallSB := TStringBuilder.Create();
  try
    KeySB.Append('__vsig_');
    HdrSB.Append('.proc ' + LinkKw + PirSym(AThunkSym) + ' (');
    SigSB.Append('(');
    if RetIsAgg then
    begin
      HdrSB.Append('%sret: ptr, ');
      SigSB.Append('ptr, ');
      KeySB.Append('sret_');
      CallSB.Append('%sret, ');
    end;
    HdrSB.Append('%self: ptr');
    SigSB.Append('ptr');
    KeySB.Append('p_');
    CallSB.Append('%self');

    IntfParams := nil;
    if (AIntf <> nil) and (AMethIdx >= 0) then
      IntfParams := AIntf.MethodParams(AMethIdx);
    if IntfParams <> nil then
      for I := 0 to IntfParams.Count - 1 do
      begin
        IP := TIntfParamInfo(IntfParams.Items[I]);
        HdrSB.Append(', ');
        SigSB.Append(', ');
        CallSB.Append(', ');
        if IP.IsOpenArray then
        begin
          HdrSB.Append('%a' + IntToStr(I) + ': ptr, %a' + IntToStr(I) + '_hi: i64');
          SigSB.Append('ptr, i64');
          KeySB.Append('oa_');
          CallSB.Append('%a' + IntToStr(I) + ', %a' + IntToStr(I) + '_hi');
        end
        else if IP.IsVar or IsAggType(IP.TypeDesc) then
        begin
          HdrSB.Append('%a' + IntToStr(I) + ': ptr');
          SigSB.Append('ptr');
          KeySB.Append('p_');
          CallSB.Append('%a' + IntToStr(I));
        end
        else
        begin
          PTy := PirScalarType(IP.TypeDesc);
          HdrSB.Append('%a' + IntToStr(I) + ': ' + PTy + PirSmallIntExtAttr(IP.TypeDesc));
          SigSB.Append(PTy + PirSmallIntExtAttr(IP.TypeDesc));
          KeySB.Append(PTy + PirSmallIntExtKey(IP.TypeDesc) + '_');
          CallSB.Append('%a' + IntToStr(I));
        end;
      end;

    if (RetDesc = nil) or RetIsAgg then
    begin
      RetPirTy := 'void';
      RetExt := '';
      RetKey := '';
    end
    else
    begin
      RetPirTy := PirScalarType(RetDesc);
      RetExt := PirSmallIntRetExtAttr(RetDesc);
      RetKey := PirSmallIntExtKey(RetDesc);
    end;
    HdrSB.Append(') : ' + RetPirTy + ', cc "c"' + RetExt);
    SigSB.Append(') : ' + RetPirTy + ', cc "c"' + RetExt);
    KeySB.Append('r_' + RetPirTy + RetKey);
    SigName := KeySB.ToString();
    FW.DeclareSig(SigName, SigSB.ToString());

    FW.EmitFuncLine(HdrSB.ToString());
    FW.EmitFuncLine('entry:');
    FW.EmitFuncLine('    %vt = load.ptr %self, align 8');
    FW.EmitFuncLine('    %vp = ptr_add.i64 %vt, ' + IntToStr((AVSlot + 1) * 8) + ' [inbounds]');
    FW.EmitFuncLine('    %fn = load.ptr %vp, align 8');
    if RetPirTy = 'void' then
    begin
      FW.EmitFuncLine('    call_indirect ' + PirSym(SigName) + ', %fn(' + CallSB.ToString() + ')');
      FW.EmitFuncLine('    ret');
    end
    else
    begin
      FW.EmitFuncLine('    %r = call_indirect ' + PirSym(SigName) + ', %fn(' + CallSB.ToString() + ')');
      FW.EmitFuncLine('    ret %r');
    end;
    FW.EmitFuncLine('.endproc');
    FW.EmitFuncBlank();
  finally
    HdrSB.Free();
    SigSB.Free();
    KeySB.Free();
    CallSB.Free();
  end;
end;

procedure TCodeGenPIR.EmitClassMetadata(ART: TRecordTypeDesc; ACD: TClassTypeDef; AWeak: Boolean);
var
  BaseSym, LinkKw, TISym, VTSym, FCSym, ImplSym, NameStrSym: string;
  ParentTI, ImplRef, PubRef, AttrsRef, MethAttrsRef: string;
  SB: TStringBuilder;
  I, J, MIdx, VSlot: Int;
  VTE: TVTableEntry;
  ImplSymName: string;
  ITD: TInterfaceTypeDesc;
  ItabSym, MethSym, MName, ThunkSym: string;
  Walk: TRecordTypeDesc;
  RetType: TTypeDesc;
  TotalSz: Int;
  PubCount: Int;
  MD: TMethodDecl;
  AttrCount, MAttrCount: Int;
  AU: TAttributeUse;
begin
  if ART = nil then Exit;
  BaseSym := TypeSymBase(ART);
  if FEmittedClassMeta.IndexOf(BaseSym) >= 0 then Exit;
  FEmittedClassMeta.Add(BaseSym);

  if AWeak then LinkKw := 'weak ' else LinkKw := 'export ';
  TISym := 'typeinfo_' + BaseSym;
  VTSym := 'vtable_' + BaseSym;
  FCSym := '_FieldCleanup_' + BaseSym;

  { 1. Field cleanup function }
  EmitFieldCleanupFunc(ART, BaseSym, AWeak);

  { 2. Class name immortal string }
  NameStrSym := FW.InternBlaiseString(ART.Name);

  { 3. Interface itabs and impllist }
  ImplRef := 'null';
  if ART.ImplementsCount() > 0 then
  begin
    ImplSym := 'impllist_' + BaseSym;
    for I := 0 to ART.ImplementsCount() - 1 do
    begin
      ITD := ART.ImplementsIntfAt(I);
      EmitInterfaceMetadata(ITD, AWeak);
      ItabSym := 'itab_' + BaseSym + '_' + TypeSymBase(ITD);
      SB := TStringBuilder.Create();
      try
        SB.Append('.rodata ');
        SB.Append(LinkKw);
        SB.Append(PirSym(ItabSym));
        SB.Append(', align 8'#10);
        if ITD.MethodCount() = 0 then
          SB.Append('    .ptr null'#10)
        else
        begin
          for MIdx := 0 to ITD.MethodCount() - 1 do
          begin
            MName := ITD.MethodName(MIdx);
            if ResolveItabEntry(ART, ITD, MName, VSlot, MethSym, RetType) then
            begin
              if VSlot >= 0 then
              begin
                ThunkSym := ItabSym + '_ivt' + IntToStr(MIdx);
                EmitItabVirtualThunk(ThunkSym, ITD, MIdx, VSlot, RetType, AWeak);
                SB.Append('    .ptr ');
                SB.Append(PirSym(ThunkSym));
                SB.Append(#10);
              end
              else
              begin
                SB.Append('    .ptr ');
                SB.Append(PirSym(CodegenMangle(RawSymName(MethSym))));
                SB.Append(#10);
              end;
            end
            else
            begin
              J := ART.FindVTableSlot(MName);
              if (J >= 0) and ART.VTableEntryAt(J).IsAbstract then
              begin
                DeclRt('_AbstractMethodError', '() : void, cc "c", noreturn');
                SB.Append('    .ptr @_AbstractMethodError'#10);
              end
              else
              begin
                MethSym := '';
                if J >= 0 then
                  MethSym := CodegenMangle(RawSymName(ART.VTableEntryAt(J).ImplName));
                if MethSym = '' then
                  MethSym := BaseSym + '_' + MName;
                SB.Append('    .ptr ');
                SB.Append(PirSym(MethSym));
                SB.Append(#10);
              end;
            end;
          end;
        end;
        SB.Append('.enddata');
        FW.EmitGlobalLine(SB.ToString());
      finally
        SB.Free();
      end;
    end;

    SB := TStringBuilder.Create();
    try
      SB.Append('.rodata ');
      SB.Append(LinkKw);
      SB.Append(PirSym(ImplSym));
      SB.Append(', align 8'#10);
      for I := 0 to ART.ImplementsCount() - 1 do
      begin
        ITD := ART.ImplementsIntfAt(I);
        ItabSym := 'itab_' + BaseSym + '_' + TypeSymBase(ITD);
        SB.Append('    .ptr ');
        SB.Append(PirSym('typeinfo_' + TypeSymBase(ITD)));
        SB.Append(', ');
        SB.Append(PirSym(ItabSym));
        SB.Append(#10);
      end;
      SB.Append('    .ptr null, null'#10'.enddata');
      FW.EmitGlobalLine(SB.ToString());
    finally
      SB.Free();
    end;
    ImplRef := PirSym(ImplSym);
  end;

  { 4. Published methods table }
  PubRef := 'null';
  if (ACD <> nil) and (ACD.Methods <> nil) then
  begin
    PubCount := 0;
    for I := 0 to ACD.Methods.Count - 1 do
      if TMethodDecl(ACD.Methods.Items[I]).IsPublished then
        PubCount := PubCount + 1;
    if PubCount > 0 then
    begin
      SB := TStringBuilder.Create();
      try
        SB.Append('.rodata ');
        SB.Append(LinkKw);
        SB.Append(PirSym('methods_' + BaseSym));
        SB.Append(', align 8'#10'    .i64 ');
        SB.Append(IntToStr(PubCount));
        SB.Append(#10);
        for I := 0 to ACD.Methods.Count - 1 do
        begin
          MD := TMethodDecl(ACD.Methods.Items[I]);
          if MD.IsPublished then
          begin
            SB.Append('    .ptr ');
            SB.Append(PirSym(FW.InternBlaiseString(MD.Name)));
            SB.Append(' + 24, ');
            SB.Append(PirSym(MethodEmitSym(MD)));
            SB.Append(#10);
          end;
        end;
        SB.Append('.enddata');
        FW.EmitGlobalLine(SB.ToString());
        PubRef := PirSym('methods_' + BaseSym);
      finally
        SB.Free();
      end;
    end;
  end;

  { 5. Class & method attribute tables }
  AttrsRef := 'null';
  MethAttrsRef := 'null';
  if (ACD <> nil) and (ACD.AttrUses <> nil) then
  begin
    AttrCount := 0;
    for I := 0 to ACD.AttrUses.Count - 1 do
    begin
      AU := TAttributeUse(ACD.AttrUses.Items[I]);
      if (AU.ResolvedClassName <> '') and (AU.ThunkDecl <> nil) then
        AttrCount := AttrCount + 1;
    end;
    if AttrCount > 0 then
    begin
      SB := TStringBuilder.Create();
      try
        SB.Append('.rodata ');
        SB.Append(LinkKw);
        SB.Append(PirSym('attrs_' + BaseSym));
        SB.Append(', align 8'#10'    .i64 ');
        SB.Append(IntToStr(AttrCount));
        SB.Append(#10);
        for I := 0 to ACD.AttrUses.Count - 1 do
        begin
          AU := TAttributeUse(ACD.AttrUses.Items[I]);
          if (AU.ResolvedClassName <> '') and (AU.ThunkDecl <> nil) then
          begin
            SB.Append('    .ptr ');
            SB.Append(PirSym('typeinfo_' + TypeSymBase(AU.ResolvedClassType, AU.ResolvedClassName)));
            SB.Append(', ');
            SB.Append(PirSym(MethodEmitSym(TMethodDecl(AU.ThunkDecl))));
            SB.Append(#10);
          end;
        end;
        SB.Append('.enddata');
        FW.EmitGlobalLine(SB.ToString());
        AttrsRef := PirSym('attrs_' + BaseSym);
      finally
        SB.Free();
      end;
    end;
  end;
  if (ACD <> nil) and (ACD.Methods <> nil) then
  begin
    MAttrCount := 0;
    for I := 0 to ACD.Methods.Count - 1 do
    begin
      MD := TMethodDecl(ACD.Methods.Items[I]);
      if MD.AttrUses <> nil then
        for J := 0 to MD.AttrUses.Count - 1 do
        begin
          AU := TAttributeUse(MD.AttrUses.Items[J]);
          if (AU.ResolvedClassName <> '') and (AU.ThunkDecl <> nil) then
            MAttrCount := MAttrCount + 1;
        end;
    end;
    if MAttrCount > 0 then
    begin
      SB := TStringBuilder.Create();
      try
        SB.Append('.rodata ');
        SB.Append(LinkKw);
        SB.Append(PirSym('mattrs_' + BaseSym));
        SB.Append(', align 8'#10'    .i64 ');
        SB.Append(IntToStr(MAttrCount));
        SB.Append(#10);
        for I := 0 to ACD.Methods.Count - 1 do
        begin
          MD := TMethodDecl(ACD.Methods.Items[I]);
          if MD.AttrUses <> nil then
            for J := 0 to MD.AttrUses.Count - 1 do
            begin
              AU := TAttributeUse(MD.AttrUses.Items[J]);
              if (AU.ResolvedClassName <> '') and (AU.ThunkDecl <> nil) then
              begin
                SB.Append('    .ptr ');
                SB.Append(PirSym(FW.InternBlaiseString(MD.Name)));
                SB.Append(' + 24, ');
                SB.Append(PirSym('typeinfo_' + TypeSymBase(AU.ResolvedClassType, AU.ResolvedClassName)));
                SB.Append(', ');
                SB.Append(PirSym(MethodEmitSym(TMethodDecl(AU.ThunkDecl))));
                SB.Append(#10);
              end;
            end;
        end;
        SB.Append('.enddata');
        FW.EmitGlobalLine(SB.ToString());
        MethAttrsRef := PirSym('mattrs_' + BaseSym);
      finally
        SB.Free();
      end;
    end;
  end;

  { 6. VTable: slot 0 = typeinfo, slot 1+k = method k }
  SB := TStringBuilder.Create();
  try
    SB.Append('.rodata ');
    SB.Append(LinkKw);
    SB.Append(PirSym(VTSym));
    SB.Append(', align 8'#10'    .ptr ');
    SB.Append(PirSym(TISym));
    SB.Append(#10);
    for I := 0 to ART.VTableCount() - 1 do
    begin
      VTE := ART.VTableEntryAt(I);
      SB.Append('    .ptr ');
      if VTE.IsAbstract or (VTE.ImplName = '') then
      begin
        DeclRt('_AbstractMethodError', '() : void, cc "c", noreturn');
        SB.Append('@_AbstractMethodError');
      end
      else
      begin
        ImplSymName := CodegenMangle(RawSymName(VTE.ImplName));
        if SameText(ImplSymName, 'TObject_Destroy') then
          DeclRt('TObject_Destroy', '(%self: ptr) : void, cc "c"')
        else if SameText(ImplSymName, 'TObject_ToString') then
          DeclRt('TObject_ToString', '(%self: ptr) : ptr, cc "c"')
        else if SameText(ImplSymName, 'TObject_AfterConstruction') then
          DeclRt('TObject_AfterConstruction', '(%self: ptr) : void, cc "c"');
        SB.Append(PirSym(ImplSymName));
      end;
      SB.Append(#10);
    end;
    SB.Append('.enddata');
    FW.EmitGlobalLine(SB.ToString());
  finally
    SB.Free();
  end;

  { 7. TypeInfo (9 x 8-byte slots = 72 bytes) }
  if ART.Parent <> nil then
    ParentTI := PirSym('typeinfo_' + TypeSymBase(ART.Parent))
  else
    ParentTI := 'null';
  TotalSz := ART.TotalSize();
  if TotalSz < 8 then TotalSz := 8;
  FW.EmitGlobalLine('.rodata ' + LinkKw + PirSym(TISym) + ', align 8'#10 +
    '    .ptr ' + ParentTI + ', ' + ImplRef + ', ' + PirSym(NameStrSym) + ' + 24, ' + PubRef + #10 +
    '    .i64 ' + IntToStr(TotalSz) + #10 +
    '    .ptr ' + PirSym(FCSym) + ', ' + PirSym(VTSym) + ', ' + AttrsRef + ', ' + MethAttrsRef + #10 +
    '.enddata');
end;

procedure TCodeGenPIR.EmitInterfaceMetadata(AIT: TInterfaceTypeDesc; AWeak: Boolean);
var
  BaseSym, LinkKw, TISym, ParentTI, NameStrSym: string;
begin
  if AIT = nil then Exit;
  BaseSym := TypeSymBase(AIT);
  if FEmittedIntfMeta.IndexOf(BaseSym) >= 0 then Exit;
  FEmittedIntfMeta.Add(BaseSym);
  if AWeak then LinkKw := 'weak ' else LinkKw := 'export ';
  TISym := 'typeinfo_' + BaseSym;
  NameStrSym := FW.InternBlaiseString(AIT.Name);
  if AIT.Parent <> nil then
  begin
    EmitInterfaceMetadata(AIT.Parent, AWeak);
    ParentTI := PirSym('typeinfo_' + TypeSymBase(AIT.Parent));
  end
  else
    ParentTI := 'null';
  FW.EmitGlobalLine('.rodata ' + LinkKw + PirSym(TISym) + ', align 8'#10 +
    '    .ptr ' + ParentTI + ', null, ' + PirSym(NameStrSym) + ' + 24'#10 +
    '.enddata');
end;

procedure TCodeGenPIR.EmitSystemClassDefs;
var
  T: TTypeDesc;
begin
  if FEmittedSystemDefs or FSeparateCompile or (FSymTable = nil) then Exit;
  FEmittedSystemDefs := True;
  T := FSymTable.FindType('TObject');
  if (T <> nil) and (T.Kind = tyClass) then
    EmitClassMetadata(TRecordTypeDesc(T), nil, False);
  T := FSymTable.FindType('TCustomAttribute');
  if (T <> nil) and (T.Kind = tyClass) then
    EmitClassMetadata(TRecordTypeDesc(T), nil, False);
  T := FSymTable.FindType('Exception');
  if (T <> nil) and (T.Kind = tyClass) then
    EmitClassMetadata(TRecordTypeDesc(T), nil, True);
end;

{ ------------------------------------------------------------------ }
{ Globals, const arrays, jumbo set consts, external decls             }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitArrayConstData(ACD: TConstDecl; AResolvedArrType: TTypeDesc);
var
  Sym, LinkKw, ElemTy, RawVal, StrSym: string;
  SB: TStringBuilder;
  I, ElemSz, ElemAl: Int;
  IsStr, IsFlt: Boolean;
  ElemDesc: TTypeDesc;
  CSym: TSymbol;
begin
  if (ACD = nil) or (not ACD.IsArrayConst) or (ACD.ArrayElements = nil) then Exit;
  if ACD.ResolvedEmitName <> '' then
    Sym := CodegenMangle(RawSymName(ACD.ResolvedEmitName))
  else
    Sym := CodegenMangle(RawSymName(ACD.Name));
  if FW.HasGlobal(Sym) then Exit;
  FW.NoteGlobal(Sym);
  if ACD.IsExportedConst then LinkKw := 'export ' else LinkKw := '';

  { Resolve actual element TTypeDesc (handles type aliases, named array types, enums, multi-dim). }
  ElemDesc := AResolvedArrType;
  if (ElemDesc = nil) and (FSymTable <> nil) then
  begin
    if ACD.ArrayElemType <> '' then
      ElemDesc := FSymTable.FindType(ACD.ArrayElemType);
    if (ElemDesc = nil) and (ACD.TypeName <> '') then
      ElemDesc := FSymTable.FindType(ACD.TypeName);
    if (ElemDesc = nil) and (ACD.Name <> '') then
    begin
      CSym := FSymTable.Lookup(ACD.Name);
      if CSym <> nil then ElemDesc := CSym.TypeDesc;
    end;
  end;
  while (ElemDesc <> nil) and (ElemDesc.Kind = tyStaticArray) do
    ElemDesc := TStaticArrayTypeDesc(ElemDesc).ElementType;

  if ElemDesc <> nil then
  begin
    IsStr := ElemDesc.IsString();
    IsFlt := IsFloatScalarType(ElemDesc);
    ElemSz := PirTypeByteSize(ElemDesc);
    ElemAl := PirTypeAlign(ElemDesc);
  end
  else
  begin
    ElemTy := LowerCase(ACD.ArrayElemType);
    IsStr := (ElemTy = 'string');
    IsFlt := (ElemTy = 'float64') or (ElemTy = 'double') or (ElemTy = 'float') or
             (ElemTy = 'float32') or (ElemTy = 'single');
    if (ElemTy = 'byte') or (ElemTy = 'uint8') or (ElemTy = 'int8') or (ElemTy = 'boolean') then
      ElemSz := 1
    else if (ElemTy = 'int16') or (ElemTy = 'smallint') or (ElemTy = 'uint16') or (ElemTy = 'word') then
      ElemSz := 2
    else if (ElemTy = 'int64') or (ElemTy = 'uint64') or (ElemTy = 'int') or (ElemTy = 'uint') or
            (ElemTy = 'qword') or (ElemTy = 'float64') or (ElemTy = 'double') or (ElemTy = 'float') or IsStr then
      ElemSz := 8
    else
      ElemSz := 4;
    ElemAl := ElemSz;
  end;

  SB := TStringBuilder.Create();
  try
    SB.Append('.rodata ');
    SB.Append(LinkKw);
    SB.Append(PirSym(Sym));
    SB.Append(', align ');
    SB.Append(IntToStr(ElemAl));
    SB.Append(#10);
    if ACD.ArrayElements.Count = 0 then
      SB.Append('    .zero 1'#10)
    else
      for I := 0 to ACD.ArrayElements.Count - 1 do
      begin
        RawVal := ACD.ArrayElements.Strings[I];
        if IsStr then
        begin
          if Length(RawVal) = 0 then
            SB.Append('    .ptr null'#10)
          else
          begin
            StrSym := FW.InternBlaiseString(RawVal);
            SB.Append('    .ptr ');
            SB.Append(PirSym(StrSym));
            SB.Append(' + 24'#10);
          end;
        end
        else if IsFlt then
        begin
          if ElemSz = 4 then SB.Append('    .f32 ') else SB.Append('    .f64 ');
          SB.Append(FormatPirFloatLit(RawVal));
          SB.Append(#10);
        end
        else
        begin
          if ElemSz = 1 then SB.Append('    .i8 ')
          else if ElemSz = 2 then SB.Append('    .i16 ')
          else if ElemSz = 8 then SB.Append('    .i64 ')
          else SB.Append('    .i32 ');
          SB.Append(RawVal);
          SB.Append(#10);
        end;
      end;
    SB.Append('.enddata');
    FW.EmitGlobalLine(SB.ToString());
  finally
    SB.Free();
  end;
end;

procedure TCodeGenPIR.EmitJumboSetConstData(ACD: TConstDecl);
var
  Sym, LinkKw: string;
  SB: TStringBuilder;
  I: Int;
begin
  if (ACD = nil) or (not ACD.IsSet) or (ACD.ConstSetBytes = nil) then Exit;
  if ACD.ResolvedSetEmitName <> '' then
    Sym := CodegenMangle(RawSymName(ACD.ResolvedSetEmitName))
  else
    Sym := CodegenMangle(RawSymName(ACD.Name));
  if FW.HasGlobal(Sym) then Exit;
  FW.NoteGlobal(Sym);
  if ACD.IsExportedConst then LinkKw := 'export ' else LinkKw := '';
  SB := TStringBuilder.Create();
  try
    SB.Append('.rodata ');
    SB.Append(LinkKw);
    SB.Append(PirSym(Sym));
    SB.Append(', align 1'#10);
    if ACD.ConstSetBytes.Count = 0 then
      SB.Append('    .zero 1'#10)
    else
    begin
      SB.Append('    .i8 ');
      for I := 0 to ACD.ConstSetBytes.Count - 1 do
      begin
        if I > 0 then SB.Append(', ');
        SB.Append(ACD.ConstSetBytes.Strings[I]);
      end;
      SB.Append(#10);
    end;
    SB.Append('.enddata');
    FW.EmitGlobalLine(SB.ToString());
  finally
    SB.Free();
  end;
end;

procedure TCodeGenPIR.EmitGlobalVars(ABlock: TBlock; AExport: Boolean);
var
  I, J, Sz, Al: Int;
  VD: TVarDecl;
  VName, Sym, LinkKw, SegKw, PirTy: string;
  TD: TTypeDesc;
begin
  if ABlock = nil then Exit;
  for I := 0 to ABlock.Decls.Count - 1 do
  begin
    VD := TVarDecl(ABlock.Decls.Items[I]);
    TD := VD.ResolvedType;
    if TD = nil then Continue;
    Sz := PirTypeByteSize(TD);
    Al := PirTypeAlign(TD);
    if AExport then LinkKw := 'export ' else LinkKw := '';
    if VD.IsThreadVar then SegKw := '.tls'
    else if VD.IsTypedConst then SegKw := '.rodata'
    else SegKw := '.data';
    for J := 0 to VD.Names.Count - 1 do
    begin
      VName := VD.Names.Strings[J];
      if FOwnModuleVars.IndexOf(FCurrentUnitName + '|' + VName) < 0 then
        FOwnModuleVars.Add(FCurrentUnitName + '|' + VName);
      Sym := GlobalSymFor(VName, FCurrentUnitName, FCurrentUnitName, FProgramName, FSymTable, FOwnModuleVars);
      if (VD.InitConst <> nil) and (VD.InitConst.RecordImage <> nil) then
        EmitGlobalRecordInitDecl(LinkKw, SegKw, Sym, TD, VD.InitConst.RecordImage)
      else
        EmitGlobalZeroDecl(LinkKw, SegKw, Sym, TD);
    end;
    { Also emit array/set init const data if attached }
    if VD.InitConst <> nil then
    begin
      if VD.InitConst.IsArrayConst then EmitArrayConstData(VD.InitConst, TD);
      if VD.InitConst.IsSet and (VD.InitConst.ConstSetBytes <> nil) then EmitJumboSetConstData(VD.InitConst);
    end;
  end;
end;

procedure TCodeGenPIR.EmitExternalDecls(ABlock: TBlock);
var
  I: Int;
  MD: TMethodDecl;
  Sym: string;
begin
  if ABlock = nil then Exit;
  for I := 0 to ABlock.ProcDecls.Count - 1 do
  begin
    MD := TMethodDecl(ABlock.ProcDecls.Items[I]);
    if not MD.IsExternal then Continue;
    Sym := MethodEmitSym(MD);
    FW.DeclareExternFunc(Sym, BuildExternalFuncSig(MD, Sym, FW));
  end;
end;

procedure TCodeGenPIR.EmitBlockTypesAndData(ABlock: TBlock; AWeak: Boolean);
var
  I, J, Sz, Al: Int;
  TD: TTypeDecl;
  Desc: TTypeDesc;
  CD: TClassTypeDef;
  RD: TRecordTypeDef;
  FD: TFieldDecl;
  Sym, PirTy, LinkKw: string;
  ConstD: TConstDecl;
begin
  if ABlock = nil then Exit;
  if AWeak then LinkKw := 'weak ' else LinkKw := 'export ';

  { Block-level const arrays and jumbo set constants }
  for I := 0 to ABlock.ConstDecls.Count - 1 do
  begin
    ConstD := TConstDecl(ABlock.ConstDecls.Items[I]);
    if ConstD.IsArrayConst then EmitArrayConstData(ConstD);
    if ConstD.IsSet and (ConstD.ConstSetBytes <> nil) then EmitJumboSetConstData(ConstD);
  end;

  for I := 0 to ABlock.TypeDecls.Count - 1 do
  begin
    TD := TTypeDecl(ABlock.TypeDecls.Items[I]);
    Desc := TTypeDesc(TD.ResolvedDesc);
    if (Desc = nil) and (FSymTable <> nil) then
      Desc := FSymTable.FindType(TD.Name);

    if (TD.Def is TClassTypeDef) and (not TClassTypeDef(TD.Def).IsForward) then
    begin
      CD := TClassTypeDef(TD.Def);
      if (Desc <> nil) and (Desc.Kind = tyClass) then
        EmitClassMetadata(TRecordTypeDesc(Desc), CD, AWeak);
      { Class-level consts & static class vars }
      for J := 0 to CD.ConstDecls.Count - 1 do
      begin
        ConstD := TConstDecl(CD.ConstDecls.Items[J]);
        if ConstD.IsArrayConst then EmitArrayConstData(ConstD);
        if ConstD.IsSet and (ConstD.ConstSetBytes <> nil) then EmitJumboSetConstData(ConstD);
      end;
      for J := 0 to CD.Fields.Count - 1 do
      begin
        FD := TFieldDecl(CD.Fields.Items[J]);
        if FD.IsClassVar and (FD.ClassVarEmitName <> '') and (FD.ResolvedType <> nil) then
        begin
          Sym := CodegenMangle(RawSymName(FD.ClassVarEmitName));
          EmitGlobalZeroDecl(LinkKw, '.data', Sym, FD.ResolvedType);
        end;
      end;
    end
    else if (TD.Def is TInterfaceTypeDef) and (not TInterfaceTypeDef(TD.Def).IsForward) then
    begin
      if (Desc <> nil) and (Desc.Kind = tyInterface) then
        EmitInterfaceMetadata(TInterfaceTypeDesc(Desc), AWeak);
    end
    else if TD.Def is TRecordTypeDef then
    begin
      RD := TRecordTypeDef(TD.Def);
      for J := 0 to RD.ConstDecls.Count - 1 do
      begin
        ConstD := TConstDecl(RD.ConstDecls.Items[J]);
        if ConstD.IsArrayConst then EmitArrayConstData(ConstD);
        if ConstD.IsSet and (ConstD.ConstSetBytes <> nil) then EmitJumboSetConstData(ConstD);
      end;
      for J := 0 to RD.Fields.Count - 1 do
      begin
        FD := TFieldDecl(RD.Fields.Items[J]);
        if FD.IsClassVar and (FD.ClassVarEmitName <> '') and (FD.ResolvedType <> nil) then
        begin
          Sym := CodegenMangle(RawSymName(FD.ClassVarEmitName));
          EmitGlobalZeroDecl(LinkKw, '.data', Sym, FD.ResolvedType);
        end;
      end;
    end;
  end;
end;

procedure TCodeGenPIR.EmitClassMethods(ART: TRecordTypeDesc; ACD: TClassTypeDef; AWeak: Boolean);
var
  I: Int;
  MD: TMethodDecl;
begin
  if (ACD = nil) or (ACD.Methods = nil) then Exit;
  for I := 0 to ACD.Methods.Count - 1 do
  begin
    MD := TMethodDecl(ACD.Methods.Items[I]);
    if (MD.Body <> nil) and (not MD.IsAbstract) and (not MD.IsExternal) and
       (MD.TypeParams = nil) and (MD.UnavailableReason = '') then
      EmitFunctionDef(MD, ART, AWeak);
  end;
end;

procedure TCodeGenPIR.EmitRecordMethods(ART: TRecordTypeDesc; ARD: TRecordTypeDef; AWeak: Boolean);
var
  I: Int;
  MD: TMethodDecl;
begin
  if (ARD = nil) or (ARD.Methods = nil) then Exit;
  for I := 0 to ARD.Methods.Count - 1 do
  begin
    MD := TMethodDecl(ARD.Methods.Items[I]);
    if (MD.Body <> nil) and (not MD.IsExternal) and (MD.TypeParams = nil) and
       (MD.UnavailableReason = '') then
      EmitFunctionDef(MD, ART, AWeak);
  end;
end;

procedure TCodeGenPIR.EmitGenericInstances(AGenClasses, AGenRecs, AGenIntfs,
                                           AGenFuncs, AGenMeths: TObjectList);
var
  I, J, Sz, Al: Int;
  GI: TGenericInstance;
  GR: TGenericRecordInstance;
  GIntf: TGenericInterfaceInstance;
  GF: TGenericFuncInstance;
  GM: TGenericMethodInstance;
  OwnerDesc: TTypeDesc;
  FD: TFieldDecl;
  Sym, PirTy: string;
begin
  if AGenIntfs <> nil then
    for I := 0 to AGenIntfs.Count - 1 do
    begin
      GIntf := TGenericInterfaceInstance(AGenIntfs.Items[I]);
      if (GIntf.TypeDesc <> nil) and (GIntf.TypeDesc.Kind = tyInterface) then
        EmitInterfaceMetadata(TInterfaceTypeDesc(GIntf.TypeDesc), True);
    end;

  if AGenClasses <> nil then
    for I := 0 to AGenClasses.Count - 1 do
    begin
      GI := TGenericInstance(AGenClasses.Items[I]);
      if FEmittedGenericTypes.IndexOf(GI.TypeName) >= 0 then Continue;
      FEmittedGenericTypes.Add(GI.TypeName);
      if (GI.TypeDesc <> nil) and (GI.TypeDesc.Kind = tyClass) then
      begin
        EmitClassMetadata(TRecordTypeDesc(GI.TypeDesc), GI.ClassDef, True);
        if (GI.ClassDef <> nil) and (GI.ClassDef.Fields <> nil) then
          for J := 0 to GI.ClassDef.Fields.Count - 1 do
          begin
            FD := TFieldDecl(GI.ClassDef.Fields.Items[J]);
            if FD.IsClassVar and (FD.ClassVarEmitName <> '') and (FD.ResolvedType <> nil) then
            begin
              Sym := CodegenMangle(RawSymName(FD.ClassVarEmitName));
              EmitGlobalZeroDecl('weak ', '.data', Sym, FD.ResolvedType);
            end;
          end;
        EmitClassMethods(TRecordTypeDesc(GI.TypeDesc), GI.ClassDef, True);
      end;
    end;

  if AGenRecs <> nil then
    for I := 0 to AGenRecs.Count - 1 do
    begin
      GR := TGenericRecordInstance(AGenRecs.Items[I]);
      if FEmittedGenericTypes.IndexOf(GR.TypeName) >= 0 then Continue;
      FEmittedGenericTypes.Add(GR.TypeName);
      if (GR.TypeDesc <> nil) and (GR.TypeDesc.Kind = tyRecord) then
        EmitRecordMethods(TRecordTypeDesc(GR.TypeDesc), GR.RecordDef, True);
    end;

  if AGenFuncs <> nil then
    for I := 0 to AGenFuncs.Count - 1 do
    begin
      GF := TGenericFuncInstance(AGenFuncs.Items[I]);
      if FEmittedGenericFuncs.IndexOf(GF.InstName) >= 0 then Continue;
      FEmittedGenericFuncs.Add(GF.InstName);
      if (GF.MethodDecl <> nil) and (GF.MethodDecl.Body <> nil) and
         (GF.MethodDecl.UnavailableReason = '') then
        EmitFunctionDef(GF.MethodDecl, nil, True);
    end;

  if AGenMeths <> nil then
    for I := 0 to AGenMeths.Count - 1 do
    begin
      GM := TGenericMethodInstance(AGenMeths.Items[I]);
      if FEmittedGenericFuncs.IndexOf(GM.OwnerType + '.' + GM.InstName) >= 0 then Continue;
      FEmittedGenericFuncs.Add(GM.OwnerType + '.' + GM.InstName);
      OwnerDesc := nil;
      if FSymTable <> nil then OwnerDesc := FSymTable.FindType(GM.OwnerType);
      if (GM.MethodDecl <> nil) and (GM.MethodDecl.Body <> nil) and
         (GM.MethodDecl.UnavailableReason = '') then
      begin
        if (OwnerDesc <> nil) and ((OwnerDesc.Kind = tyClass) or (OwnerDesc.Kind = tyRecord)) then
          EmitFunctionDef(GM.MethodDecl, TRecordTypeDesc(OwnerDesc), True)
        else
          EmitFunctionDef(GM.MethodDecl, nil, True);
      end;
    end;
end;

{ ------------------------------------------------------------------ }
{ Function / Method emission                                          }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitFunctionDef(ADecl: TMethodDecl; AOwnerClass: TRecordTypeDesc; AWeak: Boolean);
var
  FnSym, LinkKw, RetPirTy, ParamName, CapName, EnvClsSym, EnvRaw, CapPtr: string;
  SigSB: TStringBuilder;
  First, HasSelf, HasEnv: Boolean;
  I, J, Sz, Al: Int;
  P: TMethodParam;
  Slot, HiSlot, CapSlot: TLocalSlot;
  VD: TVarDecl;
  Nested, CapEncl: TMethodDecl;
  EnvRec: TRecordTypeDesc;
  FInfo: TFieldInfo;
  RetVal, BEnvSlot: string;
  SavedDecl: TMethodDecl;
  SavedOwner: TRecordTypeDesc;
  SavedRetTy: TTypeDesc;
  SavedRetAgg, SavedTerm: Boolean;
  SavedSret, SavedSelf, SavedEnv, SavedEpi, SavedDbgScope: string;
  SavedAllocas, SavedBody: TStringBuilder;
  SavedLocals, SavedLoops, SavedFinBodies: TObjectList;
  SavedExcSlots: TStringList;
  CapTy: TTypeDesc;
  ConstD: TConstDecl;
  FltStr, CUId, PtId, SpId, RetDbg, DbgParams: string;
  DeclLine: Int;
begin
  if (ADecl = nil) or (ADecl.Body = nil) or ADecl.IsExternal then Exit;
  if ADecl.TypeParams <> nil then Exit;

  { Emit local const arrays & nested routines first so symbols are cleanly organized }
  for I := 0 to ADecl.Body.ConstDecls.Count - 1 do
  begin
    ConstD := TConstDecl(ADecl.Body.ConstDecls.Items[I]);
    if ConstD.IsArrayConst then EmitArrayConstData(ConstD);
    if ConstD.IsSet and (ConstD.ConstSetBytes <> nil) then EmitJumboSetConstData(ConstD);
  end;

  FnSym := MethodEmitSym(ADecl);
  if FEmittedFuncSyms.IndexOf(FnSym) >= 0 then Exit;
  FEmittedFuncSyms.Add(FnSym);

  { Emit nested routines recursively before this function }
  for I := 0 to ADecl.Body.ProcDecls.Count - 1 do
  begin
    Nested := TMethodDecl(ADecl.Body.ProcDecls.Items[I]);
    if (Nested.Body <> nil) and (not Nested.IsExternal) then
    begin
      if Nested.ResolvedEmitName = '' then
        Nested.ResolvedEmitName := FnSym + '_' + NestedOwnEmitName(Nested);
      EmitFunctionDef(Nested, nil, AWeak);
    end;
  end;

  { Emit synthetic closure env cleanup if this routine allocates a heap env }
  if (ADecl.EnvType <> nil) and (not ADecl.IsAnonThunk) then
  begin
    EnvRec := TRecordTypeDesc(ADecl.EnvType);
    EmitFieldCleanupFunc(EnvRec, CodegenMangle(EnvRec.Name), True);
  end;
  if ADecl.BlockEnvTypes <> nil then
    for I := 0 to ADecl.BlockEnvTypes.Count - 1 do
    begin
      EnvRec := TRecordTypeDesc(ADecl.BlockEnvTypes.Items[I]);
      if EnvRec <> nil then
        EmitFieldCleanupFunc(EnvRec, CodegenMangle(EnvRec.Name), True);
    end;

  { Save outer function state (in case of nested emission) }
  SavedDecl := FCurDecl;
  SavedOwner := FCurOwnerClass;
  SavedRetTy := FCurRetType;
  SavedRetAgg := FCurRetIsAgg;
  SavedSret := FCurSretParam;
  SavedSelf := FCurSelfSlot;
  SavedEnv := FCurEnvSlot;
  SavedEpi := FCurEpilogueLbl;
  SavedDbgScope := FCurDbgScope;
  SavedAllocas := FEntryAllocas;
  SavedBody := FFuncBody;
  SavedTerm := FBlockTerminated;
  SavedLocals := FLocals;
  SavedLoops := FLoops;
  SavedFinBodies := FFinallyBodies;
  SavedExcSlots := FActiveExcSlots;

  FCurDecl := ADecl;
  FCurOwnerClass := AOwnerClass;
  FCurRetType := ADecl.ResolvedReturnType;
  if (FCurRetType <> nil) and (FCurRetType.Kind = tyVoid) then
    FCurRetType := nil;
  FCurRetIsAgg := (FCurRetType <> nil) and IsAggType(FCurRetType);
  FCurSretParam := '';
  FCurSelfSlot := '';
  FCurEnvSlot := '';
  FCurDbgScope := '';
  FEntryAllocas := TStringBuilder.Create();
  FFuncBody := TStringBuilder.Create();
  FBlockTerminated := False;
  FLocals := TObjectList.Create(True);
  FLoops := TObjectList.Create(True);
  FFinallyBodies := TObjectList.Create(False);
  FActiveExcSlots := TStringList.Create();
  FLastLocLine := -1;
  FW.ResetFuncCounters();
  FCurEpilogueLbl := FW.FreshLabel('epilogue');

  try
    HasSelf := (AOwnerClass <> nil) and (not ADecl.IsStatic) and (not ADecl.IsAnonThunk);
    { Note: uSemantic already prepends the hidden `__env: Pointer` parameter as
      ADecl.Params[0] on lifted anonymous-method thunks (IsAnonThunk = True),
      so we only synthesize an extra `%p_env` if Params is empty. }
    HasEnv  := ADecl.IsAnonThunk and (ADecl.Params.Count = 0);

    { Structured PIR debug metadata for -g }
    DeclLine := ADecl.Line;
    if DeclLine <= 0 then DeclLine := 1;
    if FEmitLocs and (FSourceFileId >= 0) then
    begin
      CUId := EnsureDbgCU();
      if (FCurRetType = nil) or FCurRetIsAgg then
        RetDbg := 'void'
      else
        RetDbg := EnsureDbgType(FCurRetType);
      DbgParams := '';
      for I := 0 to ADecl.Params.Count - 1 do
      begin
        P := TMethodParam(ADecl.Params.Items[I]);
        if I > 0 then DbgParams := DbgParams + ', ';
        DbgParams := DbgParams + EnsureDbgType(P.ResolvedType);
      end;
      PtId := FW.FreshDbgId('pt');
      FW.DeclareDbg(PtId, '.dbg_proc_type ' + PtId + ', ret=' + RetDbg + ', params=(' + DbgParams + ')');
      SpId := FW.FreshDbgId('sp');
      FW.DeclareDbg(SpId, '.dbg_proc ' + SpId + ', name="' + PirEscapeStr(ADecl.Name) +
                          '", link="' + PirEscapeStr(FnSym) + '", file=' + IntToStr(FSourceFileId) +
                          ', line=' + IntToStr(DeclLine) + ', type=' + PtId + ', scope=' + CUId);
      FCurDbgScope := SpId;
    end;

    { Build PIR procedure header signature }
    SigSB := TStringBuilder.Create();
    try
      if AWeak then LinkKw := 'weak ' else LinkKw := 'export ';
      SigSB.Append('.proc ');
      SigSB.Append(LinkKw);
      SigSB.Append(PirSym(FnSym));
      SigSB.Append(' (');
      First := True;

      { Param 0: hidden sret pointer for aggregate return }
      if FCurRetIsAgg then
      begin
        FCurSretParam := '%p_sret';
        SigSB.Append('%p_sret: ptr');
        First := False;
      end;

      { Hidden env pointer for anonymous method thunks }
      if HasEnv then
      begin
        if not First then SigSB.Append(', ');
        SigSB.Append('%p_env: ptr');
        First := False;
      end;

      { Hidden Self pointer for instance methods }
      if HasSelf then
      begin
        if not First then SigSB.Append(', ');
        SigSB.Append('%p_self: ptr');
        First := False;
      end;

      { Captured outer variables for nested procedures }
      if ADecl.CapturedVars <> nil then
        for I := 0 to ADecl.CapturedVars.Count - 1 do
        begin
          if not First then SigSB.Append(', ');
          First := False;
          SigSB.Append('%p_cap_' + IntToStr(I) + ': ptr');
        end;

      { Explicit user parameters }
      for I := 0 to ADecl.Params.Count - 1 do
      begin
        P := TMethodParam(ADecl.Params.Items[I]);
        if not First then SigSB.Append(', ');
        First := False;
        if P.IsOpenArray then
          SigSB.Append('%p_' + IntToStr(I) + ': ptr, %p_' + IntToStr(I) + '_hi: i64')
        else if P.IsVarParam or IsAggType(P.ResolvedType) then
          SigSB.Append('%p_' + IntToStr(I) + ': ptr')
        else
          SigSB.Append('%p_' + IntToStr(I) + ': ' + PirScalarType(P.ResolvedType) +
                       PirSmallIntExtAttr(P.ResolvedType));
      end;

      SigSB.Append(') : ');
      if (FCurRetType = nil) or FCurRetIsAgg then
        RetPirTy := 'void'
      else
        RetPirTy := PirScalarType(FCurRetType);
      SigSB.Append(RetPirTy);
      SigSB.Append(', cc "c"');
      if (FCurRetType <> nil) and (not FCurRetIsAgg) then
        SigSB.Append(PirSmallIntRetExtAttr(FCurRetType));
      if FCurDbgScope <> '' then
        SigSB.Append(', !dbg ' + FCurDbgScope);

      { Pure assembly procedure (`assembler; nostackframe; asm ... end;`):
        lower directly to a PIR §4.4 `naked` procedure with `.asm "..."`.
        On Darwin/Mach-O, rewrite ELF-style `.L<name>` local labels to Mach-O
        assembler-local `L<name>` labels. }
      if (ADecl.Body.Stmts.Count = 1) and (TASTStmt(ADecl.Body.Stmts.Items[0]) is TAsmStmt) then
      begin
        FltStr := TAsmStmt(ADecl.Body.Stmts.Items[0]).Code;
        if Pos('darwin', LowerCase(FW.GetTargetTriple())) >= 0 then
        begin
          RetVal := '';
          I := 0;
          while I < Length(FltStr) do
          begin
            if (StrAt(FltStr, I) = Ord('.')) and (I + 1 < Length(FltStr)) and
               (StrAt(FltStr, I + 1) = Ord('L')) and
               ((I = 0) or (StrAt(FltStr, I - 1) <= 32) or (StrAt(FltStr, I - 1) = Ord(','))) then
            begin
              RetVal := RetVal + 'L';
              I := I + 2;
            end
            else
            begin
              RetVal := RetVal + Copy(FltStr, I, 1);
              I := I + 1;
            end;
          end;
          FltStr := RetVal;
        end;
        if (Pos('x86_64', LowerCase(FW.GetTargetTriple())) >= 0) or
           (Pos('amd64', LowerCase(FW.GetTargetTriple())) >= 0) then
          FltStr := #9'.att_syntax prefix'#10 + FltStr + #10#9'.intel_syntax noprefix'#10;
        SigSB.Append(', naked');
        FW.EmitFuncLine(SigSB.ToString());
        FW.EmitFuncLine('    .asm "' + PirEscapeStr(FltStr) + '"');
        FW.EmitFuncLine('.endproc');
        FW.EmitFuncBlank();
        Exit;
      end;

      { ---- Function prologue: bind params into local slots ---- }
      if HasEnv then
      begin
        Slot := AddLocal('__env', nil, False);
        Slot.SkipRelease := True;
        FCurEnvSlot := Slot.SlotReg;
        EmitI('store.ptr %p_env, ' + FCurEnvSlot + ', align 8');
      end;

      if HasSelf then
      begin
        { Record Self is passed as a pointer (%p_self: ptr) to the aggregate,
          so treat it as a var-param pointer slot just like any var record. }
        Slot := AddLocal('Self', AOwnerClass, (AOwnerClass <> nil) and IsAggType(AOwnerClass));
        Slot.SkipRelease := True;
        FCurSelfSlot := Slot.SlotReg;
        EmitI('store.ptr %p_self, ' + FCurSelfSlot + ', align 8');
      end;

      { Bind Result slot }
      if FCurRetType <> nil then
      begin
        if FCurRetIsAgg then
        begin
          Slot := AddLocal('Result', FCurRetType, True);
          Slot.SkipRelease := True;
          EmitDbgVarDeclare('Result', FCurRetType, Slot.SlotReg, DeclLine, 0, True);
          EmitI('store.ptr %p_sret, ' + Slot.SlotReg + ', align 8');
          EmitZeroMem('%p_sret', PirTypeByteSize(FCurRetType), PirTypeAlign(FCurRetType));
        end
        else
        begin
          Slot := AddLocal('Result', FCurRetType, False);
          Slot.SkipRelease := True;
          EmitDbgVarDeclare('Result', FCurRetType, Slot.SlotReg, DeclLine, 0, False);
          EmitZeroMem(Slot.SlotReg, PirTypeByteSize(FCurRetType), PirTypeAlign(FCurRetType));
        end;
      end;

      { Bind nested captured vars }
      if ADecl.CapturedVars <> nil then
        for I := 0 to ADecl.CapturedVars.Count - 1 do
        begin
          CapName := ADecl.CapturedVars.Strings[I];
          CapTy := NestedCapturedVarType(ADecl, CapName);
          if (CapTy = nil) and SameText(CapName, 'Self') then
          begin
            CapEncl := ADecl.EnclosingDecl;
            while (CapEncl <> nil) and (CapEncl.OwnerTypeName = '') do
              CapEncl := CapEncl.EnclosingDecl;
            if (CapEncl <> nil) and (FSymTable <> nil) then
              CapTy := FSymTable.FindType(CapEncl.OwnerTypeName);
          end;
          CapSlot := AddLocal(CapName, CapTy, True);
          CapSlot.SkipRelease := True;
          EmitI('store.ptr %p_cap_' + IntToStr(I) + ', ' + CapSlot.SlotReg + ', align 8');
          if SameText(CapName, 'Self') then
          begin
            if (CapTy <> nil) and IsAggType(CapTy) then
              FCurSelfSlot := CapSlot.SlotReg
            else
              FCurSelfSlot := '%p_cap_' + IntToStr(I);
          end;
        end;

      { Bind explicit parameters }
      for I := 0 to ADecl.Params.Count - 1 do
      begin
        P := TMethodParam(ADecl.Params.Items[I]);
        ParamName := '%p_' + IntToStr(I);
        if P.IsOpenArray then
        begin
          Slot := AddLocal(P.ParamName, P.ResolvedType, False);
          Slot.IsParam := True;
          Slot.SkipRelease := True;
          EmitI('store.ptr ' + ParamName + ', ' + Slot.SlotReg + ', align 8');
          HiSlot := AddLocal(P.ParamName + '_high', FSymTable.TypeInt64, False);
          HiSlot.IsParam := True;
          HiSlot.IsOpenArrayHigh := True;
          HiSlot.SkipRelease := True;
          EmitI('store.i64 ' + ParamName + '_hi, ' + HiSlot.SlotReg + ', align 8');
        end
        else if P.IsVarParam then
        begin
          Slot := AddLocal(P.ParamName, P.ResolvedType, True);
          Slot.IsParam := True;
          Slot.IsVarParam := True;
          Slot.SkipRelease := True;
          EmitI('store.ptr ' + ParamName + ', ' + Slot.SlotReg + ', align 8');
        end
        else if IsAggType(P.ResolvedType) then
        begin
          if P.IsConstParam then
          begin
            Slot := AddLocal(P.ParamName, P.ResolvedType, True);
            Slot.IsParam := True;
            Slot.IsConstParam := True;
            Slot.SkipRelease := True;
            EmitI('store.ptr ' + ParamName + ', ' + Slot.SlotReg + ', align 8');
          end
          else
          begin
            Slot := AddLocal(P.ParamName, P.ResolvedType, False);
            Slot.IsParam := True;
            EmitCopyMem(Slot.SlotReg, ParamName, PirTypeByteSize(P.ResolvedType), PirTypeAlign(P.ResolvedType));
            EmitRetainAt(Slot.SlotReg, P.ResolvedType);
          end;
        end
        else
        begin
          Slot := AddLocal(P.ParamName, P.ResolvedType, False);
          Slot.IsParam := True;
          Slot.IsConstParam := P.IsConstParam;
          if (not P.IsConstParam) and (not (ADecl.IsAnonThunk and (I = 0))) and
             (ArcScopeExitReleaseKind(P.ResolvedType) <> arkNone) then
          begin
            EmitRetainVal(ParamName, P.ResolvedType);
            Slot.SkipRelease := False;
          end
          else
            Slot.SkipRelease := True;
          StoreScalar(ParamName, Slot.SlotReg, P.ResolvedType);
        end;
        EmitDbgVarDeclare(P.ParamName, P.ResolvedType, Slot.SlotReg, P.Line, I + 1, Slot.IsIndirect);
        if ADecl.IsAnonThunk and (I = 0) and (FCurEnvSlot = '') then
          FCurEnvSlot := Slot.SlotReg;
      end;

      { Allocate closure heap environment if this enclosing routine has EnvCaptured }
      if (ADecl.EnvType <> nil) and (not ADecl.IsAnonThunk) then
      begin
        EnvRec := TRecordTypeDesc(ADecl.EnvType);
        EnvClsSym := '_FieldCleanup_' + CodegenMangle(EnvRec.Name);
        Slot := AddLocal('__envp', FSymTable.FindType('TObject'), False);
        FCurEnvSlot := Slot.SlotReg;
        EnvRaw := FW.FreshTmp('ec');
        EmitI(EnvRaw + ' = addr ' + PirSym(EnvClsSym));
        CapPtr := EmitCallVal('_ClassAlloc', '(%sz: i64, %cl: ptr) : ptr, cc "c"', 'ptr',
                              IntToStr(EnvRec.TotalSize()) + ', ' + EnvRaw);
        EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', CapPtr);
        EmitI('store.ptr ' + CapPtr + ', ' + FCurEnvSlot + ', align 8');

        { Copy any captured params or Self into the heap env }
        for I := 0 to EnvRec.Fields.Count - 1 do
        begin
          FInfo := TFieldInfo(EnvRec.Fields.Items[I]);
          Slot := FindLocal(FInfo.Name);
          if Slot <> nil then
          begin
            EnvRaw := FW.FreshTmp('eb');
            EmitI(EnvRaw + ' = load.ptr ' + FCurEnvSlot + ', align 8');
            if FInfo.Offset = 0 then CapPtr := EnvRaw
            else
            begin
              CapPtr := FW.FreshTmp('ef');
              EmitI(CapPtr + ' = ptr_add.i64 ' + EnvRaw + ', ' + IntToStr(FInfo.Offset) + ' [inbounds]');
            end;
            if IsAggType(FInfo.TypeDesc) then
              EmitManagedCopy(CapPtr, LocalAddr(Slot), FInfo.TypeDesc, False)
            else
            begin
              RetVal := LoadScalar(LocalAddr(Slot), FInfo.TypeDesc);
              if ArcScopeExitReleaseKind(FInfo.TypeDesc) <> arkNone then
                EmitStoreManagedScalar(CapPtr, RetVal, FInfo.TypeDesc, False, FInfo.IsWeak, FInfo.IsUnretained)
              else
                StoreScalar(RetVal, CapPtr, FInfo.TypeDesc);
            end;
          end;
        end;
      end;

      { Allocate block-scoped env pointer slots (initialized to nil) }
      if ADecl.BlockEnvTypes <> nil then
        for I := 0 to ADecl.BlockEnvTypes.Count - 1 do
        begin
          BEnvSlot := '__envp_b' + IntToStr(I);
          Slot := AddLocal(BEnvSlot, FSymTable.FindType('TObject'), False);
          EmitI('store.ptr null, ' + Slot.SlotReg + ', align 8');
        end;

      { Allocate local variables (zero-initialized so ARC slots start nil) }
      for I := 0 to ADecl.Body.Decls.Count - 1 do
      begin
        VD := TVarDecl(ADecl.Body.Decls.Items[I]);
        if VD.ResolvedType = nil then Continue;
        Sz := PirTypeByteSize(VD.ResolvedType);
        Al := PirTypeAlign(VD.ResolvedType);
        for J := 0 to VD.Names.Count - 1 do
        begin
          { Skip locals that live in the heap closure env }
          if (ADecl.EnvCaptured <> nil) and (ADecl.EnvCaptured.IndexOf(VD.Names.Strings[J]) >= 0) then
            Continue;
          if (ADecl.BlockEnvCaptured <> nil) and (ADecl.BlockEnvCaptured.IndexOf(VD.Names.Strings[J]) >= 0) then
            Continue;
          Slot := AddLocal(VD.Names.Strings[J], VD.ResolvedType, False);
          Slot.IsWeak := VD.IsWeak;
          Slot.IsUnretained := VD.IsUnretained;
          EmitDbgVarDeclare(VD.Names.Strings[J], VD.ResolvedType, Slot.SlotReg, VD.Line, 0, False);
          EmitZeroMem(Slot.SlotReg, Sz, Al);
          { Handle local variable initializer (var X: Int = 42;) }
          if (VD.InitConst <> nil) and (not VD.IsBlockScoped) then
          begin
            if VD.InitConst.IsString then
            begin
              RetVal := EmitStringLitPtr(VD.InitConst.StrVal);
              EmitStoreManagedScalar(Slot.SlotReg, RetVal, VD.ResolvedType, False, False, False);
            end
            else if VD.InitConst.IsFloat then
            begin
              FltStr := FormatPirFloatLit(VD.InitConst.StrVal);
              StoreScalar(FltStr, Slot.SlotReg, VD.ResolvedType);
            end
            else if IsFloatScalarType(VD.ResolvedType) then
              StoreScalar(FormatPirFloatLit(IntToStr(VD.InitConst.IntVal)), Slot.SlotReg, VD.ResolvedType)
            else if not IsAggType(VD.ResolvedType) then
              StoreScalar(IntToStr(VD.InitConst.IntVal), Slot.SlotReg, VD.ResolvedType);
          end;
        end;
      end;

      { Emit function body statements }
      for I := 0 to ADecl.Body.Stmts.Count - 1 do
        EmitStmt(TASTStmt(ADecl.Body.Stmts.Items[I]));

      { Jump to epilogue if not already terminated }
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + FCurEpilogueLbl);
        FBlockTerminated := True;
      end;

      { ---- Epilogue: scope-exit ARC releases and return ---- }
      EmitL(FCurEpilogueLbl);
      EmitScopeExitReleases();
      if (FCurRetType = nil) or FCurRetIsAgg then
        EmitI('ret')
      else
      begin
        Slot := FindLocal('Result');
        RetVal := LoadScalar(Slot.SlotReg, FCurRetType);
        EmitI('ret ' + RetVal);
      end;

      FW.EmitFuncLine(SigSB.ToString());
      FW.EmitFuncLine('entry:');
      if FEntryAllocas.Length > 0 then
        FW.EmitFuncRaw(FEntryAllocas.ToString());
      FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
      FW.EmitFuncBlank();
    finally
      SigSB.Free();
    end;
  finally
    FEntryAllocas.Free();
    FFuncBody.Free();
    FLocals.Free();
    FLoops.Free();
    FFinallyBodies.Free();
    FActiveExcSlots.Free();
    FCurDecl := SavedDecl;
    FCurOwnerClass := SavedOwner;
    FCurRetType := SavedRetTy;
    FCurRetIsAgg := SavedRetAgg;
    FCurSretParam := SavedSret;
    FCurSelfSlot := SavedSelf;
    FCurEnvSlot := SavedEnv;
    FCurEpilogueLbl := SavedEpi;
    FCurDbgScope := SavedDbgScope;
    FEntryAllocas := SavedAllocas;
    FFuncBody := SavedBody;
    FBlockTerminated := SavedTerm;
    FLocals := SavedLocals;
    FLoops := SavedLoops;
    FFinallyBodies := SavedFinBodies;
    FActiveExcSlots := SavedExcSlots;
  end;
end;

procedure TCodeGenPIR.EmitGlobalInitAssigns(ABlock: TBlock);
var
  I, J: Int;
  VD: TVarDecl;
  GAddr, V, FltStr, ConstSym, CAddr: string;
begin
  if ABlock = nil then Exit;
  for I := 0 to ABlock.Decls.Count - 1 do
  begin
    VD := TVarDecl(ABlock.Decls.Items[I]);
    if (VD.InitConst = nil) or (VD.ResolvedType = nil) then Continue;
    if VD.InitConst.RecordImage <> nil then Continue;
    for J := 0 to VD.Names.Count - 1 do
    begin
      GAddr := GlobalAddr(VD.Names.Strings[J], FCurrentUnitName);
      if VD.InitConst.IsArrayConst then
      begin
        if VD.InitConst.ResolvedEmitName <> '' then
          ConstSym := CodegenMangle(RawSymName(VD.InitConst.ResolvedEmitName))
        else
          ConstSym := CodegenMangle(RawSymName(VD.InitConst.Name));
        CAddr := FW.FreshTmp('ca');
        EmitI(CAddr + ' = addr ' + PirSym(ConstSym));
        EmitManagedCopy(GAddr, CAddr, VD.ResolvedType, False);
      end
      else if VD.InitConst.IsSet and (VD.InitConst.ConstSetBytes <> nil) then
      begin
        if VD.InitConst.ResolvedSetEmitName <> '' then
          ConstSym := CodegenMangle(RawSymName(VD.InitConst.ResolvedSetEmitName))
        else
          ConstSym := CodegenMangle(RawSymName(VD.InitConst.Name));
        CAddr := FW.FreshTmp('sa');
        EmitI(CAddr + ' = addr ' + PirSym(ConstSym));
        EmitCopyMem(GAddr, CAddr, PirTypeByteSize(VD.ResolvedType), 1);
      end
      else if VD.InitConst.IsString then
      begin
        V := EmitStringLitPtr(VD.InitConst.StrVal);
        EmitStoreManagedScalar(GAddr, V, VD.ResolvedType, False, False, False);
      end
      else if VD.InitConst.IsFloat then
      begin
        FltStr := FormatPirFloatLit(VD.InitConst.StrVal);
        StoreScalar(FltStr, GAddr, VD.ResolvedType);
      end
      else if IsFloatScalarType(VD.ResolvedType) then
        StoreScalar(FormatPirFloatLit(IntToStr(VD.InitConst.IntVal)), GAddr, VD.ResolvedType)
      else if not IsAggType(VD.ResolvedType) then
        StoreScalar(IntToStr(VD.InitConst.IntVal), GAddr, VD.ResolvedType);
    end;
  end;
end;

procedure TCodeGenPIR.EmitGlobalReleases(ABlock: TBlock);
var
  I, J: Int;
  VD: TVarDecl;
  GAddr: string;
begin
  if ABlock = nil then Exit;
  for I := ABlock.Decls.Count - 1 downto 0 do
  begin
    VD := TVarDecl(ABlock.Decls.Items[I]);
    if VD.IsThreadVar or VD.IsUnretained or VD.IsTypedConst or (VD.ResolvedType = nil) then Continue;
    for J := 0 to VD.Names.Count - 1 do
    begin
      if VD.IsWeak then
      begin
        GAddr := GlobalAddr(VD.Names.Strings[J], FCurrentUnitName);
        EmitCallVoid('_WeakClear', '(%s: ptr) : void, cc "c"', GAddr);
      end
      else if ArcScopeExitReleaseKind(VD.ResolvedType) <> arkNone then
      begin
        GAddr := GlobalAddr(VD.Names.Strings[J], FCurrentUnitName);
        EmitReleaseAt(GAddr, VD.ResolvedType, True);
      end;
    end;
  end;
end;

procedure TCodeGenPIR.EmitUnitInitFini(AUnit: TUnit);
var
  InitSym, FiniSym: string;
  HasInit, HasFini: Boolean;
  I: Int;
begin
  HasInit := UnitNeedsInit(AUnit);
  { Also need init if any unit global has an InitConst }
  if (not HasInit) and (AUnit.IntfBlock <> nil) then
    for I := 0 to AUnit.IntfBlock.Decls.Count - 1 do
      if (TVarDecl(AUnit.IntfBlock.Decls.Items[I]).InitConst <> nil) and
         (TVarDecl(AUnit.IntfBlock.Decls.Items[I]).InitConst.RecordImage = nil) then HasInit := True;
  if (not HasInit) and (AUnit.ImplBlock <> nil) then
    for I := 0 to AUnit.ImplBlock.Decls.Count - 1 do
      if (TVarDecl(AUnit.ImplBlock.Decls.Items[I]).InitConst <> nil) and
         (TVarDecl(AUnit.ImplBlock.Decls.Items[I]).InitConst.RecordImage = nil) then HasInit := True;

  if HasInit then
  begin
    InitSym := CodegenMangle(AUnit.Name) + '_init';
    if FUnitInits.IndexOf(InitSym) < 0 then FUnitInits.Add(InitSym);
    FEntryAllocas := TStringBuilder.Create();
    FFuncBody := TStringBuilder.Create();
    FBlockTerminated := False;
    FLocals := TObjectList.Create(True);
    FLoops := TObjectList.Create(True);
    FFinallyBodies := TObjectList.Create(False);
    FActiveExcSlots := TStringList.Create();
    FW.ResetFuncCounters();
    FCurDecl := nil;
    FCurOwnerClass := nil;
    FCurRetType := nil;
    FCurRetIsAgg := False;
    FCurDbgScope := '';
    FCurEpilogueLbl := FW.FreshLabel('epilogue');
    try
      EmitGlobalInitAssigns(AUnit.IntfBlock);
      EmitGlobalInitAssigns(AUnit.ImplBlock);
      if AUnit.InitStmts <> nil then
        for I := 0 to AUnit.InitStmts.Count - 1 do
          EmitStmt(TASTStmt(AUnit.InitStmts.Items[I]));
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + FCurEpilogueLbl);
        FBlockTerminated := True;
      end;
      EmitL(FCurEpilogueLbl);
      EmitI('ret');
      FW.EmitFuncLine('.proc export ' + PirSym(InitSym) + ' () : void, cc "c"');
      FW.EmitFuncLine('entry:');
      if FEntryAllocas.Length > 0 then FW.EmitFuncRaw(FEntryAllocas.ToString());
      FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
      FW.EmitFuncBlank();
    finally
      FEntryAllocas.Free(); FEntryAllocas := nil;
      FFuncBody.Free(); FFuncBody := nil;
      FLocals.Free(); FLocals := nil;
      FLoops.Free(); FLoops := nil;
      FFinallyBodies.Free(); FFinallyBodies := nil;
      FActiveExcSlots.Free(); FActiveExcSlots := nil;
    end;
  end;

  HasFini := UnitNeedsFini(AUnit);
  if HasFini then
  begin
    FiniSym := CodegenMangle(AUnit.Name) + '_fini';
    if FUnitFinis.IndexOf(FiniSym) < 0 then FUnitFinis.Add(FiniSym);
    FEntryAllocas := TStringBuilder.Create();
    FFuncBody := TStringBuilder.Create();
    FBlockTerminated := False;
    FLocals := TObjectList.Create(True);
    FLoops := TObjectList.Create(True);
    FFinallyBodies := TObjectList.Create(False);
    FActiveExcSlots := TStringList.Create();
    FW.ResetFuncCounters();
    FCurDecl := nil;
    FCurOwnerClass := nil;
    FCurRetType := nil;
    FCurRetIsAgg := False;
    FCurDbgScope := '';
    FCurEpilogueLbl := FW.FreshLabel('epilogue');
    try
      if AUnit.FinalStmts <> nil then
        for I := 0 to AUnit.FinalStmts.Count - 1 do
          EmitStmt(TASTStmt(AUnit.FinalStmts.Items[I]));
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + FCurEpilogueLbl);
        FBlockTerminated := True;
      end;
      EmitL(FCurEpilogueLbl);
      EmitGlobalReleases(AUnit.ImplBlock);
      EmitGlobalReleases(AUnit.IntfBlock);
      EmitI('ret');
      FW.EmitFuncLine('.proc export ' + PirSym(FiniSym) + ' () : void, cc "c"');
      FW.EmitFuncLine('entry:');
      if FEntryAllocas.Length > 0 then FW.EmitFuncRaw(FEntryAllocas.ToString());
      FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
      FW.EmitFuncBlank();
    finally
      FEntryAllocas.Free(); FEntryAllocas := nil;
      FFuncBody.Free(); FFuncBody := nil;
      FLocals.Free(); FLocals := nil;
      FLoops.Free(); FLoops := nil;
      FFinallyBodies.Free(); FFinallyBodies := nil;
      FActiveExcSlots.Free(); FActiveExcSlots := nil;
    end;
  end;
end;

procedure TCodeGenPIR.EmitProgramTeardown(AProg: TProgram);
var
  I: Int;
begin
  FEntryAllocas := TStringBuilder.Create();
  FFuncBody := TStringBuilder.Create();
  FBlockTerminated := False;
  FLocals := TObjectList.Create(True);
  FLoops := TObjectList.Create(True);
  FFinallyBodies := TObjectList.Create(False);
  FActiveExcSlots := TStringList.Create();
  FW.ResetFuncCounters();
  FCurDecl := nil;
  FCurOwnerClass := nil;
  FCurRetType := nil;
  FCurRetIsAgg := False;
  FCurSretParam := '';
  FCurSelfSlot := '';
  FCurEnvSlot := '';
  FCurDbgScope := '';
  FCurEpilogueLbl := FW.FreshLabel('td_exit');
  FLastLocLine := -1;
  try
    EmitGlobalReleases(AProg.Block);
    for I := FUnitFinis.Count - 1 downto 0 do
      EmitI('call ' + PirSym(FUnitFinis.Strings[I]) + '()');
    EmitI('ret');
    FW.EmitFuncLine('.proc @__blaise_program_teardown () : void, cc "c"');
    FW.EmitFuncLine('entry:');
    if FEntryAllocas.Length > 0 then
      FW.EmitFuncRaw(FEntryAllocas.ToString());
    FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
    FW.EmitFuncBlank();
  finally
    FEntryAllocas.Free(); FEntryAllocas := nil;
    FFuncBody.Free(); FFuncBody := nil;
    FLocals.Free(); FLocals := nil;
    FLoops.Free(); FLoops := nil;
    FFinallyBodies.Free(); FFinallyBodies := nil;
    FActiveExcSlots.Free(); FActiveExcSlots := nil;
  end;
end;

procedure TCodeGenPIR.EmitMainFunction(AProg: TProgram);
var
  I: Int;
  CUId, PtId, SpId, MainHdr, TdPtr: string;
begin
  EmitProgramTeardown(AProg);

  FEntryAllocas := TStringBuilder.Create();
  FFuncBody := TStringBuilder.Create();
  FBlockTerminated := False;
  FLocals := TObjectList.Create(True);
  FLoops := TObjectList.Create(True);
  FFinallyBodies := TObjectList.Create(False);
  FActiveExcSlots := TStringList.Create();
  FW.ResetFuncCounters();
  FCurDecl := nil;
  FCurOwnerClass := nil;
  FCurRetType := nil;
  FCurRetIsAgg := False;
  FCurSretParam := '';
  FCurSelfSlot := '';
  FCurEnvSlot := '';
  FCurDbgScope := '';
  FCurEpilogueLbl := FW.FreshLabel('main_exit');
  FLastLocLine := -1;

  try
    if FEmitLocs and (FSourceFileId >= 0) then
    begin
      CUId := EnsureDbgCU();
      FW.DeclareDbg('!dt_i32', '.dbg_base !dt_i32, name="Int32", bits=32, enc=signed');
      FW.DeclareDbg('!dt_ptr', '.dbg_base !dt_ptr, name="Pointer", bits=64, enc=address');
      PtId := FW.FreshDbgId('pt');
      FW.DeclareDbg(PtId, '.dbg_proc_type ' + PtId + ', ret=!dt_i32, params=(!dt_i32, !dt_ptr)');
      SpId := FW.FreshDbgId('sp');
      FW.DeclareDbg(SpId, '.dbg_proc ' + SpId + ', name="main", link="main", file=' +
                          IntToStr(FSourceFileId) + ', line=1, type=' + PtId + ', scope=' + CUId);
      FCurDbgScope := SpId;
    end;

    EmitCallVoid('_SetArgs', '(%argc: i32 signext, %argv: ptr) : void, cc "c"', '%argc, %argv');
    EmitCallVoid('_BlaiseInit', '() : void, cc "c"', '');
    if FDebugMode then
      EmitCallVoid('_LeakTrackerEnable', '() : void, cc "c"', '');

    { Call dependency unit initializers in dependency order }
    for I := 0 to FUnitInits.Count - 1 do
      EmitI('call ' + PirSym(FUnitInits.Strings[I]) + '()');

    { Register program teardown so Halt() also runs unit finalization & global releases }
    TdPtr := FW.FreshTmp('td');
    EmitI(TdPtr + ' = addr @__blaise_program_teardown');
    EmitCallVoid('_SetProgramTeardown', '(%fn: ptr) : void, cc "c"', TdPtr);

    { Initialize program-level initialized globals }
    EmitGlobalInitAssigns(AProg.Block);

    { Program body statements }
    if AProg.Block <> nil then
      for I := 0 to AProg.Block.Stmts.Count - 1 do
        EmitStmt(TASTStmt(AProg.Block.Stmts.Items[I]));

    if not FBlockTerminated then
    begin
      EmitI('jmp ' + FCurEpilogueLbl);
      FBlockTerminated := True;
    end;

    EmitL(FCurEpilogueLbl);
    EmitScopeExitReleases();
    EmitCallVoid('_RunProgramTeardown', '() : void, cc "c"', '');
    EmitI('ret 0');

    MainHdr := '.proc export @main (%argc: i32 signext, %argv: ptr) : i32, cc "c", signext';
    if FCurDbgScope <> '' then
      MainHdr := MainHdr + ', !dbg ' + FCurDbgScope;
    FW.EmitFuncLine(MainHdr);
    FW.EmitFuncLine('entry:');
    if FEntryAllocas.Length > 0 then
      FW.EmitFuncRaw(FEntryAllocas.ToString());
    FW.EmitFuncLine(FFuncBody.ToString() + '.endproc');
    FW.EmitFuncBlank();
  finally
    FCurDbgScope := '';
    FEntryAllocas.Free(); FEntryAllocas := nil;
    FFuncBody.Free(); FFuncBody := nil;
    FLocals.Free(); FLocals := nil;
    FLoops.Free(); FLoops := nil;
    FFinallyBodies.Free(); FFinallyBodies := nil;
  end;
end;

{ ------------------------------------------------------------------ }
{ L-Value Address Resolution                                          }
{ ------------------------------------------------------------------ }

function TCodeGenPIR.EmitLValueAddr(AExpr: TASTExpr; out AOutType: TTypeDesc): string;
var
  DummyAl: Int;
begin
  Result := EmitLValueAddrAlign(AExpr, AOutType, DummyAl);
end;

function TCodeGenPIR.EmitLValueAddrAlign(AExpr: TASTExpr; out AOutType: TTypeDesc;
                                         out AOutAlign: Int): string;
var
  Id: TIdentExpr;
  FA: TFieldAccessExpr;
  Sub: TStringSubscriptExpr;
  Dr: TDerefExpr;
  BasePtr, IdxVal, Idx64, AdjIdx, Off, ConstSym, TmpBuf: string;
  BaseTy, ElemTy: TTypeDesc;
  SAT: TStaticArrayTypeDesc;
  ElemSz, BaseAl: Int;
  Slot: TLocalSlot;
  Sym: TSymbol;
begin
  AOutType := nil;
  AOutAlign := 1;
  if AExpr = nil then
    raise EPIRCodeGenError.Create('nil l-value expression');
  AOutType := AExpr.ResolvedType;
  AOutAlign := PirTypeAlign(AOutType);

  if AExpr is TIdentExpr then
  begin
    Id := TIdentExpr(AExpr);
    if Id.ConstArraySymbol <> '' then
    begin
      ConstSym := CodegenMangle(RawSymName(Id.ConstArraySymbol));
      Result := FW.FreshTmp('ca');
      EmitI(Result + ' = addr ' + PirSym(ConstSym));
      Exit;
    end;
    if Id.IsImplicitSelf and (Id.ImplicitFieldInfo <> nil) then
    begin
      BasePtr := LoadSelfPtr();
      AOutAlign := GcdAlign(CurSelfAlign(), TFieldInfo(Id.ImplicitFieldInfo).Offset, PirTypeAlign(AOutType));
      if TFieldInfo(Id.ImplicitFieldInfo).Offset = 0 then Exit(BasePtr);
      Result := FW.FreshTmp('fp');
      EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' +
            IntToStr(TFieldInfo(Id.ImplicitFieldInfo).Offset) + ' [inbounds]');
      Exit;
    end;
    Result := VarAddr(Id.Name, Id.IsGlobal, Id.ResolvedOwnerUnit);
    Exit;
  end;

  if AExpr is TFieldAccessExpr then
  begin
    FA := TFieldAccessExpr(AExpr);
    if FA.IsClassVarRead and (FA.ClassVarEmitName <> '') then
    begin
      Result := FW.FreshTmp('cv');
      EmitI(Result + ' = addr ' + PirSym(CodegenMangle(RawSymName(FA.ClassVarEmitName))));
      Exit;
    end;
    if FA.ConstArraySymbol <> '' then
    begin
      Result := FW.FreshTmp('ca');
      EmitI(Result + ' = addr ' + PirSym(CodegenMangle(RawSymName(FA.ConstArraySymbol))));
      Exit;
    end;
    BaseAl := 8;
    if FA.Base <> nil then
    begin
      if (FA.Base.ResolvedType <> nil) and (FA.Base.ResolvedType.Kind = tyClass) then
      begin
        BasePtr := EmitExpr(FA.Base);
        BaseAl := 8;
      end
      else
        BasePtr := EmitLValueAddrAlign(FA.Base, BaseTy, BaseAl);
    end
    else
    begin
      if FA.IsImplicitSelf and (FA.ImplicitBaseInfo <> nil) then
      begin
        BasePtr := LoadSelfPtr();
        BaseAl := GcdAlign(CurSelfAlign(), FA.ImplicitBaseInfo.Offset, PirTypeAlign(FA.ImplicitBaseInfo.TypeDesc));
        if FA.ImplicitBaseInfo.Offset <> 0 then
        begin
          TmpBuf := FW.FreshTmp('bf');
          EmitI(TmpBuf + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(FA.ImplicitBaseInfo.Offset) + ' [inbounds]');
          BasePtr := TmpBuf;
        end;
        if FA.IsClassAccess then
        begin
          TmpBuf := FW.FreshTmp('co');
          EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align ' + IntToStr(GcdAlign(BaseAl, 0, 8)));
          BasePtr := TmpBuf;
          BaseAl := 8;
        end;
      end
      else
      begin
        BasePtr := VarAddr(FA.RecordName, FA.IsGlobal, '');
        if FA.IsClassAccess then
        begin
          TmpBuf := FW.FreshTmp('co');
          EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align 8');
          BasePtr := TmpBuf;
          BaseAl := 8;
        end
        else
        begin
          BaseTy := nil;
          Slot := FindLocal(FA.RecordName);
          if Slot <> nil then BaseTy := Slot.TypeDesc
          else if FSymTable <> nil then
          begin
            Sym := FSymTable.Lookup(FA.RecordName);
            if Sym <> nil then BaseTy := Sym.TypeDesc;
          end;
          if BaseTy <> nil then BaseAl := PirTypeAlign(BaseTy);
        end;
      end;
    end;
    if FA.FieldInfo <> nil then
    begin
      BaseAl := GcdAlign(BaseAl, FA.FieldInfo.Offset, PirTypeAlign(FA.FieldInfo.TypeDesc));
      if FA.FieldInfo.Offset <> 0 then
      begin
        TmpBuf := FW.FreshTmp('fp');
        EmitI(TmpBuf + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(FA.FieldInfo.Offset) + ' [inbounds]');
        BasePtr := TmpBuf;
      end;
      if FA.IsCharAccess and (FA.PropIndexExpr <> nil) then
      begin
        TmpBuf := FW.FreshTmp('sf');
        EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align ' + IntToStr(GcdAlign(BaseAl, 0, 8)));
        IdxVal := EmitExpr(FA.PropIndexExpr);
        Idx64 := CoerceIntWidth(IdxVal, PirScalarType(FA.PropIndexExpr.ResolvedType), 'i64',
                                IsUnsignedIntType(FA.PropIndexExpr.ResolvedType));
        AOutAlign := 1;
        Result := FW.FreshTmp('cp');
        EmitI(Result + ' = ptr_add.i64 ' + TmpBuf + ', ' + Idx64 + ' [inbounds]');
        Exit;
      end;
      if FA.IsArrayAccess and (FA.PropIndexExpr <> nil) then
      begin
        IdxVal := EmitExpr(FA.PropIndexExpr);
        Idx64 := CoerceIntWidth(IdxVal, PirScalarType(FA.PropIndexExpr.ResolvedType), 'i64',
                                IsUnsignedIntType(FA.PropIndexExpr.ResolvedType));
        if FA.FieldInfo.TypeDesc.Kind = tyStaticArray then
        begin
          SAT := TStaticArrayTypeDesc(FA.FieldInfo.TypeDesc);
          ElemSz := PirTypeByteSize(SAT.ElementType);
          AOutAlign := GcdAlign(BaseAl, ElemSz, PirTypeAlign(SAT.ElementType));
          if SAT.LowBound <> 0 then
          begin
            AdjIdx := FW.FreshTmp('ai');
            EmitI(AdjIdx + ' = sub.i64 ' + Idx64 + ', ' + IntToStr(SAT.LowBound));
          end
          else
            AdjIdx := Idx64;
        end
        else
        begin
          { Dynamic array field }
          TmpBuf := FW.FreshTmp('da');
          EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align ' + IntToStr(GcdAlign(BaseAl, 0, 8)));
          BasePtr := TmpBuf;
          ElemTy := TDynArrayTypeDesc(FA.FieldInfo.TypeDesc).ElementType;
          ElemSz := PirTypeByteSize(ElemTy);
          AOutAlign := GcdAlign(PirTypeAlign(ElemTy), ElemSz, PirTypeAlign(ElemTy));
          AdjIdx := Idx64;
        end;
        Off := FW.FreshTmp('off');
        EmitI(Off + ' = mul.i64 ' + AdjIdx + ', ' + IntToStr(ElemSz));
        Result := FW.FreshTmp('ep');
        EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' + Off + ' [inbounds]');
        Exit;
      end;
      AOutAlign := BaseAl;
    end
    else
      AOutAlign := GcdAlign(BaseAl, 0, PirTypeAlign(AOutType));
    Result := BasePtr;
    Exit;
  end;

  if AExpr is TStringSubscriptExpr then
  begin
    Sub := TStringSubscriptExpr(AExpr);
    BaseTy := Sub.StrExpr.ResolvedType;
    IdxVal := EmitExpr(Sub.IndexExpr);
    Idx64 := CoerceIntWidth(IdxVal, PirScalarType(Sub.IndexExpr.ResolvedType), 'i64',
                            IsUnsignedIntType(Sub.IndexExpr.ResolvedType));
    if (BaseTy <> nil) and (BaseTy.Kind = tyStaticArray) then
    begin
      SAT := TStaticArrayTypeDesc(BaseTy);
      BasePtr := EmitLValueAddrAlign(Sub.StrExpr, ElemTy, BaseAl);
      ElemSz := PirTypeByteSize(SAT.ElementType);
      AOutAlign := GcdAlign(BaseAl, ElemSz, PirTypeAlign(SAT.ElementType));
      if SAT.LowBound <> 0 then
      begin
        AdjIdx := FW.FreshTmp('ai');
        EmitI(AdjIdx + ' = sub.i64 ' + Idx64 + ', ' + IntToStr(SAT.LowBound));
      end
      else
        AdjIdx := Idx64;
      Off := FW.FreshTmp('off');
      EmitI(Off + ' = mul.i64 ' + AdjIdx + ', ' + IntToStr(ElemSz));
      Result := FW.FreshTmp('ep');
      EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' + Off + ' [inbounds]');
      Exit;
    end
    else if (BaseTy <> nil) and ((BaseTy.Kind = tyDynArray) or (BaseTy.Kind = tyOpenArray)) then
    begin
      if BaseTy.Kind = tyDynArray then
      begin
        BasePtr := EmitExpr(Sub.StrExpr);
        ElemTy := TDynArrayTypeDesc(BaseTy).ElementType;
      end
      else
      begin
        BasePtr := LoadScalar(EmitLValueAddr(Sub.StrExpr, ElemTy), FSymTable.TypePointer);
        ElemTy := TOpenArrayTypeDesc(BaseTy).ElementType;
      end;
      ElemSz := PirTypeByteSize(ElemTy);
      AOutAlign := GcdAlign(PirTypeAlign(ElemTy), ElemSz, PirTypeAlign(ElemTy));
      Off := FW.FreshTmp('off');
      EmitI(Off + ' = mul.i64 ' + Idx64 + ', ' + IntToStr(ElemSz));
      Result := FW.FreshTmp('ep');
      EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' + Off + ' [inbounds]');
      Exit;
    end
    else if (BaseTy <> nil) and ((BaseTy.Kind = tyPointer) or (BaseTy.Kind = tyPChar)) then
    begin
      BasePtr := EmitExpr(Sub.StrExpr);
      if (BaseTy.Kind = tyPointer) and (TPointerTypeDesc(BaseTy).BaseType <> nil) then
        ElemSz := PirTypeByteSize(TPointerTypeDesc(BaseTy).BaseType)
      else
        ElemSz := 1;
      Off := FW.FreshTmp('off');
      EmitI(Off + ' = mul.i64 ' + Idx64 + ', ' + IntToStr(ElemSz));
      Result := FW.FreshTmp('ep');
      EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' + Off + ' [inbounds]');
      Exit;
    end
    else
    begin
      { String byte address }
      BasePtr := EmitExpr(Sub.StrExpr);
      AOutAlign := 1;
      Result := FW.FreshTmp('cp');
      EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' + Idx64 + ' [inbounds]');
      Exit;
    end;
  end;

  if AExpr is TDerefExpr then
  begin
    Dr := TDerefExpr(AExpr);
    Result := EmitExpr(Dr.Expr);
    Exit;
  end;

  { Fallback: materialize r-value into a temporary stack slot and return its address }
  TmpBuf := AllocSlot(PirTypeByteSize(AExpr.ResolvedType), PirTypeAlign(AExpr.ResolvedType), 'lv');
  EmitExprInto(AExpr, TmpBuf, AExpr.ResolvedType);
  Result := TmpBuf;
end;

function TCodeGenPIR.EmitRawMemPtr(AExpr: TASTExpr): string;
var
  DummyTy: TTypeDesc;
begin
  { Upstream AnalyseRawMemOperand rewrites Move/FillByte variable operands to
    TAddrOfExpr so backends receive a pointer expression directly. }
  if AExpr is TAddrOfExpr then
    Result := EmitExpr(AExpr)
  else
    Result := EmitLValueAddr(AExpr, DummyTy);
end;

{ ------------------------------------------------------------------ }
{ Expression emission                                                 }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitClassToIntf(const AObjPtr: string; ATargetIntf: TInterfaceTypeDesc;
                                      const ADstPtr: string; AAddRef: Boolean);
var
  TISym, TIPtr, ItabPtr, Slot8, LNotNil, LNil, LDone: string;
  Cond: string;
begin
  TISym := 'typeinfo_' + TypeSymBase(ATargetIntf);
  EmitInterfaceMetadata(ATargetIntf, True);
  Cond := FW.FreshTmp('nn');
  EmitI(Cond + ' = cmp_ne.ptr ' + AObjPtr + ', null');
  LNotNil := FW.FreshLabel('ci_nn');
  LNil    := FW.FreshLabel('ci_nil');
  LDone   := FW.FreshLabel('ci_done');
  EmitI('br ' + Cond + ', ' + LNotNil + ', ' + LNil);
  FBlockTerminated := True;

  EmitL(LNotNil);
  TIPtr := FW.FreshTmp('ti');
  EmitI(TIPtr + ' = addr ' + PirSym(TISym));
  ItabPtr := EmitCallVal('_GetItab', '(%obj: ptr, %ti: ptr) : ptr, cc "c"', 'ptr',
                         AObjPtr + ', ' + TIPtr);
  if AAddRef then
    EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', AObjPtr);
  EmitI('store.ptr ' + AObjPtr + ', ' + ADstPtr + ', align 8');
  Slot8 := FW.FreshTmp('it');
  EmitI(Slot8 + ' = ptr_add.i64 ' + ADstPtr + ', 8 [inbounds]');
  EmitI('store.ptr ' + ItabPtr + ', ' + Slot8 + ', align 8');
  EmitI('jmp ' + LDone);
  FBlockTerminated := True;

  EmitL(LNil);
  EmitZeroMem(ADstPtr, 16, 8);
  EmitI('jmp ' + LDone);
  FBlockTerminated := True;

  EmitL(LDone);
end;

procedure TCodeGenPIR.EmitExprInto(AExpr: TASTExpr; const ADstPtr: string; ADstType: TTypeDesc);
var
  V, SrcPtr: string;
  SrcTy: TTypeDesc;
begin
  if (AExpr = nil) or (ADstType = nil) then Exit;

  if IsAggType(ADstType) then
  begin
    { Interface coercion from class / nil }
    if (ADstType.Kind = tyInterface) and
       ((AExpr.ResolvedType = nil) or (AExpr.ResolvedType.Kind <> tyInterface)) then
    begin
      if AExpr is TNilLiteral then
        EmitZeroMem(ADstPtr, 16, 8)
      else
      begin
        V := EmitExpr(AExpr);
        EmitClassToIntf(V, TInterfaceTypeDesc(ADstType), ADstPtr, not ArcExprOwnsRef(AExpr));
      end;
      Exit;
    end;
    { Interface-to-parent-interface or same interface }
    if (ADstType.Kind = tyInterface) and (AExpr.ResolvedType <> nil) and
       (AExpr.ResolvedType.Kind = tyInterface) and (AExpr.ResolvedType <> ADstType) then
    begin
      SrcPtr := EmitExpr(AExpr);
      V := FW.FreshTmp('io');
      EmitI(V + ' = load.ptr ' + SrcPtr + ', align 8');
      EmitClassToIntf(V, TInterfaceTypeDesc(ADstType), ADstPtr, not AggExprOwnsRef(AExpr, AExpr.ResolvedType));
      Exit;
    end;
    { Direct sret into ADstPtr for aggregate-returning calls }
    if AExpr is TFuncCallExpr then
    begin
      EmitFuncCallExpr(TFuncCallExpr(AExpr), ADstPtr);
      Exit;
    end;
    if AExpr is TMethodCallExpr then
    begin
      EmitMethodCallExpr(TMethodCallExpr(AExpr), ADstPtr);
      Exit;
    end;
    if AExpr is TIndirectFuncCallExpr then
    begin
      EmitIndirectCallExpr(TIndirectFuncCallExpr(AExpr), ADstPtr);
      Exit;
    end;
    if AExpr is TInheritedCallExpr then
    begin
      EmitInheritedCallExpr(TInheritedCallExpr(AExpr), ADstPtr);
      Exit;
    end;
    if AExpr is TAnonMethodExpr then
    begin
      EmitAnonMethodExpr(TAnonMethodExpr(AExpr), ADstPtr);
      Exit;
    end;
    if AExpr is TArrayLiteralExpr then
    begin
      EmitArrayLiteralExpr(TArrayLiteralExpr(AExpr), ADstPtr);
      Exit;
    end;
    if (AExpr is TBinaryExpr) and (TBinaryExpr(AExpr).LoweredCall <> nil) then
    begin
      EmitExprInto(TBinaryExpr(AExpr).LoweredCall, ADstPtr, ADstType);
      Exit;
    end;
    if (AExpr is TNegExpr) and (TNegExpr(AExpr).LoweredCall <> nil) then
    begin
      EmitExprInto(TNegExpr(AExpr).LoweredCall, ADstPtr, ADstType);
      Exit;
    end;
    if (AExpr is TNilLiteral) then
    begin
      EmitZeroMem(ADstPtr, PirTypeByteSize(ADstType), PirTypeAlign(ADstType));
      Exit;
    end;
    { General aggregate copy }
    SrcPtr := EmitExpr(AExpr);
    SrcTy := AExpr.ResolvedType;
    if SrcTy = nil then SrcTy := ADstType;
    EmitCopyMem(ADstPtr, SrcPtr, PirTypeByteSize(ADstType), PirTypeAlign(ADstType));
    Exit;
  end;

  { Scalar store }
  V := EmitExpr(AExpr);
  V := CoerceScalar(V, AExpr.ResolvedType, ADstType);
  StoreScalar(V, ADstPtr, ADstType);
end;

function TCodeGenPIR.EmitIdentExpr(AE: TIdentExpr): string;
var
  Addr, Tmp, Sym: string;
  MD: TMethodDecl;
begin
  if AE.LoweredExpr <> nil then
    Exit(EmitExpr(AE.LoweredExpr));

  if AE.IsConstant then
  begin
    if (AE.ResolvedType <> nil) and AE.ResolvedType.IsString() then
      Exit(EmitStringLitPtr(AE.ConstString));
    if (AE.ResolvedType <> nil) and IsFloatScalarType(AE.ResolvedType) then
    begin
      Tmp := AE.ConstString;
      if Tmp = '' then Tmp := IntToStr(AE.ConstValue);
      Tmp := FormatPirFloatLit(Tmp);
      Result := FW.FreshTmp('fc');
      EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + Tmp);
      Exit;
    end;
    if (AE.ResolvedType <> nil) and IsJumboSetType(AE.ResolvedType) then
    begin
      Sym := CodegenMangle(RawSymName(AE.ConstArraySymbol));
      if Sym = '' then Sym := CodegenMangle(RawSymName(AE.Name));
      Result := FW.FreshTmp('js');
      EmitI(Result + ' = addr ' + PirSym(Sym));
      Exit;
    end;
    Result := FW.FreshTmp('ic');
    EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(AE.ConstValue));
    Exit;
  end;

  if AE.IsMetaclassRef then
  begin
    if (AE.ResolvedType <> nil) and (AE.ResolvedType.Kind = tyMetaClass) then
      Sym := 'typeinfo_' + TypeSymBase(TMetaClassTypeDesc(AE.ResolvedType).BaseClass, AE.Name)
    else
      Sym := 'typeinfo_' + CodegenMangle(AE.Name);
    Result := FW.FreshTmp('mc');
    EmitI(Result + ' = addr ' + PirSym(Sym));
    Exit;
  end;

  if AE.ConstArraySymbol <> '' then
  begin
    Result := FW.FreshTmp('ca');
    EmitI(Result + ' = addr ' + PirSym(CodegenMangle(RawSymName(AE.ConstArraySymbol))));
    Exit;
  end;

  if AE.IsImplicitSelfMethod and (AE.ImplicitMethodDecl <> nil) then
  begin
    MD := TMethodDecl(AE.ImplicitMethodDecl);
    Addr := LoadSelfPtr();
    Exit(EmitDirectCall(MD, Addr, '', '', nil, MD.VTableSlot >= 0, MD.VTableSlot));
  end;

  if AE.IsImplicitSelf and (AE.ImplicitFieldInfo <> nil) then
  begin
    Addr := LoadSelfPtr();
    if TFieldInfo(AE.ImplicitFieldInfo).Offset <> 0 then
    begin
      Tmp := FW.FreshTmp('fp');
      EmitI(Tmp + ' = ptr_add.i64 ' + Addr + ', ' +
            IntToStr(TFieldInfo(AE.ImplicitFieldInfo).Offset) + ' [inbounds]');
      Addr := Tmp;
    end;
    if IsAggType(AE.ResolvedType) then Exit(Addr);
    Exit(LoadScalarAlign(Addr, AE.ResolvedType,
                         GcdAlign(CurSelfAlign(), TFieldInfo(AE.ImplicitFieldInfo).Offset,
                                  PirTypeAlign(AE.ResolvedType))));
  end;

  Addr := VarAddr(AE.Name, AE.IsGlobal, AE.ResolvedOwnerUnit);
  if IsAggType(AE.ResolvedType) then
    Exit(Addr);
  Result := LoadScalar(Addr, AE.ResolvedType);
end;

function TCodeGenPIR.EmitFieldAccessExpr(AE: TFieldAccessExpr): string;
var
  BasePtr, Tmp, VTPtr, TIPtr, NamePtr, SretBuf, StrBase, IdxVal, Idx64, ChVal: string;
  BaseTy: TTypeDesc;
  MD: TMethodDecl;
  ArgsList: TObjectList;
  ITD: TInterfaceTypeDesc;
  MIdx, VSlot, FAlign: Int;
  BaseOwned: Boolean;
begin
  if AE.LoweredSubscript <> nil then
    Exit(EmitExpr(AE.LoweredSubscript));

  if AE.IsConstant then
  begin
    if (AE.ResolvedType <> nil) and AE.ResolvedType.IsString() then
      Exit(EmitStringLitPtr(AE.ConstString));
    if (AE.ResolvedType <> nil) and IsFloatScalarType(AE.ResolvedType) then
    begin
      Tmp := AE.ConstString;
      if Tmp = '' then Tmp := IntToStr(AE.ConstValue);
      Tmp := FormatPirFloatLit(Tmp);
      Result := FW.FreshTmp('fc');
      EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + Tmp);
      Exit;
    end;
    Result := FW.FreshTmp('ic');
    EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(AE.ConstValue));
    Exit;
  end;

  if AE.ConstArraySymbol <> '' then
  begin
    Result := FW.FreshTmp('ca');
    EmitI(Result + ' = addr ' + PirSym(CodegenMangle(RawSymName(AE.ConstArraySymbol))));
    Exit;
  end;

  if AE.IsClassVarRead and (AE.ClassVarEmitName <> '') then
  begin
    BasePtr := FW.FreshTmp('cv');
    EmitI(BasePtr + ' = addr ' + PirSym(CodegenMangle(RawSymName(AE.ClassVarEmitName))));
    if IsAggType(AE.ResolvedType) then Exit(BasePtr);
    Exit(LoadScalar(BasePtr, AE.ResolvedType));
  end;

  if AE.IsStaticPropGet and (AE.ResolvedMethod <> nil) then
  begin
    MD := TMethodDecl(AE.ResolvedMethod);
    if IsAggType(AE.ResolvedType) then
    begin
      SretBuf := AllocSlot(PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType), 'sr');
      EmitDirectCall(MD, '', '', SretBuf, nil);
      Exit(SretBuf);
    end;
    Exit(EmitDirectCall(MD, '', '', '', nil));
  end;

  if AE.IsConstructorCall then
  begin
    { Zero-arg constructor TFoo.Create }
    BaseTy := AE.ResolvedType;
    Tmp := 'typeinfo_' + TypeSymBase(BaseTy, AE.RecordName);
    TIPtr := FW.FreshTmp('ti');
    EmitI(TIPtr + ' = addr ' + PirSym(Tmp));
    BasePtr := EmitCallVal('_ClassCreate', '(%ti: ptr) : ptr, cc "c"', 'ptr', TIPtr);
    if AE.ResolvedMethod <> nil then
    begin
      MD := TMethodDecl(AE.ResolvedMethod);
      EmitDirectCall(MD, BasePtr, '', '', nil, False, -1);
    end;
    { Call virtual AfterConstruction (vtable slot 2 -> offset 24) }
    VTPtr := FW.FreshTmp('vt');
    EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('ac_p');
    EmitI(Tmp + ' = ptr_add.i64 ' + VTPtr + ', 24 [inbounds]');
    NamePtr := FW.FreshTmp('ac_fn');
    EmitI(NamePtr + ' = load.ptr ' + Tmp + ', align 8');
    FW.DeclareSig('__sig_p_r_void', '(ptr) : void, cc "c"');
    EmitI('call_indirect @__sig_p_r_void, ' + NamePtr + '(' + BasePtr + ')');
    Exit(BasePtr);
  end;

  { Built-in .ClassName / .ClassType / .ToString }
  if AE.IsClassNameAccess then
  begin
    if AE.Base <> nil then BasePtr := EmitExpr(AE.Base)
    else BasePtr := LoadScalar(VarAddr(AE.RecordName, AE.IsGlobal, ''), FSymTable.TypePointer);
    if (AE.Base <> nil) and (AE.Base.ResolvedType <> nil) and (AE.Base.ResolvedType.Kind = tyMetaClass) then
      TIPtr := BasePtr
    else
    begin
      VTPtr := FW.FreshTmp('vt');
      EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
      TIPtr := FW.FreshTmp('ti');
      EmitI(TIPtr + ' = load.ptr ' + VTPtr + ', align 8');
    end;
    Tmp := FW.FreshTmp('cn_p');
    EmitI(Tmp + ' = ptr_add.i64 ' + TIPtr + ', 16 [inbounds]');
    Result := FW.FreshTmp('cn');
    EmitI(Result + ' = load.ptr ' + Tmp + ', align 8');
    Exit;
  end;

  if AE.IsClassTypeAccess then
  begin
    if AE.Base <> nil then BasePtr := EmitExpr(AE.Base)
    else BasePtr := LoadScalar(VarAddr(AE.RecordName, AE.IsGlobal, ''), FSymTable.TypePointer);
    VTPtr := FW.FreshTmp('vt');
    EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Result := FW.FreshTmp('ti');
    EmitI(Result + ' = load.ptr ' + VTPtr + ', align 8');
    Exit;
  end;

  if AE.IsBuiltinToString then
  begin
    if AE.Base <> nil then BasePtr := EmitExpr(AE.Base)
    else BasePtr := LoadScalar(VarAddr(AE.RecordName, AE.IsGlobal, ''), FSymTable.TypePointer);
    VTPtr := FW.FreshTmp('vt');
    EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('ts_p');
    EmitI(Tmp + ' = ptr_add.i64 ' + VTPtr + ', 16 [inbounds]');
    NamePtr := FW.FreshTmp('ts_fn');
    EmitI(NamePtr + ' = load.ptr ' + Tmp + ', align 8');
    FW.DeclareSig('__sig_p_r_ptr', '(ptr) : ptr, cc "c"');
    Result := FW.FreshTmp('ts');
    EmitI(Result + ' = call_indirect @__sig_p_r_ptr, ' + NamePtr + '(' + BasePtr + ')');
    Exit;
  end;

  { Method-backed property read or zero-arg method call }
  if (AE.PropRead <> nil) or AE.IsMethodCall or AE.IsInterfaceCall then
  begin
    BaseOwned := False;
    if AE.Base <> nil then
    begin
      if (AE.Base.ResolvedType <> nil) and (AE.Base.ResolvedType.Kind = tyClass) then
      begin
        BasePtr := EmitExpr(AE.Base);
        BaseOwned := ArcExprOwnsRef(AE.Base);
      end
      else
      begin
        BasePtr := EmitLValueAddr(AE.Base, BaseTy);
        BaseOwned := (AE.Base.ResolvedType <> nil) and IsAggType(AE.Base.ResolvedType) and
                     AggExprOwnsRef(AE.Base, AE.Base.ResolvedType) and
                     (ArcScopeExitReleaseKind(AE.Base.ResolvedType) <> arkNone);
      end;
    end
    else
      BasePtr := EmitReceiverPtr(AE.RecordName, nil, AE.IsGlobal, AE.IsVarParam,
                                 AE.IsImplicitSelf, AE.ImplicitBaseInfo, AE.PropOwnerDesc);

    SretBuf := '';
    if IsAggType(AE.ResolvedType) then
      SretBuf := AllocSlot(PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType), 'sr');

    if AE.IsInterfaceCall and (AE.ResolvedClassType <> nil) and (AE.ResolvedClassType.Kind = tyInterface) then
    begin
      ITD := TInterfaceTypeDesc(AE.ResolvedClassType);
      MIdx := ITD.MethodIndex(AE.FieldName);
      if (MIdx < 0) and (AE.PropRead <> nil) then
        MIdx := ITD.MethodIndex(AE.PropRead.ReadMethod);
      Tmp := FW.FreshTmp('io');
      EmitI(Tmp + ' = load.ptr ' + BasePtr + ', align 8');
      VTPtr := FW.FreshTmp('itp');
      EmitI(VTPtr + ' = ptr_add.i64 ' + BasePtr + ', 8 [inbounds]');
      TIPtr := FW.FreshTmp('it');
      EmitI(TIPtr + ' = load.ptr ' + VTPtr + ', align 8');
      ArgsList := nil;
      if AE.PropIndexExpr <> nil then
      begin
        ArgsList := TObjectList.Create(False);
        ArgsList.Add(AE.PropIndexExpr);
      end;
      try
        Result := EmitDirectCall(nil, Tmp, '', SretBuf, ArgsList, False, -1, TIPtr, MIdx, ITD, MIdx);
      finally
        if ArgsList <> nil then ArgsList.Free();
      end;
      if BaseOwned then
        EmitReleaseAt(BasePtr, AE.Base.ResolvedType, False);
      if SretBuf <> '' then Result := SretBuf;
      Exit;
    end;

    MD := nil;
    if AE.PropReadDecl <> nil then MD := TMethodDecl(AE.PropReadDecl)
    else if AE.ResolvedMethod <> nil then MD := TMethodDecl(AE.ResolvedMethod);
    ArgsList := nil;
    if AE.PropIndexExpr <> nil then
    begin
      ArgsList := TObjectList.Create(False);
      ArgsList.Add(AE.PropIndexExpr);
    end;
    try
      if MD <> nil then
      begin
        if AE.PropAccessorVSlot >= 0 then VSlot := AE.PropAccessorVSlot
        else VSlot := MD.VTableSlot;
        Result := EmitDirectCall(MD, BasePtr, '', SretBuf, ArgsList, VSlot >= 0, VSlot);
      end
      else
      begin
        { Fallback by owner + ReadMethod name }
        Tmp := TypeSymBase(AE.PropOwnerDesc, AE.PropOwnerType) + '_' + AE.PropRead.ReadMethod;
        if SretBuf <> '' then
        begin
          EmitCallVoid(Tmp, '(%sret: ptr, %self: ptr) : void, cc "c"', SretBuf + ', ' + BasePtr);
          Result := SretBuf;
        end
        else
          Result := EmitCallVal(Tmp, '(%self: ptr) : ' + PirScalarType(AE.ResolvedType) + ', cc "c"' +
                                PirSmallIntRetExtAttr(AE.ResolvedType),
                                PirScalarType(AE.ResolvedType), BasePtr);
      end;
    finally
      if ArgsList <> nil then ArgsList.Free();
    end;
    if BaseOwned then
    begin
      if (AE.Base.ResolvedType <> nil) and (AE.Base.ResolvedType.Kind = tyClass) then
        EmitReleaseVal(BasePtr, AE.Base.ResolvedType)
      else
        EmitReleaseAt(BasePtr, AE.Base.ResolvedType, False);
    end;
    if SretBuf <> '' then Result := SretBuf;
    Exit;
  end;

  { String field char access: Obj.StrField[Idx] }
  if AE.IsCharAccess and (AE.PropIndexExpr <> nil) then
  begin
    Tmp := EmitLValueAddr(AE, BaseTy);
    ChVal := LoadScalar(Tmp, FSymTable.TypeByte);
    Exit(CoerceScalar(ChVal, FSymTable.TypeByte, AE.ResolvedType));
  end;

  { Plain field read }
  BasePtr := EmitLValueAddrAlign(AE, BaseTy, FAlign);
  if IsAggType(AE.ResolvedType) then
    Exit(BasePtr);
  Result := LoadScalarAlign(BasePtr, AE.ResolvedType, FAlign);
end;

function TCodeGenPIR.EmitStringSubscriptExpr(AE: TStringSubscriptExpr): string;
var
  BaseTy: TTypeDesc;
  BasePtr, IdxVal, Idx64, LenVal, OobCond, LOob, LOk, ElemPtr: string;
  ElemSz: Int;
begin
  if IsFoldedPropSubscript(AE) then
    Exit(EmitExpr(AE.StrExpr));

  BaseTy := AE.StrExpr.ResolvedType;
  if (BaseTy <> nil) and (BaseTy.Kind = tyDynArray) then
  begin
    BasePtr := EmitExpr(AE.StrExpr);
    IdxVal := EmitExpr(AE.IndexExpr);
    Idx64 := CoerceIntWidth(IdxVal, PirScalarType(AE.IndexExpr.ResolvedType), 'i64',
                            IsUnsignedIntType(AE.IndexExpr.ResolvedType));
    { Dynamic array bounds check: 0 <= idx < length }
    LenVal := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', BasePtr);
    OobCond := FW.FreshTmp('oob');
    EmitI(OobCond + ' = cmp_ge_u.i64 ' + Idx64 + ', ' + LenVal);
    LOob := FW.FreshLabel('da_oob');
    LOk  := FW.FreshLabel('da_ok');
    EmitI('br ' + OobCond + ', ' + LOob + ', ' + LOk);
    FBlockTerminated := True;
    EmitL(LOob);
    EmitCallVoid('_Raise_RangeError', '() : void, cc "c", noreturn', '');
    EmitI('unreachable');
    FBlockTerminated := True;
    EmitL(LOk);
    ElemSz := PirTypeByteSize(TDynArrayTypeDesc(BaseTy).ElementType);
    ElemPtr := FW.FreshTmp('off');
    EmitI(ElemPtr + ' = mul.i64 ' + Idx64 + ', ' + IntToStr(ElemSz));
    Result := FW.FreshTmp('ep');
    EmitI(Result + ' = ptr_add.i64 ' + BasePtr + ', ' + ElemPtr + ' [inbounds]');
    if not IsAggType(AE.ResolvedType) then
      Result := LoadScalar(Result, AE.ResolvedType);
    Exit;
  end;

  ElemPtr := EmitLValueAddr(AE, BaseTy);
  if IsAggType(AE.ResolvedType) then Exit(ElemPtr);
  if (AE.StrExpr.ResolvedType <> nil) and
     ((AE.StrExpr.ResolvedType.Kind = tyPChar) or AE.StrExpr.ResolvedType.IsString()) then
  begin
    Result := LoadScalar(ElemPtr, FSymTable.TypeByte);
    Exit(CoerceScalar(Result, FSymTable.TypeByte, AE.ResolvedType));
  end;
  Result := LoadScalar(ElemPtr, AE.ResolvedType);
end;

function TCodeGenPIR.EmitBinaryExpr(AE: TBinaryExpr): string;
var
  LVal, RVal, LTyStr, RTyStr, OpTy, Res, Slot, LShort, LRight, LDone, Tmp: string;
  LT, RT, ResT: TTypeDesc;
  IsFlt, IsUns, IsStr, IsSmallSet, IsJumboSet, IsPtr: Boolean;
  CmpOp, ArithOp: string;
  LZero, LOk, ZCond, DstBuf, BitShift, Mask: string;
  ElemSz: Int;
  HookNm, HookArg: string;
begin
  if AE.LoweredCall <> nil then
    Exit(EmitExpr(AE.LoweredCall));

  LT := AE.Left.ResolvedType;
  RT := AE.Right.ResolvedType;
  ResT := AE.ResolvedType;

  { Dynamic array concatenation: A + B }
  if IsDynArrayConcatExpr(AE) then
  begin
    LVal := EmitExpr(AE.Left);
    RVal := EmitExpr(AE.Right);
    ElemSz := PirTypeByteSize(TDynArrayTypeDesc(ResT).ElementType);
    HookArg := EmitDynElemHookArg(TDynArrayTypeDesc(ResT).ElementType);
    Result := EmitCallVal('_DynArrayConcat',
                          '(%a: ptr, %b: ptr, %es: i32 signext, %hk: ptr) : ptr, cc "c"', 'ptr',
                          LVal + ', ' + RVal + ', ' + IntToStr(ElemSz) + ', ' + HookArg);
    Exit;
  end;

  { Short-circuit Boolean `and` / `or` via PIR block argument }
  if ((AE.Op = boAnd) or (AE.Op = boOr)) and
     (LT <> nil) and (LT.Kind = tyBoolean) and
     (RT <> nil) and (RT.Kind = tyBoolean) then
  begin
    LVal := CoerceToI8Bool(EmitExpr(AE.Left), LT);
    LRight := FW.FreshLabel('sc_r');
    LDone  := FW.FreshLabel('sc_d');
    if AE.Op = boAnd then
      EmitI('br ' + LVal + ', ' + LRight + ', ' + LDone + '(0)')
    else
      EmitI('br ' + LVal + ', ' + LDone + '(1), ' + LRight);
    FBlockTerminated := True;
    EmitL(LRight);
    RVal := CoerceToI8Bool(EmitExpr(AE.Right), RT);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LDone + '(' + RVal + ')');
      FBlockTerminated := True;
    end;
    Result := FW.FreshTmp('sb');
    EmitL(LDone + ' (' + Result + ': i8)');
    Exit;
  end;

  { String operations: +, =, <>, <, >, <=, >= }
  IsStr := ((LT <> nil) and LT.IsString()) or ((RT <> nil) and RT.IsString());
  if IsStr then
  begin
    LVal := EmitExpr(AE.Left);
    RVal := EmitExpr(AE.Right);
    if AE.Op = boAdd then
    begin
      Result := EmitCallVal('_StringConcat', '(%a: ptr, %b: ptr) : ptr, cc "c"', 'ptr', LVal + ', ' + RVal);
      if ArcBuiltinStrArgOwnsRef(AE.Left) then
        EmitCallVoid('_StringRelease', '(%p: ptr) : void, cc "c"', LVal);
      if ArcBuiltinStrArgOwnsRef(AE.Right) then
        EmitCallVoid('_StringRelease', '(%p: ptr) : void, cc "c"', RVal);
      Exit;
    end;
    if (AE.Op = boEQ) or (AE.Op = boNE) then
    begin
      Tmp := EmitCallVal('_StringEquals', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32', LVal + ', ' + RVal);
      Result := FW.FreshTmp('se');
      if AE.Op = boEQ then EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0')
      else EmitI(Result + ' = cmp_eq.i32 ' + Tmp + ', 0');
    end
    else
    begin
      Tmp := EmitCallVal('_StringCompare', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32', LVal + ', ' + RVal);
      Result := FW.FreshTmp('sc');
      case AE.Op of
        boLT: EmitI(Result + ' = cmp_lt_s.i32 ' + Tmp + ', 0');
        boGT: EmitI(Result + ' = cmp_gt_s.i32 ' + Tmp + ', 0');
        boLE: EmitI(Result + ' = cmp_le_s.i32 ' + Tmp + ', 0');
        boGE: EmitI(Result + ' = cmp_ge_s.i32 ' + Tmp + ', 0');
      else
        EmitI(Result + ' = cmp_eq.i32 ' + Tmp + ', 0');
      end;
    end;
    if ArcBuiltinStrArgOwnsRef(AE.Left) then
      EmitCallVoid('_StringRelease', '(%p: ptr) : void, cc "c"', LVal);
    if ArcBuiltinStrArgOwnsRef(AE.Right) then
      EmitCallVoid('_StringRelease', '(%p: ptr) : void, cc "c"', RVal);
    Exit;
  end;

  { Set membership: elem in set (with unsigned ordinal bounds guard at max(width, 32)) }
  if AE.Op = boIn then
  begin
    LVal := EmitExpr(AE.Left);
    RVal := EmitExpr(AE.Right);
    LTyStr := PirScalarType(LT);
    if IntWidthBits(LTyStr) > 32 then RTyStr := 'i64' else RTyStr := 'i32';
    Tmp := CoerceIntWidth(LVal, LTyStr, RTyStr, IsUnsignedIntType(LT));
    ZCond := FW.FreshTmp('sb');
    EmitI(ZCond + ' = cmp_lt_u.' + RTyStr + ' ' + Tmp + ', ' + IntToStr(TSetTypeDesc(RT).BitCount));
    Slot := AllocSlot(1, 1, 'in');
    EmitI('store.i8 0, ' + Slot + ', align 1');
    LOk := FW.FreshLabel('in_ok');
    LDone := FW.FreshLabel('in_dn');
    EmitI('br ' + ZCond + ', ' + LOk + ', ' + LDone);
    FBlockTerminated := True;
    EmitL(LOk);
    if IsJumboSetType(RT) then
    begin
      BitShift := CoerceIntWidth(Tmp, RTyStr, 'i32', True);
      ElemSz := TSetTypeDesc(RT).RawByteSize();
      Res := EmitCallVal('_SetIn', '(%s: ptr, %o: i32 signext, %n: i32 signext) : i32, cc "c", signext', 'i32',
                         RVal + ', ' + BitShift + ', ' + IntToStr(ElemSz));
      Mask := FW.FreshTmp('ib');
      EmitI(Mask + ' = cmp_ne.i32 ' + Res + ', 0');
      EmitI('store.i8 ' + Mask + ', ' + Slot + ', align 1');
    end
    else
    begin
      OpTy := PirScalarType(RT);
      BitShift := CoerceIntWidth(Tmp, RTyStr, OpTy, True);
      Mask := FW.FreshTmp('sh');
      EmitI(Mask + ' = shl.' + OpTy + ' 1, ' + BitShift);
      Res := FW.FreshTmp('an');
      EmitI(Res + ' = and.' + OpTy + ' ' + RVal + ', ' + Mask);
      HookArg := FW.FreshTmp('ib');
      EmitI(HookArg + ' = cmp_ne.' + OpTy + ' ' + Res + ', 0');
      EmitI('store.i8 ' + HookArg + ', ' + Slot + ', align 1');
    end;
    EmitI('jmp ' + LDone);
    FBlockTerminated := True;
    EmitL(LDone);
    Result := FW.FreshTmp('in');
    EmitI(Result + ' = load.i8 ' + Slot + ', align 1');
    Exit;
  end;

  { Jumbo set binary ops: +, -, *, =, <>, <=, >= }
  IsJumboSet := IsJumboSetType(LT) or IsJumboSetType(RT);
  if IsJumboSet then
  begin
    LVal := EmitExpr(AE.Left);
    RVal := EmitExpr(AE.Right);
    if IsJumboSetType(LT) then ElemSz := TSetTypeDesc(LT).RawByteSize()
    else ElemSz := TSetTypeDesc(RT).RawByteSize();
    case AE.Op of
      boAdd:
        begin
          DstBuf := AllocSlot(ElemSz, 1, 'js');
          EmitCallVoid('_SetUnion', '(%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"',
                       DstBuf + ', ' + LVal + ', ' + RVal + ', ' + IntToStr(ElemSz));
          Exit(DstBuf);
        end;
      boMul:
        begin
          DstBuf := AllocSlot(ElemSz, 1, 'js');
          EmitCallVoid('_SetInter', '(%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"',
                       DstBuf + ', ' + LVal + ', ' + RVal + ', ' + IntToStr(ElemSz));
          Exit(DstBuf);
        end;
      boSub:
        begin
          DstBuf := AllocSlot(ElemSz, 1, 'js');
          EmitCallVoid('_SetDiff', '(%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"',
                       DstBuf + ', ' + LVal + ', ' + RVal + ', ' + IntToStr(ElemSz));
          Exit(DstBuf);
        end;
      boEQ, boNE:
        begin
          Tmp := EmitCallVal('_SetEqual', '(%a: ptr, %b: ptr, %n: i32 signext) : i32, cc "c", signext', 'i32',
                             LVal + ', ' + RVal + ', ' + IntToStr(ElemSz));
          Result := FW.FreshTmp('je');
          if AE.Op = boEQ then EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0')
          else EmitI(Result + ' = cmp_eq.i32 ' + Tmp + ', 0');
          Exit;
        end;
      boLE:
        begin
          Tmp := EmitCallVal('_SetSubset', '(%a: ptr, %b: ptr, %n: i32 signext) : i32, cc "c", signext', 'i32',
                             LVal + ', ' + RVal + ', ' + IntToStr(ElemSz));
          Result := FW.FreshTmp('jsu');
          EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
          Exit;
        end;
      boGE:
        begin
          Tmp := EmitCallVal('_SetSubset', '(%a: ptr, %b: ptr, %n: i32 signext) : i32, cc "c", signext', 'i32',
                             RVal + ', ' + LVal + ', ' + IntToStr(ElemSz));
          Result := FW.FreshTmp('jsu');
          EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
          Exit;
        end;
    end;
  end;

  { Small set binary ops (+ = union, * = inter, - = diff, <= subset, >= superset) }
  IsSmallSet := (LT <> nil) and (LT.Kind = tySet) and (not TSetTypeDesc(LT).IsJumbo());
  if IsSmallSet then
  begin
    OpTy := PirScalarType(LT);
    LVal := EmitExpr(AE.Left);
    RVal := CoerceIntWidth(EmitExpr(AE.Right), PirScalarType(RT), OpTy, True);
    Result := FW.FreshTmp('ss');
    case AE.Op of
      boAdd: EmitI(Result + ' = or.' + OpTy + ' ' + LVal + ', ' + RVal);
      boMul: EmitI(Result + ' = and.' + OpTy + ' ' + LVal + ', ' + RVal);
      boSub:
        begin
          Tmp := FW.FreshTmp('sn');
          EmitI(Tmp + ' = not.' + OpTy + ' ' + RVal);
          EmitI(Result + ' = and.' + OpTy + ' ' + LVal + ', ' + Tmp);
        end;
      boEQ: EmitI(Result + ' = cmp_eq.' + OpTy + ' ' + LVal + ', ' + RVal);
      boNE: EmitI(Result + ' = cmp_ne.' + OpTy + ' ' + LVal + ', ' + RVal);
      boLE:
        begin
          Tmp := FW.FreshTmp('sa');
          EmitI(Tmp + ' = and.' + OpTy + ' ' + LVal + ', ' + RVal);
          EmitI(Result + ' = cmp_eq.' + OpTy + ' ' + Tmp + ', ' + LVal);
        end;
      boGE:
        begin
          Tmp := FW.FreshTmp('sa');
          EmitI(Tmp + ' = and.' + OpTy + ' ' + LVal + ', ' + RVal);
          EmitI(Result + ' = cmp_eq.' + OpTy + ' ' + Tmp + ', ' + RVal);
        end;
    else
      EmitI(Result + ' = cmp_eq.' + OpTy + ' ' + LVal + ', ' + RVal);
    end;
    Exit;
  end;

  { Interface equality / inequality against nil or another interface }
  if ((LT <> nil) and (LT.Kind = tyInterface)) or ((RT <> nil) and (RT.Kind = tyInterface)) then
  begin
    if (LT <> nil) and (LT.Kind = tyInterface) then
    begin
      Tmp := EmitExpr(AE.Left);
      LVal := FW.FreshTmp('lo');
      EmitI(LVal + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      LVal := EmitExpr(AE.Left);
    if (RT <> nil) and (RT.Kind = tyInterface) then
    begin
      Tmp := EmitExpr(AE.Right);
      RVal := FW.FreshTmp('ro');
      EmitI(RVal + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      RVal := EmitExpr(AE.Right);
    Result := FW.FreshTmp('ic');
    if AE.Op = boEQ then EmitI(Result + ' = cmp_eq.ptr ' + LVal + ', ' + RVal)
    else EmitI(Result + ' = cmp_ne.ptr ' + LVal + ', ' + RVal);
    Exit;
  end;

  { Fat procedural pointer (of object / reference to) equality / inequality }
  if IsFatProcType(LT) or IsFatProcType(RT) then
  begin
    if IsFatProcType(LT) and IsFatProcType(RT) and
       (not (AE.Left is TNilLiteral)) and (not (AE.Right is TNilLiteral)) then
    begin
      LVal := EmitExpr(AE.Left);
      RVal := EmitExpr(AE.Right);
      Tmp := FW.FreshTmp('lc');
      EmitI(Tmp + ' = load.ptr ' + LVal + ', align 8');
      Res := FW.FreshTmp('rc');
      EmitI(Res + ' = load.ptr ' + RVal + ', align 8');
      BitShift := FW.FreshTmp('ce');
      if AE.Op = boEQ then EmitI(BitShift + ' = cmp_eq.ptr ' + Tmp + ', ' + Res)
      else EmitI(BitShift + ' = cmp_ne.ptr ' + Tmp + ', ' + Res);
      Mask := FW.FreshTmp('ldp');
      EmitI(Mask + ' = ptr_add.i64 ' + LVal + ', 8 [inbounds]');
      Tmp := FW.FreshTmp('ld');
      EmitI(Tmp + ' = load.ptr ' + Mask + ', align 8');
      Mask := FW.FreshTmp('rdp');
      EmitI(Mask + ' = ptr_add.i64 ' + RVal + ', 8 [inbounds]');
      Res := FW.FreshTmp('rd');
      EmitI(Res + ' = load.ptr ' + Mask + ', align 8');
      Mask := FW.FreshTmp('de');
      if AE.Op = boEQ then EmitI(Mask + ' = cmp_eq.ptr ' + Tmp + ', ' + Res)
      else EmitI(Mask + ' = cmp_ne.ptr ' + Tmp + ', ' + Res);
      Result := FW.FreshTmp('pc');
      if AE.Op = boEQ then EmitI(Result + ' = and.i8 ' + BitShift + ', ' + Mask)
      else EmitI(Result + ' = or.i8 ' + BitShift + ', ' + Mask);
      Exit;
    end;
    if IsFatProcType(LT) then
    begin
      Tmp := EmitExpr(AE.Left);
      LVal := FW.FreshTmp('lc');
      EmitI(LVal + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      LVal := EmitExpr(AE.Left);
    if IsFatProcType(RT) then
    begin
      Tmp := EmitExpr(AE.Right);
      RVal := FW.FreshTmp('rc');
      EmitI(RVal + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      RVal := EmitExpr(AE.Right);
    Result := FW.FreshTmp('pc');
    if AE.Op = boEQ then EmitI(Result + ' = cmp_eq.ptr ' + LVal + ', ' + RVal)
    else EmitI(Result + ' = cmp_ne.ptr ' + LVal + ', ' + RVal);
    Exit;
  end;

  { Pointer arithmetic & pointer comparison }
  IsPtr := IsPtrScalarType(LT) or IsPtrScalarType(RT);
  if IsPtr then
  begin
    LVal := EmitExpr(AE.Left);
    RVal := EmitExpr(AE.Right);
    if (AE.Op = boAdd) or (AE.Op = boSub) then
    begin
      if IsPtrScalarType(LT) and IsPtrScalarType(RT) and (AE.Op = boSub) then
      begin
        { ptr - ptr -> i64 }
        Tmp := FW.FreshTmp('pi1');
        EmitI(Tmp + ' = ptrtoint.i64 ' + LVal);
        Res := FW.FreshTmp('pi2');
        EmitI(Res + ' = ptrtoint.i64 ' + RVal);
        Result := FW.FreshTmp('pd');
        EmitI(Result + ' = sub.i64 ' + Tmp + ', ' + Res);
        if (ResT <> nil) and (PirScalarType(ResT) <> 'i64') then
          Result := CoerceIntWidth(Result, 'i64', PirScalarType(ResT), False);
        Exit;
      end;
      { int + ptr -> swap operands so ptr is base and int is offset }
      if (AE.Op = boAdd) and (not IsPtrScalarType(LT)) and IsPtrScalarType(RT) then
      begin
        Tmp := CoerceIntWidth(LVal, PirScalarType(LT), 'i64', IsUnsignedIntType(LT));
        Result := FW.FreshTmp('pa');
        EmitI(Result + ' = ptr_add.i64 ' + RVal + ', ' + Tmp);
        Exit;
      end;
      { ptr +/- int }
      Tmp := CoerceIntWidth(RVal, PirScalarType(RT), 'i64', IsUnsignedIntType(RT));
      if AE.Op = boSub then
      begin
        Res := FW.FreshTmp('ng');
        EmitI(Res + ' = neg.i64 ' + Tmp);
        Tmp := Res;
      end;
      Result := FW.FreshTmp('pa');
      EmitI(Result + ' = ptr_add.i64 ' + LVal + ', ' + Tmp);
      Exit;
    end;
    if not IsPtrScalarType(LT) then LVal := CoerceScalar(LVal, LT, RT);
    if not IsPtrScalarType(RT) then RVal := CoerceScalar(RVal, RT, LT);
    Result := FW.FreshTmp('pc');
    case AE.Op of
      boEQ: EmitI(Result + ' = cmp_eq.ptr ' + LVal + ', ' + RVal);
      boNE: EmitI(Result + ' = cmp_ne.ptr ' + LVal + ', ' + RVal);
      boLT: EmitI(Result + ' = cmp_lt_u.ptr ' + LVal + ', ' + RVal);
      boLE: EmitI(Result + ' = cmp_le_u.ptr ' + LVal + ', ' + RVal);
      boGT: EmitI(Result + ' = cmp_gt_u.ptr ' + LVal + ', ' + RVal);
      boGE: EmitI(Result + ' = cmp_ge_u.ptr ' + LVal + ', ' + RVal);
    else
      EmitI(Result + ' = cmp_eq.ptr ' + LVal + ', ' + RVal);
    end;
    Exit;
  end;

  { Floating-point arithmetic, real `/` division, and float comparisons }
  IsFlt := IsFloatScalarType(LT) or IsFloatScalarType(RT) or (AE.Op = boSlash);
  if IsFlt then
  begin
    if (ResT <> nil) and (ResT.Kind = tySingle) and
       (not ((LT <> nil) and (LT.Kind = tyDouble))) and
       (not ((RT <> nil) and (RT.Kind = tyDouble))) then
      OpTy := 'f32'
    else if ((LT <> nil) and (LT.Kind = tySingle)) and ((RT <> nil) and (RT.Kind = tySingle)) and
            (AE.Op <> boSlash) then
      OpTy := 'f32'
    else
      OpTy := 'f64';
    LVal := EmitExpr(AE.Left);
    RVal := EmitExpr(AE.Right);
    if OpTy = 'f32' then
    begin
      LVal := CoerceScalar(LVal, LT, FSymTable.TypeSingle);
      RVal := CoerceScalar(RVal, RT, FSymTable.TypeSingle);
    end
    else
    begin
      LVal := CoerceScalar(LVal, LT, FSymTable.TypeDouble);
      RVal := CoerceScalar(RVal, RT, FSymTable.TypeDouble);
    end;
    if AE.Op = boMod then
    begin
      if OpTy = 'f32' then
      begin
        LVal := CoerceScalar(LVal, FSymTable.TypeSingle, FSymTable.TypeDouble);
        RVal := CoerceScalar(RVal, FSymTable.TypeSingle, FSymTable.TypeDouble);
        Tmp := EmitCallVal('_BlaiseFMod', '(%x: f64, %y: f64) : f64, cc "c"', 'f64', LVal + ', ' + RVal);
        Result := FW.FreshTmp('fr');
        EmitI(Result + ' = fptrunc.f32 ' + Tmp);
      end
      else
        Result := EmitCallVal('_BlaiseFMod', '(%x: f64, %y: f64) : f64, cc "c"', 'f64', LVal + ', ' + RVal);
      Exit;
    end;
    Result := FW.FreshTmp('fr');
    case AE.Op of
      boAdd:   EmitI(Result + ' = fadd.' + OpTy + ' ' + LVal + ', ' + RVal);
      boSub:   EmitI(Result + ' = fsub.' + OpTy + ' ' + LVal + ', ' + RVal);
      boMul:   EmitI(Result + ' = fmul.' + OpTy + ' ' + LVal + ', ' + RVal);
      boSlash: EmitI(Result + ' = fdiv.' + OpTy + ' ' + LVal + ', ' + RVal);
      boEQ:    EmitI(Result + ' = fcmp_oeq.' + OpTy + ' ' + LVal + ', ' + RVal);
      boNE:    EmitI(Result + ' = fcmp_une.' + OpTy + ' ' + LVal + ', ' + RVal);
      boLT:    EmitI(Result + ' = fcmp_olt.' + OpTy + ' ' + LVal + ', ' + RVal);
      boLE:    EmitI(Result + ' = fcmp_ole.' + OpTy + ' ' + LVal + ', ' + RVal);
      boGT:    EmitI(Result + ' = fcmp_ogt.' + OpTy + ' ' + LVal + ', ' + RVal);
      boGE:    EmitI(Result + ' = fcmp_oge.' + OpTy + ' ' + LVal + ', ' + RVal);
    else
      raise EPIRCodeGenError.Create('Unsupported floating-point binary operator');
    end;
    Exit;
  end;

  { Integer / ordinal / boolean operations }
  LVal := EmitExpr(AE.Left);
  RVal := EmitExpr(AE.Right);
  LTyStr := PirScalarType(LT);
  RTyStr := PirScalarType(RT);

  { Pick common widest integer width }
  if (AE.Op in [boEQ, boNE, boLT, boGT, boLE, boGE]) then
  begin
    if IntWidthBits(LTyStr) >= IntWidthBits(RTyStr) then OpTy := LTyStr else OpTy := RTyStr;
    if IntWidthBits(OpTy) < 32 then OpTy := 'i32';
    IsUns := IsUnsignedIntType(LT) and IsUnsignedIntType(RT);
    { If one side is UInt64, compare unsigned at i64 }
    if ((LT <> nil) and (LT.Kind = tyUInt64)) or ((RT <> nil) and (RT.Kind = tyUInt64)) then
    begin
      OpTy := 'i64';
      IsUns := True;
    end
    { If one side is UInt32 and the other is signed <= 32 bits, compare signed at i64
      so UInt32 zero-extends and signed sign-extends across [INT32_MIN, UINT32_MAX] }
    else if (OpTy = 'i32') and (IsUnsignedIntType(LT) <> IsUnsignedIntType(RT)) and
            (((LT <> nil) and (LT.Kind = tyUInt32)) or ((RT <> nil) and (RT.Kind = tyUInt32))) then
    begin
      OpTy := 'i64';
      IsUns := False;
    end;
    LVal := CoerceIntWidth(LVal, LTyStr, OpTy, IsUnsignedIntType(LT));
    RVal := CoerceIntWidth(RVal, RTyStr, OpTy, IsUnsignedIntType(RT));
    case AE.Op of
      boEQ: CmpOp := 'cmp_eq';
      boNE: CmpOp := 'cmp_ne';
      boLT: if IsUns then CmpOp := 'cmp_lt_u' else CmpOp := 'cmp_lt_s';
      boLE: if IsUns then CmpOp := 'cmp_le_u' else CmpOp := 'cmp_le_s';
      boGT: if IsUns then CmpOp := 'cmp_gt_u' else CmpOp := 'cmp_gt_s';
      boGE: if IsUns then CmpOp := 'cmp_ge_u' else CmpOp := 'cmp_ge_s';
    else
      CmpOp := 'cmp_eq';
    end;
    Result := FW.FreshTmp('cmp');
    EmitI(Result + ' = ' + CmpOp + '.' + OpTy + ' ' + LVal + ', ' + RVal);
    Exit;
  end;

  { Arithmetic / bitwise / shift }
  if ResT <> nil then OpTy := PirScalarType(ResT) else OpTy := LTyStr;
  if IntWidthBits(LTyStr) > IntWidthBits(OpTy) then OpTy := LTyStr;
  if not (AE.Op in [boShl, boShr, boSar]) then
  begin
    if IntWidthBits(RTyStr) > IntWidthBits(OpTy) then OpTy := RTyStr;
  end;
  IsUns := IsUnsignedIntType(ResT) or (IsUnsignedIntType(LT) and IsUnsignedIntType(RT));
  LVal := CoerceIntWidth(LVal, LTyStr, OpTy, IsUnsignedIntType(LT));
  if AE.Op in [boShl, boShr, boSar] then
    RVal := CoerceIntWidth(RVal, RTyStr, OpTy, True)
  else
    RVal := CoerceIntWidth(RVal, RTyStr, OpTy, IsUnsignedIntType(RT));

  { Guard integer div / mod against division by zero via _DivByZero }
  if (AE.Op = boDiv) or (AE.Op = boMod) then
  begin
    ZCond := FW.FreshTmp('dz');
    EmitI(ZCond + ' = cmp_eq.' + OpTy + ' ' + RVal + ', 0');
    LZero := FW.FreshLabel('div0');
    LOk   := FW.FreshLabel('div_ok');
    EmitI('br ' + ZCond + ', ' + LZero + ', ' + LOk);
    FBlockTerminated := True;
    EmitL(LZero);
    EmitCallVoid('_DivByZero', '() : void, cc "c"', '');
    EmitI('trap');
    FBlockTerminated := True;
    EmitL(LOk);
  end;

  case AE.Op of
    boAdd: ArithOp := 'add';
    boSub: ArithOp := 'sub';
    boMul: ArithOp := 'mul';
    boDiv: if IsUns then ArithOp := 'div_u' else ArithOp := 'div_s';
    boMod: if IsUns then ArithOp := 'rem_u' else ArithOp := 'rem_s';
    boAnd: ArithOp := 'and';
    boOr:  ArithOp := 'or';
    boXor: ArithOp := 'xor';
    boShl: ArithOp := 'shl';
    boShr: ArithOp := 'shr';
    boSar: ArithOp := 'sar';
  else
    ArithOp := 'add';
  end;
  Result := FW.FreshTmp('t');
  EmitI(Result + ' = ' + ArithOp + '.' + OpTy + ' ' + LVal + ', ' + RVal);
  if (ResT <> nil) and (PirScalarType(ResT) <> OpTy) then
    Result := CoerceIntWidth(Result, OpTy, PirScalarType(ResT), IsUns);
end;

function TCodeGenPIR.EmitReceiverPtr(const AObjName: string; AObjExpr: TASTExpr;
                                     AIsGlobal, AIsVarParam, AIsImplicitSelf: Boolean;
                                     AImplBase: TFieldInfo; AClassType: TTypeDesc): string;
var
  BasePtr, Tmp: string;
  BaseTy: TTypeDesc;
begin
  if AObjExpr <> nil then
  begin
    if (AObjExpr.ResolvedType <> nil) and (AObjExpr.ResolvedType.Kind = tyClass) then
      Exit(EmitExpr(AObjExpr));
    Exit(EmitLValueAddr(AObjExpr, BaseTy));
  end;
  if AIsImplicitSelf and (AImplBase <> nil) then
  begin
    BasePtr := LoadSelfPtr();
    if AImplBase.Offset <> 0 then
    begin
      Tmp := FW.FreshTmp('bf');
      EmitI(Tmp + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AImplBase.Offset) + ' [inbounds]');
      BasePtr := Tmp;
    end;
    if (AImplBase.TypeDesc <> nil) and (AImplBase.TypeDesc.Kind = tyClass) then
    begin
      Tmp := FW.FreshTmp('co');
      EmitI(Tmp + ' = load.ptr ' + BasePtr + ', align ' +
            IntToStr(GcdAlign(CurSelfAlign(), AImplBase.Offset, 8)));
      Exit(Tmp);
    end;
    Exit(BasePtr);
  end;
  BasePtr := VarAddr(AObjName, AIsGlobal, '');
  if (AClassType <> nil) and (AClassType.Kind = tyClass) then
  begin
    Tmp := FW.FreshTmp('co');
    EmitI(Tmp + ' = load.ptr ' + BasePtr + ', align 8');
    Exit(Tmp);
  end;
  Result := BasePtr;
end;

function TCodeGenPIR.EmitDirectCall(ADecl: TMethodDecl; const ASelfPtr, AEnvPtr, ASretPtr: string;
                                    AArgs: TObjectList; AIsVirtual: Boolean; AVSlot: Int;
                                    AIntfItabPtr: string; AIntfSlot: Int;
                                    AIntfDesc: TInterfaceTypeDesc; AIntfMethIdx: Int): string;
var
  ArgsSB, SigSB, KeySB: TStringBuilder;
  First, RetIsAgg, IsVarP, IsOAP: Boolean;
  I, J, ParamCount, ArgCount, ElemSz: Int;
  ArgExpr: TASTExpr;
  P: TMethodParam;
  IP: TIntfParamInfo;
  IntfParams: TObjectList;
  PTy, ArgTy, RetDesc: TTypeDesc;
  Val, PtrVal, HiVal, TmpBuf, FnSym, VTPtr, SlotPtr, FnPtr, SigName, RetPirTy, CapAddr: string;
  SAT: TStaticArrayTypeDesc;
  AL: TArrayLiteralExpr;
  EVal, EP: string;
  Slot: TLocalSlot;
  CapName, OrigVal: string;
  RelRegs, RelKinds: TStringList;
  RelTypes: TObjectList;
begin
  Result := '';
  ArgsSB := TStringBuilder.Create();
  SigSB  := TStringBuilder.Create();
  KeySB  := TStringBuilder.Create();
  RelRegs := TStringList.Create();
  RelTypes := TObjectList.Create(False);
  RelKinds := TStringList.Create();
  try
    First := True;
    KeySB.Append('__vsig_');
    SigSB.Append('(');

    { 1. Hidden sret parameter }
    RetIsAgg := ASretPtr <> '';
    if RetIsAgg then
    begin
      ArgsSB.Append(ASretPtr);
      SigSB.Append('ptr');
      KeySB.Append('sret_');
      First := False;
    end;

    { 2. Hidden env pointer }
    if AEnvPtr <> '' then
    begin
      if not First then begin ArgsSB.Append(', '); SigSB.Append(', '); end;
      ArgsSB.Append(AEnvPtr);
      SigSB.Append('ptr');
      KeySB.Append('p_');
      First := False;
    end;

    { 3. Hidden Self pointer }
    if ASelfPtr <> '' then
    begin
      if not First then begin ArgsSB.Append(', '); SigSB.Append(', '); end;
      ArgsSB.Append(ASelfPtr);
      SigSB.Append('ptr');
      KeySB.Append('p_');
      First := False;
    end;

    { 4. Captured outer vars for nested routines }
    if (ADecl <> nil) and (ADecl.CapturedVars <> nil) then
      for I := 0 to ADecl.CapturedVars.Count - 1 do
      begin
        CapName := ADecl.CapturedVars.Strings[I];
        CapAddr := VarAddr(CapName, False, '');
        if not First then begin ArgsSB.Append(', '); SigSB.Append(', '); end;
        ArgsSB.Append(CapAddr);
        SigSB.Append('ptr');
        KeySB.Append('p_');
        First := False;
      end;

    { 5. Explicit arguments (plus default parameter values when omitted) }
    IntfParams := nil;
    if (AIntfDesc <> nil) and (AIntfMethIdx >= 0) then
      IntfParams := AIntfDesc.MethodParams(AIntfMethIdx);
    if AArgs <> nil then ArgCount := AArgs.Count else ArgCount := 0;
    if ADecl <> nil then ParamCount := ADecl.Params.Count
    else if IntfParams <> nil then ParamCount := IntfParams.Count
    else ParamCount := ArgCount;
    if ArgCount > ParamCount then ParamCount := ArgCount; { varargs }

    for I := 0 to ParamCount - 1 do
    begin
      P := nil;
      IP := nil;
      PTy := nil;
      IsVarP := False;
      IsOAP := False;
      if (ADecl <> nil) and (I < ADecl.Params.Count) then
      begin
        P := TMethodParam(ADecl.Params.Items[I]);
        PTy := P.ResolvedType;
        IsVarP := P.IsVarParam;
        IsOAP := P.IsOpenArray;
      end
      else if (IntfParams <> nil) and (I < IntfParams.Count) then
      begin
        IP := TIntfParamInfo(IntfParams.Items[I]);
        PTy := IP.TypeDesc;
        IsVarP := IP.IsVar;
        IsOAP := IP.IsOpenArray;
      end;

      if I < ArgCount then
        ArgExpr := TASTExpr(AArgs.Items[I])
      else if (P <> nil) and (P.DefaultValue <> nil) then
        ArgExpr := P.DefaultValue
      else
        Continue;

      if not First then begin ArgsSB.Append(', '); SigSB.Append(', '); end;
      First := False;

      { Open-array parameter: pass (data_ptr, high_index) }
      if IsOAP then
      begin
        EmitOpenArrayArg(ArgExpr, PTy, PtrVal, HiVal, RelRegs, RelTypes, RelKinds);
        ArgsSB.Append(PtrVal + ', ' + HiVal);
        SigSB.Append('ptr, i64');
        KeySB.Append('oa_');
      end
      else if IsVarP then
      begin
        PtrVal := EmitLValueAddr(ArgExpr, ArgTy);
        ArgsSB.Append(PtrVal);
        SigSB.Append('ptr');
        KeySB.Append('p_');
      end
      else if (PTy <> nil) and IsAggType(PTy) then
      begin
        { Materialize into temporary if expression needs conversion/sret or owns refs }
        if (ArgExpr.ResolvedType <> nil) and (ArgExpr.ResolvedType.Kind = PTy.Kind) and
           (not AggExprOwnsRef(ArgExpr, PTy)) and
           (not (ArgExpr is TFuncCallExpr)) and (not (ArgExpr is TMethodCallExpr)) and
           (not (ArgExpr is TAnonMethodExpr)) and (not (ArgExpr is TArrayLiteralExpr)) and
           (not (ArgExpr is TNilLiteral)) and
           (not ((PTy.Kind = tyInterface) and (ArgExpr.ResolvedType <> PTy))) then
          PtrVal := EmitExpr(ArgExpr)
        else
        begin
          PtrVal := AllocSlot(PirTypeByteSize(PTy), PirTypeAlign(PTy), 'ag');
          EmitExprInto(ArgExpr, PtrVal, PTy);
          if AggExprOwnsRef(ArgExpr, PTy) and (ArcScopeExitReleaseKind(PTy) <> arkNone) then
          begin
            RelRegs.Add(PtrVal);
            RelTypes.Add(PTy);
            RelKinds.Add('A');
          end;
        end;
        ArgsSB.Append(PtrVal);
        SigSB.Append('ptr');
        KeySB.Append('p_');
      end
      else
      begin
        Val := EmitExpr(ArgExpr);
        OrigVal := Val;
        if (ArgExpr.ResolvedType <> nil) and (ArcScopeExitReleaseKind(ArgExpr.ResolvedType) <> arkNone) then
        begin
          if ArcExprOwnsRef(ArgExpr) then
          begin
            RelRegs.Add(OrigVal);
            RelTypes.Add(ArgExpr.ResolvedType);
            RelKinds.Add('V');
          end
          else if ArcExprIsUnownedStrTransient(ArgExpr) then
          begin
            { Pin rc=0 string transient to rc=1 across the call so both const
              and by-value callees leave it safely releasable after return. }
            EmitCallVoid('_StringAddRef', '(%p: ptr) : void, cc "c"', OrigVal);
            RelRegs.Add(OrigVal);
            RelTypes.Add(ArgExpr.ResolvedType);
            RelKinds.Add('V');
          end;
        end;
        if PTy <> nil then
        begin
          Val := CoerceScalar(Val, ArgExpr.ResolvedType, PTy);
          SigSB.Append(PirScalarType(PTy) + PirSmallIntExtAttr(PTy));
          KeySB.Append(PirScalarType(PTy) + PirSmallIntExtKey(PTy) + '_');
        end
        else
        begin
          { Varargs trailing argument: apply C default promotions & PIR literal typing }
          if (ADecl <> nil) and ADecl.IsVarArgs and (I >= ADecl.Params.Count) then
          begin
            if (ArgExpr.ResolvedType <> nil) and IsAggType(ArgExpr.ResolvedType) then
            begin
              ArgsSB.Append(Val + ': byval(' + PirSym(RegisterCAbiType(FW, ArgExpr.ResolvedType)) + ')');
              Continue;
            end;
            if ArgExpr.ResolvedType <> nil then
            begin
              if ArgExpr.ResolvedType.Kind = tySingle then
                Val := CoerceScalar(Val, ArgExpr.ResolvedType, FSymTable.TypeDouble)
              else if (PirScalarType(ArgExpr.ResolvedType) = 'i8') or
                      (PirScalarType(ArgExpr.ResolvedType) = 'i16') then
                Val := CoerceIntWidth(Val, PirScalarType(ArgExpr.ResolvedType), 'i32',
                                      IsUnsignedIntType(ArgExpr.ResolvedType));
            end;
            if (Length(Val) > 0) and (StrAt(Val, 0) <> Ord('%')) and (Val <> 'null') and
               (Pos(':', Val) < 0) and (ArgExpr.ResolvedType <> nil) then
            begin
              if ArgExpr.ResolvedType.Kind = tySingle then
                Val := Val + ': f64'
              else if (PirScalarType(ArgExpr.ResolvedType) = 'i8') or
                      (PirScalarType(ArgExpr.ResolvedType) = 'i16') then
                Val := Val + ': i32'
              else
                Val := Val + ': ' + PirScalarType(ArgExpr.ResolvedType);
            end;
            ArgsSB.Append(Val);
            Continue;
          end;
          SigSB.Append(PirScalarType(ArgExpr.ResolvedType) + PirSmallIntExtAttr(ArgExpr.ResolvedType));
          KeySB.Append(PirScalarType(ArgExpr.ResolvedType) + PirSmallIntExtKey(ArgExpr.ResolvedType) + '_');
        end;
        ArgsSB.Append(Val);
      end;
    end;

    { Determine return PIR type }
    RetDesc := nil;
    if RetIsAgg then
      RetPirTy := 'void'
    else if (ADecl <> nil) and ADecl.IsExternal and
            ((MethodEmitSym(ADecl) = 'memcpy') or (MethodEmitSym(ADecl) = 'memset') or
             (MethodEmitSym(ADecl) = 'memmove')) then
      RetPirTy := 'ptr'
    else if (ADecl <> nil) and (ADecl.ResolvedReturnType <> nil) and
            (ADecl.ResolvedReturnType.Kind <> tyVoid) then
    begin
      RetDesc := ADecl.ResolvedReturnType;
      RetPirTy := PirScalarType(RetDesc);
    end
    else if (AIntfDesc <> nil) and (AIntfMethIdx >= 0) and
            (AIntfDesc.MethodReturnTypeName(AIntfMethIdx) <> '') then
    begin
      if FSymTable <> nil then
        PTy := FSymTable.FindType(AIntfDesc.MethodReturnTypeName(AIntfMethIdx))
      else
        PTy := nil;
      RetDesc := PTy;
      if PTy <> nil then RetPirTy := PirScalarType(PTy) else RetPirTy := 'i64';
    end
    else
      RetPirTy := 'void';

    SigSB.Append(') : ' + RetPirTy + ', cc "c"' + PirSmallIntRetExtAttr(RetDesc));
    KeySB.Append('r_' + RetPirTy + PirSmallIntExtKey(RetDesc));
    SigName := KeySB.ToString();

    { Emit interface dispatch, virtual dispatch, or direct call }
    if AIntfItabPtr <> '' then
    begin
      FW.DeclareSig(SigName, SigSB.ToString());
      if AIntfSlot = 0 then SlotPtr := AIntfItabPtr
      else
      begin
        SlotPtr := FW.FreshTmp('is');
        EmitI(SlotPtr + ' = ptr_add.i64 ' + AIntfItabPtr + ', ' + IntToStr(AIntfSlot * 8) + ' [inbounds]');
      end;
      FnPtr := FW.FreshTmp('ifn');
      EmitI(FnPtr + ' = load.ptr ' + SlotPtr + ', align 8');
      if RetPirTy = 'void' then
        EmitI('call_indirect ' + PirSym(SigName) + ', ' + FnPtr + '(' + ArgsSB.ToString() + ')')
      else
      begin
        Result := FW.FreshTmp('ir');
        EmitI(Result + ' = call_indirect ' + PirSym(SigName) + ', ' + FnPtr + '(' + ArgsSB.ToString() + ')');
      end;
    end
    else if AIsVirtual and (AVSlot >= 0) and (ASelfPtr <> '') then
    begin
      FW.DeclareSig(SigName, SigSB.ToString());
      VTPtr := FW.FreshTmp('vt');
      EmitI(VTPtr + ' = load.ptr ' + ASelfPtr + ', align 8');
      SlotPtr := FW.FreshTmp('vs');
      EmitI(SlotPtr + ' = ptr_add.i64 ' + VTPtr + ', ' + IntToStr((AVSlot + 1) * 8) + ' [inbounds]');
      FnPtr := FW.FreshTmp('vfn');
      EmitI(FnPtr + ' = load.ptr ' + SlotPtr + ', align 8');
      if RetPirTy = 'void' then
        EmitI('call_indirect ' + PirSym(SigName) + ', ' + FnPtr + '(' + ArgsSB.ToString() + ')')
      else
      begin
        Result := FW.FreshTmp('vr');
        EmitI(Result + ' = call_indirect ' + PirSym(SigName) + ', ' + FnPtr + '(' + ArgsSB.ToString() + ')');
      end;
    end
    else
    begin
      FnSym := MethodEmitSym(ADecl);
      if RetPirTy = 'void' then
        EmitI('call ' + PirSym(FnSym) + '(' + ArgsSB.ToString() + ')')
      else
      begin
        Result := FW.FreshTmp('cr');
        EmitI(Result + ' = call ' + PirSym(FnSym) + '(' + ArgsSB.ToString() + ')');
      end;
    end;
    FlushTempReleases(RelRegs, RelTypes, RelKinds);
    if RetIsAgg then Result := ASretPtr;
  finally
    RelRegs.Free();
    RelTypes.Free();
    RelKinds.Free();
    ArgsSB.Free();
    SigSB.Free();
    KeySB.Free();
  end;
end;

procedure TCodeGenPIR.EmitOpenArrayArg(AArgExpr: TASTExpr; AParamType: TTypeDesc;
                                       out APtrVal, AHiVal: string;
                                       ARelRegs: TStringList; ARelTypes: TObjectList;
                                       ARelKinds: TStringList);
var
  ArgTy, ElemTy: TTypeDesc;
  AL: TArrayLiteralExpr;
  SAT: TStaticArrayTypeDesc;
  Slot: TLocalSlot;
  ElemSz, J, TagVal: Int;
  TmpBuf, EP, EVal, ValSlot, BoxSlot: string;
  IsVarRecArr: Boolean;
  El: TASTExpr;
begin
  ArgTy := AArgExpr.ResolvedType;
  ElemTy := nil;
  if (AParamType <> nil) and (AParamType.Kind = tyOpenArray) then
    ElemTy := TOpenArrayTypeDesc(AParamType).ElementType;
  IsVarRecArr := (ElemTy <> nil) and (ElemTy.Kind = tyRecord) and SameText(ElemTy.Name, 'TVarRec');

  if (AArgExpr is TArrayLiteralExpr) then
  begin
    AL := TArrayLiteralExpr(AArgExpr);
    if IsVarRecArr then
    begin
      if AL.Elements.Count = 0 then
      begin
        APtrVal := 'null';
        AHiVal := '-1';
      end
      else
      begin
        TmpBuf := AllocSlot(AL.Elements.Count * 16, 8, 'vr');
        EmitZeroMem(TmpBuf, AL.Elements.Count * 16, 8);
        for J := 0 to AL.Elements.Count - 1 do
        begin
          El := TASTExpr(AL.Elements.Items[J]);
          if J = 0 then EP := TmpBuf
          else
          begin
            EP := FW.FreshTmp('vre');
            EmitI(EP + ' = ptr_add.i64 ' + TmpBuf + ', ' + IntToStr(J * 16) + ' [inbounds]');
          end;
          ValSlot := FW.FreshTmp('vrv');
          EmitI(ValSlot + ' = ptr_add.i64 ' + EP + ', 8 [inbounds]');
          if (El.ResolvedType <> nil) and IsFloatScalarType(El.ResolvedType) then
          begin
            { vtExtended (3): stack-box Double for the duration of the call }
            EVal := CoerceScalar(EmitExpr(El), El.ResolvedType, FSymTable.TypeDouble);
            BoxSlot := AllocSlot(8, 8, 'vrf');
            EmitI('store.f64 ' + EVal + ', ' + BoxSlot + ', align 8');
            EmitI('store.i8 3, ' + EP + ', align 1');
            EmitI('store.ptr ' + BoxSlot + ', ' + ValSlot + ', align 8');
          end
          else if (El.ResolvedType <> nil) and (El.ResolvedType.Kind = tyBoolean) then
          begin
            EVal := CoerceIntWidth(CoerceToI8Bool(EmitExpr(El), El.ResolvedType), 'i8', 'i64', True);
            EmitI('store.i8 1, ' + EP + ', align 1');
            EmitI('store.i64 ' + EVal + ', ' + ValSlot + ', align 8');
          end
          else if (El.ResolvedType <> nil) and El.ResolvedType.IsString() then
          begin
            EVal := EmitExpr(El);
            if (ARelRegs <> nil) and (ArcExprOwnsRef(El) or ArcExprIsUnownedStrTransient(El)) then
            begin
              if ArcExprIsUnownedStrTransient(El) then
                EmitCallVoid('_StringAddRef', '(%p: ptr) : void, cc "c"', EVal);
              ARelRegs.Add(EVal);
              ARelTypes.Add(El.ResolvedType);
              ARelKinds.Add('V');
            end;
            EmitI('store.i8 20, ' + EP + ', align 1');
            EmitI('store.ptr ' + EVal + ', ' + ValSlot + ', align 8');
          end
          else if (El.ResolvedType <> nil) and
                  ((El.ResolvedType.Kind = tyClass) or (El.ResolvedType.Kind = tyMetaClass)) then
          begin
            EVal := EmitExpr(El);
            if (ARelRegs <> nil) and (El.ResolvedType.Kind = tyClass) and ArcExprOwnsRef(El) then
            begin
              ARelRegs.Add(EVal);
              ARelTypes.Add(El.ResolvedType);
              ARelKinds.Add('V');
            end;
            EmitI('store.i8 7, ' + EP + ', align 1');
            EmitI('store.ptr ' + EVal + ', ' + ValSlot + ', align 8');
          end
          else if (El.ResolvedType <> nil) and (El.ResolvedType.Kind = tyEnum) then
          begin
            EVal := CoerceIntWidth(EmitExpr(El), PirScalarType(El.ResolvedType), 'i64', False);
            EmitI('store.i8 24, ' + EP + ', align 1');
            EmitI('store.i64 ' + EVal + ', ' + ValSlot + ', align 8');
          end
          else if (El.ResolvedType <> nil) and
                  ((El.ResolvedType.Kind = tyInt64) or (El.ResolvedType.Kind = tyUInt64)) then
          begin
            EVal := EmitExpr(El);
            EmitI('store.i8 16, ' + EP + ', align 1');
            EmitI('store.i64 ' + EVal + ', ' + ValSlot + ', align 8');
          end
          else if (El.ResolvedType <> nil) and IsIntType(El.ResolvedType) then
          begin
            EVal := CoerceIntWidth(EmitExpr(El), PirScalarType(El.ResolvedType), 'i64',
                                   IsUnsignedIntType(El.ResolvedType));
            EmitI('store.i8 0, ' + EP + ', align 1');
            EmitI('store.i64 ' + EVal + ', ' + ValSlot + ', align 8');
          end
          else
          begin
            TagVal := 5;
            EVal := EmitExpr(El);
            EmitI('store.i8 ' + IntToStr(TagVal) + ', ' + EP + ', align 1');
            EmitI('store.ptr ' + EVal + ', ' + ValSlot + ', align 8');
          end;
        end;
        APtrVal := TmpBuf;
        AHiVal := IntToStr(AL.Elements.Count - 1);
      end;
      Exit;
    end;

    if ElemTy <> nil then
      ElemSz := PirTypeByteSize(ElemTy)
    else
      ElemSz := 8;
    if AL.Elements.Count = 0 then
    begin
      APtrVal := 'null';
      AHiVal := '-1';
    end
    else
    begin
      TmpBuf := AllocSlot(AL.Elements.Count * ElemSz, 8, 'oa');
      for J := 0 to AL.Elements.Count - 1 do
      begin
        El := TASTExpr(AL.Elements.Items[J]);
        if J = 0 then EP := TmpBuf
        else
        begin
          EP := FW.FreshTmp('oae');
          EmitI(EP + ' = ptr_add.i64 ' + TmpBuf + ', ' + IntToStr(J * ElemSz) + ' [inbounds]');
        end;
        if ElemTy <> nil then
        begin
          EmitExprInto(El, EP, ElemTy);
          if (ARelRegs <> nil) and (ArcScopeExitReleaseKind(ElemTy) <> arkNone) then
          begin
            if IsAggType(ElemTy) then
            begin
              if AggExprOwnsRef(El, ElemTy) then
              begin
                ARelRegs.Add(EP);
                ARelTypes.Add(ElemTy);
                ARelKinds.Add('A');
              end;
            end
            else if ArcExprOwnsRef(El) or ArcExprIsUnownedStrTransient(El) then
            begin
              if ArcExprIsUnownedStrTransient(El) then
                EmitRetainAt(EP, ElemTy);
              ARelRegs.Add(EP);
              ARelTypes.Add(ElemTy);
              ARelKinds.Add('A');
            end;
          end;
        end
        else
          EmitExprInto(El, EP, El.ResolvedType);
      end;
      APtrVal := TmpBuf;
      AHiVal := IntToStr(AL.Elements.Count - 1);
    end;
  end
  else if (ArgTy <> nil) and (ArgTy.Kind = tyStaticArray) then
  begin
    SAT := TStaticArrayTypeDesc(ArgTy);
    APtrVal := EmitLValueAddr(AArgExpr, ArgTy);
    AHiVal := IntToStr(SAT.HighBound - SAT.LowBound);
  end
  else if (ArgTy <> nil) and (ArgTy.Kind = tyDynArray) then
  begin
    APtrVal := EmitExpr(AArgExpr);
    if (ARelRegs <> nil) and ArcExprOwnsRef(AArgExpr) then
    begin
      ARelRegs.Add(APtrVal);
      ARelTypes.Add(ArgTy);
      ARelKinds.Add('V');
    end;
    EVal := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', APtrVal);
    AHiVal := FW.FreshTmp('hi');
    EmitI(AHiVal + ' = sub.i64 ' + EVal + ', 1');
  end
  else if (ArgTy <> nil) and (ArgTy.Kind = tyOpenArray) and (AArgExpr is TIdentExpr) then
  begin
    APtrVal := LoadScalar(VarAddr(TIdentExpr(AArgExpr).Name, False, ''), FSymTable.TypePointer);
    Slot := FindLocal(TIdentExpr(AArgExpr).Name + '_high');
    if Slot <> nil then
      AHiVal := LoadScalar(Slot.SlotReg, FSymTable.TypeInt64)
    else
      AHiVal := '-1';
  end
  else
  begin
    APtrVal := EmitExpr(AArgExpr);
    AHiVal := '0';
  end;
end;

function TCodeGenPIR.EmitProcVarCall(const ACalleePtr: string; AProcType: TProceduralTypeDesc;
                                     const ASretPtr: string; AArgs: TObjectList): string;
var
  IsFat, RetIsAgg, First: Boolean;
  CodePtr, DataPtr, Slot8, SigName, SigBody, RetPirTy, Val, OrigVal, PtrVal, HiVal: string;
  ArgsSB: TStringBuilder;
  RelRegs, RelKinds: TStringList;
  RelTypes: TObjectList;
  I: Int;
  P: TProcParamInfo;
  ArgExpr: TASTExpr;
  ArgTy: TTypeDesc;
begin
  Result := '';
  IsFat := IsFatProcType(AProcType);
  RetIsAgg := ASretPtr <> '';
  if IsFat then
  begin
    CodePtr := FW.FreshTmp('fc');
    EmitI(CodePtr + ' = load.ptr ' + ACalleePtr + ', align 8');
    Slot8 := FW.FreshTmp('fdp');
    EmitI(Slot8 + ' = ptr_add.i64 ' + ACalleePtr + ', 8 [inbounds]');
    DataPtr := FW.FreshTmp('fd');
    EmitI(DataPtr + ' = load.ptr ' + Slot8 + ', align 8');
  end
  else
  begin
    CodePtr := ACalleePtr;
    DataPtr := '';
  end;

  SigBody := BuildProcSigBody(AProcType, IsFat, SigName);
  FW.DeclareSig(SigName, SigBody);

  ArgsSB := TStringBuilder.Create();
  RelRegs := TStringList.Create();
  RelTypes := TObjectList.Create(False);
  RelKinds := TStringList.Create();
  try
    First := True;
    if RetIsAgg then
    begin
      ArgsSB.Append(ASretPtr);
      First := False;
    end;
    if IsFat then
    begin
      if not First then ArgsSB.Append(', ');
      ArgsSB.Append(DataPtr);
      First := False;
    end;
    if (AArgs <> nil) and (AProcType <> nil) then
      for I := 0 to AArgs.Count - 1 do
      begin
        ArgExpr := TASTExpr(AArgs.Items[I]);
        if not First then ArgsSB.Append(', ');
        First := False;
        P := nil;
        if I < AProcType.Params.Count then
          P := TProcParamInfo(AProcType.Params.Items[I]);
        if (P <> nil) and (P.TypeDesc <> nil) and (P.TypeDesc.Kind = tyOpenArray) then
        begin
          EmitOpenArrayArg(ArgExpr, P.TypeDesc, PtrVal, HiVal, RelRegs, RelTypes, RelKinds);
          ArgsSB.Append(PtrVal + ', ' + HiVal);
        end
        else if (P <> nil) and P.IsVarParam then
          ArgsSB.Append(EmitLValueAddr(ArgExpr, ArgTy))
        else if (P <> nil) and IsAggType(P.TypeDesc) then
        begin
          PtrVal := AllocSlot(PirTypeByteSize(P.TypeDesc), PirTypeAlign(P.TypeDesc), 'pa');
          EmitExprInto(ArgExpr, PtrVal, P.TypeDesc);
          if AggExprOwnsRef(ArgExpr, P.TypeDesc) and (ArcScopeExitReleaseKind(P.TypeDesc) <> arkNone) then
          begin
            RelRegs.Add(PtrVal);
            RelTypes.Add(P.TypeDesc);
            RelKinds.Add('A');
          end;
          ArgsSB.Append(PtrVal);
        end
        else
        begin
          Val := EmitExpr(ArgExpr);
          OrigVal := Val;
          if (ArgExpr.ResolvedType <> nil) and (ArcScopeExitReleaseKind(ArgExpr.ResolvedType) <> arkNone) then
          begin
            if ArcExprOwnsRef(ArgExpr) then
            begin
              RelRegs.Add(OrigVal);
              RelTypes.Add(ArgExpr.ResolvedType);
              RelKinds.Add('V');
            end
            else if ArcExprIsUnownedStrTransient(ArgExpr) then
            begin
              EmitCallVoid('_StringAddRef', '(%p: ptr) : void, cc "c"', OrigVal);
              RelRegs.Add(OrigVal);
              RelTypes.Add(ArgExpr.ResolvedType);
              RelKinds.Add('V');
            end;
          end;
          if (P <> nil) and (P.TypeDesc <> nil) then
            Val := CoerceScalar(Val, ArgExpr.ResolvedType, P.TypeDesc);
          ArgsSB.Append(Val);
        end;
      end;

    if (AProcType = nil) or (AProcType.ReturnType = nil) or RetIsAgg then
      RetPirTy := 'void'
    else
      RetPirTy := PirScalarType(AProcType.ReturnType);

    if RetPirTy = 'void' then
      EmitI('call_indirect ' + PirSym(SigName) + ', ' + CodePtr + '(' + ArgsSB.ToString() + ')')
    else
    begin
      Result := FW.FreshTmp('pr');
      EmitI(Result + ' = call_indirect ' + PirSym(SigName) + ', ' + CodePtr + '(' + ArgsSB.ToString() + ')');
    end;
    FlushTempReleases(RelRegs, RelTypes, RelKinds);
    if RetIsAgg then Result := ASretPtr;
  finally
    RelRegs.Free();
    RelTypes.Free();
    RelKinds.Free();
    ArgsSB.Free();
  end;
end;

function TCodeGenPIR.EmitBuiltinFuncExpr(AE: TFuncCallExpr; out AHandled: Boolean): string;
var
  A0, A1, A2: TASTExpr;
  V0, V1, V2, Tmp, Tmp2, PairsBuf, ElemPtr, HookArg, HookNm: string;
  Adj, Cond, LOob, LOk, BasePtr, VTPtr, FnPtr: string;
  T0: TTypeDesc;
  Slot: TLocalSlot;
  ElemSz, I, Cnt: Int;
  LoVal, HiVal: Int64;
  AL: TArrayLiteralExpr;
  El: TASTExpr;
  TagVal: Int;
  SAT: TStaticArrayTypeDesc;
  CtorArgs: TObjectList;
  MD: TMethodDecl;
begin
  AHandled := True;
  Result := '';

  if AE.Args.Count > 0 then A0 := TASTExpr(AE.Args.Items[0]) else A0 := nil;
  if AE.Args.Count > 1 then A1 := TASTExpr(AE.Args.Items[1]) else A1 := nil;
  if AE.Args.Count > 2 then A2 := TASTExpr(AE.Args.Items[2]) else A2 := nil;

  { Inline bounds check: __IndexCheck(I, Lo, Hi) or __IndexCheck(I, High(A)) }
  if IsIndexCheck(AE) and (A0 <> nil) and (A1 <> nil) then
  begin
    V0 := EmitExpr(A0);
    Tmp := CoerceIntWidth(V0, PirScalarType(A0.ResolvedType), 'i64',
                          IsUnsignedIntType(A0.ResolvedType));
    if (AE.Args.Count = 3) and (A2 <> nil) then
    begin
      LoVal := TIntLiteral(A1).Value;
      HiVal := TIntLiteral(A2).Value;
      if LoVal <> 0 then
      begin
        Adj := FW.FreshTmp('ic_adj');
        EmitI(Adj + ' = sub.i64 ' + Tmp + ', ' + IntToStr(LoVal));
      end
      else
        Adj := Tmp;
      Cond := FW.FreshTmp('ic_oob');
      EmitI(Cond + ' = cmp_gt_u.i64 ' + Adj + ', ' + IntToStr(HiVal - LoVal));
    end
    else
    begin
      V1 := CoerceIntWidth(EmitExpr(A1), PirScalarType(A1.ResolvedType), 'i64',
                           IsUnsignedIntType(A1.ResolvedType));
      Adj := FW.FreshTmp('ic_cnt');
      EmitI(Adj + ' = add.i64 ' + V1 + ', 1');
      Cond := FW.FreshTmp('ic_oob');
      EmitI(Cond + ' = cmp_ge_u.i64 ' + Tmp + ', ' + Adj);
    end;
    LOob := FW.FreshLabel('ic_oob');
    LOk  := FW.FreshLabel('ic_ok');
    EmitI('br ' + Cond + ', ' + LOob + ', ' + LOk);
    FBlockTerminated := True;
    EmitL(LOob);
    EmitCallVoid('_Raise_RangeError', '() : void, cc "c", noreturn', '');
    EmitI('unreachable');
    FBlockTerminated := True;
    EmitL(LOk);
    Result := CoerceScalar(V0, A0.ResolvedType, AE.ResolvedType);
    Exit;
  end;

  { ClassCreate(MetaClass, ...args): dynamic metaclass instantiation }
  if IsBuiltinCall(AE, 'ClassCreate') and (A0 <> nil) then
  begin
    V0 := EmitExpr(A0);
    BasePtr := EmitCallVal('_ClassCreate', '(%ti: ptr) : ptr, cc "c"', 'ptr', V0);
    if AE.ResolvedDecl <> nil then
    begin
      MD := TMethodDecl(AE.ResolvedDecl);
      CtorArgs := TObjectList.Create(False);
      try
        for I := 1 to AE.Args.Count - 1 do
          CtorArgs.Add(AE.Args.Items[I]);
        EmitDirectCall(MD, BasePtr, '', '', CtorArgs, MD.VTableSlot >= 0, MD.VTableSlot);
      finally
        CtorArgs.Free();
      end;
    end;
    { Call virtual AfterConstruction (vtable slot 2 -> offset 24) }
    VTPtr := FW.FreshTmp('vt');
    EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('ac_p');
    EmitI(Tmp + ' = ptr_add.i64 ' + VTPtr + ', 24 [inbounds]');
    FnPtr := FW.FreshTmp('ac_fn');
    EmitI(FnPtr + ' = load.ptr ' + Tmp + ', align 8');
    FW.DeclareSig('__sig_p_r_void', '(ptr) : void, cc "c"');
    EmitI('call_indirect @__sig_p_r_void, ' + FnPtr + '(' + BasePtr + ')');
    Exit(BasePtr);
  end;

  { SizeOf(x / T) }
  if IsBuiltinCall(AE, 'SizeOf') and (A0 <> nil) then
  begin
    T0 := A0.ResolvedType;
    if (T0 = nil) and (A0 is TIdentExpr) and (FSymTable <> nil) then
      T0 := FSymTable.FindType(TIdentExpr(A0).Name);
    Result := FW.FreshTmp('sz');
    EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(PirTypeByteSize(T0)));
    Exit;
  end;

  { Length(s / static_arr / dyn_arr / open_arr) }
  if IsBuiltinCall(AE, 'Length') and (A0 <> nil) then
  begin
    T0 := A0.ResolvedType;
    if (T0 <> nil) and T0.IsString() then
    begin
      V0 := EmitExpr(A0);
      Tmp := EmitCallVal('_StringLength', '(%s: ptr) : i64, cc "c"', 'i64', V0);
      Result := CoerceScalar(Tmp, FSymTable.TypeInt64, AE.ResolvedType);
      Exit;
    end;
    if (T0 <> nil) and (T0.Kind = tyStaticArray) then
    begin
      SAT := TStaticArrayTypeDesc(T0);
      Result := FW.FreshTmp('len');
      EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' +
            IntToStr(SAT.HighBound - SAT.LowBound + 1));
      Exit;
    end;
    if (T0 <> nil) and (T0.Kind = tyDynArray) then
    begin
      V0 := EmitExpr(A0);
      Tmp := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', V0);
      Result := CoerceScalar(Tmp, FSymTable.TypeInt64, AE.ResolvedType);
      Exit;
    end;
    if (T0 <> nil) and (T0.Kind = tyOpenArray) and (A0 is TIdentExpr) then
    begin
      Slot := FindLocal(TIdentExpr(A0).Name + '_high');
      if Slot <> nil then
      begin
        V0 := LoadScalar(Slot.SlotReg, FSymTable.TypeInt64);
        Tmp := FW.FreshTmp('len');
        EmitI(Tmp + ' = add.i64 ' + V0 + ', 1');
        Result := CoerceScalar(Tmp, FSymTable.TypeInt64, AE.ResolvedType);
        Exit;
      end;
    end;
  end;

  { High / Low }
  if (IsBuiltinCall(AE, 'High') or IsBuiltinCall(AE, 'Low')) and (A0 <> nil) then
  begin
    T0 := A0.ResolvedType;
    if (T0 = nil) and (A0 is TIdentExpr) and (FSymTable <> nil) then
      T0 := FSymTable.FindType(TIdentExpr(A0).Name);
    if (T0 <> nil) and (T0.Kind = tyStaticArray) then
    begin
      SAT := TStaticArrayTypeDesc(T0);
      Result := FW.FreshTmp('hl');
      if IsBuiltinCall(AE, 'Low') then
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(SAT.LowBound))
      else
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(SAT.HighBound));
      Exit;
    end;
    if (T0 <> nil) and (T0.Kind = tyDynArray) then
    begin
      if IsBuiltinCall(AE, 'Low') then
      begin
        Result := FW.FreshTmp('lo');
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 0');
      end
      else
      begin
        V0 := EmitExpr(A0);
        Tmp := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', V0);
        Tmp2 := FW.FreshTmp('hi');
        EmitI(Tmp2 + ' = sub.i64 ' + Tmp + ', 1');
        Result := CoerceScalar(Tmp2, FSymTable.TypeInt64, AE.ResolvedType);
      end;
      Exit;
    end;
    if (T0 <> nil) and (T0.Kind = tyOpenArray) and (A0 is TIdentExpr) then
    begin
      if IsBuiltinCall(AE, 'Low') then
      begin
        Result := FW.FreshTmp('lo');
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 0');
      end
      else
      begin
        Slot := FindLocal(TIdentExpr(A0).Name + '_high');
        V0 := LoadScalar(Slot.SlotReg, FSymTable.TypeInt64);
        Result := CoerceScalar(V0, FSymTable.TypeInt64, AE.ResolvedType);
      end;
      Exit;
    end;
    if (T0 <> nil) and T0.IsString() then
    begin
      if IsBuiltinCall(AE, 'Low') then
      begin
        Result := FW.FreshTmp('lo');
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 0');
      end
      else
      begin
        V0 := EmitExpr(A0);
        Tmp := EmitCallVal('_StringLength', '(%s: ptr) : i64, cc "c"', 'i64', V0);
        Tmp2 := FW.FreshTmp('hi');
        EmitI(Tmp2 + ' = sub.i64 ' + Tmp + ', 1');
        Result := CoerceScalar(Tmp2, FSymTable.TypeInt64, AE.ResolvedType);
      end;
      Exit;
    end;
    if (T0 <> nil) and (T0.Kind = tyEnum) then
    begin
      Result := FW.FreshTmp('ehl');
      if IsBuiltinCall(AE, 'Low') then
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(TEnumTypeDesc(T0).MinOrdinal()))
      else
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(TEnumTypeDesc(T0).MaxOrdinal()));
      Exit;
    end;
    if (T0 <> nil) and T0.IsSubrange then
    begin
      Result := FW.FreshTmp('shl');
      if IsBuiltinCall(AE, 'Low') then
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(T0.SubrangeLow))
      else
        EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(T0.SubrangeHigh));
      Exit;
    end;
    if T0 <> nil then
    begin
      Result := FW.FreshTmp('ihl');
      if IsBuiltinCall(AE, 'Low') then
      begin
        case T0.Kind of
          tyInt8:     EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' -128');
          tySmallInt: EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' -32768');
          tyInteger:  EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' -2147483648');
          tyInt64:    EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' -9223372036854775808');
        else
          EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 0');
        end;
      end
      else
      begin
        case T0.Kind of
          tyBoolean:  EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 1');
          tyInt8:     EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 127');
          tyByte:     EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 255');
          tySmallInt: EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 32767');
          tyWord:     EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 65535');
          tyInteger:  EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 2147483647');
          tyUInt32:   EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 4294967295');
          tyInt64:    EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 9223372036854775807');
          tyUInt64:   EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' -1');
        else
          EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' 0');
        end;
      end;
      Exit;
    end;
  end;

  { Ord / Chr / Succ / Pred / Assigned }
  if IsBuiltinCall(AE, 'Ord') and (A0 <> nil) then
  begin
    if (A0 is TStringLiteral) and (Length(TStringLiteral(A0).Value) > 0) then
    begin
      Result := FW.FreshTmp('ord');
      EmitI(Result + ' = const.' + PirScalarType(AE.ResolvedType) + ' ' + IntToStr(StrAt(TStringLiteral(A0).Value, 0)));
      Exit;
    end;
    V0 := EmitExpr(A0);
    Result := CoerceScalar(V0, A0.ResolvedType, AE.ResolvedType);
    Exit;
  end;

  if IsBuiltinCall(AE, 'Chr') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInteger);
    Result := EmitCallVal('_Chr', '(%n: i32 signext) : ptr, cc "c"', 'ptr', V0);
    Exit;
  end;

  if IsBuiltinCall(AE, 'UpCase') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInteger);
    Result := EmitCallVal('_UpCase', '(%n: i32 signext) : ptr, cc "c"', 'ptr', V0);
    Exit;
  end;

  if (IsBuiltinCall(AE, 'Succ') or IsBuiltinCall(AE, 'Pred')) and (A0 <> nil) then
  begin
    V0 := EmitExpr(A0);
    Tmp := PirScalarType(AE.ResolvedType);
    V0 := CoerceScalar(V0, A0.ResolvedType, AE.ResolvedType);
    Result := FW.FreshTmp('sp');
    if IsBuiltinCall(AE, 'Succ') then EmitI(Result + ' = add.' + Tmp + ' ' + V0 + ', 1')
    else EmitI(Result + ' = sub.' + Tmp + ' ' + V0 + ', 1');
    Exit;
  end;

  if IsBuiltinCall(AE, 'Assigned') and (A0 <> nil) then
  begin
    if (A0.ResolvedType <> nil) and ((A0.ResolvedType.Kind = tyInterface) or IsFatProcType(A0.ResolvedType)) then
    begin
      Tmp := EmitExpr(A0);
      V0 := FW.FreshTmp('ap');
      EmitI(V0 + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      V0 := EmitExpr(A0);
    Result := FW.FreshTmp('asgn');
    EmitI(Result + ' = cmp_ne.ptr ' + V0 + ', null');
    Exit;
  end;

  { Math builtins }
  if IsBuiltinCall(AE, 'Abs') and (A0 <> nil) then
  begin
    V0 := EmitExpr(A0);
    if IsFloatScalarType(AE.ResolvedType) then
    begin
      V0 := CoerceScalar(V0, A0.ResolvedType, AE.ResolvedType);
      Result := FW.FreshTmp('fa');
      EmitI(Result + ' = fabs.' + PirScalarType(AE.ResolvedType) + ' ' + V0);
    end
    else
    begin
      V0 := CoerceScalar(V0, A0.ResolvedType, AE.ResolvedType);
      Result := FW.FreshTmp('ia');
      EmitI(Result + ' = abs.' + PirScalarType(AE.ResolvedType) + ' ' + V0);
    end;
    Exit;
  end;

  if IsBuiltinCall(AE, 'Sqrt') and (A0 <> nil) then
  begin
    if (AE.ResolvedType <> nil) and (AE.ResolvedType.Kind = tySingle) then
    begin
      V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeSingle);
      Result := FW.FreshTmp('sq');
      EmitI(Result + ' = fsqrt.f32 ' + V0);
    end
    else
    begin
      V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeDouble);
      Result := FW.FreshTmp('sq');
      EmitI(Result + ' = fsqrt.f64 ' + V0);
    end;
    Exit;
  end;

  if IsBuiltinCall(AE, 'Trunc') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeDouble);
    Result := FW.FreshTmp('tr');
    EmitI(Result + ' = fptosi.' + PirScalarType(AE.ResolvedType) + ' ' + FormatCastOperand(V0, 'f64'));
    Exit;
  end;

  if IsBuiltinCall(AE, 'Round') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeDouble);
    Tmp := EmitCallVal('_BlaiseRoundD', '(%x: f64) : f64, cc "c"', 'f64', V0);
    Result := FW.FreshTmp('rn');
    EmitI(Result + ' = fptosi.' + PirScalarType(AE.ResolvedType) + ' ' + Tmp);
    Exit;
  end;

  if IsBuiltinCall(AE, 'Floor') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeDouble);
    Tmp := EmitCallVal('_BlaiseFloorD', '(%x: f64) : f64, cc "c"', 'f64', V0);
    Result := FW.FreshTmp('fl');
    EmitI(Result + ' = fptosi.' + PirScalarType(AE.ResolvedType) + ' ' + Tmp);
    Exit;
  end;

  if IsBuiltinCall(AE, 'Ceil') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeDouble);
    Tmp := EmitCallVal('_BlaiseCeilD', '(%x: f64) : f64, cc "c"', 'f64', V0);
    Result := FW.FreshTmp('cl');
    EmitI(Result + ' = fptosi.' + PirScalarType(AE.ResolvedType) + ' ' + Tmp);
    Exit;
  end;

  { String / conversion / dynamic array builtins }
  if IsBuiltinCall(AE, 'IntToStr') and (A0 <> nil) then
  begin
    if (A0.ResolvedType <> nil) and (A0.ResolvedType.Kind = tyInt64) then
      Result := EmitCallVal('_Int64ToStr', '(%n: i64) : ptr, cc "c"', 'ptr', EmitExpr(A0))
    else if (A0.ResolvedType <> nil) and (A0.ResolvedType.Kind = tyUInt64) then
      Result := EmitCallVal('_UInt64ToStr', '(%n: i64) : ptr, cc "c"', 'ptr', EmitExpr(A0))
    else if (A0.ResolvedType <> nil) and (A0.ResolvedType.Kind = tyUInt32) then
    begin
      V0 := CoerceIntWidth(EmitExpr(A0), PirScalarType(A0.ResolvedType), 'i64', True);
      Result := EmitCallVal('_Int64ToStr', '(%n: i64) : ptr, cc "c"', 'ptr', V0);
    end
    else
    begin
      V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInteger);
      Result := EmitCallVal('_IntToStr', '(%n: i32 signext) : ptr, cc "c"', 'ptr', V0);
    end;
    Exit;
  end;
  if IsBuiltinCall(AE, 'Int64ToStr') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInt64);
    Result := EmitCallVal('_Int64ToStr', '(%n: i64) : ptr, cc "c"', 'ptr', V0);
    Exit;
  end;
  if IsBuiltinCall(AE, 'UInt64ToStr') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeUInt64);
    Result := EmitCallVal('_UInt64ToStr', '(%n: i64) : ptr, cc "c"', 'ptr', V0);
    Exit;
  end;
  if IsBuiltinCall(AE, 'DoubleToStr') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeDouble);
    Result := EmitCallVal('_DoubleToStr', '(%v: f64) : ptr, cc "c"', 'ptr', V0);
    Exit;
  end;
  if IsBuiltinCall(AE, 'SingleToStr') and (A0 <> nil) then
  begin
    V0 := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeSingle);
    Result := EmitCallVal('_SingleToStr', '(%v: f32) : ptr, cc "c"', 'ptr', V0);
    Exit;
  end;
  if IsBuiltinCall(AE, 'StrToInt') and (A0 <> nil) then
  begin
    Result := EmitCallVal('_StrToIntChecked', '(%s: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Result := CoerceScalar(Result, FSymTable.TypeInteger, AE.ResolvedType);
    Exit;
  end;
  if IsBuiltinCall(AE, 'StrToInt64') and (A0 <> nil) then
  begin
    Result := EmitCallVal('_StrToInt64Checked', '(%s: ptr) : i64, cc "c"', 'i64', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(AE, 'StrToDouble') and (A0 <> nil) then
  begin
    Result := EmitCallVal('_StrToDouble', '(%s: ptr) : f64, cc "c"', 'f64', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(AE, 'UpperCase') and (A0 <> nil) then
    Exit(EmitCallVal('_StringUpperCase', '(%s: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'LowerCase') and (A0 <> nil) then
    Exit(EmitCallVal('_StringLowerCase', '(%s: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'Trim') and (A0 <> nil) then
    Exit(EmitCallVal('_StringTrim', '(%s: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'Pos') and (A0 <> nil) and (A1 <> nil) then
  begin
    Tmp := EmitCallVal('_StringPos', '(%sub: ptr, %s: ptr) : i64, cc "c"', 'i64',
                       EmitExpr(A0) + ', ' + EmitExpr(A1));
    Exit(CoerceScalar(Tmp, FSymTable.TypeInt64, AE.ResolvedType));
  end;
  if IsBuiltinCall(AE, 'PosEx') and (A0 <> nil) and (A1 <> nil) and (A2 <> nil) then
  begin
    V2 := CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInt64);
    Tmp := EmitCallVal('_StringPosEx', '(%sub: ptr, %s: ptr, %st: i64) : i64, cc "c"', 'i64',
                       EmitExpr(A0) + ', ' + EmitExpr(A1) + ', ' + V2);
    Exit(CoerceScalar(Tmp, FSymTable.TypeInt64, AE.ResolvedType));
  end;
  if IsBuiltinCall(AE, 'SameText') and (A0 <> nil) and (A1 <> nil) then
  begin
    Tmp := EmitCallVal('_StringSameText', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32',
                       EmitExpr(A0) + ', ' + EmitExpr(A1));
    Result := FW.FreshTmp('st');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'CompareStr') and (A0 <> nil) and (A1 <> nil) then
    Exit(CoerceScalar(EmitCallVal('_StringCompare', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32',
                      EmitExpr(A0) + ', ' + EmitExpr(A1)), FSymTable.TypeInteger, AE.ResolvedType));
  if IsBuiltinCall(AE, 'CompareText') and (A0 <> nil) and (A1 <> nil) then
    Exit(CoerceScalar(EmitCallVal('_StringCompareText', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32',
                      EmitExpr(A0) + ', ' + EmitExpr(A1)), FSymTable.TypeInteger, AE.ResolvedType));
  if IsBuiltinCall(AE, 'OrdAt') and (A0 <> nil) and (A1 <> nil) then
  begin
    V1 := CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64);
    Exit(CoerceScalar(EmitCallVal('_OrdAt', '(%s: ptr, %i: i64) : i32, cc "c", signext', 'i32',
                      EmitExpr(A0) + ', ' + V1), FSymTable.TypeInteger, AE.ResolvedType));
  end;

  { Copy on dynamic array or string }
  if IsBuiltinCall(AE, 'Copy') and (A0 <> nil) then
  begin
    if IsDynArrayCopyCall(AE) then
    begin
      V0 := EmitExpr(A0);
      if A1 <> nil then V1 := CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64)
      else V1 := '0';
      if A2 <> nil then V2 := CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInt64)
      else V2 := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', V0);
      ElemSz := PirTypeByteSize(TDynArrayTypeDesc(A0.ResolvedType).ElementType);
      HookArg := EmitDynElemHookArg(TDynArrayTypeDesc(A0.ResolvedType).ElementType);
      Exit(EmitCallVal('_DynArrayCopy', '(%s: ptr, %i: i64, %c: i64, %es: i32 signext, %hk: ptr) : ptr, cc "c"', 'ptr',
                       V0 + ', ' + V1 + ', ' + V2 + ', ' + IntToStr(ElemSz) + ', ' + HookArg));
    end
    else
    begin
      V0 := EmitExpr(A0);
      if A1 <> nil then V1 := CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64)
      else V1 := '0';
      if A2 <> nil then V2 := CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInt64)
      else V2 := EmitCallVal('_StringLength', '(%s: ptr) : i64, cc "c"', 'i64', V0);
      Exit(EmitCallVal('_StringCopy', '(%s: ptr, %f: i64, %c: i64) : ptr, cc "c"', 'ptr',
                       V0 + ', ' + V1 + ', ' + V2));
    end;
  end;

  { Format(fmt, [args]) }
  if IsBuiltinCall(AE, 'Format') and (A0 <> nil) and (A1 <> nil) then
  begin
    V0 := EmitExpr(A0);
    if A1 is TArrayLiteralExpr then
    begin
      AL := TArrayLiteralExpr(A1);
      Cnt := AL.Elements.Count;
      if Cnt = 0 then
        Exit(EmitCallVal('_StringFormatN', '(%f: ptr, %a: ptr, %c: i32 signext) : ptr, cc "c"', 'ptr',
                         V0 + ', null, 0'));
      PairsBuf := AllocSlot(Cnt * 16, 8, 'fm');
      for I := 0 to Cnt - 1 do
      begin
        El := TASTExpr(AL.Elements.Items[I]);
        V1 := EmitExpr(El);
        if (El.ResolvedType <> nil) and El.ResolvedType.IsString() then
        begin
          TagVal := 1;
          Tmp := FW.FreshTmp('fp');
          EmitI(Tmp + ' = ptrtoint.i64 ' + FormatCastOperand(V1, 'ptr'));
        end
        else if (El.ResolvedType <> nil) and IsFloatScalarType(El.ResolvedType) then
        begin
          TagVal := 2;
          Tmp2 := CoerceScalar(V1, El.ResolvedType, FSymTable.TypeDouble);
          Tmp := FW.FreshTmp('fb');
          EmitI(Tmp + ' = bitcast.i64 ' + FormatCastOperand(Tmp2, 'f64'));
        end
        else
        begin
          TagVal := 0;
          Tmp := CoerceScalar(V1, El.ResolvedType, FSymTable.TypeInt64);
        end;
        if I = 0 then ElemPtr := PairsBuf
        else
        begin
          ElemPtr := FW.FreshTmp('fp');
          EmitI(ElemPtr + ' = ptr_add.i64 ' + PairsBuf + ', ' + IntToStr(I * 16) + ' [inbounds]');
        end;
        EmitI('store.i64 ' + IntToStr(TagVal) + ', ' + ElemPtr + ', align 8');
        Tmp2 := FW.FreshTmp('fv');
        EmitI(Tmp2 + ' = ptr_add.i64 ' + ElemPtr + ', 8 [inbounds]');
        EmitI('store.i64 ' + Tmp + ', ' + Tmp2 + ', align 8');
      end;
      Exit(EmitCallVal('_StringFormatN', '(%f: ptr, %a: ptr, %c: i32 signext) : ptr, cc "c"', 'ptr',
                       V0 + ', ' + PairsBuf + ', ' + IntToStr(Cnt)));
    end
    else
    begin
      EmitOpenArrayArg(A1, A1.ResolvedType, V1, Tmp);
      Tmp2 := FW.FreshTmp('fc');
      EmitI(Tmp2 + ' = add.i64 ' + Tmp + ', 1');
      ElemPtr := CoerceIntWidth(Tmp2, 'i64', 'i32', False);
      Exit(EmitCallVal('_StringFormatVarRecs',
                       '(%f: ptr, %v: ptr, %c: i32 signext) : ptr, cc "c"', 'ptr',
                       V0 + ', ' + V1 + ', ' + ElemPtr));
    end;
  end;

  { Memory & OS builtins }
  if IsBuiltinCall(AE, 'GetMem') and (A0 <> nil) then
    Exit(EmitCallVal('_BlaiseGetMem', '(%sz: i64) : ptr, cc "c"', 'ptr',
                     CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInt64)));
  if IsBuiltinCall(AE, 'ReallocMem') and (A0 <> nil) and (A1 <> nil) then
    Exit(EmitCallVal('_BlaiseReallocMem', '(%p: ptr, %sz: i64) : ptr, cc "c"', 'ptr',
                     EmitExpr(A0) + ', ' + CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64)));
  if IsBuiltinCall(AE, 'ParamCount') then
    Exit(CoerceScalar(EmitCallVal('_ParamCount', '() : i32, cc "c", signext', 'i32', ''),
                      FSymTable.TypeInteger, AE.ResolvedType));
  if IsBuiltinCall(AE, 'ParamStr') and (A0 <> nil) then
    Exit(EmitCallVal('_ParamStr', '(%i: i32 signext) : ptr, cc "c"', 'ptr',
                     CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInteger)));
  if IsBuiltinCall(AE, 'CurrentExceptionMessage') then
    Exit(EmitCallVal('_CurrentExceptionMessage', '() : ptr, cc "c"', 'ptr', ''));
  if IsBuiltinCall(AE, 'GetProcessID') then
    Exit(CoerceScalar(EmitCallVal('_GetProcessID', '() : i32, cc "c", signext', 'i32', ''),
                      FSymTable.TypeInteger, AE.ResolvedType));
  if IsBuiltinCall(AE, 'GetCurrentDir') then
    Exit(EmitCallVal('_GetCurrentDir', '() : ptr, cc "c"', 'ptr', ''));
  if IsBuiltinCall(AE, 'GetTempDir') then
    Exit(EmitCallVal('_GetTempDir', '() : ptr, cc "c"', 'ptr', ''));
  if (IsBuiltinCall(AE, 'GetEnvVar') or IsBuiltinCall(AE, 'GetEnvironmentVariable')) and (A0 <> nil) then
    Exit(EmitCallVal('_GetEnvVar', '(%n: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'FileExists') and (A0 <> nil) then
  begin
    Tmp := EmitCallVal('_FileExists', '(%p: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Result := FW.FreshTmp('fe');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'DirectoryExists') and (A0 <> nil) then
  begin
    Tmp := EmitCallVal('_DirectoryExists', '(%p: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Result := FW.FreshTmp('de');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'ReadFile') and (A0 <> nil) then
    Exit(EmitCallVal('_ReadFile', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'FileAge') and (A0 <> nil) then
    Exit(EmitCallVal('_FileAge', '(%p: ptr) : i64, cc "c"', 'i64', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ForceDirectories') and (A0 <> nil) then
  begin
    Tmp := EmitCallVal('_ForceDirectories', '(%p: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Result := FW.FreshTmp('fd');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'ExtractFileName') and (A0 <> nil) then
    Exit(EmitCallVal('_ExtractFileName', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ExtractFilePath') and (A0 <> nil) then
    Exit(EmitCallVal('_ExtractFilePath', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ExtractFileDir') and (A0 <> nil) then
    Exit(EmitCallVal('_ExtractFileDir', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ExtractFileExt') and (A0 <> nil) then
    Exit(EmitCallVal('_ExtractFileExt', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ChangeFileExt') and (A0 <> nil) and (A1 <> nil) then
    Exit(EmitCallVal('_ChangeFileExt', '(%p: ptr, %e: ptr) : ptr, cc "c"', 'ptr',
                     EmitExpr(A0) + ', ' + EmitExpr(A1)));
  if IsBuiltinCall(AE, 'IncludeTrailingPathDelimiter') and (A0 <> nil) then
    Exit(EmitCallVal('_IncludeTrailingPathDelimiter', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ExcludeTrailingPathDelimiter') and (A0 <> nil) then
    Exit(EmitCallVal('_ExcludeTrailingPathDelimiter', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'RenameFile') and (A0 <> nil) and (A1 <> nil) then
  begin
    Tmp := EmitCallVal('_RenameFile', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32',
                       EmitExpr(A0) + ', ' + EmitExpr(A1));
    Result := FW.FreshTmp('rf');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'SetCurrentDir') and (A0 <> nil) then
  begin
    Tmp := EmitCallVal('_SetCurrentDir', '(%p: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Result := FW.FreshTmp('cd');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'Exec') and (A0 <> nil) then
    Exit(CoerceScalar(EmitCallVal('_Exec', '(%c: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0)),
                      FSymTable.TypeInteger, AE.ResolvedType));
  if IsBuiltinCall(AE, 'ListDir') and (A0 <> nil) then
    Exit(EmitCallVal('_ListDir', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'GetTempFileName') then
    Exit(EmitCallVal('_GetTempFileName', '() : ptr, cc "c"', 'ptr', ''));
  if IsBuiltinCall(AE, 'ProcessCreate') then
    Exit(EmitCallVal('_ProcessCreate', '() : ptr, cc "c"', 'ptr', ''));
  if IsBuiltinCall(AE, 'ProcessRunning') and (A0 <> nil) then
  begin
    Tmp := EmitCallVal('_ProcessRunning', '(%h: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Result := FW.FreshTmp('pr');
    EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
    Exit;
  end;
  if IsBuiltinCall(AE, 'ProcessReadOutput') and (A0 <> nil) then
    Exit(EmitCallVal('_ProcessReadOutput', '(%h: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
  if IsBuiltinCall(AE, 'ProcessExitCode') and (A0 <> nil) then
    Exit(CoerceScalar(EmitCallVal('_ProcessExitCode', '(%h: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0)),
                      FSymTable.TypeInteger, AE.ResolvedType));

  { Reflection / RTTI built-ins }
  if IsBuiltinCall(AE, 'MethodAddress') and (A0 <> nil) and (A1 <> nil) then
    Exit(EmitCallVal('_MethodAddress', '(%s: ptr, %n: ptr) : ptr, cc "c"', 'ptr',
                     EmitExpr(A0) + ', ' + EmitExpr(A1)));
  if AE.IsBuiltinHasClassAttr and (A0 <> nil) and (A1 <> nil) then
    Exit(EmitCallVal('_HasClassAttribute', '(%c: ptr, %a: ptr) : i8, cc "c", zeroext', 'i8',
                     EmitExpr(A0) + ', ' + EmitExpr(A1)));
  if (AE.AttrRTTIBuiltin <> '') and (A0 <> nil) and (A1 <> nil) then
  begin
    if SameText(AE.AttrRTTIBuiltin, 'GetClassAttribute') then
      Exit(EmitCallVal('_GetClassAttribute', '(%c: ptr, %a: ptr) : ptr, cc "c"', 'ptr',
                       EmitExpr(A0) + ', ' + EmitExpr(A1)))
    else if SameText(AE.AttrRTTIBuiltin, 'HasMethodAttribute') and (A2 <> nil) then
      Exit(EmitCallVal('_HasMethodAttribute', '(%c: ptr, %n: ptr, %a: ptr) : i8, cc "c", zeroext', 'i8',
                       EmitExpr(A0) + ', ' + EmitExpr(A1) + ', ' + EmitExpr(A2)))
    else if SameText(AE.AttrRTTIBuiltin, 'GetMethodAttribute') and (A2 <> nil) then
      Exit(EmitCallVal('_GetMethodAttribute', '(%c: ptr, %n: ptr, %a: ptr) : ptr, cc "c"', 'ptr',
                       EmitExpr(A0) + ', ' + EmitExpr(A1) + ', ' + EmitExpr(A2)))
    else if SameText(AE.AttrRTTIBuiltin, 'MethodAttributeCount') then
      Exit(CoerceScalar(EmitCallVal('_MethodAttributeCount', '(%c: ptr, %n: ptr) : i32, cc "c", signext', 'i32',
                                    EmitExpr(A0) + ', ' + EmitExpr(A1)),
                        FSymTable.TypeInteger, AE.ResolvedType))
    else if SameText(AE.AttrRTTIBuiltin, 'GetMethodAttributeAt') and (A2 <> nil) then
      Exit(EmitCallVal('_GetMethodAttributeAt', '(%c: ptr, %n: ptr, %i: i32 signext) : ptr, cc "c"', 'ptr',
                       EmitExpr(A0) + ', ' + EmitExpr(A1) + ', ' +
                       CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInteger)));
  end;

  { Typecasts: string(pchar), PChar(str), Pointer(x), Int32(x), Float64(x), TClass(x), TRunMethod(M), ... }
  if (AE.ResolvedDecl = nil) and (not AE.IsIndirectCall) and (not AE.IsProcFieldCall) and
     (AE.Args.Count = 1) and (A0 <> nil) and
     (AE.IsTypeCast or ((AE.ResolvedType <> nil) and SameText(AE.Name, AE.ResolvedType.Name))) then
  begin
    if (AE.ResolvedType <> nil) and AE.ResolvedType.IsString() and
       (A0.ResolvedType <> nil) and ((A0.ResolvedType.Kind = tyPChar) or (A0.ResolvedType.Kind = tyPointer)) then
      Exit(EmitCallVal('_StringFromPChar', '(%p: ptr) : ptr, cc "c"', 'ptr', EmitExpr(A0)));
    if (AE.ResolvedType <> nil) and (AE.ResolvedType.Kind = tyInterface) then
    begin
      Tmp := AllocSlot(16, 8, 'ic');
      EmitExprInto(A0, Tmp, AE.ResolvedType);
      Exit(Tmp);
    end;
    if (AE.ResolvedType <> nil) and IsAggType(AE.ResolvedType) and
       (A0.ResolvedType <> nil) and IsAggType(A0.ResolvedType) and
       (PirTypeByteSize(A0.ResolvedType) = PirTypeByteSize(AE.ResolvedType)) then
      Exit(EmitExpr(A0));
    if (AE.ResolvedType <> nil) and (not IsAggType(AE.ResolvedType)) then
    begin
      if TryLiteralImm(A0, Tmp, Tmp2) then
      begin
        if (AE.ResolvedType.Kind <> tyBoolean) and (Tmp2 <> PirScalarType(AE.ResolvedType)) then
          Exit(CoerceScalar(Tmp, A0.ResolvedType, AE.ResolvedType));
        if (AE.ResolvedType.Kind <> tyBoolean) and (Tmp2 = PirScalarType(AE.ResolvedType)) then
          Exit(EmitCopy(Tmp2, Tmp));
      end;
      V0 := EmitExpr(A0);
      Exit(CoerceScalar(V0, A0.ResolvedType, AE.ResolvedType));
    end;
  end;

  AHandled := False;
end;

function TCodeGenPIR.EmitFuncCallExpr(AE: TFuncCallExpr; const ASretPtr: string): string;
var
  Handled: Boolean;
  SretBuf, CalleePtr, SelfPtr, FieldPtr: string;
  MD: TMethodDecl;
  PT: TProceduralTypeDesc;
begin
  if AE.LoweredCall <> nil then
  begin
    if ASretPtr <> '' then
    begin
      EmitExprInto(AE.LoweredCall, ASretPtr, AE.ResolvedType);
      Exit(ASretPtr);
    end;
    Exit(EmitExpr(AE.LoweredCall));
  end;

  if (((AE.ResolvedDecl = nil) and (not AE.IsIndirectCall) and (not AE.IsProcFieldCall)) or
      IsBuiltinCall(AE, 'ClassCreate')) then
  begin
    Result := EmitBuiltinFuncExpr(AE, Handled);
    if Handled then
    begin
      if (ASretPtr <> '') and IsAggType(AE.ResolvedType) and (Result <> ASretPtr) then
      begin
        EmitCopyMem(ASretPtr, Result, PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType));
        Result := ASretPtr;
      end;
      Exit;
    end;
  end;

  SretBuf := ASretPtr;
  if (SretBuf = '') and IsAggType(AE.ResolvedType) then
    SretBuf := AllocSlot(PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType), 'sr');

  if AE.IsIndirectCall then
  begin
    PT := TProceduralTypeDesc(AE.ResolvedProcType);
    CalleePtr := VarAddr(AE.Name, AE.IndirectCallIsGlobal, '');
    if not IsFatProcType(PT) then
      CalleePtr := LoadScalar(CalleePtr, PT);
    Exit(EmitProcVarCall(CalleePtr, PT, SretBuf, AE.Args));
  end;

  if AE.IsProcFieldCall and (AE.ProcFieldInfo <> nil) then
  begin
    PT := TProceduralTypeDesc(AE.ProcFieldInfo.TypeDesc);
    SelfPtr := LoadSelfPtr();
    if AE.ProcFieldInfo.Offset = 0 then FieldPtr := SelfPtr
    else
    begin
      FieldPtr := FW.FreshTmp('fp');
      EmitI(FieldPtr + ' = ptr_add.i64 ' + SelfPtr + ', ' + IntToStr(AE.ProcFieldInfo.Offset) + ' [inbounds]');
    end;
    if not IsFatProcType(PT) then
      FieldPtr := LoadScalar(FieldPtr, PT);
    Exit(EmitProcVarCall(FieldPtr, PT, SretBuf, AE.Args));
  end;

  MD := TMethodDecl(AE.ResolvedDecl);
  if MD = nil then
    raise EPIRCodeGenError.Create('Unsupported built-in or unresolved function call: ' + AE.Name);
  SelfPtr := '';
  if AE.IsImplicitSelfMethod and HasSelfPtr() then
    SelfPtr := LoadSelfPtr();
  Result := EmitDirectCall(MD, SelfPtr, '', SretBuf, AE.Args,
                           (MD.VTableSlot >= 0) and (SelfPtr <> ''),
                           MD.VTableSlot);
end;

function TCodeGenPIR.EmitMethodCallExpr(AE: TMethodCallExpr; const ASretPtr: string): string;
var
  BasePtr, TIPtr, VTPtr, Tmp, FnPtr, SretBuf, FieldPtr, ObjPtr, ItabPtr: string;
  MD: TMethodDecl;
  ITD: TInterfaceTypeDesc;
  PT: TProceduralTypeDesc;
  RecvTy: TTypeDesc;
  RecvSlot: TLocalSlot;
  RecvSym: TSymbol;
  MIdx: Int;
  RecvOwned: Boolean;
begin
  if AE.LoweredCall <> nil then
  begin
    if ASretPtr <> '' then
    begin
      EmitExprInto(AE.LoweredCall, ASretPtr, AE.ResolvedType);
      Exit(ASretPtr);
    end;
    Exit(EmitExpr(AE.LoweredCall));
  end;

  { Built-in InheritsFrom }
  if AE.IsBuiltinInheritsFrom and (AE.Args.Count = 1) then
  begin
    RecvTy := AE.ResolvedClassType;
    if AE.ObjExpr <> nil then
    begin
      if RecvTy = nil then RecvTy := AE.ObjExpr.ResolvedType;
      BasePtr := EmitExpr(AE.ObjExpr);
    end
    else
    begin
      if RecvTy = nil then
      begin
        RecvSlot := FindLocal(AE.ObjectName);
        if RecvSlot <> nil then RecvTy := RecvSlot.TypeDesc
        else if FSymTable <> nil then
        begin
          RecvSym := FSymTable.Lookup(AE.ObjectName);
          if RecvSym <> nil then RecvTy := RecvSym.TypeDesc;
        end;
      end;
      BasePtr := LoadScalar(VarAddr(AE.ObjectName, AE.IsGlobal, ''), FSymTable.TypePointer);
    end;
    TIPtr := EmitExpr(TASTExpr(AE.Args.Items[0]));
    if (RecvTy <> nil) and (RecvTy.Kind = tyClass) then
    begin
      Tmp := EmitCallVal('_IsInstance', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32',
                         BasePtr + ', ' + TIPtr);
      Result := FW.FreshTmp('ih');
      EmitI(Result + ' = cmp_ne.i32 ' + Tmp + ', 0');
      Exit;
    end;
    Exit(EmitCallVal('_InheritsFrom', '(%c: ptr, %p: ptr) : i8, cc "c", zeroext', 'i8', BasePtr + ', ' + TIPtr));
  end;

  { Built-in ToString }
  if AE.IsBuiltinToString then
  begin
    BasePtr := EmitReceiverPtr(AE.ObjectName, AE.ObjExpr, AE.IsGlobal, AE.IsVarParam, False, nil, AE.ResolvedClassType);
    RecvOwned := (AE.ObjExpr <> nil) and (AE.ObjExpr.ResolvedType <> nil) and
                 (AE.ObjExpr.ResolvedType.Kind = tyClass) and ArcExprOwnsRef(AE.ObjExpr);
    VTPtr := FW.FreshTmp('vt');
    EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('ts_p');
    EmitI(Tmp + ' = ptr_add.i64 ' + VTPtr + ', 16 [inbounds]');
    FnPtr := FW.FreshTmp('ts_fn');
    EmitI(FnPtr + ' = load.ptr ' + Tmp + ', align 8');
    FW.DeclareSig('__sig_p_r_ptr', '(ptr) : ptr, cc "c"');
    Result := FW.FreshTmp('ts');
    EmitI(Result + ' = call_indirect @__sig_p_r_ptr, ' + FnPtr + '(' + BasePtr + ')');
    if RecvOwned then
      EmitReleaseVal(BasePtr, AE.ObjExpr.ResolvedType);
    Exit;
  end;

  { Constructor call: TFoo.Create(args) or MetaClassVar.Create(args) }
  if AE.IsConstructorCall then
  begin
    if AE.IsMetaclassDispatch then
    begin
      if AE.ObjExpr <> nil then TIPtr := EmitExpr(AE.ObjExpr)
      else TIPtr := LoadScalar(VarAddr(AE.ObjectName, AE.IsGlobal, ''), FSymTable.TypePointer);
    end
    else
    begin
      TIPtr := FW.FreshTmp('ti');
      EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(AE.ResolvedClassType, AE.ObjectName)));
    end;
    BasePtr := EmitCallVal('_ClassCreate', '(%ti: ptr) : ptr, cc "c"', 'ptr', TIPtr);
    MD := TMethodDecl(AE.ResolvedMethod);
    if MD <> nil then
      EmitDirectCall(MD, BasePtr, '', '', AE.Args, AE.IsMetaclassDispatch and (MD.VTableSlot >= 0), MD.VTableSlot);
    { Call AfterConstruction (vtable slot 2 -> offset 24) }
    VTPtr := FW.FreshTmp('vt');
    EmitI(VTPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('ac_p');
    EmitI(Tmp + ' = ptr_add.i64 ' + VTPtr + ', 24 [inbounds]');
    FnPtr := FW.FreshTmp('ac_fn');
    EmitI(FnPtr + ' = load.ptr ' + Tmp + ', align 8');
    FW.DeclareSig('__sig_p_r_void', '(ptr) : void, cc "c"');
    EmitI('call_indirect @__sig_p_r_void, ' + FnPtr + '(' + BasePtr + ')');
    Exit(BasePtr);
  end;

  SretBuf := ASretPtr;
  if (SretBuf = '') and IsAggType(AE.ResolvedType) then
    SretBuf := AllocSlot(PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType), 'sr');

  { Static class/record method call (no Self) }
  if AE.IsStaticCall then
  begin
    MD := TMethodDecl(AE.ResolvedMethod);
    Exit(EmitDirectCall(MD, '', '', SretBuf, AE.Args, False, -1));
  end;

  BasePtr := EmitReceiverPtr(AE.ObjectName, AE.ObjExpr, AE.IsGlobal, AE.IsVarParam, False, nil, AE.ResolvedClassType);
  RecvOwned := False;
  if (AE.ObjExpr <> nil) and (AE.ObjExpr.ResolvedType <> nil) then
  begin
    if AE.ObjExpr.ResolvedType.Kind = tyClass then
      RecvOwned := ArcExprOwnsRef(AE.ObjExpr)
    else if IsAggType(AE.ObjExpr.ResolvedType) and
            AggExprOwnsRef(AE.ObjExpr, AE.ObjExpr.ResolvedType) and
            (ArcScopeExitReleaseKind(AE.ObjExpr.ResolvedType) <> arkNone) then
      RecvOwned := True;
  end;

  { Procedural field call: Obj.Handler(args) }
  if AE.IsProcFieldCall and (AE.ProcFieldInfo <> nil) then
  begin
    PT := TProceduralTypeDesc(AE.ResolvedProcType);
    if AE.ProcFieldInfo.Offset = 0 then FieldPtr := BasePtr
    else
    begin
      FieldPtr := FW.FreshTmp('fp');
      EmitI(FieldPtr + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AE.ProcFieldInfo.Offset) + ' [inbounds]');
    end;
    if not IsFatProcType(PT) then
      FieldPtr := LoadScalar(FieldPtr, PT);
    Result := EmitProcVarCall(FieldPtr, PT, SretBuf, AE.Args);
    if RecvOwned then
    begin
      if AE.ObjExpr.ResolvedType.Kind = tyClass then EmitReleaseVal(BasePtr, AE.ObjExpr.ResolvedType)
      else EmitReleaseAt(BasePtr, AE.ObjExpr.ResolvedType, False);
    end;
    Exit;
  end;

  { Interface method call }
  if (AE.ResolvedClassType <> nil) and (AE.ResolvedClassType.Kind = tyInterface) then
  begin
    ITD := TInterfaceTypeDesc(AE.ResolvedClassType);
    MIdx := ITD.MethodIndex(AE.Name);
    ObjPtr := FW.FreshTmp('io');
    EmitI(ObjPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('itp');
    EmitI(Tmp + ' = ptr_add.i64 ' + BasePtr + ', 8 [inbounds]');
    ItabPtr := FW.FreshTmp('it');
    EmitI(ItabPtr + ' = load.ptr ' + Tmp + ', align 8');
    Result := EmitDirectCall(nil, ObjPtr, '', SretBuf, AE.Args, False, -1, ItabPtr, MIdx, ITD, MIdx);
    if RecvOwned then
      EmitReleaseAt(BasePtr, AE.ObjExpr.ResolvedType, False);
    Exit;
  end;

  { Regular or virtual class/record method call }
  MD := TMethodDecl(AE.ResolvedMethod);
  if MD = nil then
    raise EPIRCodeGenError.Create('Unresolved method call expression: ' + AE.Name);
  Result := EmitDirectCall(MD, BasePtr, '', SretBuf, AE.Args,
                           MD.VTableSlot >= 0, MD.VTableSlot);
  if RecvOwned then
  begin
    if AE.ObjExpr.ResolvedType.Kind = tyClass then EmitReleaseVal(BasePtr, AE.ObjExpr.ResolvedType)
    else EmitReleaseAt(BasePtr, AE.ObjExpr.ResolvedType, False);
  end;
end;

function TCodeGenPIR.EmitIndirectCallExpr(AE: TIndirectFuncCallExpr; const ASretPtr: string): string;
var
  CalleePtr, SretBuf: string;
  PT: TProceduralTypeDesc;
begin
  PT := TProceduralTypeDesc(AE.ResolvedProcType);
  SretBuf := ASretPtr;
  if (SretBuf = '') and IsAggType(AE.ResolvedType) then
    SretBuf := AllocSlot(PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType), 'sr');
  CalleePtr := EmitExpr(AE.CalleeExpr);
  Result := EmitProcVarCall(CalleePtr, PT, SretBuf, AE.Args);
end;

function TCodeGenPIR.EmitInheritedCallExpr(AE: TInheritedCallExpr; const ASretPtr: string): string;
var
  SelfPtr, SretBuf: string;
  MD: TMethodDecl;
begin
  MD := TMethodDecl(AE.ResolvedMethod);
  SretBuf := ASretPtr;
  if (SretBuf = '') and IsAggType(AE.ResolvedType) then
    SretBuf := AllocSlot(PirTypeByteSize(AE.ResolvedType), PirTypeAlign(AE.ResolvedType), 'sr');
  SelfPtr := LoadSelfPtr();
  Result := EmitDirectCall(MD, SelfPtr, '', SretBuf, AE.Args, False, -1);
end;

function TCodeGenPIR.EmitAnonMethodExpr(AE: TAnonMethodExpr; const ADstPtr: string): string;
var
  Lifted: TMethodDecl;
  Dst, CodePtr, EnvPtr, Slot8, EnvSlotReg: string;
  Slot: TLocalSlot;
begin
  Dst := ADstPtr;
  if Dst = '' then Dst := AllocSlot(16, 8, 'cl');
  Lifted := TMethodDecl(AE.LiftedDecl);
  CodePtr := FW.FreshTmp('cf');
  EmitI(CodePtr + ' = addr ' + PirSym(MethodEmitSym(Lifted)));

  EnvPtr := 'null';
  if (Lifted <> nil) and (Lifted.EnvCaptured <> nil) and (Lifted.EnvCaptured.Count > 0) then
  begin
    EnvSlotReg := FCurEnvSlot;
    if Lifted.EnvSlotName <> '' then
    begin
      Slot := FindLocal(Lifted.EnvSlotName);
      if Slot <> nil then EnvSlotReg := Slot.SlotReg;
    end;
    if EnvSlotReg <> '' then
    begin
      EnvPtr := FW.FreshTmp('ce');
      EmitI(EnvPtr + ' = load.ptr ' + EnvSlotReg + ', align 8');
      EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', EnvPtr);
    end;
  end;

  EmitI('store.ptr ' + CodePtr + ', ' + Dst + ', align 8');
  Slot8 := FW.FreshTmp('c8');
  EmitI(Slot8 + ' = ptr_add.i64 ' + Dst + ', 8 [inbounds]');
  EmitI('store.ptr ' + EnvPtr + ', ' + Slot8 + ', align 8');
  Result := Dst;
end;

function TCodeGenPIR.EmitArrayLiteralExpr(AE: TArrayLiteralExpr; const ADstPtr: string): string;
var
  ResT, ElemTy: TTypeDesc;
  I, ElemSz, Cnt, OrdVal: Int;
  Dst, ArrPtr, EP, HookNm, HookArg, Mask, Bit, Tmp, OpTy: string;
  El: TASTExpr;
begin
  ResT := AE.ResolvedType;
  Cnt := AE.Elements.Count;

  { Small set literal: [a, b, c] }
  if (ResT <> nil) and (ResT.Kind = tySet) and (not TSetTypeDesc(ResT).IsJumbo()) then
  begin
    OpTy := PirScalarType(ResT);
    Mask := FW.FreshTmp('sm');
    EmitI(Mask + ' = const.' + OpTy + ' 0');
    for I := 0 to Cnt - 1 do
    begin
      El := TASTExpr(AE.Elements.Items[I]);
      Tmp := CoerceIntWidth(EmitExpr(El), PirScalarType(El.ResolvedType), OpTy, True);
      Bit := FW.FreshTmp('sb');
      EmitI(Bit + ' = shl.' + OpTy + ' 1, ' + Tmp);
      ArrPtr := FW.FreshTmp('so');
      EmitI(ArrPtr + ' = or.' + OpTy + ' ' + Mask + ', ' + Bit);
      Mask := ArrPtr;
    end;
    Exit(Mask);
  end;

  { Jumbo set literal }
  if IsJumboSetType(ResT) then
  begin
    ElemSz := TSetTypeDesc(ResT).RawByteSize();
    Dst := ADstPtr;
    if Dst = '' then Dst := AllocSlot(ElemSz, 1, 'js');
    EmitZeroMem(Dst, ElemSz, 1);
    for I := 0 to Cnt - 1 do
    begin
      El := TASTExpr(AE.Elements.Items[I]);
      Tmp := CoerceIntWidth(EmitExpr(El), PirScalarType(El.ResolvedType), 'i32', IsUnsignedIntType(El.ResolvedType));
      EmitCallVoid('_SetInclude', '(%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"',
                   Dst + ', ' + Tmp + ', ' + IntToStr(ElemSz));
    end;
    Exit(Dst);
  end;

  { Dynamic array literal: [1, 2, 3] }
  if (ResT <> nil) and (ResT.Kind = tyDynArray) then
  begin
    if Cnt = 0 then Exit('null');
    ElemTy := TDynArrayTypeDesc(ResT).ElementType;
    ElemSz := PirTypeByteSize(ElemTy);
    HookArg := EmitDynElemHookArg(ElemTy);
    ArrPtr := EmitCallVal('_DynArraySetLengthM',
                          '(%p: ptr, %n: i64, %es: i32 signext, %hk: ptr) : ptr, cc "c"', 'ptr',
                          'null, ' + IntToStr(Cnt) + ', ' + IntToStr(ElemSz) + ', ' + HookArg);
    for I := 0 to Cnt - 1 do
    begin
      El := TASTExpr(AE.Elements.Items[I]);
      if I = 0 then EP := ArrPtr
      else
      begin
        EP := FW.FreshTmp('ep');
        EmitI(EP + ' = ptr_add.i64 ' + ArrPtr + ', ' + IntToStr(I * ElemSz) + ' [inbounds]');
      end;
      if IsAggType(ElemTy) then
      begin
        EmitExprInto(El, EP, ElemTy);
        if not AggExprOwnsRef(El, ElemTy) then
          EmitRetainAt(EP, ElemTy);
      end
      else
      begin
        Tmp := CoerceScalar(EmitExpr(El), El.ResolvedType, ElemTy);
        if ArcScopeExitReleaseKind(ElemTy) <> arkNone then
          EmitStoreManagedScalar(EP, Tmp, ElemTy, ArcExprOwnsRef(El), False, False)
        else
          StoreScalar(Tmp, EP, ElemTy);
      end;
    end;
    Exit(ArrPtr);
  end;

  { Static array literal }
  if (ResT <> nil) and (ResT.Kind = tyStaticArray) then
  begin
    ElemTy := TStaticArrayTypeDesc(ResT).ElementType;
    ElemSz := PirTypeByteSize(ElemTy);
    Dst := ADstPtr;
    if Dst = '' then Dst := AllocSlot(PirTypeByteSize(ResT), PirTypeAlign(ResT), 'sa');
    EmitZeroMem(Dst, PirTypeByteSize(ResT), PirTypeAlign(ResT));
    for I := 0 to Cnt - 1 do
    begin
      El := TASTExpr(AE.Elements.Items[I]);
      if I = 0 then EP := Dst
      else
      begin
        EP := FW.FreshTmp('ep');
        EmitI(EP + ' = ptr_add.i64 ' + Dst + ', ' + IntToStr(I * ElemSz) + ' [inbounds]');
      end;
      if IsAggType(ElemTy) then
      begin
        EmitExprInto(El, EP, ElemTy);
        if not AggExprOwnsRef(El, ElemTy) then
          EmitRetainAt(EP, ElemTy);
      end
      else
      begin
        Tmp := CoerceScalar(EmitExpr(El), El.ResolvedType, ElemTy);
        if ArcScopeExitReleaseKind(ElemTy) <> arkNone then
          EmitStoreManagedScalar(EP, Tmp, ElemTy, ArcExprOwnsRef(El), False, False)
        else
          StoreScalar(Tmp, EP, ElemTy);
      end;
    end;
    Exit(Dst);
  end;

  OrdVal := 0;
  Result := FW.FreshTmp('al');
  EmitI(Result + ' = const.i64 ' + IntToStr(OrdVal));
end;

function TCodeGenPIR.EmitExpr(AExpr: TASTExpr): string;
var
  IL: TIntLiteral;
  FL: TFloatLiteral;
  SL: TStringLiteral;
  NE: TNotExpr;
  NG: TNegExpr;
  AO: TAddrOfExpr;
  DR: TDerefExpr;
  ISE: TIsExpr;
  ASE: TAsExpr;
  SUP: TSupportsExpr;
  V, Tmp, TIPtr, Res, FltStr, ObjPtr, DstAddr, LOk, LFail, LDone, Cond, Slot8: string;
  Ty: TTypeDesc;
  MDecl: TMethodDecl;
  PT: TProceduralTypeDesc;
  FA: TFieldAccessExpr;
  Sub: TStringSubscriptExpr;
  StrSlot, OldS, UniqS, IdxVal, Idx64, BasePtr: string;
  StrAl, BaseAl: Int;
begin
  if AExpr = nil then Exit('0');

  if AExpr is TIntLiteral then
  begin
    IL := TIntLiteral(AExpr);
    Result := FW.FreshTmp('i');
    EmitI(Result + ' = const.' + PirScalarType(IL.ResolvedType) + ' ' + IntToStr(IL.Value));
    Exit;
  end;

  if AExpr is TFloatLiteral then
  begin
    FL := TFloatLiteral(AExpr);
    FltStr := FormatPirFloatLit(FL.Value);
    Result := FW.FreshTmp('f');
    EmitI(Result + ' = const.' + PirScalarType(FL.ResolvedType) + ' ' + FltStr);
    Exit;
  end;

  if AExpr is TStringLiteral then
  begin
    SL := TStringLiteral(AExpr);
    if SL.IsCharCoerce then
    begin
      Result := FW.FreshTmp('ch');
      EmitI(Result + ' = const.' + PirScalarType(SL.ResolvedType) + ' ' + IntToStr(SL.CharOrdValue));
      Exit;
    end;
    Exit(EmitStringLitPtr(SL.Value));
  end;

  if AExpr is TNilLiteral then
  begin
    if IsAggType(AExpr.ResolvedType) then
    begin
      Result := AllocSlot(PirTypeByteSize(AExpr.ResolvedType), PirTypeAlign(AExpr.ResolvedType), 'nl');
      EmitZeroMem(Result, PirTypeByteSize(AExpr.ResolvedType), PirTypeAlign(AExpr.ResolvedType));
      Exit;
    end;
    Exit('null');
  end;

  if AExpr is TIdentExpr then Exit(EmitIdentExpr(TIdentExpr(AExpr)));
  if AExpr is TFieldAccessExpr then Exit(EmitFieldAccessExpr(TFieldAccessExpr(AExpr)));
  if AExpr is TStringSubscriptExpr then Exit(EmitStringSubscriptExpr(TStringSubscriptExpr(AExpr)));
  if AExpr is TBinaryExpr then Exit(EmitBinaryExpr(TBinaryExpr(AExpr)));
  if AExpr is TFuncCallExpr then Exit(EmitFuncCallExpr(TFuncCallExpr(AExpr), ''));
  if AExpr is TMethodCallExpr then Exit(EmitMethodCallExpr(TMethodCallExpr(AExpr), ''));
  if AExpr is TIndirectFuncCallExpr then Exit(EmitIndirectCallExpr(TIndirectFuncCallExpr(AExpr), ''));
  if AExpr is TInheritedCallExpr then Exit(EmitInheritedCallExpr(TInheritedCallExpr(AExpr), ''));
  if AExpr is TAnonMethodExpr then Exit(EmitAnonMethodExpr(TAnonMethodExpr(AExpr), ''));
  if AExpr is TArrayLiteralExpr then Exit(EmitArrayLiteralExpr(TArrayLiteralExpr(AExpr), ''));

  if AExpr is TNotExpr then
  begin
    NE := TNotExpr(AExpr);
    V := EmitExpr(NE.Expr);
    Result := FW.FreshTmp('nt');
    if (NE.ResolvedType <> nil) and (NE.ResolvedType.Kind = tyBoolean) then
    begin
      V := CoerceToI8Bool(V, NE.Expr.ResolvedType);
      EmitI(Result + ' = xor.i8 ' + V + ', 1');
    end
    else
    begin
      V := CoerceScalar(V, NE.Expr.ResolvedType, NE.ResolvedType);
      EmitI(Result + ' = not.' + PirScalarType(NE.ResolvedType) + ' ' + V);
    end;
    Exit;
  end;

  if AExpr is TNegExpr then
  begin
    NG := TNegExpr(AExpr);
    if NG.LoweredCall <> nil then Exit(EmitExpr(NG.LoweredCall));
    V := EmitExpr(NG.Expr);
    V := CoerceScalar(V, NG.Expr.ResolvedType, NG.ResolvedType);
    Result := FW.FreshTmp('ng');
    if IsFloatScalarType(NG.ResolvedType) then
      EmitI(Result + ' = fneg.' + PirScalarType(NG.ResolvedType) + ' ' + V)
    else
      EmitI(Result + ' = neg.' + PirScalarType(NG.ResolvedType) + ' ' + V);
    Exit;
  end;

  if AExpr is TDerefExpr then
  begin
    DR := TDerefExpr(AExpr);
    V := EmitExpr(DR.Expr);
    if IsAggType(DR.ResolvedType) then Exit(V);
    Exit(LoadScalar(V, DR.ResolvedType));
  end;

  if AExpr is TAddrOfExpr then
  begin
    AO := TAddrOfExpr(AExpr);
    { Address of a standalone routine (@MyFunc) }
    if AO.ResolvedFreeRoutine <> nil then
    begin
      MDecl := TMethodDecl(AO.ResolvedFreeRoutine);
      Result := FW.FreshTmp('fn');
      EmitI(Result + ' = addr ' + PirSym(MethodEmitSym(MDecl)));
      if IsFatProcType(AO.ResolvedType) then
      begin
        Tmp := AllocSlot(16, 8, 'fp');
        EmitI('store.ptr ' + Result + ', ' + Tmp + ', align 8');
        Slot8 := FW.FreshTmp('f8');
        EmitI(Slot8 + ' = ptr_add.i64 ' + Tmp + ', 8 [inbounds]');
        EmitI('store.ptr null, ' + Slot8 + ', align 8');
        Exit(Tmp);
      end;
      Exit;
    end;
    { Address of a method (@Obj.Meth) -> 16-byte method pointer (Code, Self) }
    if (AO.Expr is TFieldAccessExpr) and (TFieldAccessExpr(AO.Expr).ResolvedMethod <> nil) and
       IsFatProcType(AO.ResolvedType) then
    begin
      PT := TProceduralTypeDesc(AO.ResolvedType);
      MDecl := TMethodDecl(TFieldAccessExpr(AO.Expr).ResolvedMethod);
      Tmp := AllocSlot(16, 8, 'mp');
      Res := FW.FreshTmp('mc');
      EmitI(Res + ' = addr ' + PirSym(MethodEmitSym(MDecl)));
      ObjPtr := EmitReceiverPtr(TFieldAccessExpr(AO.Expr).RecordName, TFieldAccessExpr(AO.Expr).Base,
                                TFieldAccessExpr(AO.Expr).IsGlobal, TFieldAccessExpr(AO.Expr).IsVarParam,
                                TFieldAccessExpr(AO.Expr).IsImplicitSelf, TFieldAccessExpr(AO.Expr).ImplicitBaseInfo,
                                TFieldAccessExpr(AO.Expr).ResolvedClassType);
      if TFieldAccessExpr(AO.Expr).IsClassAccess and (TFieldAccessExpr(AO.Expr).Base = nil) and
         (TFieldAccessExpr(AO.Expr).ResolvedClassType = nil) then
      begin
        Slot8 := FW.FreshTmp('mo');
        EmitI(Slot8 + ' = load.ptr ' + ObjPtr + ', align 8');
        ObjPtr := Slot8;
      end;
      EmitI('store.ptr ' + Res + ', ' + Tmp + ', align 8');
      Slot8 := FW.FreshTmp('m8');
      EmitI(Slot8 + ' = ptr_add.i64 ' + Tmp + ', 8 [inbounds]');
      EmitI('store.ptr ' + ObjPtr + ', ' + Slot8 + ', align 8');
      Exit(Tmp);
    end;
    { @S[I]: copy-on-write via _StringUnique unless BorrowedStr (const param) }
    if (AO.Expr is TStringSubscriptExpr) and
       (TStringSubscriptExpr(AO.Expr).StrExpr <> nil) and
       (TStringSubscriptExpr(AO.Expr).StrExpr.ResolvedType <> nil) and
       TStringSubscriptExpr(AO.Expr).StrExpr.ResolvedType.IsString() then
    begin
      Sub := TStringSubscriptExpr(AO.Expr);
      IdxVal := EmitExpr(Sub.IndexExpr);
      Idx64 := CoerceIntWidth(IdxVal, PirScalarType(Sub.IndexExpr.ResolvedType), 'i64',
                              IsUnsignedIntType(Sub.IndexExpr.ResolvedType));
      if (not AO.BorrowedStr) and
         (not ((Sub.StrExpr is TIdentExpr) and TIdentExpr(Sub.StrExpr).IsConstant)) then
      begin
        StrSlot := EmitLValueAddrAlign(Sub.StrExpr, Ty, StrAl);
        StrAl := GcdAlign(StrAl, 0, 8);
        OldS := FW.FreshTmp('so');
        EmitI(OldS + ' = load.ptr ' + StrSlot + ', align ' + IntToStr(StrAl));
        UniqS := EmitCallVal('_StringUnique', '(%s: ptr) : ptr, cc "c"', 'ptr', OldS);
        EmitI('store.ptr ' + UniqS + ', ' + StrSlot + ', align ' + IntToStr(StrAl));
      end
      else
        UniqS := EmitExpr(Sub.StrExpr);
      Result := FW.FreshTmp('cp');
      EmitI(Result + ' = ptr_add.i64 ' + UniqS + ', ' + Idx64 + ' [inbounds]');
      Exit;
    end;
    { @Rec.S[I] / @Obj.S[I]: copy-on-write on string field unless BorrowedStr }
    if (AO.Expr is TFieldAccessExpr) and
       TFieldAccessExpr(AO.Expr).IsCharAccess and
       (TFieldAccessExpr(AO.Expr).PropIndexExpr <> nil) and
       (TFieldAccessExpr(AO.Expr).FieldInfo <> nil) then
    begin
      FA := TFieldAccessExpr(AO.Expr);
      if AO.BorrowedStr then
      begin
        Result := EmitLValueAddr(AO.Expr, Ty);
        Exit;
      end;
      BaseAl := 8;
      if FA.Base <> nil then
      begin
        if (FA.Base.ResolvedType <> nil) and (FA.Base.ResolvedType.Kind = tyClass) then
          BasePtr := EmitExpr(FA.Base)
        else
          BasePtr := EmitLValueAddrAlign(FA.Base, Ty, BaseAl);
      end
      else if FA.IsImplicitSelf and (FA.ImplicitBaseInfo <> nil) then
      begin
        BasePtr := LoadSelfPtr();
        BaseAl := GcdAlign(CurSelfAlign(), FA.ImplicitBaseInfo.Offset, PirTypeAlign(FA.ImplicitBaseInfo.TypeDesc));
        if FA.ImplicitBaseInfo.Offset <> 0 then
        begin
          Tmp := FW.FreshTmp('bf');
          EmitI(Tmp + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(FA.ImplicitBaseInfo.Offset) + ' [inbounds]');
          BasePtr := Tmp;
        end;
        if FA.IsClassAccess then
        begin
          Tmp := FW.FreshTmp('co');
          EmitI(Tmp + ' = load.ptr ' + BasePtr + ', align ' + IntToStr(GcdAlign(BaseAl, 0, 8)));
          BasePtr := Tmp;
          BaseAl := 8;
        end;
      end
      else
      begin
        BasePtr := VarAddr(FA.RecordName, FA.IsGlobal, '');
        if FA.IsClassAccess then
        begin
          Tmp := FW.FreshTmp('co');
          EmitI(Tmp + ' = load.ptr ' + BasePtr + ', align 8');
          BasePtr := Tmp;
        end;
      end;
      StrAl := GcdAlign(BaseAl, FA.FieldInfo.Offset, 8);
      if FA.FieldInfo.Offset <> 0 then
      begin
        StrSlot := FW.FreshTmp('fp');
        EmitI(StrSlot + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(FA.FieldInfo.Offset) + ' [inbounds]');
      end
      else
        StrSlot := BasePtr;
      OldS := FW.FreshTmp('so');
      EmitI(OldS + ' = load.ptr ' + StrSlot + ', align ' + IntToStr(StrAl));
      UniqS := EmitCallVal('_StringUnique', '(%s: ptr) : ptr, cc "c"', 'ptr', OldS);
      EmitI('store.ptr ' + UniqS + ', ' + StrSlot + ', align ' + IntToStr(StrAl));
      IdxVal := EmitExpr(FA.PropIndexExpr);
      Idx64 := CoerceIntWidth(IdxVal, PirScalarType(FA.PropIndexExpr.ResolvedType), 'i64',
                              IsUnsignedIntType(FA.PropIndexExpr.ResolvedType));
      Result := FW.FreshTmp('cp');
      EmitI(Result + ' = ptr_add.i64 ' + UniqS + ', ' + Idx64 + ' [inbounds]');
      Exit;
    end;
    Result := EmitLValueAddr(AO.Expr, Ty);
    Exit;
  end;

  if AExpr is TIsExpr then
  begin
    ISE := TIsExpr(AExpr);
    if (ISE.Obj.ResolvedType <> nil) and (ISE.Obj.ResolvedType.Kind = tyInterface) then
    begin
      Tmp := EmitExpr(ISE.Obj);
      ObjPtr := FW.FreshTmp('io');
      EmitI(ObjPtr + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      ObjPtr := EmitExpr(ISE.Obj);
    TIPtr := FW.FreshTmp('ti');
    if (ISE.ResolvedTargetType <> nil) and (ISE.ResolvedTargetType.Kind = tyInterface) then
    begin
      EmitInterfaceMetadata(TInterfaceTypeDesc(ISE.ResolvedTargetType), True);
      EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(ISE.ResolvedTargetType, ISE.TypeName)));
      Res := EmitCallVal('_ImplementsInterface', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32', ObjPtr + ', ' + TIPtr);
    end
    else
    begin
      EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(ISE.ResolvedTargetType, ISE.TypeName)));
      Res := EmitCallVal('_IsInstance', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32', ObjPtr + ', ' + TIPtr);
    end;
    Result := FW.FreshTmp('isb');
    EmitI(Result + ' = cmp_ne.i32 ' + Res + ', 0');
    Exit;
  end;

  if AExpr is TAsExpr then
  begin
    ASE := TAsExpr(AExpr);
    if (ASE.Obj.ResolvedType <> nil) and (ASE.Obj.ResolvedType.Kind = tyInterface) then
    begin
      Tmp := EmitExpr(ASE.Obj);
      ObjPtr := FW.FreshTmp('io');
      EmitI(ObjPtr + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      ObjPtr := EmitExpr(ASE.Obj);
    if (ASE.ResolvedType <> nil) and (ASE.ResolvedType.Kind = tyInterface) then
    begin
      EmitInterfaceMetadata(TInterfaceTypeDesc(ASE.ResolvedType), True);
      TIPtr := FW.FreshTmp('ti');
      EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(ASE.ResolvedType, ASE.TypeName)));
      Res := EmitCallVal('_ImplementsInterface', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32', ObjPtr + ', ' + TIPtr);
      Cond := FW.FreshTmp('ok');
      EmitI(Cond + ' = cmp_ne.i32 ' + Res + ', 0');
      LOk := FW.FreshLabel('as_ok');
      LFail := FW.FreshLabel('as_fail');
      EmitI('br ' + Cond + ', ' + LOk + ', ' + LFail);
      FBlockTerminated := True;
      EmitL(LFail);
      EmitCallVoid('_Raise_InvalidCast', '() : void, cc "c", noreturn', '');
      EmitI('unreachable');
      FBlockTerminated := True;
      EmitL(LOk);
      DstAddr := AllocSlot(16, 8, 'as');
      EmitClassToIntf(ObjPtr, TInterfaceTypeDesc(ASE.ResolvedType), DstAddr,
                      not ((ASE.Obj.ResolvedType <> nil) and (ASE.Obj.ResolvedType.Kind = tyClass) and
                           ArcExprOwnsRef(ASE.Obj)));
      Exit(DstAddr);
    end
    else
    begin
      TIPtr := FW.FreshTmp('ti');
      EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(ASE.ResolvedType, ASE.TypeName)));
      { nil is always allowed by `as` in Object Pascal }
      LOk := FW.FreshLabel('as_ok');
      LFail := FW.FreshLabel('as_chk');
      LDone := FW.FreshLabel('as_fail');
      Cond := FW.FreshTmp('nn');
      EmitI(Cond + ' = cmp_eq.ptr ' + ObjPtr + ', null');
      EmitI('br ' + Cond + ', ' + LOk + ', ' + LFail);
      FBlockTerminated := True;
      EmitL(LFail);
      Res := EmitCallVal('_IsInstance', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32', ObjPtr + ', ' + TIPtr);
      Cond := FW.FreshTmp('ok');
      EmitI(Cond + ' = cmp_ne.i32 ' + Res + ', 0');
      EmitI('br ' + Cond + ', ' + LOk + ', ' + LDone);
      FBlockTerminated := True;
      EmitL(LDone);
      EmitCallVoid('_Raise_InvalidCast', '() : void, cc "c", noreturn', '');
      EmitI('unreachable');
      FBlockTerminated := True;
      EmitL(LOk);
      Exit(ObjPtr);
    end;
  end;

  if AExpr is TSupportsExpr then
  begin
    SUP := TSupportsExpr(AExpr);
    if (SUP.Obj.ResolvedType <> nil) and (SUP.Obj.ResolvedType.Kind = tyInterface) then
    begin
      Tmp := EmitExpr(SUP.Obj);
      ObjPtr := FW.FreshTmp('io');
      EmitI(ObjPtr + ' = load.ptr ' + Tmp + ', align 8');
    end
    else
      ObjPtr := EmitExpr(SUP.Obj);
    if (SUP.ResolvedIntfType <> nil) and (SUP.ResolvedIntfType.Kind = tyInterface) then
      EmitInterfaceMetadata(TInterfaceTypeDesc(SUP.ResolvedIntfType), True);
    TIPtr := FW.FreshTmp('ti');
    EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(SUP.ResolvedIntfType, SUP.IntfTypeName)));
    Res := EmitCallVal('_ImplementsInterface', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32', ObjPtr + ', ' + TIPtr);
    Cond := FW.FreshTmp('sup');
    EmitI(Cond + ' = cmp_ne.i32 ' + Res + ', 0');
    if SUP.OutVarName <> '' then
    begin
      DstAddr := VarAddr(SUP.OutVarName, SUP.OutVarIsGlobal, '');
      LOk := FW.FreshLabel('sup_ok');
      LFail := FW.FreshLabel('sup_no');
      LDone := FW.FreshLabel('sup_dn');
      EmitI('br ' + Cond + ', ' + LOk + ', ' + LFail);
      FBlockTerminated := True;
      EmitL(LOk);
      EmitReleaseAt(DstAddr, SUP.ResolvedIntfType, True);
      EmitClassToIntf(ObjPtr, TInterfaceTypeDesc(SUP.ResolvedIntfType), DstAddr, True);
      EmitI('jmp ' + LDone);
      FBlockTerminated := True;
      EmitL(LFail);
      EmitReleaseAt(DstAddr, SUP.ResolvedIntfType, True);
      EmitI('jmp ' + LDone);
      FBlockTerminated := True;
      EmitL(LDone);
    end;
    Exit(Cond);
  end;

  raise EPIRCodeGenError.Create('Unsupported expression node: ' + AExpr.ClassName);
end;

{ ------------------------------------------------------------------ }
{ Statement emission                                                  }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.EmitCompoundStmt(AStmt: TCompoundStmt);
var
  I: Int;
begin
  if AStmt = nil then Exit;
  for I := 0 to AStmt.Stmts.Count - 1 do
    EmitStmt(TASTStmt(AStmt.Stmts.Items[I]));
end;

procedure TCodeGenPIR.EmitAssignment(AStmt: TAssignment);
var
  DstAddr, Val, TmpBuf: string;
  LhsTy: TTypeDesc;
  DstAl: Int;
begin
  if AStmt.SetterCall <> nil then
  begin
    EmitStmt(AStmt.SetterCall);
    Exit;
  end;
  LhsTy := AStmt.ResolvedLhsType;
  DstAl := PirTypeAlign(LhsTy);
  if AStmt.ImplicitSelfField <> nil then
  begin
    DstAddr := LoadSelfPtr();
    DstAl := GcdAlign(CurSelfAlign(), TFieldInfo(AStmt.ImplicitSelfField).Offset, PirTypeAlign(LhsTy));
    if TFieldInfo(AStmt.ImplicitSelfField).Offset <> 0 then
    begin
      TmpBuf := FW.FreshTmp('fp');
      EmitI(TmpBuf + ' = ptr_add.i64 ' + DstAddr + ', ' +
            IntToStr(TFieldInfo(AStmt.ImplicitSelfField).Offset) + ' [inbounds]');
      DstAddr := TmpBuf;
    end;
  end
  else
    DstAddr := VarAddr(AStmt.Name, AStmt.IsGlobal, AStmt.ResolvedOwnerUnit);

  if IsAggType(LhsTy) then
  begin
    EmitAssignAgg(DstAddr, LhsTy, AStmt.Expr, DstAl, AStmt.IsUnretainedLhs);
    Exit;
  end;

  Val := EmitExpr(AStmt.Expr);
  Val := CoerceScalar(Val, AStmt.Expr.ResolvedType, LhsTy);
  if (LhsTy <> nil) and (ArcScopeExitReleaseKind(LhsTy) <> arkNone) then
    EmitStoreManagedScalar(DstAddr, Val, LhsTy, ArcExprOwnsRef(AStmt.Expr), AStmt.IsWeakLhs, AStmt.IsUnretainedLhs, DstAl)
  else
    StoreScalarAlign(Val, DstAddr, LhsTy, DstAl);
end;

procedure TCodeGenPIR.EmitSubscriptStoreAt(const ABasePtr: string; AContainerTy: TTypeDesc;
                                           AIdxExpr, AValExpr: TASTExpr);
var
  BasePtr, IdxVal, Idx64, AdjIdx, Off, ElemPtr, TmpBuf, Val, LenVal, OobCond, LOob, LOk: string;
  ElemTy: TTypeDesc;
  SAT: TStaticArrayTypeDesc;
  ElemSz: Int;
begin
  BasePtr := ABasePtr;
  IdxVal := EmitExpr(AIdxExpr);
  Idx64 := CoerceIntWidth(IdxVal, PirScalarType(AIdxExpr.ResolvedType), 'i64',
                          IsUnsignedIntType(AIdxExpr.ResolvedType));

  if (AContainerTy <> nil) and (AContainerTy.Kind = tyStaticArray) then
  begin
    SAT := TStaticArrayTypeDesc(AContainerTy);
    ElemTy := SAT.ElementType;
    ElemSz := PirTypeByteSize(ElemTy);
    if SAT.LowBound <> 0 then
    begin
      AdjIdx := FW.FreshTmp('ai');
      EmitI(AdjIdx + ' = sub.i64 ' + Idx64 + ', ' + IntToStr(SAT.LowBound));
    end
    else
      AdjIdx := Idx64;
  end
  else if (AContainerTy <> nil) and (AContainerTy.Kind = tyDynArray) then
  begin
    TmpBuf := FW.FreshTmp('da');
    EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align 8');
    BasePtr := TmpBuf;
    LenVal := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', BasePtr);
    OobCond := FW.FreshTmp('oob');
    EmitI(OobCond + ' = cmp_ge_u.i64 ' + Idx64 + ', ' + LenVal);
    LOob := FW.FreshLabel('da_oob');
    LOk  := FW.FreshLabel('da_ok');
    EmitI('br ' + OobCond + ', ' + LOob + ', ' + LOk);
    FBlockTerminated := True;
    EmitL(LOob);
    EmitCallVoid('_Raise_RangeError', '() : void, cc "c", noreturn', '');
    EmitI('unreachable');
    FBlockTerminated := True;
    EmitL(LOk);
    ElemTy := TDynArrayTypeDesc(AContainerTy).ElementType;
    ElemSz := PirTypeByteSize(ElemTy);
    AdjIdx := Idx64;
  end
  else if (AContainerTy <> nil) and (AContainerTy.Kind = tyOpenArray) then
  begin
    TmpBuf := FW.FreshTmp('oa');
    EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align 8');
    BasePtr := TmpBuf;
    ElemTy := TOpenArrayTypeDesc(AContainerTy).ElementType;
    ElemSz := PirTypeByteSize(ElemTy);
    AdjIdx := Idx64;
  end
  else if (AContainerTy <> nil) and AContainerTy.IsString() then
  begin
    { String byte write: ensure unique copy-on-write buffer first }
    TmpBuf := FW.FreshTmp('so');
    EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align 8');
    LenVal := EmitCallVal('_StringUnique', '(%s: ptr) : ptr, cc "c"', 'ptr', TmpBuf);
    EmitI('store.ptr ' + LenVal + ', ' + BasePtr + ', align 8');
    ElemPtr := FW.FreshTmp('cp');
    EmitI(ElemPtr + ' = ptr_add.i64 ' + LenVal + ', ' + Idx64 + ' [inbounds]');
    Val := CoerceScalar(EmitExpr(AValExpr), AValExpr.ResolvedType, FSymTable.TypeByte);
    EmitI('store.i8 ' + Val + ', ' + ElemPtr + ', align 1');
    Exit;
  end
  else
  begin
    { Pointer / PChar subscript write }
    TmpBuf := FW.FreshTmp('pp');
    EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align 8');
    BasePtr := TmpBuf;
    if (AContainerTy <> nil) and (AContainerTy.Kind = tyPChar) then
      ElemTy := FSymTable.TypeByte
    else if (AContainerTy <> nil) and (AContainerTy.Kind = tyPointer) and
            (TPointerTypeDesc(AContainerTy).BaseType <> nil) then
      ElemTy := TPointerTypeDesc(AContainerTy).BaseType
    else
      ElemTy := AValExpr.ResolvedType;
    ElemSz := PirTypeByteSize(ElemTy);
    AdjIdx := Idx64;
  end;

  Off := FW.FreshTmp('off');
  EmitI(Off + ' = mul.i64 ' + AdjIdx + ', ' + IntToStr(ElemSz));
  ElemPtr := FW.FreshTmp('ep');
  EmitI(ElemPtr + ' = ptr_add.i64 ' + BasePtr + ', ' + Off + ' [inbounds]');

  if IsAggType(ElemTy) then
    EmitAssignAgg(ElemPtr, ElemTy, AValExpr, PirTypeAlign(ElemTy), False)
  else
  begin
    Val := CoerceScalar(EmitExpr(AValExpr), AValExpr.ResolvedType, ElemTy);
    if ArcScopeExitReleaseKind(ElemTy) <> arkNone then
      EmitStoreManagedScalar(ElemPtr, Val, ElemTy, ArcExprOwnsRef(AValExpr), False, False)
    else
      StoreScalar(Val, ElemPtr, ElemTy);
  end;
end;

procedure TCodeGenPIR.EmitFieldAssignment(AStmt: TFieldAssignment);
var
  BasePtr, DstAddr, Val, TmpBuf: string;
  DstTy, RecTy: TTypeDesc;
  IsWeakF, IsUnretF: Boolean;
  BaseAl, DstAl: Int;
  Slot: TLocalSlot;
  Sym: TSymbol;
begin
  if AStmt.SetterCall <> nil then
  begin
    EmitStmt(AStmt.SetterCall);
    Exit;
  end;

  IsWeakF := False;
  IsUnretF := False;
  BaseAl := 8;
  DstAl := 8;
  if AStmt.IsClassVarWrite and (AStmt.ClassVarEmitName <> '') then
  begin
    DstAddr := FW.FreshTmp('cv');
    EmitI(DstAddr + ' = addr ' + PirSym(CodegenMangle(RawSymName(AStmt.ClassVarEmitName))));
    DstTy := AStmt.ClassVarLhsType;
    DstAl := PirTypeAlign(DstTy);
  end
  else
  begin
    if AStmt.ObjExpr <> nil then
    begin
      if (AStmt.ObjExpr.ResolvedType <> nil) and (AStmt.ObjExpr.ResolvedType.Kind = tyClass) then
      begin
        BasePtr := EmitExpr(AStmt.ObjExpr);
        BaseAl := 8;
      end
      else
        BasePtr := EmitLValueAddrAlign(AStmt.ObjExpr, DstTy, BaseAl);
    end
    else if AStmt.IsImplicitSelf and (AStmt.ImplicitBaseInfo <> nil) then
    begin
      BasePtr := LoadSelfPtr();
      BaseAl := GcdAlign(CurSelfAlign(), AStmt.ImplicitBaseInfo.Offset, PirTypeAlign(AStmt.ImplicitBaseInfo.TypeDesc));
      if AStmt.ImplicitBaseInfo.Offset <> 0 then
      begin
        TmpBuf := FW.FreshTmp('bf');
        EmitI(TmpBuf + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AStmt.ImplicitBaseInfo.Offset) + ' [inbounds]');
        BasePtr := TmpBuf;
      end;
      if AStmt.IsClassAccess then
      begin
        TmpBuf := FW.FreshTmp('co');
        EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align ' + IntToStr(GcdAlign(BaseAl, 0, 8)));
        BasePtr := TmpBuf;
        BaseAl := 8;
      end;
    end
    else
    begin
      BasePtr := VarAddr(AStmt.RecordName, AStmt.IsGlobal, '');
      if AStmt.IsClassAccess then
      begin
        TmpBuf := FW.FreshTmp('co');
        EmitI(TmpBuf + ' = load.ptr ' + BasePtr + ', align 8');
        BasePtr := TmpBuf;
        BaseAl := 8;
      end
      else
      begin
        RecTy := nil;
        Slot := FindLocal(AStmt.RecordName);
        if Slot <> nil then RecTy := Slot.TypeDesc
        else if FSymTable <> nil then
        begin
          Sym := FSymTable.Lookup(AStmt.RecordName);
          if Sym <> nil then RecTy := Sym.TypeDesc;
        end;
        if RecTy <> nil then BaseAl := PirTypeAlign(RecTy);
      end;
    end;

    DstAddr := BasePtr;
    DstTy := AStmt.Expr.ResolvedType;
    DstAl := GcdAlign(BaseAl, 0, PirTypeAlign(DstTy));
    if AStmt.FieldInfo <> nil then
    begin
      if AStmt.FieldInfo.Offset <> 0 then
      begin
        DstAddr := FW.FreshTmp('fp');
        EmitI(DstAddr + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AStmt.FieldInfo.Offset) + ' [inbounds]');
      end;
      DstTy := AStmt.FieldInfo.TypeDesc;
      IsWeakF := AStmt.FieldInfo.IsWeak;
      IsUnretF := AStmt.FieldInfo.IsUnretained;
      DstAl := GcdAlign(BaseAl, AStmt.FieldInfo.Offset, PirTypeAlign(DstTy));
    end;
  end;

  if AStmt.IsElemWrite and (AStmt.PropIndexExpr <> nil) and (DstTy <> nil) then
  begin
    EmitSubscriptStoreAt(DstAddr, DstTy, AStmt.PropIndexExpr, AStmt.Expr);
    Exit;
  end;

  if IsAggType(DstTy) then
    EmitAssignAgg(DstAddr, DstTy, AStmt.Expr, DstAl, IsUnretF)
  else
  begin
    Val := CoerceScalar(EmitExpr(AStmt.Expr), AStmt.Expr.ResolvedType, DstTy);
    if ArcScopeExitReleaseKind(DstTy) <> arkNone then
      EmitStoreManagedScalar(DstAddr, Val, DstTy, ArcExprOwnsRef(AStmt.Expr), IsWeakF, IsUnretF, DstAl)
    else
      StoreScalarAlign(Val, DstAddr, DstTy, DstAl);
  end;
end;

procedure TCodeGenPIR.EmitStaticSubscriptAssign(AStmt: TStaticSubscriptAssign);
var
  BasePtr, TmpBuf: string;
  ArrTy: TTypeDesc;
begin
  if AStmt.SetterCall <> nil then
  begin
    EmitStmt(AStmt.SetterCall);
    Exit;
  end;

  ArrTy := AStmt.ResolvedArrayType;
  if AStmt.BaseExpr <> nil then
    BasePtr := EmitLValueAddr(AStmt.BaseExpr, ArrTy)
  else if AStmt.IsImplicitSelf and (AStmt.ImplicitFieldInfo <> nil) then
  begin
    BasePtr := LoadSelfPtr();
    if AStmt.ImplicitFieldInfo.Offset <> 0 then
    begin
      TmpBuf := FW.FreshTmp('fp');
      EmitI(TmpBuf + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AStmt.ImplicitFieldInfo.Offset) + ' [inbounds]');
      BasePtr := TmpBuf;
    end;
  end
  else
    BasePtr := VarAddr(AStmt.ArrayName, AStmt.IsGlobal, '');

  EmitSubscriptStoreAt(BasePtr, ArrTy, AStmt.IndexExpr, AStmt.ValueExpr);
end;

procedure TCodeGenPIR.EmitPointerWriteStmt(AStmt: TPointerWriteStmt);
var
  P, V: string;
  Ty: TTypeDesc;
begin
  P := EmitExpr(AStmt.PtrExpr);
  Ty := AStmt.BaseTy;
  if Ty = nil then Ty := AStmt.ValExpr.ResolvedType;
  if IsAggType(Ty) then
    EmitAssignAgg(P, Ty, AStmt.ValExpr, PirTypeAlign(Ty), False)
  else
  begin
    V := CoerceScalar(EmitExpr(AStmt.ValExpr), AStmt.ValExpr.ResolvedType, Ty);
    if ArcScopeExitReleaseKind(Ty) <> arkNone then
      EmitStoreManagedScalar(P, V, Ty, ArcExprOwnsRef(AStmt.ValExpr), False, False)
    else
      StoreScalar(V, P, Ty);
  end;
end;

procedure TCodeGenPIR.EmitIfStmt(AStmt: TIfStmt);
var
  Cond, LThen, LElse, LEnd: string;
begin
  Cond := CoerceToI8Bool(EmitExpr(AStmt.Condition), AStmt.Condition.ResolvedType);
  LThen := FW.FreshLabel('if_t');
  LEnd  := FW.FreshLabel('if_e');
  if AStmt.ElseStmt <> nil then
  begin
    LElse := FW.FreshLabel('if_f');
    EmitI('br ' + Cond + ', ' + LThen + ', ' + LElse);
    FBlockTerminated := True;
    EmitL(LThen);
    EmitStmt(AStmt.ThenStmt);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LEnd);
      FBlockTerminated := True;
    end;
    EmitL(LElse);
    EmitStmt(AStmt.ElseStmt);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LEnd);
      FBlockTerminated := True;
    end;
  end
  else
  begin
    EmitI('br ' + Cond + ', ' + LThen + ', ' + LEnd);
    FBlockTerminated := True;
    EmitL(LThen);
    EmitStmt(AStmt.ThenStmt);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LEnd);
      FBlockTerminated := True;
    end;
  end;
  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitWhileStmt(AStmt: TWhileStmt);
var
  LCond, LBody, LEnd, Cond: string;
  LF: TLoopFrame;
begin
  LCond := FW.FreshLabel('wh_c');
  LBody := FW.FreshLabel('wh_b');
  LEnd  := FW.FreshLabel('wh_e');
  EmitI('jmp ' + LCond);
  FBlockTerminated := True;

  EmitL(LCond);
  Cond := CoerceToI8Bool(EmitExpr(AStmt.Condition), AStmt.Condition.ResolvedType);
  EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
  FBlockTerminated := True;

  PushLoop(LCond, LEnd);
  try
    EmitL(LBody);
    EmitStmt(AStmt.Body);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LCond);
      FBlockTerminated := True;
    end;
  finally
    FLoops.Delete(FLoops.Count - 1);
  end;
  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitRepeatStmt(AStmt: TRepeatStmt);
var
  LBody, LCond, LEnd, Cond: string;
  LF: TLoopFrame;
begin
  LBody := FW.FreshLabel('rp_b');
  LCond := FW.FreshLabel('rp_c');
  LEnd  := FW.FreshLabel('rp_e');
  EmitI('jmp ' + LBody);
  FBlockTerminated := True;

  PushLoop(LCond, LEnd);
  try
    EmitL(LBody);
    EmitCompoundStmt(AStmt.Body);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LCond);
      FBlockTerminated := True;
    end;
  finally
    FLoops.Delete(FLoops.Count - 1);
  end;

  EmitL(LCond);
  Cond := CoerceToI8Bool(EmitExpr(AStmt.Condition), AStmt.Condition.ResolvedType);
  EmitI('br ' + Cond + ', ' + LEnd + ', ' + LBody);
  FBlockTerminated := True;
  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitForStmt(AStmt: TForStmt);
var
  VAddr, StartVal, EndVal, EndSlot, CurVal, Cond, NextVal, DoneCond: string;
  LCond, LBody, LStep, LEnd, OpTy, CmpOp, StepOp: string;
  VTy: TTypeDesc;
  IsUns: Boolean;
  LF: TLoopFrame;
begin
  VTy := AStmt.VarType;
  if VTy = nil then VTy := AStmt.StartExpr.ResolvedType;
  OpTy := PirScalarType(VTy);
  IsUns := IsUnsignedIntType(VTy);

  StartVal := CoerceScalar(EmitExpr(AStmt.StartExpr), AStmt.StartExpr.ResolvedType, VTy);
  EndVal   := CoerceScalar(EmitExpr(AStmt.EndExpr), AStmt.EndExpr.ResolvedType, VTy);
  EndSlot  := AllocSlot(PirTypeByteSize(VTy), PirTypeAlign(VTy), 'fe');
  StoreScalar(EndVal, EndSlot, VTy);

  VAddr := VarAddr(AStmt.VarName, AStmt.IsGlobal, '');
  StoreScalar(StartVal, VAddr, VTy);

  { Check initial condition: if Start > End (or Start < End for downto), skip loop }
  if AStmt.IsDownTo then
  begin
    if IsUns then CmpOp := 'cmp_ge_u' else CmpOp := 'cmp_ge_s';
    StepOp := 'sub';
  end
  else
  begin
    if IsUns then CmpOp := 'cmp_le_u' else CmpOp := 'cmp_le_s';
    StepOp := 'add';
  end;

  LCond := FW.FreshLabel('for_c');
  LBody := FW.FreshLabel('for_b');
  LStep := FW.FreshLabel('for_s');
  LEnd  := FW.FreshLabel('for_e');

  EndVal := LoadScalar(EndSlot, VTy);
  Cond := FW.FreshTmp('fc');
  EmitI(Cond + ' = ' + CmpOp + '.' + OpTy + ' ' + StartVal + ', ' + EndVal);
  EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
  FBlockTerminated := True;

  PushLoop(LStep, LEnd);
  try
    EmitL(LBody);
    EmitStmt(AStmt.Body);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LStep);
      FBlockTerminated := True;
    end;
  finally
    FLoops.Delete(FLoops.Count - 1);
  end;

  { Step safely without wraparound overflow at High(T)/Low(T): compare Cur = End BEFORE stepping! }
  EmitL(LStep);
  VAddr := VarAddr(AStmt.VarName, AStmt.IsGlobal, '');
  CurVal := LoadScalar(VAddr, VTy);
  EndVal := LoadScalar(EndSlot, VTy);
  DoneCond := FW.FreshTmp('fd');
  EmitI(DoneCond + ' = cmp_eq.' + OpTy + ' ' + CurVal + ', ' + EndVal);
  EmitI('br ' + DoneCond + ', ' + LEnd + ', ' + LCond);
  FBlockTerminated := True;

  EmitL(LCond);
  NextVal := FW.FreshTmp('fn');
  EmitI(NextVal + ' = ' + StepOp + '.' + OpTy + ' ' + CurVal + ', 1');
  StoreScalar(NextVal, VAddr, VTy);
  EmitI('jmp ' + LBody);
  FBlockTerminated := True;

  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitForInStmt(AStmt: TForInStmt);
var
  BasePtr, LenSlot, IdxSlot, VarAddrReg, LCond, LBody, LStep, LEnd: string;
  IdxVal, LenVal, Cond, Off, ElemPtr, NextI, ElemVal, MaskVal, BitVal, InBit, Tmp, AdvSlot: string;
  ElemTy, CollTy, EnumTy: TTypeDesc;
  ElemSz: Int;
  LF: TLoopFrame;
  Slot: TLocalSlot;
  EnumSlot, EnumPtr, MoveOk, OldEnum: string;
  MoveDecl, CurrDecl, GetEDecl: TMethodDecl;
begin
  if AStmt.Lowered <> nil then
  begin
    EmitStmt(AStmt.Lowered);
    Exit;
  end;

  ElemTy := AStmt.ResolvedVarType;
  ElemSz := PirTypeByteSize(ElemTy);
  CollTy := AStmt.CollExpr.ResolvedType;

  { 1. Static array / dynamic array / open array / string byte & UTF-8 codepoint iteration }
  if AStmt.IsArrayIter or AStmt.IsDynArrayIter or AStmt.IsOpenArrayIter or
     AStmt.IsStringIter or AStmt.IsCodePointIter then
  begin
    LenSlot := AllocSlot(8, 8, 'fl');
    IdxSlot := AllocSlot(8, 8, 'fi');
    AdvSlot := '';
    if AStmt.IsCodePointIter then
      AdvSlot := AllocSlot(8, 8, 'fa');
    EmitI('store.i64 0, ' + IdxSlot + ', align 8');

    if AStmt.IsArrayIter then
    begin
      BasePtr := EmitLValueAddr(AStmt.CollExpr, CollTy);
      EmitI('store.i64 ' + IntToStr(AStmt.ArrayHigh - AStmt.ArrayLow + 1) + ', ' + LenSlot + ', align 8');
    end
    else if AStmt.IsDynArrayIter then
    begin
      BasePtr := EmitExpr(AStmt.CollExpr);
      LenVal := EmitCallVal('_DynArrayLength', '(%p: ptr) : i64, cc "c"', 'i64', BasePtr);
      EmitI('store.i64 ' + LenVal + ', ' + LenSlot + ', align 8');
    end
    else if AStmt.IsOpenArrayIter then
    begin
      BasePtr := LoadScalar(EmitLValueAddr(AStmt.CollExpr, CollTy), FSymTable.TypePointer);
      Slot := FindLocal(TIdentExpr(AStmt.CollExpr).Name + '_high');
      if Slot <> nil then
      begin
        Tmp := LoadScalar(Slot.SlotReg, FSymTable.TypeInt64);
        LenVal := FW.FreshTmp('ol');
        EmitI(LenVal + ' = add.i64 ' + Tmp + ', 1');
      end
      else
        LenVal := '0';
      EmitI('store.i64 ' + LenVal + ', ' + LenSlot + ', align 8');
    end
    else
    begin
      { String bytes or UTF-8 codepoints }
      BasePtr := EmitExpr(AStmt.CollExpr);
      LenVal := EmitCallVal('_StringLength', '(%s: ptr) : i64, cc "c"', 'i64', BasePtr);
      EmitI('store.i64 ' + LenVal + ', ' + LenSlot + ', align 8');
      ElemSz := 1;
    end;

    LCond := FW.FreshLabel('fi_c');
    LBody := FW.FreshLabel('fi_b');
    LStep := FW.FreshLabel('fi_s');
    LEnd  := FW.FreshLabel('fi_e');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;

    EmitL(LCond);
    IdxVal := FW.FreshTmp('ix');
    EmitI(IdxVal + ' = load.i64 ' + IdxSlot + ', align 8');
    LenVal := FW.FreshTmp('ln');
    EmitI(LenVal + ' = load.i64 ' + LenSlot + ', align 8');
    Cond := FW.FreshTmp('lt');
    EmitI(Cond + ' = cmp_lt_s.i64 ' + IdxVal + ', ' + LenVal);
    EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
    FBlockTerminated := True;

    PushLoop(LStep, LEnd);
    try
      EmitL(LBody);
      VarAddrReg := VarAddr(AStmt.VarName, AStmt.VarIsGlobal, '');
      if AStmt.IsCodePointIter then
      begin
        { _Utf8DecodeAt packs codepoint in low 32 bits and byte advance in high 32 bits }
        Tmp := EmitCallVal('_Utf8DecodeAt', '(%s: ptr, %i: i64) : i64, cc "c"', 'i64',
                           BasePtr + ', ' + IdxVal);
        MaskVal := FW.FreshTmp('adv');
        EmitI(MaskVal + ' = shr.i64 ' + Tmp + ', 32');
        EmitI('store.i64 ' + MaskVal + ', ' + AdvSlot + ', align 8');
        ElemVal := CoerceIntWidth(Tmp, 'i64', PirScalarType(ElemTy), False);
        StoreScalar(ElemVal, VarAddrReg, ElemTy);
      end
      else
      begin
        Off := FW.FreshTmp('off');
        EmitI(Off + ' = mul.i64 ' + IdxVal + ', ' + IntToStr(ElemSz));
        ElemPtr := FW.FreshTmp('ep');
        EmitI(ElemPtr + ' = ptr_add.i64 ' + BasePtr + ', ' + Off + ' [inbounds]');
        if IsAggType(ElemTy) then
          EmitManagedCopy(VarAddrReg, ElemPtr, ElemTy, True)
        else
        begin
          if AStmt.IsStringIter then
            ElemVal := CoerceScalar(LoadScalar(ElemPtr, FSymTable.TypeByte), FSymTable.TypeByte, ElemTy)
          else
            ElemVal := LoadScalar(ElemPtr, ElemTy);
          if ArcScopeExitReleaseKind(ElemTy) <> arkNone then
            EmitStoreManagedScalar(VarAddrReg, ElemVal, ElemTy, False, False, False)
          else
            StoreScalar(ElemVal, VarAddrReg, ElemTy);
        end;
      end;
      EmitStmt(AStmt.Body);
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + LStep);
        FBlockTerminated := True;
      end;
    finally
      FLoops.Delete(FLoops.Count - 1);
    end;

    EmitL(LStep);
    IdxVal := FW.FreshTmp('ix');
    EmitI(IdxVal + ' = load.i64 ' + IdxSlot + ', align 8');
    if AStmt.IsCodePointIter then
    begin
      MaskVal := FW.FreshTmp('ad');
      EmitI(MaskVal + ' = load.i64 ' + AdvSlot + ', align 8');
      NextI := FW.FreshTmp('ni');
      EmitI(NextI + ' = add.i64 ' + IdxVal + ', ' + MaskVal);
    end
    else
    begin
      NextI := FW.FreshTmp('ni');
      EmitI(NextI + ' = add.i64 ' + IdxVal + ', 1');
    end;
    EmitI('store.i64 ' + NextI + ', ' + IdxSlot + ', align 8');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;
    EmitL(LEnd);
    Exit;
  end;

  { 2. Set iteration }
  if AStmt.IsSetIter then
  begin
    IdxSlot := AllocSlot(8, 8, 'si');
    EmitI('store.i64 0, ' + IdxSlot + ', align 8');
    if AStmt.SetIsJumbo then
      BasePtr := EmitExpr(AStmt.CollExpr)
    else
      MaskVal := CoerceIntWidth(EmitExpr(AStmt.CollExpr), PirScalarType(CollTy), 'i64', True);

    LCond := FW.FreshLabel('fs_c');
    LBody := FW.FreshLabel('fs_b');
    LStep := FW.FreshLabel('fs_s');
    LEnd  := FW.FreshLabel('fs_e');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;

    EmitL(LCond);
    IdxVal := FW.FreshTmp('ix');
    EmitI(IdxVal + ' = load.i64 ' + IdxSlot + ', align 8');
    Cond := FW.FreshTmp('lt');
    EmitI(Cond + ' = cmp_lt_s.i64 ' + IdxVal + ', ' + IntToStr(AStmt.SetBitCount));
    EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
    FBlockTerminated := True;

    PushLoop(LStep, LEnd);
    try
      EmitL(LBody);
      if AStmt.SetIsJumbo then
      begin
        Tmp := CoerceIntWidth(IdxVal, 'i64', 'i32', True);
        BitVal := EmitCallVal('_SetIn', '(%s: ptr, %o: i32 signext, %n: i32 signext) : i32, cc "c", signext', 'i32',
                              BasePtr + ', ' + Tmp + ', ' + IntToStr((AStmt.SetBitCount + 7) div 8));
        InBit := FW.FreshTmp('in');
        EmitI(InBit + ' = cmp_ne.i32 ' + BitVal + ', 0');
      end
      else
      begin
        BitVal := FW.FreshTmp('sh');
        EmitI(BitVal + ' = shl.i64 1, ' + IdxVal);
        Tmp := FW.FreshTmp('an');
        EmitI(Tmp + ' = and.i64 ' + MaskVal + ', ' + BitVal);
        InBit := FW.FreshTmp('in');
        EmitI(InBit + ' = cmp_ne.i64 ' + Tmp + ', 0');
      end;
      ElemPtr := FW.FreshLabel('fs_hit');
      EmitI('br ' + InBit + ', ' + ElemPtr + ', ' + LStep);
      FBlockTerminated := True;

      EmitL(ElemPtr);
      VarAddrReg := VarAddr(AStmt.VarName, AStmt.VarIsGlobal, '');
      StoreScalar(CoerceIntWidth(IdxVal, 'i64', PirScalarType(ElemTy), True), VarAddrReg, ElemTy);
      EmitStmt(AStmt.Body);
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + LStep);
        FBlockTerminated := True;
      end;
    finally
      FLoops.Delete(FLoops.Count - 1);
    end;

    EmitL(LStep);
    IdxVal := FW.FreshTmp('ix');
    EmitI(IdxVal + ' = load.i64 ' + IdxSlot + ', align 8');
    NextI := FW.FreshTmp('ni');
    EmitI(NextI + ' = add.i64 ' + IdxVal + ', 1');
    EmitI('store.i64 ' + NextI + ', ' + IdxSlot + ', align 8');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;
    EmitL(LEnd);
    Exit;
  end;

  { 3. Class enumerator iteration (GetEnumerator / MoveNext / Current) }
  GetEDecl := TMethodDecl(AStmt.GetEnumDecl);
  MoveDecl := TMethodDecl(AStmt.MoveNextDecl);
  CurrDecl := TMethodDecl(AStmt.CurrentDecl);
  if (GetEDecl <> nil) and (MoveDecl <> nil) and (CurrDecl <> nil) then
  begin
    BasePtr := EmitExpr(AStmt.CollExpr);
    EnumPtr := EmitDirectCall(GetEDecl, BasePtr, '', '', nil, GetEDecl.VTableSlot >= 0, GetEDecl.VTableSlot);
    Slot := nil;
    if AStmt.EnumVarName <> '' then
      Slot := FindLocal(AStmt.EnumVarName);
    if Slot <> nil then
      EnumSlot := Slot.SlotReg
    else
    begin
      EnumTy := GetEDecl.ResolvedReturnType;
      if ((EnumTy = nil) or (ArcScopeExitReleaseKind(EnumTy) = arkNone)) and (FSymTable <> nil) then
        EnumTy := FSymTable.FindType('TObject');
      Slot := AddLocal('__enum_' + IntToStr(FLocals.Count), EnumTy, False);
      EnumSlot := Slot.SlotReg;
      FEntryAllocas.Append('    store.ptr null, ' + EnumSlot + ', align 8' + #10);
    end;
    OldEnum := FW.FreshTmp('oe');
    EmitI(OldEnum + ' = load.ptr ' + EnumSlot + ', align 8');
    EmitI('store.ptr ' + EnumPtr + ', ' + EnumSlot + ', align 8');
    EmitCallVoid('_ClassRelease', '(%p: ptr) : void, cc "c"', OldEnum);

    LCond := FW.FreshLabel('fe_c');
    LBody := FW.FreshLabel('fe_b');
    LEnd  := FW.FreshLabel('fe_e');
    EmitI('jmp ' + LCond);
    FBlockTerminated := True;

    EmitL(LCond);
    EnumPtr := FW.FreshTmp('ep');
    EmitI(EnumPtr + ' = load.ptr ' + EnumSlot + ', align 8');
    MoveOk := EmitDirectCall(MoveDecl, EnumPtr, '', '', nil, MoveDecl.VTableSlot >= 0, MoveDecl.VTableSlot);
    Cond := CoerceToI8Bool(MoveOk, MoveDecl.ResolvedReturnType);
    EmitI('br ' + Cond + ', ' + LBody + ', ' + LEnd);
    FBlockTerminated := True;

    PushLoop(LCond, LEnd);
    try
      EmitL(LBody);
      VarAddrReg := VarAddr(AStmt.VarName, AStmt.VarIsGlobal, '');
      if IsAggType(ElemTy) then
      begin
        Tmp := AllocSlot(PirTypeByteSize(ElemTy), PirTypeAlign(ElemTy), 'ec');
        EmitDirectCall(CurrDecl, EnumPtr, '', Tmp, nil, CurrDecl.VTableSlot >= 0, CurrDecl.VTableSlot);
        EmitReleaseAt(VarAddrReg, ElemTy, False);
        EmitCopyMem(VarAddrReg, Tmp, PirTypeByteSize(ElemTy), PirTypeAlign(ElemTy));
      end
      else
      begin
        ElemVal := EmitDirectCall(CurrDecl, EnumPtr, '', '', nil, CurrDecl.VTableSlot >= 0, CurrDecl.VTableSlot);
        ElemVal := CoerceScalar(ElemVal, CurrDecl.ResolvedReturnType, ElemTy);
        if ArcScopeExitReleaseKind(ElemTy) <> arkNone then
          EmitStoreManagedScalar(VarAddrReg, ElemVal, ElemTy, True, False, False)
        else
          StoreScalar(ElemVal, VarAddrReg, ElemTy);
      end;
      EmitStmt(AStmt.Body);
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + LCond);
        FBlockTerminated := True;
      end;
    finally
      FLoops.Delete(FLoops.Count - 1);
    end;

    EmitL(LEnd);
    EnumPtr := FW.FreshTmp('ep');
    EmitI(EnumPtr + ' = load.ptr ' + EnumSlot + ', align 8');
    EmitI('store.ptr null, ' + EnumSlot + ', align 8');
    EmitCallVoid('_ClassRelease', '(%p: ptr) : void, cc "c"', EnumPtr);
  end;
end;

procedure TCodeGenPIR.EmitCaseStmt(AStmt: TCaseStmt);
var
  SelVal, SelPirTy, LEnd, LDef, LNext, LBody, ValExpr, CmpVal, Cond, LoVal, HiVal, C1, C2, RangeDir: string;
  SelTy: TTypeDesc;
  I, J, K: Int;
  Br: TCaseBranch;
  VNode: TASTExpr;
  Rng: TSetRangeExpr;
  IsUns, CanSwitch: Boolean;
  Arms: TObjectList;
  BranchLbls: TStringList;
  Arm, PrevArm: TSwitchArm;
  CVal, CLo, CHi: Int64;
begin
  SelTy := AStmt.Selector.ResolvedType;
  SelVal := EmitExpr(AStmt.Selector);
  SelPirTy := PirScalarType(SelTy);
  IsUns := IsUnsignedIntType(SelTy);
  LEnd := FW.FreshLabel('cs_e');

  { Native PIR switch.<I> with .case / .range_s / .range_u for constant ordinal/range cases }
  CanSwitch := (not AStmt.IsStringCase) and IsIntType(SelTy) and
               ((SelPirTy = 'i8') or (SelPirTy = 'i16') or (SelPirTy = 'i32') or (SelPirTy = 'i64')) and
               (AStmt.Branches.Count > 0);
  if CanSwitch then
  begin
    Arms := TObjectList.Create(True);
    BranchLbls := TStringList.Create();
    try
      for I := 0 to AStmt.Branches.Count - 1 do
      begin
        Br := TCaseBranch(AStmt.Branches.Items[I]);
        if Br.Values.Count = 0 then
        begin
          CanSwitch := False;
          Break;
        end;
        LBody := FW.FreshLabel('cs_b');
        BranchLbls.Add(LBody);
        for J := 0 to Br.Values.Count - 1 do
        begin
          VNode := TASTExpr(Br.Values.Items[J]);
          if VNode is TSetRangeExpr then
          begin
            Rng := TSetRangeExpr(VNode);
            if (not TryEvalConstIntExpr(Rng.LowExpr, CLo)) or
               (not TryEvalConstIntExpr(Rng.HighExpr, CHi)) or
               (CLo > CHi) or
               (not FitsInSwitchType(CLo, SelPirTy, IsUns)) or
               (not FitsInSwitchType(CHi, SelPirTy, IsUns)) then
            begin
              CanSwitch := False;
              Break;
            end;
            Arm := TSwitchArm.Create();
            Arm.LoVal := CLo;
            Arm.HiVal := CHi;
            Arm.IsRange := (CLo <> CHi);
            Arm.TargetLbl := LBody;
            Arms.Add(Arm);
          end
          else
          begin
            if (not TryEvalConstIntExpr(VNode, CVal)) or
               (not FitsInSwitchType(CVal, SelPirTy, IsUns)) then
            begin
              CanSwitch := False;
              Break;
            end;
            Arm := TSwitchArm.Create();
            Arm.LoVal := CVal;
            Arm.HiVal := CVal;
            Arm.IsRange := False;
            Arm.TargetLbl := LBody;
            Arms.Add(Arm);
          end;
        end;
        if not CanSwitch then Break;
      end;

      { Verify all switch cases/ranges are pairwise disjoint (PIR verifier requirement) }
      if CanSwitch then
      begin
        for I := 0 to Arms.Count - 1 do
        begin
          Arm := TSwitchArm(Arms.Items[I]);
          for K := 0 to I - 1 do
          begin
            PrevArm := TSwitchArm(Arms.Items[K]);
            if (Arm.LoVal <= PrevArm.HiVal) and (PrevArm.LoVal <= Arm.HiVal) then
            begin
              CanSwitch := False;
              Break;
            end;
          end;
          if not CanSwitch then Break;
        end;
      end;

      if CanSwitch then
      begin
        if AStmt.ElseStmt <> nil then LDef := FW.FreshLabel('cs_d') else LDef := LEnd;
        if IsUns then RangeDir := '.range_u' else RangeDir := '.range_s';
        EmitI('switch.' + SelPirTy + ' ' + SelVal + ', ' + LDef);
        for I := 0 to Arms.Count - 1 do
        begin
          Arm := TSwitchArm(Arms.Items[I]);
          if Arm.IsRange then
            EmitI('    ' + RangeDir + ' ' + IntToStr(Arm.LoVal) + ', ' + IntToStr(Arm.HiVal) + ', ' + Arm.TargetLbl)
          else
            EmitI('    .case ' + IntToStr(Arm.LoVal) + ', ' + Arm.TargetLbl);
        end;
        EmitI('.endswitch');
        FBlockTerminated := True;

        for I := 0 to AStmt.Branches.Count - 1 do
        begin
          Br := TCaseBranch(AStmt.Branches.Items[I]);
          EmitL(BranchLbls.Strings[I]);
          EmitStmt(Br.Stmt);
          if not FBlockTerminated then
          begin
            EmitI('jmp ' + LEnd);
            FBlockTerminated := True;
          end;
        end;

        if AStmt.ElseStmt <> nil then
        begin
          EmitL(LDef);
          EmitStmt(AStmt.ElseStmt);
          if not FBlockTerminated then
          begin
            EmitI('jmp ' + LEnd);
            FBlockTerminated := True;
          end;
        end;

        EmitL(LEnd);
        Exit;
      end;
    finally
      Arms.Free();
      BranchLbls.Free();
    end;
  end;

  { Fallback comparison chain: string case, non-constant arms, or overlapping/out-of-range arms }
  for I := 0 to AStmt.Branches.Count - 1 do
  begin
    Br := TCaseBranch(AStmt.Branches.Items[I]);
    LBody := FW.FreshLabel('cs_b');
    LNext := FW.FreshLabel('cs_n');
    for J := 0 to Br.Values.Count - 1 do
    begin
      VNode := TASTExpr(Br.Values.Items[J]);
      if VNode is TSetRangeExpr then
      begin
        Rng := TSetRangeExpr(VNode);
        LoVal := CoerceScalar(EmitExpr(Rng.LowExpr), Rng.LowExpr.ResolvedType, SelTy);
        HiVal := CoerceScalar(EmitExpr(Rng.HighExpr), Rng.HighExpr.ResolvedType, SelTy);
        C1 := FW.FreshTmp('ge');
        C2 := FW.FreshTmp('le');
        if IsUns then
        begin
          EmitI(C1 + ' = cmp_ge_u.' + SelPirTy + ' ' + SelVal + ', ' + LoVal);
          EmitI(C2 + ' = cmp_le_u.' + SelPirTy + ' ' + SelVal + ', ' + HiVal);
        end
        else
        begin
          EmitI(C1 + ' = cmp_ge_s.' + SelPirTy + ' ' + SelVal + ', ' + LoVal);
          EmitI(C2 + ' = cmp_le_s.' + SelPirTy + ' ' + SelVal + ', ' + HiVal);
        end;
        Cond := FW.FreshTmp('rg');
        EmitI(Cond + ' = and.i8 ' + C1 + ', ' + C2);
      end
      else if AStmt.IsStringCase then
      begin
        ValExpr := EmitExpr(VNode);
        CmpVal := EmitCallVal('_StringEquals', '(%a: ptr, %b: ptr) : i32, cc "c", signext', 'i32', SelVal + ', ' + ValExpr);
        Cond := FW.FreshTmp('eq');
        EmitI(Cond + ' = cmp_ne.i32 ' + CmpVal + ', 0');
      end
      else
      begin
        ValExpr := CoerceScalar(EmitExpr(VNode), VNode.ResolvedType, SelTy);
        Cond := FW.FreshTmp('eq');
        EmitI(Cond + ' = cmp_eq.' + SelPirTy + ' ' + SelVal + ', ' + ValExpr);
      end;
      if J < Br.Values.Count - 1 then
      begin
        CmpVal := FW.FreshLabel('cs_v');
        EmitI('br ' + Cond + ', ' + LBody + ', ' + CmpVal);
        FBlockTerminated := True;
        EmitL(CmpVal);
      end
      else
      begin
        EmitI('br ' + Cond + ', ' + LBody + ', ' + LNext);
        FBlockTerminated := True;
      end;
    end;

    EmitL(LBody);
    EmitStmt(Br.Stmt);
    if not FBlockTerminated then
    begin
      EmitI('jmp ' + LEnd);
      FBlockTerminated := True;
    end;
    EmitL(LNext);
  end;

  if AStmt.ElseStmt <> nil then
    EmitStmt(AStmt.ElseStmt);
  if not FBlockTerminated then
  begin
    EmitI('jmp ' + LEnd);
    FBlockTerminated := True;
  end;
  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitTryFinallyStmt(AStmt: TTryFinallyStmt);
var
  FrameSlot, ExcFlagSlot, SavedExcSlot, SJVal, Cond, LTry, LExn, LFin, LReraise, LEnd, FlgVal, CurExc: string;
  ExcSlotObj: TLocalSlot;
begin
  FrameSlot := AllocSlot(768, 16, 'ef');
  ExcFlagSlot := AllocSlot(4, 4, 'exf');
  EmitI('store.i32 0, ' + ExcFlagSlot + ', align 4');
  ExcSlotObj := AddLocal('__fex_' + IntToStr(FLocals.Count), FSymTable.FindType('TObject'), False);
  SavedExcSlot := ExcSlotObj.SlotReg;
  FEntryAllocas.Append('    store.ptr null, ' + SavedExcSlot + ', align 8' + #10);
  EmitI('store.ptr null, ' + SavedExcSlot + ', align 8');

  EmitCallVoid('_PushExcFrame', '(%f: ptr) : void, cc "c"', FrameSlot);
  DeclRt('__pir_setjmp', '(%buf: ptr) : i32, cc "c", returns_twice, signext');
  SJVal := FW.FreshTmp('sj');
  EmitI(SJVal + ' = call @__pir_setjmp(' + FrameSlot + ')');
  Cond := FW.FreshTmp('sjc');
  EmitI(Cond + ' = cmp_eq.i32 ' + SJVal + ', 0');

  LTry := FW.FreshLabel('tf_try');
  LExn := FW.FreshLabel('tf_exn');
  LFin := FW.FreshLabel('tf_fin');
  LReraise := FW.FreshLabel('tf_re');
  LEnd := FW.FreshLabel('tf_end');

  EmitI('br ' + Cond + ', ' + LTry + ', ' + LExn);
  FBlockTerminated := True;

  EmitL(LTry);
  if FFinallyBodies <> nil then FFinallyBodies.Add(AStmt.FinallyBody);
  try
    EmitCompoundStmt(AStmt.TryBody);
  finally
    if (FFinallyBodies <> nil) and (FFinallyBodies.Count > 0) then
      FFinallyBodies.Delete(FFinallyBodies.Count - 1);
  end;
  if not FBlockTerminated then
  begin
    EmitCallVoid('_PopExcFrame', '() : void, cc "c"', '');
    EmitI('jmp ' + LFin);
    FBlockTerminated := True;
  end;

  EmitL(LExn);
  { Take ownership of the in-flight +1 exception reference into SavedExcSlot so
    inner try..except blocks inside finally cannot clobber or free it before LReraise runs. }
  CurExc := EmitCallVal('_CurrentException', '() : ptr, cc "c"', 'ptr', '');
  EmitI('store.ptr ' + CurExc + ', ' + SavedExcSlot + ', align 8');
  EmitI('store.i32 1, ' + ExcFlagSlot + ', align 4');
  EmitI('jmp ' + LFin);
  FBlockTerminated := True;

  EmitL(LFin);
  EmitCompoundStmt(AStmt.FinallyBody);
  if not FBlockTerminated then
  begin
    FlgVal := FW.FreshTmp('fl');
    EmitI(FlgVal + ' = load.i32 ' + ExcFlagSlot + ', align 4');
    Cond := FW.FreshTmp('re');
    EmitI(Cond + ' = cmp_ne.i32 ' + FlgVal + ', 0');
    EmitI('br ' + Cond + ', ' + LReraise + ', ' + LEnd);
    FBlockTerminated := True;
  end;

  EmitL(LReraise);
  CurExc := FW.FreshTmp('re_ex');
  EmitI(CurExc + ' = load.ptr ' + SavedExcSlot + ', align 8');
  EmitI('store.ptr null, ' + SavedExcSlot + ', align 8');
  EmitCallVoid('_Reraise', '(%e: ptr) : void, cc "c", noreturn', CurExc);
  EmitI('unreachable');
  FBlockTerminated := True;

  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitTryExceptStmt(AStmt: TTryExceptStmt);
var
  FrameSlot, SavedExcSlot, SJVal, Cond, LTry, LExn, LEnd, LNext, LMatch, CurExc, TIPtr, IsM, VarSlot: string;
  I: Int;
  H: TExceptHandlerClause;
  Slot, ExcSlotObj: TLocalSlot;
begin
  FrameSlot := AllocSlot(768, 16, 'ef');
  ExcSlotObj := AddLocal('__eex_' + IntToStr(FLocals.Count), FSymTable.FindType('TObject'), False);
  SavedExcSlot := ExcSlotObj.SlotReg;
  FEntryAllocas.Append('    store.ptr null, ' + SavedExcSlot + ', align 8' + #10);
  EmitI('store.ptr null, ' + SavedExcSlot + ', align 8');

  EmitCallVoid('_PushExcFrame', '(%f: ptr) : void, cc "c"', FrameSlot);
  DeclRt('__pir_setjmp', '(%buf: ptr) : i32, cc "c", returns_twice, signext');
  SJVal := FW.FreshTmp('sj');
  EmitI(SJVal + ' = call @__pir_setjmp(' + FrameSlot + ')');
  Cond := FW.FreshTmp('sjc');
  EmitI(Cond + ' = cmp_eq.i32 ' + SJVal + ', 0');

  LTry := FW.FreshLabel('te_try');
  LExn := FW.FreshLabel('te_exn');
  LEnd := FW.FreshLabel('te_end');
  EmitI('br ' + Cond + ', ' + LTry + ', ' + LExn);
  FBlockTerminated := True;

  EmitL(LTry);
  if FFinallyBodies <> nil then FFinallyBodies.Add(nil);
  try
    EmitCompoundStmt(AStmt.TryBody);
  finally
    if (FFinallyBodies <> nil) and (FFinallyBodies.Count > 0) then
      FFinallyBodies.Delete(FFinallyBodies.Count - 1);
  end;
  if not FBlockTerminated then
  begin
    EmitCallVoid('_PopExcFrame', '() : void, cc "c"', '');
    EmitI('jmp ' + LEnd);
    FBlockTerminated := True;
  end;

  EmitL(LExn);
  { Take ownership of the in-flight +1 exception reference into SavedExcSlot so
    nested try..except inside this handler cannot clobber bare `raise;` or free E,
    and normal handler exit releases it deterministically. }
  CurExc := EmitCallVal('_CurrentException', '() : ptr, cc "c"', 'ptr', '');
  EmitI('store.ptr ' + CurExc + ', ' + SavedExcSlot + ', align 8');
  if FActiveExcSlots <> nil then FActiveExcSlots.Add(SavedExcSlot);
  try
    if (AStmt.Handlers <> nil) and (AStmt.Handlers.Count > 0) then
    begin
      for I := 0 to AStmt.Handlers.Count - 1 do
      begin
        H := TExceptHandlerClause(AStmt.Handlers.Items[I]);
        LMatch := FW.FreshLabel('on_m');
        LNext  := FW.FreshLabel('on_n');
        TIPtr := FW.FreshTmp('ti');
        EmitI(TIPtr + ' = addr ' + PirSym('typeinfo_' + TypeSymBase(H.ResolvedType, H.TypeName)));
        IsM := EmitCallVal('_IsInstance', '(%o: ptr, %t: ptr) : i32, cc "c", signext', 'i32', CurExc + ', ' + TIPtr);
        Cond := FW.FreshTmp('mc');
        EmitI(Cond + ' = cmp_ne.i32 ' + IsM + ', 0');
        EmitI('br ' + Cond + ', ' + LMatch + ', ' + LNext);
        FBlockTerminated := True;

        EmitL(LMatch);
        if H.VarName <> '' then
        begin
          Slot := FindLocal(H.VarName);
          if Slot = nil then
          begin
            Slot := AddLocal(H.VarName, H.ResolvedType, False);
            FEntryAllocas.Append('    store.ptr null, ' + Slot.SlotReg + ', align 8' + #10);
          end;
          VarSlot := LocalAddr(Slot);
          EmitStoreManagedScalar(VarSlot, CurExc, H.ResolvedType, False, False, False);
        end;
        EmitCompoundStmt(H.Body);
        if not FBlockTerminated then
        begin
          EmitReleaseAt(SavedExcSlot, FSymTable.FindType('TObject'), True);
          EmitI('jmp ' + LEnd);
          FBlockTerminated := True;
        end;
        EmitL(LNext);
      end;
      if AStmt.ElseBody <> nil then
      begin
        EmitCompoundStmt(AStmt.ElseBody);
        if not FBlockTerminated then
        begin
          EmitReleaseAt(SavedExcSlot, FSymTable.FindType('TObject'), True);
          EmitI('jmp ' + LEnd);
          FBlockTerminated := True;
        end;
      end
      else
      begin
        CurExc := FW.FreshTmp('re_ex');
        EmitI(CurExc + ' = load.ptr ' + SavedExcSlot + ', align 8');
        EmitI('store.ptr null, ' + SavedExcSlot + ', align 8');
        EmitCallVoid('_Reraise', '(%e: ptr) : void, cc "c", noreturn', CurExc);
        EmitI('unreachable');
        FBlockTerminated := True;
      end;
    end
    else if AStmt.ExceptBody <> nil then
    begin
      EmitCompoundStmt(AStmt.ExceptBody);
      if not FBlockTerminated then
      begin
        EmitReleaseAt(SavedExcSlot, FSymTable.FindType('TObject'), True);
        EmitI('jmp ' + LEnd);
        FBlockTerminated := True;
      end;
    end
    else
    begin
      EmitReleaseAt(SavedExcSlot, FSymTable.FindType('TObject'), True);
      EmitI('jmp ' + LEnd);
      FBlockTerminated := True;
    end;
  finally
    if (FActiveExcSlots <> nil) and (FActiveExcSlots.Count > 0) then
      FActiveExcSlots.Delete(FActiveExcSlots.Count - 1);
  end;

  EmitL(LEnd);
end;

procedure TCodeGenPIR.EmitRaiseStmt(AStmt: TRaiseStmt);
var
  Obj, ExcSlot: string;
begin
  if AStmt.Expr <> nil then
  begin
    Obj := EmitExpr(AStmt.Expr);
    { _Raise consumes one owned (+1) reference: retain only if Expr does not own. }
    if not ArcExprOwnsRef(AStmt.Expr) then
      EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', Obj);
    EmitCallVoid('_Raise', '(%o: ptr) : void, cc "c", noreturn', Obj);
  end
  else
  begin
    if (FActiveExcSlots <> nil) and (FActiveExcSlots.Count > 0) then
    begin
      ExcSlot := FActiveExcSlots.Strings[FActiveExcSlots.Count - 1];
      Obj := FW.FreshTmp('re_ex');
      EmitI(Obj + ' = load.ptr ' + ExcSlot + ', align 8');
      EmitI('store.ptr null, ' + ExcSlot + ', align 8');
    end
    else
      Obj := 'null';
    EmitCallVoid('_Reraise', '(%o: ptr) : void, cc "c", noreturn', Obj);
  end;
  EmitI('unreachable');
  FBlockTerminated := True;
end;

procedure TCodeGenPIR.EmitExitStmt(AStmt: TExitStmt);
begin
  if AStmt.ResultAssign <> nil then
    EmitStmt(AStmt.ResultAssign);
  EmitExcUnwindTo(0);
  if not FBlockTerminated then
  begin
    EmitI('jmp ' + FCurEpilogueLbl);
    FBlockTerminated := True;
  end;
end;

procedure TCodeGenPIR.EmitVarDeclStmt(AStmt: TVarDeclStmt);
var
  EnvRec: TRecordTypeDesc;
  EnvSlot: TLocalSlot;
  ClSym, ClPtr, NewEnv, OldEnv, Addr: string;
  J: Int;
begin
  if AStmt.IsEnvAllocSite and (AStmt.EnvType <> nil) and (AStmt.EnvSlotName <> '') then
  begin
    EnvRec := TRecordTypeDesc(AStmt.EnvType);
    EnvSlot := FindLocal(AStmt.EnvSlotName);
    if EnvSlot <> nil then
    begin
      ClSym := '_FieldCleanup_' + CodegenMangle(EnvRec.Name);
      ClPtr := FW.FreshTmp('bc');
      EmitI(ClPtr + ' = addr ' + PirSym(ClSym));
      NewEnv := EmitCallVal('_ClassAlloc', '(%sz: i64, %cl: ptr) : ptr, cc "c"', 'ptr',
                            IntToStr(EnvRec.TotalSize()) + ', ' + ClPtr);
      EmitCallVoid('_ClassAddRef', '(%p: ptr) : void, cc "c"', NewEnv);
      OldEnv := FW.FreshTmp('oe');
      EmitI(OldEnv + ' = load.ptr ' + EnvSlot.SlotReg + ', align 8');
      EmitI('store.ptr ' + NewEnv + ', ' + EnvSlot.SlotReg + ', align 8');
      EmitCallVoid('_ClassRelease', '(%p: ptr) : void, cc "c"', OldEnv);
    end;
  end;
  if AStmt.InitAssign <> nil then
    EmitStmt(AStmt.InitAssign)
  else if (AStmt.Decl <> nil) and (AStmt.Decl.ResolvedType <> nil) then
  begin
    for J := 0 to AStmt.Decl.Names.Count - 1 do
    begin
      Addr := VarAddr(AStmt.Decl.Names.Strings[J], False, '');
      EmitReleaseAt(Addr, AStmt.Decl.ResolvedType, True);
      EmitZeroMem(Addr, PirTypeByteSize(AStmt.Decl.ResolvedType), PirTypeAlign(AStmt.Decl.ResolvedType));
    end;
  end;
end;

procedure TCodeGenPIR.EmitWriteCall(ACall: TProcCall; ANewline: Boolean);
var
  StartIdx, I: Int;
  FdStr, Val: string;
  Arg: TASTExpr;
  Ty: TTypeDesc;
begin
  FdStr := '1';
  StartIdx := 0;
  if (ACall.Args.Count > 0) and (TASTExpr(ACall.Args.Items[0]) is TIdentExpr) then
  begin
    if SameText(TIdentExpr(ACall.Args.Items[0]).Name, 'StdErr') then
    begin
      FdStr := '2';
      StartIdx := 1;
    end
    else if SameText(TIdentExpr(ACall.Args.Items[0]).Name, 'StdOut') then
    begin
      FdStr := '1';
      StartIdx := 1;
    end;
  end;

  for I := StartIdx to ACall.Args.Count - 1 do
  begin
    Arg := TASTExpr(ACall.Args.Items[I]);
    Ty := Arg.ResolvedType;
    Val := EmitExpr(Arg);
    if (Ty = nil) or Ty.IsString() then
    begin
      EmitCallVoid('_SysWriteStr', '(%fd: i32 signext, %s: ptr) : void, cc "c"', FdStr + ', ' + Val);
      if ArcBuiltinStrArgOwnsRef(Arg) then
        EmitCallVoid('_StringRelease', '(%p: ptr) : void, cc "c"', Val);
    end
    else if Ty.Kind = tyBoolean then
      EmitCallVoid('_SysWriteBool', '(%fd: i32 signext, %b: i8 zeroext) : void, cc "c"', FdStr + ', ' + CoerceToI8Bool(Val, Ty))
    else if Ty.Kind = tySingle then
      EmitCallVoid('_SysWriteSingle', '(%fd: i32 signext, %v: f32) : void, cc "c"', FdStr + ', ' + Val)
    else if Ty.Kind = tyDouble then
      EmitCallVoid('_SysWriteDouble', '(%fd: i32 signext, %v: f64) : void, cc "c"', FdStr + ', ' + Val)
    else if Ty.Kind = tyUInt64 then
      EmitCallVoid('_SysWriteUInt64', '(%fd: i32 signext, %n: i64) : void, cc "c"', FdStr + ', ' + Val)
    else if (Ty.Kind = tyInt64) or (Ty.Kind = tyUInt32) then
      EmitCallVoid('_SysWriteInt64', '(%fd: i32 signext, %n: i64) : void, cc "c"',
                   FdStr + ', ' + CoerceIntWidth(Val, PirScalarType(Ty), 'i64', IsUnsignedIntType(Ty)))
    else
      EmitCallVoid('_SysWriteInt', '(%fd: i32 signext, %n: i32 signext) : void, cc "c"',
                   FdStr + ', ' + CoerceIntWidth(Val, PirScalarType(Ty), 'i32', IsUnsignedIntType(Ty)));
  end;
  if ANewline then
    EmitCallVoid('_SysWriteNewline', '(%fd: i32 signext) : void, cc "c"', FdStr);
end;

function TCodeGenPIR.EmitBuiltinProcStmt(ACall: TProcCall): Boolean;
var
  A0, A1, A2: TASTExpr;
  Addr, OldVal, NewVal, StepVal, OpTy, HookNm, HookArg, Tmp: string;
  Ty: TTypeDesc;
  ElemSz: Int;
begin
  Result := True;
  if ACall.Args.Count > 0 then A0 := TASTExpr(ACall.Args.Items[0]) else A0 := nil;
  if ACall.Args.Count > 1 then A1 := TASTExpr(ACall.Args.Items[1]) else A1 := nil;
  if ACall.Args.Count > 2 then A2 := TASTExpr(ACall.Args.Items[2]) else A2 := nil;

  if IsBuiltinCall(ACall, 'WriteLn') then
  begin
    EmitWriteCall(ACall, True);
    Exit;
  end;
  if IsBuiltinCall(ACall, 'Write') then
  begin
    EmitWriteCall(ACall, False);
    Exit;
  end;

  { Inc(x [, delta]) / Dec(x [, delta]) }
  if (IsBuiltinCall(ACall, 'Inc') or IsBuiltinCall(ACall, 'Dec')) and (A0 <> nil) then
  begin
    Addr := EmitLValueAddr(A0, Ty);
    if (Ty <> nil) and ((Ty.Kind = tyPointer) or (Ty.Kind = tyPChar)) then
    begin
      OldVal := LoadScalar(Addr, Ty);
      if A1 <> nil then StepVal := CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64)
      else StepVal := '1';
      if IsBuiltinCall(ACall, 'Dec') then
      begin
        Tmp := FW.FreshTmp('ng');
        EmitI(Tmp + ' = neg.i64 ' + StepVal);
        StepVal := Tmp;
      end;
      NewVal := FW.FreshTmp('pi');
      EmitI(NewVal + ' = ptr_add.i64 ' + OldVal + ', ' + StepVal);
      StoreScalar(NewVal, Addr, Ty);
      Exit;
    end;
    OpTy := PirScalarType(Ty);
    OldVal := LoadScalar(Addr, Ty);
    if A1 <> nil then StepVal := CoerceScalar(EmitExpr(A1), A1.ResolvedType, Ty)
    else StepVal := '1';
    NewVal := FW.FreshTmp('id');
    if IsBuiltinCall(ACall, 'Inc') then
      EmitI(NewVal + ' = add.' + OpTy + ' ' + OldVal + ', ' + StepVal)
    else
      EmitI(NewVal + ' = sub.' + OpTy + ' ' + OldVal + ', ' + StepVal);
    StoreScalar(NewVal, Addr, Ty);
    Exit;
  end;

  { SetLength(arr/str, newLen) }
  if IsBuiltinCall(ACall, 'SetLength') and (A0 <> nil) and (A1 <> nil) then
  begin
    Addr := EmitLValueAddr(A0, Ty);
    OldVal := FW.FreshTmp('ov');
    EmitI(OldVal + ' = load.ptr ' + Addr + ', align 8');
    StepVal := CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64);
    if (Ty <> nil) and Ty.IsString() then
    begin
      NewVal := EmitCallVal('_StringSetLength', '(%s: ptr, %n: i64) : ptr, cc "c"', 'ptr',
                            OldVal + ', ' + StepVal);
      EmitStoreManagedScalar(Addr, NewVal, Ty, False, False, False);
    end
    else
    begin
      ElemSz := PirTypeByteSize(TDynArrayTypeDesc(Ty).ElementType);
      HookArg := EmitDynElemHookArg(TDynArrayTypeDesc(Ty).ElementType);
      NewVal := EmitCallVal('_DynArraySetLengthM',
                            '(%p: ptr, %n: i64, %es: i32 signext, %hk: ptr) : ptr, cc "c"', 'ptr',
                            OldVal + ', ' + StepVal + ', ' + IntToStr(ElemSz) + ', ' + HookArg);
      EmitI('store.ptr ' + NewVal + ', ' + Addr + ', align 8');
    end;
    Exit;
  end;

  { Delete(s/arr, idx, count) }
  if IsBuiltinCall(ACall, 'Delete') and (A0 <> nil) and (A1 <> nil) and (A2 <> nil) then
  begin
    Addr := EmitLValueAddr(A0, Ty);
    OldVal := FW.FreshTmp('ov');
    EmitI(OldVal + ' = load.ptr ' + Addr + ', align 8');
    StepVal := CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64);
    Tmp := CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInt64);
    if (Ty <> nil) and Ty.IsString() then
    begin
      NewVal := EmitCallVal('_StringDelete', '(%s: ptr, %i: i64, %c: i64) : ptr, cc "c"', 'ptr',
                            OldVal + ', ' + StepVal + ', ' + Tmp);
      EmitStoreManagedScalar(Addr, NewVal, Ty, False, False, False);
    end
    else
    begin
      ElemSz := PirTypeByteSize(TDynArrayTypeDesc(Ty).ElementType);
      HookArg := EmitDynElemHookArg(TDynArrayTypeDesc(Ty).ElementType);
      NewVal := EmitCallVal('_DynArrayDelete', '(%p: ptr, %i: i64, %c: i64, %es: i32 signext, %hk: ptr) : ptr, cc "c"', 'ptr',
                            OldVal + ', ' + StepVal + ', ' + Tmp + ', ' + IntToStr(ElemSz) + ', ' + HookArg);
      EmitI('store.ptr ' + NewVal + ', ' + Addr + ', align 8');
    end;
    Exit;
  end;

  { Insert(src, dst, idx) on dynamic array }
  if IsBuiltinCall(ACall, 'Insert') and (A0 <> nil) and (A1 <> nil) and (A2 <> nil) then
  begin
    Tmp := EmitExpr(A0);
    Addr := EmitLValueAddr(A1, Ty);
    OldVal := FW.FreshTmp('ov');
    EmitI(OldVal + ' = load.ptr ' + Addr + ', align 8');
    StepVal := CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInt64);
    ElemSz := PirTypeByteSize(TDynArrayTypeDesc(Ty).ElementType);
    HookArg := EmitDynElemHookArg(TDynArrayTypeDesc(Ty).ElementType);
    NewVal := EmitCallVal('_DynArrayInsert', '(%p: ptr, %s: ptr, %i: i64, %es: i32 signext, %hk: ptr) : ptr, cc "c"', 'ptr',
                          OldVal + ', ' + Tmp + ', ' + StepVal + ', ' + IntToStr(ElemSz) + ', ' + HookArg);
    EmitI('store.ptr ' + NewVal + ', ' + Addr + ', align 8');
    Exit;
  end;

  { Include(s, elem) / Exclude(s, elem) with ordinal bounds guard }
  if (IsBuiltinCall(ACall, 'Include') or IsBuiltinCall(ACall, 'Exclude')) and (A0 <> nil) and (A1 <> nil) then
  begin
    Addr := EmitLValueAddr(A0, Ty);
    StepVal := EmitExpr(A1);
    OpTy := PirScalarType(A1.ResolvedType);
    if IntWidthBits(OpTy) > 32 then HookNm := 'i64' else HookNm := 'i32';
    OldVal := CoerceIntWidth(StepVal, OpTy, HookNm, IsUnsignedIntType(A1.ResolvedType));
    Tmp := FW.FreshTmp('sb');
    EmitI(Tmp + ' = cmp_lt_u.' + HookNm + ' ' + OldVal + ', ' + IntToStr(TSetTypeDesc(Ty).BitCount));
    NewVal := FW.FreshLabel('ie_ok');
    HookArg := FW.FreshLabel('ie_dn');
    EmitI('br ' + Tmp + ', ' + NewVal + ', ' + HookArg);
    FBlockTerminated := True;
    EmitL(NewVal);
    if IsJumboSetType(Ty) then
    begin
      StepVal := CoerceIntWidth(OldVal, HookNm, 'i32', True);
      ElemSz := TSetTypeDesc(Ty).RawByteSize();
      if IsBuiltinCall(ACall, 'Include') then
        EmitCallVoid('_SetInclude', '(%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"',
                     Addr + ', ' + StepVal + ', ' + IntToStr(ElemSz))
      else
        EmitCallVoid('_SetExclude', '(%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"',
                     Addr + ', ' + StepVal + ', ' + IntToStr(ElemSz));
    end
    else
    begin
      OpTy := PirScalarType(Ty);
      StepVal := CoerceIntWidth(OldVal, HookNm, OpTy, True);
      OldVal := LoadScalar(Addr, Ty);
      Tmp := FW.FreshTmp('sh');
      EmitI(Tmp + ' = shl.' + OpTy + ' 1, ' + StepVal);
      NewVal := FW.FreshTmp('ns');
      if IsBuiltinCall(ACall, 'Include') then
        EmitI(NewVal + ' = or.' + OpTy + ' ' + OldVal + ', ' + Tmp)
      else
      begin
        StepVal := FW.FreshTmp('nt');
        EmitI(StepVal + ' = not.' + OpTy + ' ' + Tmp);
        EmitI(NewVal + ' = and.' + OpTy + ' ' + OldVal + ', ' + StepVal);
      end;
      StoreScalar(NewVal, Addr, Ty);
    end;
    EmitI('jmp ' + HookArg);
    FBlockTerminated := True;
    EmitL(HookArg);
    Exit;
  end;

  { Memory & OS proc builtins }
  if IsBuiltinCall(ACall, 'FreeMem') and (A0 <> nil) then
  begin
    EmitCallVoid('_BlaiseFreeMem', '(%p: ptr) : void, cc "c"', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'Halt') then
  begin
    if A0 <> nil then StepVal := CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInteger)
    else StepVal := '0';
    EmitCallVoid('_HaltProgram', '(%c: i32 signext) : void, cc "c", noreturn', StepVal);
    EmitI('unreachable');
    FBlockTerminated := True;
    Exit;
  end;
  if IsBuiltinCall(ACall, 'Sleep') and (A0 <> nil) then
  begin
    EmitCallVoid('_Sleep', '(%ms: i32 signext) : void, cc "c"',
                 CoerceScalar(EmitExpr(A0), A0.ResolvedType, FSymTable.TypeInteger));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'Move') and (A0 <> nil) and (A1 <> nil) and (A2 <> nil) then
  begin
    EmitCallVoid('_BlaiseMove', '(%s: ptr, %d: ptr, %n: i64) : void, cc "c"',
                 EmitRawMemPtr(A0) + ', ' + EmitRawMemPtr(A1) + ', ' +
                 CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInt64));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'FillByte') and (A0 <> nil) and (A1 <> nil) and (A2 <> nil) then
  begin
    EmitCallVoid('_BlaiseFillByte', '(%d: ptr, %n: i64, %v: i32 signext) : void, cc "c"',
                 EmitRawMemPtr(A0) + ', ' +
                 CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64) + ', ' +
                 CoerceScalar(EmitExpr(A2), A2.ResolvedType, FSymTable.TypeInteger));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ZeroMem') and (A0 <> nil) and (A1 <> nil) then
  begin
    EmitCallVoid('_BlaiseFillByte', '(%d: ptr, %n: i64, %v: i32 signext) : void, cc "c"',
                 EmitExpr(A0) + ', ' +
                 CoerceScalar(EmitExpr(A1), A1.ResolvedType, FSymTable.TypeInt64) + ', 0');
    Exit;
  end;
  if IsBuiltinCall(ACall, 'WriteFile') and (A0 <> nil) and (A1 <> nil) then
  begin
    EmitCallVoid('_WriteFile', '(%p: ptr, %c: ptr) : void, cc "c"', EmitExpr(A0) + ', ' + EmitExpr(A1));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'AppendFile') and (A0 <> nil) and (A1 <> nil) then
  begin
    EmitCallVoid('_AppendFile', '(%p: ptr, %c: ptr) : void, cc "c"', EmitExpr(A0) + ', ' + EmitExpr(A1));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'DeleteFile') and (A0 <> nil) then
  begin
    EmitCallVoid('_DeleteFile', '(%p: ptr) : void, cc "c"', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'RemoveDir') and (A0 <> nil) then
  begin
    EmitCallVoid('_RemoveDir', '(%p: ptr) : void, cc "c"', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ProcessSetExe') and (A0 <> nil) and (A1 <> nil) then
  begin
    EmitCallVoid('_ProcessSetExe', '(%h: ptr, %e: ptr) : void, cc "c"', EmitExpr(A0) + ', ' + EmitExpr(A1));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ProcessAddArg') and (A0 <> nil) and (A1 <> nil) then
  begin
    EmitCallVoid('_ProcessAddArg', '(%h: ptr, %a: ptr) : void, cc "c"', EmitExpr(A0) + ', ' + EmitExpr(A1));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ProcessExecute') and (A0 <> nil) then
  begin
    EmitCallVoid('_ProcessExecute', '(%h: ptr) : void, cc "c"', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ProcessWaitOnExit') and (A0 <> nil) then
  begin
    EmitCallVoid('_ProcessWaitOnExit', '(%h: ptr) : void, cc "c"', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ProcessFree') and (A0 <> nil) then
  begin
    EmitCallVoid('_ProcessFree', '(%h: ptr) : void, cc "c"', EmitExpr(A0));
    Exit;
  end;
  if IsBuiltinCall(ACall, 'ForceDirectories') and (A0 <> nil) then
  begin
    EmitCallVal('_ForceDirectories', '(%p: ptr) : i32, cc "c", signext', 'i32', EmitExpr(A0));
    Exit;
  end;

  Result := False;
end;

procedure TCodeGenPIR.EmitProcCallStmt(AStmt: TProcCall);
var
  MD: TMethodDecl;
  PT: TProceduralTypeDesc;
  CalleePtr, SelfPtr, FieldPtr, SretBuf, RetVal: string;
begin
  if AStmt.LoweredCall <> nil then
  begin
    EmitStmt(AStmt.LoweredCall);
    Exit;
  end;

  if (AStmt.ResolvedDecl = nil) and (not AStmt.IsIndirectCall) and (not AStmt.IsProcFieldCall) then
  begin
    if EmitBuiltinProcStmt(AStmt) then Exit;
  end;

  if AStmt.IsIndirectCall then
  begin
    PT := TProceduralTypeDesc(AStmt.ResolvedProcType);
    CalleePtr := VarAddr(AStmt.Name, AStmt.IndirectCallIsGlobal, '');
    if not IsFatProcType(PT) then
      CalleePtr := LoadScalar(CalleePtr, PT);
    SretBuf := '';
    if (PT <> nil) and (PT.ReturnType <> nil) and IsAggType(PT.ReturnType) then
      SretBuf := AllocSlot(PirTypeByteSize(PT.ReturnType), PirTypeAlign(PT.ReturnType), 'ds');
    RetVal := EmitProcVarCall(CalleePtr, PT, SretBuf, AStmt.Args);
    if PT <> nil then EmitDiscardCallResult(SretBuf, RetVal, PT.ReturnType);
    Exit;
  end;

  if AStmt.IsProcFieldCall and (AStmt.ProcFieldInfo <> nil) then
  begin
    PT := TProceduralTypeDesc(AStmt.ProcFieldInfo.TypeDesc);
    SelfPtr := LoadSelfPtr();
    if AStmt.ProcFieldInfo.Offset = 0 then FieldPtr := SelfPtr
    else
    begin
      FieldPtr := FW.FreshTmp('fp');
      EmitI(FieldPtr + ' = ptr_add.i64 ' + SelfPtr + ', ' + IntToStr(AStmt.ProcFieldInfo.Offset) + ' [inbounds]');
    end;
    if not IsFatProcType(PT) then FieldPtr := LoadScalar(FieldPtr, PT);
    SretBuf := '';
    if (PT <> nil) and (PT.ReturnType <> nil) and IsAggType(PT.ReturnType) then
      SretBuf := AllocSlot(PirTypeByteSize(PT.ReturnType), PirTypeAlign(PT.ReturnType), 'ds');
    RetVal := EmitProcVarCall(FieldPtr, PT, SretBuf, AStmt.Args);
    if PT <> nil then EmitDiscardCallResult(SretBuf, RetVal, PT.ReturnType);
    Exit;
  end;

  MD := TMethodDecl(AStmt.ResolvedDecl);
  if MD = nil then Exit;
  SelfPtr := '';
  if AStmt.IsImplicitSelfMethod and HasSelfPtr() then
    SelfPtr := LoadSelfPtr();
  SretBuf := '';
  if (MD.ResolvedReturnType <> nil) and IsAggType(MD.ResolvedReturnType) then
    SretBuf := AllocSlot(PirTypeByteSize(MD.ResolvedReturnType), PirTypeAlign(MD.ResolvedReturnType), 'ds');
  RetVal := EmitDirectCall(MD, SelfPtr, '', SretBuf, AStmt.Args,
                           (MD.VTableSlot >= 0) and (SelfPtr <> ''), MD.VTableSlot);
  EmitDiscardCallResult(SretBuf, RetVal, MD.ResolvedReturnType);
end;

procedure TCodeGenPIR.EmitMethodCallStmt(AStmt: TMethodCallStmt);
var
  BasePtr, SlotAddr, ObjPtr, ItabPtr, Tmp, FieldPtr, SretBuf, RetVal: string;
  MD: TMethodDecl;
  ITD: TInterfaceTypeDesc;
  PT: TProceduralTypeDesc;
  DummyTy: TTypeDesc;
  MIdx: Int;
  RecvOwned: Boolean;
begin
  if AStmt.LoweredCall <> nil then
  begin
    EmitStmt(AStmt.LoweredCall);
    Exit;
  end;

  { Obj.Free() -> release and nil the slot so scope-exit ARC does not double-free }
  if SameText(AStmt.Name, 'Free') and (AStmt.Args.Count = 0) and (not AStmt.IsStaticCall) then
  begin
    if (AStmt.ObjExpr <> nil) and
       (ArcIsArrayElemSlot(AStmt.ObjExpr) or
        (AStmt.ObjExpr is TIdentExpr) or
        ((AStmt.ObjExpr is TFieldAccessExpr) and
         (TFieldAccessExpr(AStmt.ObjExpr).ResolvedMethod = nil))) then
    begin
      SlotAddr := EmitLValueAddr(AStmt.ObjExpr, DummyTy);
      EmitReleaseAt(SlotAddr, FSymTable.FindType('TObject'), True);
      Exit;
    end;
    if (AStmt.ObjExpr = nil) and (AStmt.ObjectName <> '') then
    begin
      if AStmt.IsImplicitSelf and (AStmt.ImplicitBaseInfo <> nil) then
      begin
        BasePtr := LoadSelfPtr();
        if AStmt.ImplicitBaseInfo.Offset <> 0 then
        begin
          SlotAddr := FW.FreshTmp('fp');
          EmitI(SlotAddr + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AStmt.ImplicitBaseInfo.Offset) + ' [inbounds]');
        end
        else
          SlotAddr := BasePtr;
      end
      else
        SlotAddr := VarAddr(AStmt.ObjectName, AStmt.IsGlobal, '');
      EmitReleaseAt(SlotAddr, FSymTable.FindType('TObject'), True);
      Exit;
    end;
    ObjPtr := EmitReceiverPtr(AStmt.ObjectName, AStmt.ObjExpr, AStmt.IsGlobal, AStmt.IsVarParam,
                              AStmt.IsImplicitSelf, AStmt.ImplicitBaseInfo, AStmt.ResolvedClassType);
    EmitCallVoid('_ClassFree', '(%p: ptr) : void, cc "c"', ObjPtr);
    Exit;
  end;

  SretBuf := '';
  if (AStmt.ResolvedReturnTypeDesc <> nil) and IsAggType(AStmt.ResolvedReturnTypeDesc) then
    SretBuf := AllocSlot(PirTypeByteSize(AStmt.ResolvedReturnTypeDesc), PirTypeAlign(AStmt.ResolvedReturnTypeDesc), 'ds');

  if AStmt.IsStaticCall then
  begin
    MD := TMethodDecl(AStmt.ResolvedMethod);
    RetVal := EmitDirectCall(MD, '', '', SretBuf, AStmt.Args, False, -1);
    EmitDiscardCallResult(SretBuf, RetVal, AStmt.ResolvedReturnTypeDesc);
    Exit;
  end;

  BasePtr := EmitReceiverPtr(AStmt.ObjectName, AStmt.ObjExpr, AStmt.IsGlobal, AStmt.IsVarParam,
                             AStmt.IsImplicitSelf, AStmt.ImplicitBaseInfo, AStmt.ResolvedClassType);
  RecvOwned := False;
  if (AStmt.ObjExpr <> nil) and (AStmt.ObjExpr.ResolvedType <> nil) then
  begin
    if AStmt.ObjExpr.ResolvedType.Kind = tyClass then
      RecvOwned := ArcExprOwnsRef(AStmt.ObjExpr)
    else if IsAggType(AStmt.ObjExpr.ResolvedType) and
            AggExprOwnsRef(AStmt.ObjExpr, AStmt.ObjExpr.ResolvedType) and
            (ArcScopeExitReleaseKind(AStmt.ObjExpr.ResolvedType) <> arkNone) then
      RecvOwned := True;
  end;

  if AStmt.IsProcFieldCall and (AStmt.ProcFieldInfo <> nil) then
  begin
    PT := TProceduralTypeDesc(AStmt.ResolvedProcType);
    if AStmt.ProcFieldInfo.Offset = 0 then FieldPtr := BasePtr
    else
    begin
      FieldPtr := FW.FreshTmp('fp');
      EmitI(FieldPtr + ' = ptr_add.i64 ' + BasePtr + ', ' + IntToStr(AStmt.ProcFieldInfo.Offset) + ' [inbounds]');
    end;
    if not IsFatProcType(PT) then FieldPtr := LoadScalar(FieldPtr, PT);
    RetVal := EmitProcVarCall(FieldPtr, PT, SretBuf, AStmt.Args);
    EmitDiscardCallResult(SretBuf, RetVal, AStmt.ResolvedReturnTypeDesc);
    if RecvOwned then
    begin
      if AStmt.ObjExpr.ResolvedType.Kind = tyClass then EmitReleaseVal(BasePtr, AStmt.ObjExpr.ResolvedType)
      else EmitReleaseAt(BasePtr, AStmt.ObjExpr.ResolvedType, False);
    end;
    Exit;
  end;

  if (AStmt.ResolvedClassType <> nil) and (AStmt.ResolvedClassType.Kind = tyInterface) then
  begin
    ITD := TInterfaceTypeDesc(AStmt.ResolvedClassType);
    MIdx := ITD.MethodIndex(AStmt.Name);
    ObjPtr := FW.FreshTmp('io');
    EmitI(ObjPtr + ' = load.ptr ' + BasePtr + ', align 8');
    Tmp := FW.FreshTmp('itp');
    EmitI(Tmp + ' = ptr_add.i64 ' + BasePtr + ', 8 [inbounds]');
    ItabPtr := FW.FreshTmp('it');
    EmitI(ItabPtr + ' = load.ptr ' + Tmp + ', align 8');
    RetVal := EmitDirectCall(nil, ObjPtr, '', SretBuf, AStmt.Args, False, -1, ItabPtr, MIdx, ITD, MIdx);
    EmitDiscardCallResult(SretBuf, RetVal, AStmt.ResolvedReturnTypeDesc);
    if RecvOwned then
      EmitReleaseAt(BasePtr, AStmt.ObjExpr.ResolvedType, False);
    Exit;
  end;

  MD := TMethodDecl(AStmt.ResolvedMethod);
  if MD = nil then Exit;
  RetVal := EmitDirectCall(MD, BasePtr, '', SretBuf, AStmt.Args, MD.VTableSlot >= 0, MD.VTableSlot);
  EmitDiscardCallResult(SretBuf, RetVal, AStmt.ResolvedReturnTypeDesc);
  if RecvOwned then
  begin
    if AStmt.ObjExpr.ResolvedType.Kind = tyClass then EmitReleaseVal(BasePtr, AStmt.ObjExpr.ResolvedType)
    else EmitReleaseAt(BasePtr, AStmt.ObjExpr.ResolvedType, False);
  end;
end;

procedure TCodeGenPIR.EmitInheritedCallStmt(AStmt: TInheritedCallStmt);
var
  SelfPtr, SretBuf, RetVal: string;
  MD: TMethodDecl;
begin
  MD := TMethodDecl(AStmt.ResolvedMethod);
  if MD = nil then Exit;
  SelfPtr := LoadSelfPtr();
  SretBuf := '';
  if (MD.ResolvedReturnType <> nil) and IsAggType(MD.ResolvedReturnType) then
    SretBuf := AllocSlot(PirTypeByteSize(MD.ResolvedReturnType), PirTypeAlign(MD.ResolvedReturnType), 'ds');
  RetVal := EmitDirectCall(MD, SelfPtr, '', SretBuf, AStmt.Args, False, -1);
  EmitDiscardCallResult(SretBuf, RetVal, MD.ResolvedReturnType);
end;

procedure TCodeGenPIR.EmitStmt(AStmt: TASTStmt);
var
  LF: TLoopFrame;
  EC: TExprCallStmt;
begin
  if AStmt = nil then Exit;
  EmitLoc(AStmt.Line, AStmt.Col);

  if AStmt is TCompoundStmt then EmitCompoundStmt(TCompoundStmt(AStmt))
  else if AStmt is TAssignment then EmitAssignment(TAssignment(AStmt))
  else if AStmt is TFieldAssignment then EmitFieldAssignment(TFieldAssignment(AStmt))
  else if AStmt is TStaticSubscriptAssign then EmitStaticSubscriptAssign(TStaticSubscriptAssign(AStmt))
  else if AStmt is TPointerWriteStmt then EmitPointerWriteStmt(TPointerWriteStmt(AStmt))
  else if AStmt is TIfStmt then EmitIfStmt(TIfStmt(AStmt))
  else if AStmt is TWhileStmt then EmitWhileStmt(TWhileStmt(AStmt))
  else if AStmt is TRepeatStmt then EmitRepeatStmt(TRepeatStmt(AStmt))
  else if AStmt is TForStmt then EmitForStmt(TForStmt(AStmt))
  else if AStmt is TForInStmt then EmitForInStmt(TForInStmt(AStmt))
  else if AStmt is TCaseStmt then EmitCaseStmt(TCaseStmt(AStmt))
  else if AStmt is TTryFinallyStmt then EmitTryFinallyStmt(TTryFinallyStmt(AStmt))
  else if AStmt is TTryExceptStmt then EmitTryExceptStmt(TTryExceptStmt(AStmt))
  else if AStmt is TRaiseStmt then EmitRaiseStmt(TRaiseStmt(AStmt))
  else if AStmt is TExitStmt then EmitExitStmt(TExitStmt(AStmt))
  else if AStmt is TVarDeclStmt then EmitVarDeclStmt(TVarDeclStmt(AStmt))
  else if AStmt is TProcCall then EmitProcCallStmt(TProcCall(AStmt))
  else if AStmt is TMethodCallStmt then EmitMethodCallStmt(TMethodCallStmt(AStmt))
  else if AStmt is TInheritedCallStmt then EmitInheritedCallStmt(TInheritedCallStmt(AStmt))
  else if AStmt is TExprCallStmt then
  begin
    EC := TExprCallStmt(AStmt);
    if EC.Call <> nil then
    begin
      if (EC.Call.ResolvedType <> nil) and IsAggType(EC.Call.ResolvedType) then
      begin
        if AggExprOwnsRef(EC.Call, EC.Call.ResolvedType) then
          EmitReleaseAt(EmitExpr(EC.Call), EC.Call.ResolvedType, False)
        else
          EmitExpr(EC.Call);
      end
      else if (EC.Call.ResolvedType <> nil) and ArcExprOwnsRef(EC.Call) then
        EmitReleaseVal(EmitExpr(EC.Call), EC.Call.ResolvedType)
      else
        EmitExpr(EC.Call);
    end;
  end
  else if AStmt is TBreakStmt then
  begin
    if (FLoops <> nil) and (FLoops.Count > 0) then
    begin
      LF := TLoopFrame(FLoops.Items[FLoops.Count - 1]);
      EmitExcUnwindTo(LF.TryDepth);
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + LF.BreakLabel);
        FBlockTerminated := True;
      end;
    end;
  end
  else if AStmt is TContinueStmt then
  begin
    if (FLoops <> nil) and (FLoops.Count > 0) then
    begin
      LF := TLoopFrame(FLoops.Items[FLoops.Count - 1]);
      EmitExcUnwindTo(LF.TryDepth);
      if not FBlockTerminated then
      begin
        EmitI('jmp ' + LF.ContinueLabel);
        FBlockTerminated := True;
      end;
    end;
  end
  else if AStmt is TAsmStmt then
    raise EPIRCodeGenError.Create('Inline `asm` blocks are not supported by PIR v1.0.0 (docs/PIR.md §1.3)')
  else
    raise EPIRCodeGenError.Create('Unsupported statement node: ' + AStmt.ClassName);
end;

{ ------------------------------------------------------------------ }
{ ICodeGen entry points                                               }
{ ------------------------------------------------------------------ }

procedure TCodeGenPIR.Generate(AProg: TProgram);
begin
  ResetModuleState();
  if AProg.SymbolTable <> nil then
    FSymTable := AProg.SymbolTable;
  AppendProgram(AProg);
end;

procedure TCodeGenPIR.GenerateUnit(AUnit: TUnit);
begin
  ResetModuleState();
  if AUnit.SymbolTable <> nil then
    FSymTable := AUnit.SymbolTable;
  AppendUnit(AUnit);
end;

procedure TCodeGenPIR.AppendUnit(AUnit: TUnit);
var
  I: Int;
  TD: TTypeDecl;
  Desc: TTypeDesc;
  MD: TMethodDecl;
  SavedSymTable: TSymbolTable;
begin
  if AUnit = nil then Exit;
  SavedSymTable := FSymTable;
  if AUnit.SymbolTable <> nil then
    FSymTable := AUnit.SymbolTable;
  FCurrentUnitName := AUnit.Name;
  try
    if (AUnit.SourceFile <> '') and FEmitLocs then
      FSourceFileId := FW.AddSourceFile(AUnit.SourceFile);

    EmitSystemClassDefs();
    EmitExternalDecls(AUnit.IntfBlock);
    EmitExternalDecls(AUnit.ImplBlock);
    EmitBlockTypesAndData(AUnit.IntfBlock, False);
    EmitBlockTypesAndData(AUnit.ImplBlock, False);
    EmitGlobalVars(AUnit.IntfBlock, True);
    EmitGlobalVars(AUnit.ImplBlock, False);

    { Emit class and record methods declared in interface and implementation }
    if AUnit.IntfBlock <> nil then
      for I := 0 to AUnit.IntfBlock.TypeDecls.Count - 1 do
      begin
        TD := TTypeDecl(AUnit.IntfBlock.TypeDecls.Items[I]);
        Desc := TTypeDesc(TD.ResolvedDesc);
        if (Desc = nil) and (FSymTable <> nil) then Desc := FSymTable.FindType(TD.Name);
        if (TD.Def is TClassTypeDef) and (Desc <> nil) and (Desc.Kind = tyClass) then
          EmitClassMethods(TRecordTypeDesc(Desc), TClassTypeDef(TD.Def), False)
        else if (TD.Def is TRecordTypeDef) and (Desc <> nil) and (Desc.Kind = tyRecord) then
          EmitRecordMethods(TRecordTypeDesc(Desc), TRecordTypeDef(TD.Def), False);
      end;
    if AUnit.ImplBlock <> nil then
      for I := 0 to AUnit.ImplBlock.TypeDecls.Count - 1 do
      begin
        TD := TTypeDecl(AUnit.ImplBlock.TypeDecls.Items[I]);
        Desc := TTypeDesc(TD.ResolvedDesc);
        if (Desc = nil) and (FSymTable <> nil) then Desc := FSymTable.FindType(TD.Name);
        if (TD.Def is TClassTypeDef) and (Desc <> nil) and (Desc.Kind = tyClass) then
          EmitClassMethods(TRecordTypeDesc(Desc), TClassTypeDef(TD.Def), False)
        else if (TD.Def is TRecordTypeDef) and (Desc <> nil) and (Desc.Kind = tyRecord) then
          EmitRecordMethods(TRecordTypeDesc(Desc), TRecordTypeDef(TD.Def), False);
      end;

    { Emit standalone unit routines }
    if AUnit.ImplBlock <> nil then
      for I := 0 to AUnit.ImplBlock.ProcDecls.Count - 1 do
      begin
        MD := TMethodDecl(AUnit.ImplBlock.ProcDecls.Items[I]);
        if (MD.Body <> nil) and (not MD.IsExternal) and (MD.TypeParams = nil) then
          EmitFunctionDef(MD, nil,
            SameText(AUnit.Name, 'runtime.arc') or
            SameText(AUnit.Name, 'runtime.str') or
            SameText(AUnit.Name, 'runtime.mem') or
            SameText(AUnit.Name, 'runtime.set') or
            SameText(AUnit.Name, 'runtime.exc') or
            SameText(AUnit.Name, 'runtime.thread'));
      end;

    EmitGenericInstances(AUnit.GenericInstances, AUnit.GenericRecordInstances,
                         AUnit.GenericIntfInstances, AUnit.GenericFuncInstances,
                         AUnit.GenericMethodInstances);

    EmitUnitInitFini(AUnit);
  finally
    FCurrentUnitName := '';
    FSymTable := SavedSymTable;
  end;
end;

procedure TCodeGenPIR.AppendProgram(AProg: TProgram);
var
  I: Int;
  TD: TTypeDecl;
  Desc: TTypeDesc;
  MD: TMethodDecl;
begin
  if AProg = nil then Exit;
  if AProg.SymbolTable <> nil then
    FSymTable := AProg.SymbolTable;
  FProgramName := AProg.Name;
  FCurrentUnitName := '';
  if (FSourceFilePath <> '') and FEmitLocs then
    FSourceFileId := FW.AddSourceFile(FSourceFilePath);

  EmitSystemClassDefs();
  EmitExternalDecls(AProg.Block);
  EmitBlockTypesAndData(AProg.Block, False);
  EmitGlobalVars(AProg.Block, False);

  if AProg.Block <> nil then
  begin
    for I := 0 to AProg.Block.TypeDecls.Count - 1 do
    begin
      TD := TTypeDecl(AProg.Block.TypeDecls.Items[I]);
      Desc := TTypeDesc(TD.ResolvedDesc);
      if (Desc = nil) and (FSymTable <> nil) then Desc := FSymTable.FindType(TD.Name);
      if (TD.Def is TClassTypeDef) and (Desc <> nil) and (Desc.Kind = tyClass) then
        EmitClassMethods(TRecordTypeDesc(Desc), TClassTypeDef(TD.Def), False)
      else if (TD.Def is TRecordTypeDef) and (Desc <> nil) and (Desc.Kind = tyRecord) then
        EmitRecordMethods(TRecordTypeDesc(Desc), TRecordTypeDef(TD.Def), False);
    end;

    for I := 0 to AProg.Block.ProcDecls.Count - 1 do
    begin
      MD := TMethodDecl(AProg.Block.ProcDecls.Items[I]);
      if (MD.Body <> nil) and (not MD.IsExternal) and (MD.TypeParams = nil) then
        EmitFunctionDef(MD, nil, False);
    end;
  end;

  EmitGenericInstances(AProg.GenericInstances, AProg.GenericRecordInstances,
                       AProg.GenericIntfInstances, AProg.GenericFuncInstances,
                       AProg.GenericMethodInstances);

  EmitMainFunction(AProg);
end;

end.
