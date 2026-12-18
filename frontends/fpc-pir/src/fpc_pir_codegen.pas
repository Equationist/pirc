{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit fpc_pir_codegen;

{$mode objfpc}
{$H+}

{ Post-pass_1 FPC tnode AST + TAsmList -> PIR v1.0.0 HIR code generator.
  Invoked from pass_2.do_secondpass (for every procedure body) and from
  agpir.TPirAssembler.WriteAsmList / MakeObject (for static globals, typed
  constants, VMTs, RTTI, and module finalization). }

interface

uses
  SysUtils,
  globtype, globals, verbose, cclasses, constexp, compinnr,
  symconst, symtype, symbase, symdef, symsym, symtable, defutil, defcmp,
  node, nbas, ncon, nld, nmem, nadd, nmat, ncnv, ncal, nflw, nset, ninl, ncgrtti,
  procinfo, fmodule, ppu, aasmbase, aasmtai, aasmdata,
  fpc_pir_writer, fpc_pir_types;

type
  TPirVal = record
    Reg: AnsiString;
    PirTy: AnsiString;
    Def: tdef;
    IsAddr: Boolean;
    Align: Int64;
  end;

  TSymSlotEntry = record
    Sym: Pointer;
    SlotReg: AnsiString;
    Def: tdef;
    IsByRefPtr: Boolean; { slot holds a pointer to the actual storage }
    FrameOff: Int64;     { offset inside nested parentfp frame, or -1 }
  end;

  TTempSlotEntry = record
    TempNode: Pointer;
    SlotReg: AnsiString;
    Def: tdef;
  end;

  TLabelEntry = record
    LabSym: Pointer;
    LabName: AnsiString;
    TryDepth: LongInt;
  end;

  TTryKind = (tkTryExcept, tkTryFinally);
  TUnwindKind = (ukJump, ukExitProc);

  TTryFrameEntry = record
    Kind: TTryKind;
    ActionSlot: AnsiString;
    LblFin: AnsiString;
    InTryBody: Boolean;
  end;

  TPendingExitEntry = record
    FrameIdx: LongInt;
    ActionCode: LongInt;
    Kind: TUnwindKind;
    TargetLbl: AnsiString;
    TargetDepth: LongInt;
  end;

  TPirCodeGen = class
  private
    FW: TPirWriter;
    FTargetTriple: AnsiString;
    FEnabled: Boolean;
    FCombinedMode: Boolean;
    FDumpAst: Boolean;
    FOutDir: AnsiString;
    FMainPirPath: AnsiString;
    FHasError: Boolean;
    FCurModule: Pointer;

    { Per-module emitted symbol sets }
    FDefinedProcs: TPirHashMap;
    FUnitPirFiles: array of AnsiString;
    FUnitInitProcs: array of AnsiString;
    FUnitFiniProcs: array of AnsiString;
    FMainProcSym: AnsiString;

    { Per-procedure lowering state }
    FCurPI: tprocinfo;
    FCurPD: tprocdef;
    FEntryBuf: TPirBuf;
    FBodyBuf: TPirBuf;
    FCurTerm: Boolean;
    FCurHasSret: Boolean;
    FCurRetDef: tdef;
    FCurRetSlot: AnsiString;
    FCurSelfSlot: AnsiString;
    FCurParentFpSlot: AnsiString;
    FCurFrameSlot: AnsiString;
    FCurFrameSize: Int64;

    FSyms: array of TSymSlotEntry;
    FSymCount: LongInt;
    FTemps: array of TTempSlotEntry;
    FTempCount: LongInt;
    FLabels: array of TLabelEntry;
    FLabelCount: LongInt;

    FLoopBreak: array[0..63] of AnsiString;
    FLoopCont: array[0..63] of AnsiString;
    FLoopTryDepth: array[0..63] of LongInt;
    FLoopDepth: LongInt;
    FTryStack: array[0..63] of TTryFrameEntry;
    FTryStackLen: LongInt;
    FPendingExits: array of TPendingExitEntry;
    FPendingExitCount: LongInt;
    FExcObjSlots: array[0..63] of AnsiString;
    FExcObjDepth: LongInt;
    FExitLabels: array[0..63] of AnsiString;
    FExitTryDepth: array[0..63] of LongInt;
    FExitDepth: LongInt;

    procedure EmitEntry(const S: AnsiString);
    procedure EmitBody(const S: AnsiString);
    procedure EmitLabel(const L: AnsiString);
    procedure EmitJmp(const L: AnsiString);
    procedure EmitBr(const Cond, LTrue, LFalse: AnsiString);
    procedure EmitUnreachable;
    function EmitAlloca(Sz, Al: Int64): AnsiString;
    function EmitPtrAdd(const BaseReg: AnsiString; Off: Int64): AnsiString;
    function EmitPtrAddReg(const BaseReg, OffReg: AnsiString): AnsiString;
    procedure EmitZeroInit(const PtrReg: AnsiString; Sz, Al: Int64);
    procedure EmitCopyMem(const DstReg, SrcReg: AnsiString; Sz, Al: Int64);

    function FindSymSlot(Sym: Pointer): LongInt;
    procedure AddSymSlot(Sym: Pointer; const SlotReg: AnsiString; Def: tdef;
                         IsByRef: Boolean; FrameOff: Int64);
    function FindTempSlot(TN: Pointer): LongInt;
    procedure AddTempSlot(TN: Pointer; const SlotReg: AnsiString; Def: tdef);
    function GetOrCreateLabel(LabSym: Pointer): AnsiString;
    function GetLabelTryDepth(LabSym: Pointer): LongInt;
    procedure SetLabelTryDepth(LabSym: Pointer; Depth: LongInt);
    procedure ScanLabelTryDepths(N: tnode; Depth: LongInt);
    function RegisterPendingExit(FrameIdx: LongInt; Kind: TUnwindKind;
                                 const TargetLbl: AnsiString; TargetDepth: LongInt): LongInt;
    procedure EmitUnwindJump(Kind: TUnwindKind; const TargetLbl: AnsiString; TargetDepth: LongInt);

    function EnsureExternProc(PD: tprocdef): AnsiString;
    procedure EnsureRtExtern(const Sym, DeclLine: AnsiString);

    function MakeVal(const Reg, PirTy: AnsiString; Def: tdef; IsAddr: Boolean): TPirVal;
    function MakeAddrVal(const Reg: AnsiString; Def: tdef; EffAlign: Int64): TPirVal;
    function MakeVoidVal: TPirVal;
    function MakeZeroVal(Def: tdef): TPirVal;

    function CoerceScalar(const V: TPirVal; const DstPirTy: AnsiString;
                          DstSigned: Boolean; DstDef: tdef): TPirVal;
    function CoerceToDef(const V: TPirVal; DstDef: tdef): TPirVal;
    function ToBoolI8(const V: TPirVal): AnsiString;
    function LoadFromAddr(const PtrReg: AnsiString; Def: tdef): TPirVal;
    function LoadFromAddrAlign(const PtrReg: AnsiString; Def: tdef; EffAlign: Int64): TPirVal;
    procedure StoreToAddr(const PtrReg: AnsiString; DstDef: tdef; const V: TPirVal);
    procedure StoreToAddrAlign(const PtrReg: AnsiString; DstDef: tdef; const V: TPirVal; EffAlign: Int64);
    procedure EmitReturnValue;

    function EmitAddr(N: tnode): TPirVal;
    function EmitExpr(N: tnode): TPirVal;
    procedure EmitStmt(N: tnode);

    function EmitLoadNode(N: tloadnode; WantAddr: Boolean): TPirVal;
    function EmitSubscriptNode(N: tsubscriptnode; WantAddr: Boolean): TPirVal;
    function EmitVecNode(N: tvecnode; WantAddr: Boolean): TPirVal;
    function EmitTypeConvNode(N: ttypeconvnode): TPirVal;
    function EmitBinOpNode(N: tbinarynode): TPirVal;
    function EmitCallNode(N: tcallnode): TPirVal;
    function EmitInlineNode(N: tinlinenode): TPirVal;
    procedure EmitCaseNode(N: tcasenode);
    procedure EmitTryExceptNode(N: ttryexceptnode);
    procedure EmitTryFinallyNode(N: ttryfinallynode);
    procedure EmitRaiseNode(N: traisenode);

    procedure EmitAsmListData(List: TAsmList; IsReadOnly: Boolean);
    procedure CollectUnitInitFini(M: tmodule);
    procedure EmitMainWrapper(M: tmodule);
  public
    constructor Create;
    destructor Destroy; override;

    procedure ResetAll;
    procedure BeginModule(M: tmodule);
    procedure EmitProcedure(PI: tprocinfo; Body: tnode);
    procedure EmitIntfWrapper(PD: tprocdef; const LabelName: AnsiString; IOffset: LongInt);
    procedure EmitModuleData(M: tmodule);
    procedure FinishModule(M: tmodule);

    function GetCombinedPir: AnsiString;
    function WriteCombinedPir(const Path: AnsiString): Boolean;
    function UnitPirCount: LongInt;
    function GetUnitPirFile(Idx: LongInt): AnsiString;

    property TargetTriple: AnsiString read FTargetTriple write FTargetTriple;
    property Enabled: Boolean read FEnabled write FEnabled;
    property CombinedMode: Boolean read FCombinedMode write FCombinedMode;
    property DumpAst: Boolean read FDumpAst write FDumpAst;
    property OutDir: AnsiString read FOutDir write FOutDir;
    property MainPirPath: AnsiString read FMainPirPath write FMainPirPath;
    property HasError: Boolean read FHasError write FHasError;
  end;

var
  PirCG: TPirCodeGen;

implementation

{ ---- Helpers for TPirCodeGen ---- }

constructor TPirCodeGen.Create;
begin
  inherited Create;
  FW := TPirWriter.Create;
  FTargetTriple := '';
  FEnabled := False;
  FCombinedMode := False;
  FDumpAst := False;
  FOutDir := '.';
  FMainPirPath := '';
  FHasError := False;
  FCurModule := nil;
  PirBufInit(FEntryBuf, 4096);
  PirBufInit(FBodyBuf, 16384);
  FSymCount := 0;
  FTempCount := 0;
  FLabelCount := 0;
  FLoopDepth := 0;
  FTryStackLen := 0;
  FPendingExitCount := 0;
  FExcObjDepth := 0;
  FExitDepth := 0;
end;

destructor TPirCodeGen.Destroy;
begin
  PirBufFree(FEntryBuf);
  PirBufFree(FBodyBuf);
  FW.Free;
  inherited Destroy;
end;

procedure TPirCodeGen.ResetAll;
begin
  FW.Reset;
  FW.SetTargetTriple(FTargetTriple);
  FHasError := False;
  FCurModule := nil;
  SetLength(FUnitPirFiles, 0);
  SetLength(FUnitInitProcs, 0);
  SetLength(FUnitFiniProcs, 0);
  FMainProcSym := '';
  FDefinedProcs.Count := 0;
  FDefinedProcs.Cap := 0;
  SetLength(FDefinedProcs.Slots, 0);
end;

procedure TPirCodeGen.BeginModule(M: tmodule);
begin
  if not FEnabled then Exit;
  FCurModule := Pointer(M);
  if not FCombinedMode then
  begin
    FW.Reset;
    FW.SetTargetTriple(FTargetTriple);
    FDefinedProcs.Count := 0;
    FDefinedProcs.Cap := 0;
    SetLength(FDefinedProcs.Slots, 0);
  end;
end;

procedure TPirCodeGen.EmitEntry(const S: AnsiString);
begin
  PirBufPutLn(FEntryBuf, S);
end;

procedure TPirCodeGen.EmitBody(const S: AnsiString);
begin
  if FCurTerm then
  begin
    { Start an unreachable dead block to keep PIR SSA well-formed }
    EmitLabel(FW.FreshLabel('Ldead_'));
  end;
  PirBufPutLn(FBodyBuf, S);
end;

procedure TPirCodeGen.EmitLabel(const L: AnsiString);
begin
  if not FCurTerm then
    PirBufPutLn(FBodyBuf, '    jmp ' + L);
  PirBufPutLn(FBodyBuf, L + ':');
  FCurTerm := False;
end;

procedure TPirCodeGen.EmitJmp(const L: AnsiString);
begin
  if FCurTerm then Exit;
  PirBufPutLn(FBodyBuf, '    jmp ' + L);
  FCurTerm := True;
end;

procedure TPirCodeGen.EmitBr(const Cond, LTrue, LFalse: AnsiString);
begin
  if FCurTerm then Exit;
  PirBufPutLn(FBodyBuf, '    br ' + Cond + ', ' + LTrue + ', ' + LFalse);
  FCurTerm := True;
end;

procedure TPirCodeGen.EmitUnreachable;
begin
  if FCurTerm then Exit;
  PirBufPutLn(FBodyBuf, '    unreachable');
  FCurTerm := True;
end;

function TPirCodeGen.EmitAlloca(Sz, Al: Int64): AnsiString;
begin
  if Sz < 1 then Sz := 1;
  if Al < 1 then Al := 1;
  if Al > 8 then Al := 8;
  Result := FW.FreshTmp('s');
  EmitEntry('    ' + Result + ' = alloca.ptr ' + IntToStr(Sz) + ', align ' + IntToStr(Al));
end;

function TPirCodeGen.EmitPtrAdd(const BaseReg: AnsiString; Off: Int64): AnsiString;
begin
  if Off = 0 then Exit(BaseReg);
  Result := FW.FreshTmp('p');
  EmitBody('    ' + Result + ' = ptr_add.i64 ' + BaseReg + ', ' + IntToStr(Off));
end;

function TPirCodeGen.EmitPtrAddReg(const BaseReg, OffReg: AnsiString): AnsiString;
begin
  Result := FW.FreshTmp('p');
  EmitBody('    ' + Result + ' = ptr_add.i64 ' + BaseReg + ', ' + OffReg);
end;

procedure TPirCodeGen.EmitZeroInit(const PtrReg: AnsiString; Sz, Al: Int64);
begin
  if Sz <= 0 then Exit;
  if Al < 1 then Al := 1;
  if Al > 8 then Al := 8;
  if (Sz = 1) then EmitBody('    store.i8 0, ' + PtrReg + ', align 1')
  else if (Sz = 2) and (Al >= 2) then EmitBody('    store.i16 0, ' + PtrReg + ', align 2')
  else if (Sz = 4) and (Al >= 4) then EmitBody('    store.i32 0, ' + PtrReg + ', align 4')
  else if (Sz = 8) and (Al >= 8) then EmitBody('    store.i64 0, ' + PtrReg + ', align 8')
  else EmitBody('    memset ' + PtrReg + ', 0, ' + IntToStr(Sz) + ', align ' + IntToStr(Al));
end;

procedure TPirCodeGen.EmitCopyMem(const DstReg, SrcReg: AnsiString; Sz, Al: Int64);
begin
  if Sz <= 0 then Exit;
  if Al < 1 then Al := 1;
  if Al > 8 then Al := 8;
  EmitBody('    memcpy ' + DstReg + ', ' + SrcReg + ', ' + IntToStr(Sz) + ', align ' + IntToStr(Al));
end;

function TPirCodeGen.FindSymSlot(Sym: Pointer): LongInt;
var
  I: LongInt;
begin
  for I := 0 to FSymCount - 1 do
    if FSyms[I].Sym = Sym then Exit(I);
  Result := -1;
end;

procedure TPirCodeGen.AddSymSlot(Sym: Pointer; const SlotReg: AnsiString; Def: tdef;
                                 IsByRef: Boolean; FrameOff: Int64);
var
  NewCap: LongInt;
begin
  if FSymCount >= Length(FSyms) then
  begin
    NewCap := Length(FSyms) * 2;
    if NewCap < 32 then NewCap := 32;
    SetLength(FSyms, NewCap);
  end;
  FSyms[FSymCount].Sym := Sym;
  FSyms[FSymCount].SlotReg := SlotReg;
  FSyms[FSymCount].Def := Def;
  FSyms[FSymCount].IsByRefPtr := IsByRef;
  FSyms[FSymCount].FrameOff := FrameOff;
  FSymCount := FSymCount + 1;
end;

function TPirCodeGen.FindTempSlot(TN: Pointer): LongInt;
var
  I: LongInt;
begin
  for I := 0 to FTempCount - 1 do
    if FTemps[I].TempNode = TN then Exit(I);
  Result := -1;
end;

procedure TPirCodeGen.AddTempSlot(TN: Pointer; const SlotReg: AnsiString; Def: tdef);
var
  NewCap: LongInt;
begin
  if FTempCount >= Length(FTemps) then
  begin
    NewCap := Length(FTemps) * 2;
    if NewCap < 32 then NewCap := 32;
    SetLength(FTemps, NewCap);
  end;
  FTemps[FTempCount].TempNode := TN;
  FTemps[FTempCount].SlotReg := SlotReg;
  FTemps[FTempCount].Def := Def;
  FTempCount := FTempCount + 1;
end;

function AlignPow2Of(Off: Int64): Int64;
var
  A: Int64;
begin
  if Off = 0 then Exit(8);
  if Off < 0 then Off := -Off;
  A := 1;
  while (A < 8) and ((Off and A) = 0) do
    A := A shl 1;
  Result := A;
end;

function MinAlign(A, B: Int64): Int64;
begin
  if A < 1 then A := 1;
  if B < 1 then B := 1;
  if A < B then Result := A else Result := B;
  if Result > 8 then Result := 8;
end;

function TPirCodeGen.GetOrCreateLabel(LabSym: Pointer): AnsiString;
var
  I, NewCap: LongInt;
begin
  for I := 0 to FLabelCount - 1 do
    if FLabels[I].LabSym = LabSym then Exit(FLabels[I].LabName);
  Result := FW.FreshLabel('Lusr_');
  if FLabelCount >= Length(FLabels) then
  begin
    NewCap := Length(FLabels) * 2;
    if NewCap < 16 then NewCap := 16;
    SetLength(FLabels, NewCap);
  end;
  FLabels[FLabelCount].LabSym := LabSym;
  FLabels[FLabelCount].LabName := Result;
  FLabels[FLabelCount].TryDepth := 0;
  FLabelCount := FLabelCount + 1;
end;

function TPirCodeGen.GetLabelTryDepth(LabSym: Pointer): LongInt;
var
  I: LongInt;
begin
  for I := 0 to FLabelCount - 1 do
    if FLabels[I].LabSym = LabSym then Exit(FLabels[I].TryDepth);
  Result := 0;
end;

procedure TPirCodeGen.SetLabelTryDepth(LabSym: Pointer; Depth: LongInt);
var
  I: LongInt;
begin
  GetOrCreateLabel(LabSym);
  for I := 0 to FLabelCount - 1 do
    if FLabels[I].LabSym = LabSym then
    begin
      FLabels[I].TryDepth := Depth;
      Exit;
    end;
end;

procedure TPirCodeGen.ScanLabelTryDepths(N: tnode; Depth: LongInt);
var
  S: tstatementnode;
  I: LongInt;
  CB: pcaseblock;
  CurOn: tnode;
begin
  if N = nil then Exit;
  case N.nodetype of
    blockn:
      ScanLabelTryDepths(tblocknode(N).left, Depth);
    statementn:
      begin
        S := tstatementnode(N);
        while S <> nil do
        begin
          if S.left <> nil then ScanLabelTryDepths(S.left, Depth);
          if (S.right <> nil) and (S.right.nodetype = statementn) then
            S := tstatementnode(S.right)
          else
          begin
            if S.right <> nil then ScanLabelTryDepths(S.right, Depth);
            S := nil;
          end;
        end;
      end;
    ifn:
      begin
        ScanLabelTryDepths(tifnode(N).right, Depth);
        ScanLabelTryDepths(tifnode(N).t1, Depth);
      end;
    whilerepeatn:
      ScanLabelTryDepths(twhilerepeatnode(N).right, Depth);
    forn:
      ScanLabelTryDepths(tfornode(N).t2, Depth);
    casen:
      begin
        if tcasenode(N).blocks <> nil then
          for I := 0 to tcasenode(N).blocks.Count - 1 do
          begin
            CB := pcaseblock(tcasenode(N).blocks[I]);
            if (CB <> nil) and (CB^.statement <> nil) then
              ScanLabelTryDepths(CB^.statement, Depth);
          end;
        ScanLabelTryDepths(tcasenode(N).elseblock, Depth);
      end;
    labeln:
      begin
        if tlabelnode(N).labsym <> nil then
          SetLabelTryDepth(Pointer(tlabelnode(N).labsym), Depth);
        ScanLabelTryDepths(tlabelnode(N).left, Depth);
      end;
    tryexceptn:
      begin
        ScanLabelTryDepths(ttryexceptnode(N).left, Depth + 1);
        CurOn := ttryexceptnode(N).right;
        while (CurOn <> nil) and (CurOn.nodetype = onn) do
        begin
          ScanLabelTryDepths(tonnode(CurOn).right, Depth);
          CurOn := tonnode(CurOn).left;
        end;
        ScanLabelTryDepths(ttryexceptnode(N).t1, Depth);
      end;
    tryfinallyn:
      begin
        ScanLabelTryDepths(ttryfinallynode(N).left, Depth + 1);
        ScanLabelTryDepths(ttryfinallynode(N).right, Depth);
      end;
  end;
end;

function TPirCodeGen.RegisterPendingExit(FrameIdx: LongInt; Kind: TUnwindKind;
                                         const TargetLbl: AnsiString; TargetDepth: LongInt): LongInt;
var
  I, NewCap, MaxCode: LongInt;
begin
  MaxCode := 1;
  for I := 0 to FPendingExitCount - 1 do
  begin
    if FPendingExits[I].FrameIdx = FrameIdx then
    begin
      if (FPendingExits[I].Kind = Kind) and
         (FPendingExits[I].TargetLbl = TargetLbl) and
         (FPendingExits[I].TargetDepth = TargetDepth) then
        Exit(FPendingExits[I].ActionCode);
      if FPendingExits[I].ActionCode > MaxCode then
        MaxCode := FPendingExits[I].ActionCode;
    end;
  end;
  Result := MaxCode + 1;
  if FPendingExitCount >= Length(FPendingExits) then
  begin
    NewCap := Length(FPendingExits) * 2;
    if NewCap < 16 then NewCap := 16;
    SetLength(FPendingExits, NewCap);
  end;
  FPendingExits[FPendingExitCount].FrameIdx := FrameIdx;
  FPendingExits[FPendingExitCount].ActionCode := Result;
  FPendingExits[FPendingExitCount].Kind := Kind;
  FPendingExits[FPendingExitCount].TargetLbl := TargetLbl;
  FPendingExits[FPendingExitCount].TargetDepth := TargetDepth;
  FPendingExitCount := FPendingExitCount + 1;
end;

procedure TPirCodeGen.EmitUnwindJump(Kind: TUnwindKind; const TargetLbl: AnsiString; TargetDepth: LongInt);
var
  Idx, ActCode: LongInt;
begin
  if TargetDepth < 0 then TargetDepth := 0;
  Idx := FTryStackLen - 1;
  while Idx >= TargetDepth do
  begin
    if FTryStack[Idx].InTryBody then
    begin
      EmitBody('    call @_PopExcFrame()');
      if FTryStack[Idx].Kind = tkTryFinally then
      begin
        ActCode := RegisterPendingExit(Idx, Kind, TargetLbl, TargetDepth);
        EmitBody('    store.i32 ' + IntToStr(ActCode) + ', ' + FTryStack[Idx].ActionSlot + ', align 4');
        EmitJmp(FTryStack[Idx].LblFin);
        Exit;
      end;
    end;
    Idx := Idx - 1;
  end;
  if Kind = ukExitProc then
    EmitReturnValue
  else if TargetLbl <> '' then
    EmitJmp(TargetLbl);
end;

procedure TPirCodeGen.EnsureRtExtern(const Sym, DeclLine: AnsiString);
begin
  FW.DeclareExternFunc(Sym, DeclLine);
end;

function TPirCodeGen.EnsureExternProc(PD: tprocdef): AnsiString;
var
  Sym: AnsiString;
begin
  Sym := PirMangledProcName(PD);
  if not FW.HasGlobal('__defproc_' + Sym) then
    FW.DeclareExternFunc(Sym, PirBuildExternProcDecl(FW, PD, Sym));
  Result := Sym;
end;

function TPirCodeGen.MakeVal(const Reg, PirTy: AnsiString; Def: tdef; IsAddr: Boolean): TPirVal;
begin
  Result.Reg := Reg;
  Result.PirTy := PirTy;
  Result.Def := Def;
  Result.IsAddr := IsAddr;
  if Def <> nil then Result.Align := PirDefAlign(Def)
  else Result.Align := 1;
end;

function TPirCodeGen.MakeAddrVal(const Reg: AnsiString; Def: tdef; EffAlign: Int64): TPirVal;
begin
  Result.Reg := Reg;
  Result.PirTy := 'ptr';
  Result.Def := Def;
  Result.IsAddr := True;
  if EffAlign < 1 then EffAlign := 1;
  if EffAlign > 8 then EffAlign := 8;
  Result.Align := EffAlign;
end;

function TPirCodeGen.MakeVoidVal: TPirVal;
begin
  Result.Reg := '';
  Result.PirTy := 'void';
  Result.Def := nil;
  Result.IsAddr := False;
  Result.Align := 1;
end;

function TPirCodeGen.MakeZeroVal(Def: tdef): TPirVal;
var
  PT, R: AnsiString;
begin
  if (Def = nil) or ((Def.typ = orddef) and (torddef(Def).ordtype = uvoid)) then
    Exit(MakeVoidVal);
  if PirIsAggDef(Def) then
  begin
    R := EmitAlloca(PirDefSize(Def), PirDefAlign(Def));
    EmitZeroInit(R, PirDefSize(Def), PirDefAlign(Def));
    Exit(MakeVal(R, 'ptr', Def, True));
  end;
  PT := PirScalarType(Def);
  R := FW.FreshTmp('z');
  if PT = 'ptr' then EmitBody('    ' + R + ' = const.ptr null')
  else if PT = 'f32' then EmitBody('    ' + R + ' = const.f32 0.0')
  else if PT = 'f64' then EmitBody('    ' + R + ' = const.f64 0.0')
  else EmitBody('    ' + R + ' = const.' + PT + ' 0');
  Result := MakeVal(R, PT, Def, False);
end;

function PirBitsOf(const PT: AnsiString): LongInt;
begin
  if PT = 'i8' then Exit(8);
  if PT = 'i16' then Exit(16);
  if PT = 'i32' then Exit(32);
  if PT = 'i64' then Exit(64);
  if PT = 'ptr' then Exit(64);
  if PT = 'f32' then Exit(32);
  if PT = 'f64' then Exit(64);
  Result := 0;
end;

function TPirCodeGen.CoerceScalar(const V: TPirVal; const DstPirTy: AnsiString;
                                  DstSigned: Boolean; DstDef: tdef): TPirVal;
var
  SrcTy, R, Op: AnsiString;
  SrcBits, DstBits: LongInt;
  SrcSigned: Boolean;
begin
  SrcTy := V.PirTy;
  if (DstPirTy = 'void') or (DstPirTy = '') then Exit(MakeVoidVal);
  if (SrcTy = 'void') or (V.Reg = '') then Exit(MakeZeroVal(DstDef));
  if SrcTy = DstPirTy then
    Exit(MakeVal(V.Reg, DstPirTy, DstDef, False));

  SrcSigned := PirIsSignedDef(V.Def);

  { ptr <-> int }
  if (SrcTy = 'ptr') and ((DstPirTy = 'i8') or (DstPirTy = 'i16') or (DstPirTy = 'i32') or (DstPirTy = 'i64')) then
  begin
    R := FW.FreshTmp('p2i');
    EmitBody('    ' + R + ' = ptrtoint.i64 ' + V.Reg);
    if DstPirTy = 'i64' then Exit(MakeVal(R, 'i64', DstDef, False));
    Result := CoerceScalar(MakeVal(R, 'i64', nil, False), DstPirTy, DstSigned, DstDef);
    Exit;
  end;
  if ((SrcTy = 'i8') or (SrcTy = 'i16') or (SrcTy = 'i32') or (SrcTy = 'i64')) and (DstPirTy = 'ptr') then
  begin
    if SrcTy <> 'i64' then
    begin
      R := FW.FreshTmp('ext');
      if SrcSigned then Op := 'sext.i64 ' else Op := 'zext.i64 ';
      EmitBody('    ' + R + ' = ' + Op + V.Reg);
    end
    else
      R := V.Reg;
    Result.Reg := FW.FreshTmp('i2p');
    EmitBody('    ' + Result.Reg + ' = inttoptr.ptr ' + R);
    Result.PirTy := 'ptr'; Result.Def := DstDef; Result.IsAddr := False;
    Exit;
  end;

  { int <-> float }
  if ((SrcTy = 'i8') or (SrcTy = 'i16') or (SrcTy = 'i32') or (SrcTy = 'i64')) and
     ((DstPirTy = 'f32') or (DstPirTy = 'f64')) then
  begin
    R := V.Reg;
    if (SrcTy = 'i8') or (SrcTy = 'i16') then
    begin
      R := FW.FreshTmp('ext');
      if SrcSigned then EmitBody('    ' + R + ' = sext.i32 ' + V.Reg)
      else EmitBody('    ' + R + ' = zext.i32 ' + V.Reg);
    end;
    Result.Reg := FW.FreshTmp('i2f');
    if SrcSigned then Op := 'sitofp.' else Op := 'uitofp.';
    EmitBody('    ' + Result.Reg + ' = ' + Op + DstPirTy + ' ' + R);
    Result.PirTy := DstPirTy; Result.Def := DstDef; Result.IsAddr := False;
    Exit;
  end;
  if ((SrcTy = 'f32') or (SrcTy = 'f64')) and
     ((DstPirTy = 'i8') or (DstPirTy = 'i16') or (DstPirTy = 'i32') or (DstPirTy = 'i64')) then
  begin
    R := FW.FreshTmp('f2i');
    if DstSigned then Op := 'fptosi.i64 ' else Op := 'fptoui.i64 ';
    EmitBody('    ' + R + ' = ' + Op + V.Reg);
    if DstPirTy = 'i64' then Exit(MakeVal(R, 'i64', DstDef, False));
    Result := CoerceScalar(MakeVal(R, 'i64', nil, False), DstPirTy, DstSigned, DstDef);
    Exit;
  end;

  { float <-> float }
  if (SrcTy = 'f32') and (DstPirTy = 'f64') then
  begin
    R := FW.FreshTmp('fpext');
    EmitBody('    ' + R + ' = fpext.f64 ' + V.Reg);
    Exit(MakeVal(R, 'f64', DstDef, False));
  end;
  if (SrcTy = 'f64') and (DstPirTy = 'f32') then
  begin
    R := FW.FreshTmp('fptr');
    EmitBody('    ' + R + ' = fptrunc.f32 ' + V.Reg);
    Exit(MakeVal(R, 'f32', DstDef, False));
  end;

  { int <-> int }
  SrcBits := PirBitsOf(SrcTy);
  DstBits := PirBitsOf(DstPirTy);
  if (SrcBits > 0) and (DstBits > 0) then
  begin
    R := FW.FreshTmp('cv');
    if DstBits < SrcBits then
      EmitBody('    ' + R + ' = trunc.' + DstPirTy + ' ' + V.Reg)
    else if SrcSigned then
      EmitBody('    ' + R + ' = sext.' + DstPirTy + ' ' + V.Reg)
    else
      EmitBody('    ' + R + ' = zext.' + DstPirTy + ' ' + V.Reg);
    Exit(MakeVal(R, DstPirTy, DstDef, False));
  end;

  Result := MakeVal(V.Reg, DstPirTy, DstDef, False);
end;

function TPirCodeGen.CoerceToDef(const V: TPirVal; DstDef: tdef): TPirVal;
var
  Slot, R: AnsiString;
  MaxLen: Int64;
begin
  if DstDef = nil then Exit(V);
  if PirIsAggDef(DstDef) then
  begin
    if V.IsAddr then Exit(MakeVal(V.Reg, 'ptr', DstDef, True));
    { ShortString from AnsiString / PChar / Char }
    if PirIsShortStrDef(DstDef) then
    begin
      MaxLen := PirDefSize(DstDef) - 1;
      if MaxLen < 1 then MaxLen := 255;
      Slot := EmitAlloca(PirDefSize(DstDef), 1);
      if PirIsAnsiStrDef(V.Def) then
      begin
        EnsureRtExtern('fpc_pir_sstr_from_ansi', '.proc extern @fpc_pir_sstr_from_ansi (%d: ptr, %m: i64, %s: ptr) : void, cc "c"');
        EmitBody('    call @fpc_pir_sstr_from_ansi(' + Slot + ', ' + IntToStr(MaxLen) + ', ' + V.Reg + ')');
      end
      else if V.PirTy = 'ptr' then
      begin
        EnsureRtExtern('fpc_pir_sstr_from_cstr', '.proc extern @fpc_pir_sstr_from_cstr (%d: ptr, %m: i64, %s: ptr) : void, cc "c"');
        EmitBody('    call @fpc_pir_sstr_from_cstr(' + Slot + ', ' + IntToStr(MaxLen) + ', ' + V.Reg + ')');
      end
      else if (V.Def <> nil) and (V.Def.typ = orddef) and (torddef(V.Def).ordtype = uchar) then
      begin
        EnsureRtExtern('fpc_pir_sstr_from_char', '.proc extern @fpc_pir_sstr_from_char (%d: ptr, %m: i64, %c: i8 zeroext) : void, cc "c"');
        R := CoerceScalar(V, 'i8', False, nil).Reg;
        EmitBody('    call @fpc_pir_sstr_from_char(' + Slot + ', ' + IntToStr(MaxLen) + ', ' + R + ')');
      end
      else
      begin
        { Packed ShortString bitcast (e.g. Word((ch shl 8) or 1) -> ShortString) }
        EmitZeroInit(Slot, PirDefSize(DstDef), 1);
        if (V.Reg <> '') and (V.PirTy <> 'void') then
          EmitBody('    store.' + V.PirTy + ' ' + V.Reg + ', ' + Slot + ', align 1');
      end;
      Exit(MakeVal(Slot, 'ptr', DstDef, True));
    end;
    { Materialize scalar into aggregate slot }
    Slot := EmitAlloca(PirDefSize(DstDef), PirDefAlign(DstDef));
    EmitZeroInit(Slot, PirDefSize(DstDef), PirDefAlign(DstDef));
    if (V.Reg <> '') and (V.PirTy <> 'void') then
      EmitBody('    store.' + V.PirTy + ' ' + V.Reg + ', ' + Slot + ', align 1');
    Exit(MakeVal(Slot, 'ptr', DstDef, True));
  end;

  { Scalar destination from aggregate source (e.g. ShortString -> AnsiString/Char/PChar) }
  if V.IsAddr then
  begin
    if PirIsShortStrDef(V.Def) and PirIsAnsiStrDef(DstDef) then
    begin
      EnsureRtExtern('fpc_pir_sstr_to_ansi', '.proc extern @fpc_pir_sstr_to_ansi (%s: ptr) : ptr, cc "c"');
      R := FW.FreshTmp('s2a');
      EmitBody('    ' + R + ' = call @fpc_pir_sstr_to_ansi(' + V.Reg + ')');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    if PirIsPtrDef(DstDef) then
      Exit(MakeVal(V.Reg, 'ptr', DstDef, False));
    Exit(LoadFromAddrAlign(V.Reg, DstDef, V.Align));
  end;

  if PirIsBoolDef(DstDef) then
  begin
    R := ToBoolI8(V);
    Result := CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(DstDef), False, DstDef);
    Exit;
  end;

  Result := CoerceScalar(V, PirScalarType(DstDef), PirIsSignedDef(DstDef), DstDef);
end;

function TPirCodeGen.ToBoolI8(const V: TPirVal): AnsiString;
begin
  if (V.Reg = '') or (V.PirTy = 'void') then
  begin
    Result := FW.FreshTmp('bf');
    EmitBody('    ' + Result + ' = const.i8 0');
    Exit;
  end;
  { Only canonical 0/1 Pascal booleans (pasbool1/pasbool8) skip normalization;
    ByteBool (bool8bit, where True=$FF and any non-zero is true) MUST normalize
    via cmp_ne.i8 so PIR br/select/xor always receive 0 or 1. }
  if (V.Def <> nil) and (V.Def.typ = orddef) and
     (torddef(V.Def).ordtype in [pasbool1, pasbool8]) and (V.PirTy = 'i8') then
    Exit(V.Reg);
  Result := FW.FreshTmp('b');
  if V.PirTy = 'ptr' then
    EmitBody('    ' + Result + ' = cmp_ne.ptr ' + V.Reg + ', null')
  else if (V.PirTy = 'f32') or (V.PirTy = 'f64') then
    EmitBody('    ' + Result + ' = fcmp_une.' + V.PirTy + ' ' + V.Reg + ', 0.0')
  else
    EmitBody('    ' + Result + ' = cmp_ne.' + V.PirTy + ' ' + V.Reg + ', 0');
end;

function TPirCodeGen.LoadFromAddr(const PtrReg: AnsiString; Def: tdef): TPirVal;
begin
  Result := LoadFromAddrAlign(PtrReg, Def, PirDefAlign(Def));
end;

function TPirCodeGen.LoadFromAddrAlign(const PtrReg: AnsiString; Def: tdef; EffAlign: Int64): TPirVal;
var
  PT, R: AnsiString;
  Al: Int64;
begin
  if Def = nil then Exit(MakeAddrVal(PtrReg, nil, EffAlign));
  Al := MinAlign(PirDefAlign(Def), EffAlign);
  if PirIsAggDef(Def) then Exit(MakeAddrVal(PtrReg, Def, Al));
  PT := PirScalarType(Def);
  if PT = 'void' then Exit(MakeVoidVal);
  R := FW.FreshTmp('ld');
  EmitBody('    ' + R + ' = load.' + PT + ' ' + PtrReg + ', align ' + IntToStr(Al));
  Result := MakeVal(R, PT, Def, False);
end;

procedure TPirCodeGen.StoreToAddr(const PtrReg: AnsiString; DstDef: tdef; const V: TPirVal);
begin
  StoreToAddrAlign(PtrReg, DstDef, V, PirDefAlign(DstDef));
end;

procedure TPirCodeGen.StoreToAddrAlign(const PtrReg: AnsiString; DstDef: tdef; const V: TPirVal; EffAlign: Int64);
var
  CV: TPirVal;
  Sz, Al, MaxLen: Int64;
begin
  if (DstDef = nil) or (PtrReg = '') then Exit;
  if PirIsAggDef(DstDef) then
  begin
    if PirIsShortStrDef(DstDef) then
    begin
      MaxLen := PirDefSize(DstDef) - 1;
      if MaxLen < 1 then MaxLen := 255;
      if PirIsShortStrDef(V.Def) and V.IsAddr then
      begin
        EnsureRtExtern('fpc_pir_sstr_assign', '.proc extern @fpc_pir_sstr_assign (%d: ptr, %m: i64, %s: ptr) : void, cc "c"');
        EmitBody('    call @fpc_pir_sstr_assign(' + PtrReg + ', ' + IntToStr(MaxLen) + ', ' + V.Reg + ')');
        Exit;
      end;
      CV := CoerceToDef(V, DstDef);
      EnsureRtExtern('fpc_pir_sstr_assign', '.proc extern @fpc_pir_sstr_assign (%d: ptr, %m: i64, %s: ptr) : void, cc "c"');
      EmitBody('    call @fpc_pir_sstr_assign(' + PtrReg + ', ' + IntToStr(MaxLen) + ', ' + CV.Reg + ')');
      Exit;
    end;
    CV := CoerceToDef(V, DstDef);
    Sz := PirDefSize(DstDef);
    Al := MinAlign(MinAlign(PirDefAlign(DstDef), EffAlign), CV.Align);
    if Sz > 0 then
      EmitCopyMem(PtrReg, CV.Reg, Sz, Al);
    Exit;
  end;
  CV := CoerceToDef(V, DstDef);
  if (CV.PirTy = 'void') or (CV.Reg = '') then Exit;
  Al := MinAlign(PirDefAlign(DstDef), EffAlign);
  EmitBody('    store.' + CV.PirTy + ' ' + CV.Reg + ', ' + PtrReg + ', align ' + IntToStr(Al));
end;

procedure TPirCodeGen.EmitReturnValue;
var
  RV: TPirVal;
begin
  if FCurTerm then Exit;
  if FCurHasSret then
  begin
    EmitBody('    ret');
    FCurTerm := True;
    Exit;
  end;
  if (FCurRetDef = nil) or ((FCurRetDef.typ = orddef) and (torddef(FCurRetDef).ordtype = uvoid)) then
  begin
    EmitBody('    ret');
    FCurTerm := True;
    Exit;
  end;
  if FCurRetSlot <> '' then
    RV := LoadFromAddr(FCurRetSlot, FCurRetDef)
  else if (FCurPD <> nil) and (FCurPD.proctypeoption = potype_constructor) and (FCurSelfSlot <> '') then
    RV := CoerceScalar(LoadFromAddr(FCurSelfSlot, voidpointertype), PirScalarType(FCurRetDef), False, FCurRetDef)
  else
    RV := MakeZeroVal(FCurRetDef);
  EmitBody('    ret ' + RV.Reg);
  FCurTerm := True;
end;

{ ---- Address & Expression Lowering ---- }

function TPirCodeGen.EmitLoadNode(N: tloadnode; WantAddr: Boolean): TPirVal;
var
  Sym: tsym;
  Idx: LongInt;
  AddrReg, Tmp, VarSym: AnsiString;
  Def: tdef;
  CS: tconstsym;
  PD: tprocdef;
  PFP, Slot: AnsiString;
  CurDepth, TargetDepth, Steps: LongInt;
  CurPI: tprocinfo;
  LocalSym: tlocalvarsym;
  ParaSym: tparavarsym;
  StatSym: tstaticvarsym;
  LabName: AnsiString;
begin
  Sym := N.symtableentry;
  Def := N.resultdef;
  if Sym = nil then Exit(MakeZeroVal(Def));

  { Local variable or parameter in current procedure }
  Idx := FindSymSlot(Pointer(Sym));
  if Idx >= 0 then
  begin
    AddrReg := FSyms[Idx].SlotReg;
    if FSyms[Idx].IsByRefPtr then
    begin
      if (Sym.typ = paravarsym) and (vo_is_self in tparavarsym(Sym).varoptions) and
         PirIsPtrDef(Def) and (not is_class(FSyms[Idx].Def)) then
      begin
        { Object constructor/destructor: Self accessed as raw Pointer slot }
        if WantAddr then Exit(MakeVal(AddrReg, 'ptr', Def, True))
        else Exit(LoadFromAddr(AddrReg, Def));
      end;
      Tmp := FW.FreshTmp('ref');
      EmitBody('    ' + Tmp + ' = load.ptr ' + AddrReg + ', align 8');
      AddrReg := Tmp;
    end;
    if WantAddr or PirIsAggDef(Def) then
      Exit(MakeVal(AddrReg, 'ptr', Def, True))
    else
      Exit(LoadFromAddr(AddrReg, Def));
  end;

  { Static / global variable }
  if Sym.typ = staticvarsym then
  begin
    StatSym := tstaticvarsym(Sym);
    VarSym := PirMangledVarName(StatSym);
    if not FW.HasGlobal(VarSym) then
      FW.DeclareExternGlobal(VarSym, '.data extern ' + PirSym(VarSym) + ', ptr');
    AddrReg := FW.FreshTmp('ga');
    EmitBody('    ' + AddrReg + ' = addr ' + PirSym(VarSym));
    if WantAddr or PirIsAggDef(Def) then
      Exit(MakeVal(AddrReg, 'ptr', Def, True))
    else
      Exit(LoadFromAddr(AddrReg, Def));
  end;

  { Constant symbol }
  if Sym.typ = constsym then
  begin
    CS := tconstsym(Sym);
    if CS.consttyp = constord then
    begin
      Tmp := FW.FreshTmp('ci');
      EmitBody('    ' + Tmp + ' = const.' + PirScalarType(Def) + ' ' + IntToStr(CS.value.valueord.svalue));
      Exit(MakeVal(Tmp, PirScalarType(Def), Def, False));
    end;
    if CS.consttyp = constnil then
    begin
      Tmp := FW.FreshTmp('cn');
      EmitBody('    ' + Tmp + ' = const.ptr null');
      Exit(MakeVal(Tmp, 'ptr', Def, False));
    end;
    Exit(MakeZeroVal(Def));
  end;

  { Procedure address (procvar assignment / @proc) }
  if Sym.typ = procsym then
  begin
    PD := N.procdef;
    if (PD = nil) and (tprocsym(Sym).procdeflist.Count > 0) then
      PD := tprocdef(tprocsym(Sym).procdeflist[0]);
    if PD <> nil then
    begin
      VarSym := EnsureExternProc(PD);
      if PirIsMethodPtrDef(Def) or
         ((PD.struct <> nil) and (not (po_staticmethod in PD.procoptions)) and
          (not is_objectpascal_helper(PD.struct)) and
          ((N.left <> nil) or (FCurSelfSlot <> ''))) then
      begin
        Slot := EmitAlloca(16, 8);
        if N.left <> nil then
        begin
          if (N.left.resultdef <> nil) and
             (((N.left.resultdef.typ = objectdef) and is_class(N.left.resultdef)) or
              (N.left.resultdef.typ = classrefdef) or PirIsPtrDef(N.left.resultdef)) then
            PFP := CoerceScalar(EmitExpr(N.left), 'ptr', False, nil).Reg
          else
            PFP := EmitAddr(N.left).Reg;
        end
        else if FCurSelfSlot <> '' then
        begin
          PFP := FW.FreshTmp('slf');
          EmitBody('    ' + PFP + ' = load.ptr ' + FCurSelfSlot + ', align 8');
        end
        else
        begin
          PFP := FW.FreshTmp('nl');
          EmitBody('    ' + PFP + ' = const.ptr null');
        end;
        if (po_virtualmethod in PD.procoptions) and (not (loadnf_inherited in N.loadnodeflags)) and
           (PD.struct <> nil) and is_class(PD.struct) and (PD.extnumber >= 0) then
        begin
          if ((N.left <> nil) and (N.left.resultdef <> nil) and (N.left.resultdef.typ = classrefdef)) or
             ((N.left = nil) and (FCurPD <> nil) and (po_classmethod in FCurPD.procoptions)) then
            AddrReg := PFP
          else
          begin
            AddrReg := FW.FreshTmp('vmt');
            EmitBody('    ' + AddrReg + ' = load.ptr ' + PFP + ', align 8');
          end;
          Tmp := FW.FreshTmp('vfp');
          EmitBody('    ' + Tmp + ' = load.ptr ' + EmitPtrAdd(AddrReg, tobjectdef(PD.struct).vmtmethodoffset(PD.extnumber)) + ', align 8');
        end
        else
        begin
          Tmp := FW.FreshTmp('fp');
          EmitBody('    ' + Tmp + ' = addr ' + PirSym(VarSym));
        end;
        EmitBody('    store.ptr ' + Tmp + ', ' + Slot + ', align 8');
        EmitBody('    store.ptr ' + PFP + ', ' + EmitPtrAdd(Slot, 8) + ', align 8');
        Exit(MakeVal(Slot, 'ptr', Def, True));
      end;
      Tmp := FW.FreshTmp('fp');
      EmitBody('    ' + Tmp + ' = addr ' + PirSym(VarSym));
      Exit(MakeVal(Tmp, 'ptr', Def, False));
    end;
  end;

  { Nested procedure accessing outer variable via parentfp chain }
  if (Sym.typ = localvarsym) or (Sym.typ = paravarsym) then
  begin
    if (FCurParentFpSlot <> '') and (N.symtable <> nil) then
    begin
      CurDepth := FCurPD.parast.symtablelevel;
      TargetDepth := N.symtable.symtablelevel;
      PFP := FW.FreshTmp('pfp');
      EmitBody('    ' + PFP + ' = load.ptr ' + FCurParentFpSlot + ', align 8');
      Steps := CurDepth - TargetDepth - 1;
      while Steps > 0 do
      begin
        Tmp := FW.FreshTmp('pfp');
        EmitBody('    ' + Tmp + ' = load.ptr ' + PFP + ', align 8');
        PFP := Tmp;
        Steps := Steps - 1;
      end;
      { Find symbol's frame offset in parent's symtables }
      CurPI := FCurPI.parent;
      while (CurPI <> nil) and (CurPI.procdef.parast.symtablelevel <> TargetDepth) do
        CurPI := CurPI.parent;
      if CurPI <> nil then
      begin
        { Recompute exact slot index in parent frame: [0]=prev parentfp, [1..]=sym ptrs }
        Idx := 1;
        if CurPI.procdef.parast <> nil then
        begin
          for Steps := 0 to CurPI.procdef.parast.SymList.Count - 1 do
          begin
            if CurPI.procdef.parast.SymList[Steps] = Sym then
            begin
              Tmp := FW.FreshTmp('ov');
              EmitBody('    ' + Tmp + ' = load.ptr ' + EmitPtrAdd(PFP, Int64(Idx) * 8) + ', align 8');
              if WantAddr or PirIsAggDef(Def) then
                Exit(MakeVal(Tmp, 'ptr', Def, True))
              else
                Exit(LoadFromAddr(Tmp, Def));
            end;
            if tsym(CurPI.procdef.parast.SymList[Steps]).typ = paravarsym then
              Idx := Idx + 1;
          end;
        end;
        if CurPI.procdef.localst <> nil then
        begin
          for Steps := 0 to CurPI.procdef.localst.SymList.Count - 1 do
          begin
            if CurPI.procdef.localst.SymList[Steps] = Sym then
            begin
              Tmp := FW.FreshTmp('ov');
              EmitBody('    ' + Tmp + ' = load.ptr ' + EmitPtrAdd(PFP, Int64(Idx) * 8) + ', align 8');
              if WantAddr or PirIsAggDef(Def) then
                Exit(MakeVal(Tmp, 'ptr', Def, True))
              else
                Exit(LoadFromAddr(Tmp, Def));
            end;
            if tsym(CurPI.procdef.localst.SymList[Steps]).typ = localvarsym then
              Idx := Idx + 1;
          end;
        end;
      end;
    end;
  end;

  { Suppress unused local var hints }
  LocalSym := nil; ParaSym := nil; LabName := '';
  if (LocalSym <> nil) or (ParaSym <> nil) or (LabName <> '') then begin end;

  if WantAddr then
  begin
    Slot := EmitAlloca(PirDefSize(Def), PirDefAlign(Def));
    EmitZeroInit(Slot, PirDefSize(Def), PirDefAlign(Def));
    Exit(MakeVal(Slot, 'ptr', Def, True));
  end;
  Result := MakeZeroVal(Def);
end;

function TPirCodeGen.EmitSubscriptNode(N: tsubscriptnode; WantAddr: Boolean): TPirVal;
var
  Base: TPirVal;
  BasePtr, FldPtr: AnsiString;
  Off, BaseAlign, EffAlign: Int64;
begin
  if (N.left <> nil) and (N.left.resultdef <> nil) and
     (N.left.resultdef.typ = objectdef) and is_class(N.left.resultdef) then
  begin
    Base := EmitExpr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := 8;
  end
  else
  begin
    Base := EmitAddr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := Base.Align;
    if (N.left <> nil) and (N.left.resultdef <> nil) then
      BaseAlign := MinAlign(BaseAlign, PirDefAlign(N.left.resultdef));
  end;
  Off := 0;
  if N.vs <> nil then Off := N.vs.fieldoffset;
  FldPtr := EmitPtrAdd(BasePtr, Off);
  EffAlign := MinAlign(MinAlign(BaseAlign, AlignPow2Of(Off)), PirDefAlign(N.resultdef));
  if WantAddr or PirIsAggDef(N.resultdef) then
    Result := MakeAddrVal(FldPtr, N.resultdef, EffAlign)
  else
    Result := LoadFromAddrAlign(FldPtr, N.resultdef, EffAlign);
end;

function TPirCodeGen.EmitVecNode(N: tvecnode; WantAddr: Boolean): TPirVal;
var
  Base, IdxV: TPirVal;
  BasePtr, IdxReg, AdjReg, MulReg, ElemPtr: AnsiString;
  LDef: tdef;
  ElemSz, Lo, BaseAlign, EffAlign: Int64;
begin
  LDef := N.left.resultdef;
  IdxV := CoerceScalar(EmitExpr(N.right), 'i64', True, nil);
  IdxReg := IdxV.Reg;
  ElemSz := PirDefSize(N.resultdef);
  if ElemSz < 1 then ElemSz := 1;

  AdjReg := IdxReg;
  if PirIsShortStrDef(LDef) then
  begin
    Base := EmitAddr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := 1;
    { ShortString is 0-indexed (0 = length, 1..255 = chars) }
    ElemSz := 1;
  end
  else if PirIsAnsiStrDef(LDef) or PirIsUnicodeStrDef(LDef) then
  begin
    Base := EmitExpr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := 8;
    { AnsiString/UnicodeString is 1-based }
    AdjReg := FW.FreshTmp('idx');
    EmitBody('    ' + AdjReg + ' = sub.i64 ' + IdxReg + ', 1');
  end
  else if PirIsDynArrDef(LDef) then
  begin
    Base := EmitExpr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := 8;
  end
  else if (LDef <> nil) and (LDef.typ = pointerdef) then
  begin
    Base := EmitExpr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := PirDefAlign(N.resultdef);
  end
  else if (LDef <> nil) and (LDef.typ = arraydef) then
  begin
    Base := EmitAddr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := MinAlign(Base.Align, PirDefAlign(LDef));
    Lo := 0;
    if not (is_open_array(LDef) or is_array_of_const(LDef)) then
      Lo := tarraydef(LDef).lowrange;
    if Lo <> 0 then
    begin
      AdjReg := FW.FreshTmp('idx');
      EmitBody('    ' + AdjReg + ' = sub.i64 ' + IdxReg + ', ' + IntToStr(Lo));
    end;
  end
  else
  begin
    Base := EmitAddr(N.left);
    BasePtr := Base.Reg;
    BaseAlign := 1;
    ElemSz := 1;
  end;

  if ElemSz > 1 then
  begin
    MulReg := FW.FreshTmp('off');
    EmitBody('    ' + MulReg + ' = mul.i64 ' + AdjReg + ', ' + IntToStr(ElemSz));
    ElemPtr := EmitPtrAddReg(BasePtr, MulReg);
  end
  else
    ElemPtr := EmitPtrAddReg(BasePtr, AdjReg);

  EffAlign := MinAlign(MinAlign(BaseAlign, AlignPow2Of(ElemSz)), PirDefAlign(N.resultdef));
  if WantAddr or PirIsAggDef(N.resultdef) then
    Result := MakeAddrVal(ElemPtr, N.resultdef, EffAlign)
  else
    Result := LoadFromAddrAlign(ElemPtr, N.resultdef, EffAlign);
end;

function TPirCodeGen.EmitAddr(N: tnode): TPirVal;
var
  V: TPirVal;
  Idx: LongInt;
  Slot: AnsiString;
begin
  if N = nil then
  begin
    Slot := FW.FreshTmp('nl');
    EmitBody('    ' + Slot + ' = const.ptr null');
    Exit(MakeVal(Slot, 'ptr', nil, True));
  end;
  case N.nodetype of
    loadn:
      Exit(EmitLoadNode(tloadnode(N), True));
    subscriptn:
      Exit(EmitSubscriptNode(tsubscriptnode(N), True));
    vecn:
      Exit(EmitVecNode(tvecnode(N), True));
    derefn:
      begin
        V := EmitExpr(tderefnode(N).left);
        Exit(MakeVal(V.Reg, 'ptr', N.resultdef, True));
      end;
    temprefn:
      begin
        Idx := FindTempSlot(Pointer(ttemprefnode(N).tempinfo));
        if Idx >= 0 then
          Exit(MakeVal(FTemps[Idx].SlotReg, 'ptr', N.resultdef, True));
        Slot := EmitAlloca(PirDefSize(N.resultdef), PirDefAlign(N.resultdef));
        EmitZeroInit(Slot, PirDefSize(N.resultdef), PirDefAlign(N.resultdef));
        AddTempSlot(Pointer(ttemprefnode(N).tempinfo), Slot, N.resultdef);
        Exit(MakeVal(Slot, 'ptr', N.resultdef, True));
      end;
    typeconvn:
      begin
        { Variable typecast lvalue: T(x) -> address of x with type T }
        if (ttypeconvnode(N).convtype in [tc_equal, tc_none, tc_int_2_int, tc_array_2_pointer,
                                          tc_pointer_2_array, tc_dynarray_2_openarray,
                                          tc_elem_2_openarray, tc_set_to_set]) or
           (nf_explicit in N.flags) then
        begin
          if (ttypeconvnode(N).convtype in [tc_dynarray_2_openarray, tc_pointer_2_array]) then
          begin
            V := EmitExpr(ttypeconvnode(N).left);
            Exit(MakeVal(V.Reg, 'ptr', N.resultdef, True));
          end;
          if (ttypeconvnode(N).left.nodetype = loadn) and PirIsPtrDef(N.resultdef) and
             (tloadnode(ttypeconvnode(N).left).symtableentry <> nil) and
             (tloadnode(ttypeconvnode(N).left).symtableentry.typ = paravarsym) and
             (vo_is_self in tparavarsym(tloadnode(ttypeconvnode(N).left).symtableentry).varoptions) then
          begin
            Idx := FindSymSlot(Pointer(tloadnode(ttypeconvnode(N).left).symtableentry));
            if (Idx >= 0) and FSyms[Idx].IsByRefPtr then
              Exit(MakeVal(FSyms[Idx].SlotReg, 'ptr', N.resultdef, True));
          end;
          if (ttypeconvnode(N).left.nodetype in [loadn, subscriptn, vecn, derefn, temprefn, typeconvn]) then
          begin
            V := EmitAddr(ttypeconvnode(N).left);
            Exit(MakeAddrVal(V.Reg, N.resultdef, MinAlign(V.Align, PirDefAlign(N.resultdef))));
          end;
        end;
        V := EmitExpr(N);
        if V.IsAddr then Exit(V);
        Slot := EmitAlloca(PirDefSize(N.resultdef), PirDefAlign(N.resultdef));
        StoreToAddr(Slot, N.resultdef, V);
        Exit(MakeVal(Slot, 'ptr', N.resultdef, True));
      end;
    inlinen:
      begin
        if (tinlinenode(N).inlinenumber = in_unaligned_x) or
           (tinlinenode(N).inlinenumber = in_aligned_x) then
        begin
          if (tinlinenode(N).left <> nil) and (tinlinenode(N).left.nodetype = callparan) then
            V := EmitAddr(tcallparanode(tinlinenode(N).left).left)
          else
            V := EmitAddr(tinlinenode(N).left);
          if tinlinenode(N).inlinenumber = in_unaligned_x then
            V.Align := 1;
          Exit(V);
        end;
      end;
    callparan:
      Exit(EmitAddr(tcallparanode(N).left));
    rttin:
      Exit(EmitExpr(N));
  end;
  { Fallback: evaluate expression and spill to temporary alloca }
  V := EmitExpr(N);
  if V.IsAddr then Exit(V);
  Slot := EmitAlloca(PirDefSize(N.resultdef), PirDefAlign(N.resultdef));
  StoreToAddr(Slot, N.resultdef, V);
  Result := MakeVal(Slot, 'ptr', N.resultdef, True);
end;

function TPirCodeGen.EmitTypeConvNode(N: ttypeconvnode): TPirVal;
var
  LV: TPirVal;
  DstDef, SrcDef: tdef;
  R, Slot, LblNonNil, LblDone, IsNil: AnsiString;
  MaxLen, SrcSz, DstSz: Int64;
  SC: tstringconstnode;
  SVal: AnsiString;
  Sym: AnsiString;
  HD: tobjectdef;
  ImplIntf: timplementedinterface;
begin
  DstDef := N.resultdef;
  SrcDef := N.left.resultdef;

  { Object constructor/destructor: Pointer(Self) reads the Self pointer slot directly }
  if (N.left.nodetype = loadn) and PirIsPtrDef(DstDef) and
     (tloadnode(N.left).symtableentry <> nil) and
     (tloadnode(N.left).symtableentry.typ = paravarsym) and
     (vo_is_self in tparavarsym(tloadnode(N.left).symtableentry).varoptions) then
  begin
    if (FCurSelfSlot <> '') and (SrcDef <> nil) and (not is_class(SrcDef)) then
      Exit(LoadFromAddr(FCurSelfSlot, DstDef));
  end;

  { Special case: stringconstn -> PChar }
  if (N.convtype in [tc_cstring_2_pchar, tc_cchar_2_pchar]) and (N.left.nodetype = stringconstn) then
  begin
    SC := tstringconstnode(N.left);
    SVal := '';
    if (SC.len > 0) and (SC.value_str <> nil) then
    begin
      SetLength(SVal, SC.len);
      Move(SC.value_str^, PAnsiChar(SVal)^, SC.len);
    end;
    Sym := FW.InternCString(SVal);
    R := FW.FreshTmp('cs');
    EmitBody('    ' + R + ' = addr @' + Sym);
    Exit(MakeVal(R, 'ptr', DstDef, False));
  end;

  { Array to pointer }
  if N.convtype = tc_array_2_pointer then
  begin
    if PirIsDynArrDef(SrcDef) then
    begin
      LV := EmitExpr(N.left);
      Exit(MakeVal(LV.Reg, 'ptr', DstDef, False));
    end;
    LV := EmitAddr(N.left);
    Exit(MakeVal(LV.Reg, 'ptr', DstDef, False));
  end;

  { Class instance to interface pointer: add ImplIntf.ioffset when non-nil }
  if (N.convtype = tc_class_2_intf) and (SrcDef <> nil) and (DstDef <> nil) and
     (SrcDef.typ = objectdef) and (DstDef.typ = objectdef) then
  begin
    LV := EmitExpr(N.left);
    ImplIntf := nil;
    HD := tobjectdef(SrcDef);
    while (HD <> nil) and (ImplIntf = nil) do
    begin
      ImplIntf := find_implemented_interface(HD, tobjectdef(DstDef));
      HD := HD.childof;
    end;
    if (ImplIntf <> nil) and (ImplIntf.IType = etStandard) and (ImplIntf.ioffset <> 0) then
    begin
      Slot := EmitAlloca(8, 8);
      EmitBody('    store.i64 0, ' + Slot + ', align 8');
      IsNil := FW.FreshTmp('in');
      EmitBody('    ' + IsNil + ' = cmp_ne.ptr ' + LV.Reg + ', null');
      LblNonNil := FW.FreshLabel('Lc2i_nn_');
      LblDone := FW.FreshLabel('Lc2i_dn_');
      EmitBr(IsNil, LblNonNil, LblDone);
      EmitLabel(LblNonNil);
      R := EmitPtrAdd(LV.Reg, ImplIntf.ioffset);
      EmitBody('    store.ptr ' + R + ', ' + Slot + ', align 8');
      EmitJmp(LblDone);
      EmitLabel(LblDone);
      R := FW.FreshTmp('ip');
      EmitBody('    ' + R + ' = load.ptr ' + Slot + ', align 8');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    Exit(MakeVal(LV.Reg, 'ptr', DstDef, False));
  end;

  { Dynamic array to open array / pointer to array }
  if N.convtype in [tc_dynarray_2_openarray, tc_pointer_2_array] then
  begin
    LV := EmitExpr(N.left);
    Exit(MakeVal(LV.Reg, 'ptr', DstDef, True));
  end;

  { AnsiString to PChar }
  if N.convtype = tc_ansistring_2_pchar then
  begin
    LV := EmitExpr(N.left);
    EnsureRtExtern('fpc_pir_ansi_pchar', '.proc extern @fpc_pir_ansi_pchar (%s: ptr) : ptr, cc "c"');
    R := FW.FreshTmp('pc');
    EmitBody('    ' + R + ' = call @fpc_pir_ansi_pchar(' + LV.Reg + ')');
    Exit(MakeVal(R, 'ptr', DstDef, False));
  end;

  { PChar to AnsiString / ShortString }
  if N.convtype = tc_pchar_2_string then
  begin
    LV := EmitExpr(N.left);
    if PirIsAnsiStrDef(DstDef) then
    begin
      EnsureRtExtern('fpc_pir_ansi_from_cstr', '.proc extern @fpc_pir_ansi_from_cstr (%p: ptr) : ptr, cc "c"');
      R := FW.FreshTmp('a');
      EmitBody('    ' + R + ' = call @fpc_pir_ansi_from_cstr(' + LV.Reg + ')');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    if PirIsShortStrDef(DstDef) then
    begin
      MaxLen := PirDefSize(DstDef) - 1;
      if MaxLen < 1 then MaxLen := 255;
      Slot := EmitAlloca(PirDefSize(DstDef), 1);
      EnsureRtExtern('fpc_pir_sstr_from_cstr', '.proc extern @fpc_pir_sstr_from_cstr (%d: ptr, %m: i64, %s: ptr) : void, cc "c"');
      EmitBody('    call @fpc_pir_sstr_from_cstr(' + Slot + ', ' + IntToStr(MaxLen) + ', ' + LV.Reg + ')');
      Exit(MakeVal(Slot, 'ptr', DstDef, True));
    end;
  end;

  { Char to String }
  if N.convtype = tc_char_2_string then
  begin
    LV := EmitExpr(N.left);
    if PirIsShortStrDef(DstDef) and (LV.PirTy = 'i16') then
    begin
      { FPC pass_1 packs 1-char ShortString into Word((ch shl 8) or 1) }
      Slot := EmitAlloca(PirDefSize(DstDef), 1);
      EmitZeroInit(Slot, PirDefSize(DstDef), 1);
      EmitBody('    store.i16 ' + LV.Reg + ', ' + Slot + ', align 1');
      Exit(MakeVal(Slot, 'ptr', DstDef, True));
    end;
    LV := CoerceScalar(LV, 'i8', False, nil);
    if PirIsAnsiStrDef(DstDef) then
    begin
      EnsureRtExtern('fpc_pir_ansi_from_char', '.proc extern @fpc_pir_ansi_from_char (%c: i8 zeroext) : ptr, cc "c"');
      R := FW.FreshTmp('a');
      EmitBody('    ' + R + ' = call @fpc_pir_ansi_from_char(' + LV.Reg + ')');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    if PirIsShortStrDef(DstDef) then
    begin
      MaxLen := PirDefSize(DstDef) - 1;
      if MaxLen < 1 then MaxLen := 255;
      Slot := EmitAlloca(PirDefSize(DstDef), 1);
      EnsureRtExtern('fpc_pir_sstr_from_char', '.proc extern @fpc_pir_sstr_from_char (%d: ptr, %m: i64, %c: i8 zeroext) : void, cc "c"');
      EmitBody('    call @fpc_pir_sstr_from_char(' + Slot + ', ' + IntToStr(MaxLen) + ', ' + LV.Reg + ')');
      Exit(MakeVal(Slot, 'ptr', DstDef, True));
    end;
  end;

  { String to String }
  if N.convtype = tc_string_2_string then
  begin
    LV := EmitExpr(N.left);
    if PirIsShortStrDef(SrcDef) and PirIsAnsiStrDef(DstDef) then
    begin
      EnsureRtExtern('fpc_pir_sstr_to_ansi', '.proc extern @fpc_pir_sstr_to_ansi (%s: ptr) : ptr, cc "c"');
      R := FW.FreshTmp('a');
      EmitBody('    ' + R + ' = call @fpc_pir_sstr_to_ansi(' + LV.Reg + ')');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    if PirIsAnsiStrDef(SrcDef) and PirIsShortStrDef(DstDef) then
    begin
      MaxLen := PirDefSize(DstDef) - 1;
      if MaxLen < 1 then MaxLen := 255;
      Slot := EmitAlloca(PirDefSize(DstDef), 1);
      EnsureRtExtern('fpc_pir_sstr_from_ansi', '.proc extern @fpc_pir_sstr_from_ansi (%d: ptr, %m: i64, %s: ptr) : void, cc "c"');
      EmitBody('    call @fpc_pir_sstr_from_ansi(' + Slot + ', ' + IntToStr(MaxLen) + ', ' + LV.Reg + ')');
      Exit(MakeVal(Slot, 'ptr', DstDef, True));
    end;
    if PirIsUnicodeStrDef(SrcDef) and PirIsAnsiStrDef(DstDef) then
    begin
      EnsureRtExtern('fpc_pir_ustr_to_ansi', '.proc extern @fpc_pir_ustr_to_ansi (%u: ptr) : ptr, cc "c"');
      R := FW.FreshTmp('a');
      EmitBody('    ' + R + ' = call @fpc_pir_ustr_to_ansi(' + LV.Reg + ')');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    if PirIsAnsiStrDef(SrcDef) and PirIsUnicodeStrDef(DstDef) then
    begin
      EnsureRtExtern('fpc_pir_ustr_from_ansi', '.proc extern @fpc_pir_ustr_from_ansi (%s: ptr) : ptr, cc "c"');
      R := FW.FreshTmp('u');
      EmitBody('    ' + R + ' = call @fpc_pir_ustr_from_ansi(' + LV.Reg + ')');
      Exit(MakeVal(R, 'ptr', DstDef, False));
    end;
    Exit(CoerceToDef(LV, DstDef));
  end;

  { Nil to method pointer (16B zeroed) }
  if N.convtype = tc_nil_2_methodprocvar then
  begin
    Slot := EmitAlloca(16, 8);
    EmitZeroInit(Slot, 16, 8);
    Exit(MakeVal(Slot, 'ptr', DstDef, True));
  end;

  { Set to Set conversion (e.g. smallset -> jumbo set or size adjustment) }
  if N.convtype = tc_set_to_set then
  begin
    LV := EmitExpr(N.left);
    if PirIsJumboSetDef(DstDef) then
    begin
      DstSz := PirDefSize(DstDef);
      Slot := EmitAlloca(DstSz, 8);
      EmitZeroInit(Slot, DstSz, 8);
      if LV.IsAddr then
      begin
        SrcSz := PirDefSize(SrcDef);
        if SrcSz > DstSz then SrcSz := DstSz;
        EmitCopyMem(Slot, LV.Reg, SrcSz, 1);
      end
      else
      begin
        R := CoerceScalar(LV, 'i64', False, nil).Reg;
        EmitBody('    store.i64 ' + R + ', ' + Slot + ', align 8');
      end;
      Exit(MakeVal(Slot, 'ptr', DstDef, True));
    end;
    if LV.IsAddr then
      Exit(LoadFromAddr(LV.Reg, DstDef));
    Exit(CoerceToDef(LV, DstDef));
  end;

  { Bitcast / explicit value typecast between same-sized types (e.g. float <-> int)
    ONLY when convtype is tc_equal/tc_none (NOT tc_int_2_real like single(intval)!) }
  if (nf_explicit in N.flags) and ((N.convtype = tc_equal) or (N.convtype = tc_none)) and
     (SrcDef <> nil) and (DstDef <> nil) and
     (not PirIsAggDef(SrcDef)) and (not PirIsAggDef(DstDef)) and
     ((PirIsFloatDef(SrcDef) and PirIsIntDef(DstDef)) or
      (PirIsIntDef(SrcDef) and PirIsFloatDef(DstDef))) and
     (PirDefSize(SrcDef) = PirDefSize(DstDef)) then
  begin
    LV := EmitExpr(N.left);
    R := FW.FreshTmp('bc');
    EmitBody('    ' + R + ' = bitcast.' + PirScalarType(DstDef) + ' ' + LV.Reg);
    Exit(MakeVal(R, PirScalarType(DstDef), DstDef, False));
  end;

  { General type conversion }
  LV := EmitExpr(N.left);
  if (N.convtype = tc_int_2_bool) or (N.convtype = tc_bool_2_bool) then
  begin
    R := ToBoolI8(LV);
    Exit(CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(DstDef), False, DstDef));
  end;
  if N.convtype = tc_bool_2_int then
  begin
    R := ToBoolI8(LV);
    Exit(CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(DstDef), False, DstDef));
  end;

  Result := CoerceToDef(LV, DstDef);
end;

function TPirCodeGen.EmitBinOpNode(N: tbinarynode): TPirVal;
var
  LDef, RDef, ResDef: tdef;
  LV, RV: TPirVal;
  OpTy, LReg, RReg, R, R2, R3, OpName, Slot: AnsiString;
  ResSlot, LhsB, RhsB, LblRhs, LblEnd: AnsiString;
  IsSigned, IsFloat, IsPtr: Boolean;
  SetSz: Int64;
begin
  LDef := N.left.resultdef;
  RDef := N.right.resultdef;
  ResDef := N.resultdef;

  { Short-circuit boolean AND / OR }
  if ((N.nodetype = andn) or (N.nodetype = orn)) and PirIsBoolDef(ResDef) then
  begin
    ResSlot := EmitAlloca(1, 1);
    LV := EmitExpr(N.left);
    LhsB := ToBoolI8(LV);
    EmitBody('    store.i8 ' + LhsB + ', ' + ResSlot + ', align 1');
    LblRhs := FW.FreshLabel('Lsc_rhs_');
    LblEnd := FW.FreshLabel('Lsc_end_');
    if N.nodetype = andn then
      EmitBr(LhsB, LblRhs, LblEnd)
    else
      EmitBr(LhsB, LblEnd, LblRhs);
    EmitLabel(LblRhs);
    RV := EmitExpr(N.right);
    RhsB := ToBoolI8(RV);
    EmitBody('    store.i8 ' + RhsB + ', ' + ResSlot + ', align 1');
    EmitJmp(LblEnd);
    EmitLabel(LblEnd);
    R := FW.FreshTmp('sc');
    EmitBody('    ' + R + ' = load.i8 ' + ResSlot + ', align 1');
    Exit(CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(ResDef), False, ResDef));
  end;

  { Boolean XOR (normalized so ByteBool/Boolean mix works cleanly) }
  if (N.nodetype = xorn) and PirIsBoolDef(ResDef) then
  begin
    LV := EmitExpr(N.left);
    RV := EmitExpr(N.right);
    LhsB := ToBoolI8(LV);
    RhsB := ToBoolI8(RV);
    R := FW.FreshTmp('bx');
    EmitBody('    ' + R + ' = cmp_ne.i8 ' + LhsB + ', ' + RhsB);
    Exit(CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(ResDef), False, ResDef));
  end;

  { Set membership: x in s }
  if N.nodetype = inn then
  begin
    LV := CoerceScalar(EmitExpr(N.left), 'i64', False, nil);
    RV := EmitExpr(N.right);
    { Subtract setbase if non-zero (applies to both jumbo and small sets) }
    LReg := LV.Reg;
    if (RDef <> nil) and (RDef.typ = setdef) and (tsetdef(RDef).setbase <> 0) then
    begin
      R2 := FW.FreshTmp('sb');
      EmitBody('    ' + R2 + ' = sub.i64 ' + LReg + ', ' + IntToStr(tsetdef(RDef).setbase));
      LReg := R2;
      LV := MakeVal(LReg, 'i64', nil, False);
    end;
    if PirIsJumboSetDef(RDef) or RV.IsAddr then
    begin
      SetSz := PirDefSize(RDef);
      if SetSz < 1 then SetSz := 32;
      EnsureRtExtern('_SetIn', '.proc extern @_SetIn (%s: ptr, %o: i32 signext, %n: i32 signext) : i32, cc "c", signext');
      R2 := CoerceScalar(LV, 'i32', True, nil).Reg;
      R3 := FW.FreshTmp('si');
      EmitBody('    ' + R3 + ' = call @_SetIn(' + RV.Reg + ', ' + R2 + ', ' + IntToStr(SetSz) + ')');
      R := FW.FreshTmp('inb');
      EmitBody('    ' + R + ' = cmp_ne.i32 ' + R3 + ', 0');
      Exit(MakeVal(R, 'i8', ResDef, False));
    end;
    { Small set (<=64 bits): (ord <u 64) & (((set >> ord) & 1) != 0)
      Guard against hardware shift-amount masking (e.g. length=65 mod 64 = 1)! }
    RReg := CoerceScalar(RV, 'i64', False, nil).Reg;
    LhsB := FW.FreshTmp('rng');
    EmitBody('    ' + LhsB + ' = cmp_lt_u.i64 ' + LReg + ', 64');
    R2 := FW.FreshTmp('sh');
    EmitBody('    ' + R2 + ' = shr.i64 ' + RReg + ', ' + LReg);
    R3 := FW.FreshTmp('am');
    EmitBody('    ' + R3 + ' = and.i64 ' + R2 + ', 1');
    RhsB := FW.FreshTmp('ib');
    EmitBody('    ' + RhsB + ' = cmp_ne.i64 ' + R3 + ', 0');
    R := FW.FreshTmp('inb');
    EmitBody('    ' + R + ' = and.i8 ' + RhsB + ', ' + LhsB);
    Exit(MakeVal(R, 'i8', ResDef, False));
  end;

  { Jumbo set binary ops (+, -, *, ><, =, <>, <=, >=) }
  if (PirIsJumboSetDef(LDef) or PirIsJumboSetDef(RDef) or PirIsJumboSetDef(ResDef)) and
     (N.nodetype in [addn, subn, muln, symdifn, equaln, unequaln, lten, gten]) then
  begin
    SetSz := PirDefSize(LDef);
    if PirDefSize(RDef) > SetSz then SetSz := PirDefSize(RDef);
    if SetSz < 1 then SetSz := 32;
    LV := EmitExpr(N.left);
    RV := EmitExpr(N.right);
    if not LV.IsAddr then LV := CoerceToDef(LV, RDef);
    if not RV.IsAddr then RV := CoerceToDef(RV, LDef);
    if N.nodetype in [equaln, unequaln, lten, gten] then
    begin
      R2 := FW.FreshTmp('sc');
      R := FW.FreshTmp('sb');
      if (N.nodetype = equaln) or (N.nodetype = unequaln) then
      begin
        EnsureRtExtern('_SetEqual', '.proc extern @_SetEqual (%a: ptr, %b: ptr, %n: i32 signext) : i32, cc "c", signext');
        EmitBody('    ' + R2 + ' = call @_SetEqual(' + LV.Reg + ', ' + RV.Reg + ', ' + IntToStr(SetSz) + ')');
        if N.nodetype = equaln then EmitBody('    ' + R + ' = cmp_ne.i32 ' + R2 + ', 0')
        else EmitBody('    ' + R + ' = cmp_eq.i32 ' + R2 + ', 0');
      end
      else if N.nodetype = lten then
      begin
        EnsureRtExtern('_SetSubset', '.proc extern @_SetSubset (%a: ptr, %b: ptr, %n: i32 signext) : i32, cc "c", signext');
        EmitBody('    ' + R2 + ' = call @_SetSubset(' + LV.Reg + ', ' + RV.Reg + ', ' + IntToStr(SetSz) + ')');
        EmitBody('    ' + R + ' = cmp_ne.i32 ' + R2 + ', 0');
      end
      else
      begin
        EnsureRtExtern('_SetSubset', '.proc extern @_SetSubset (%a: ptr, %b: ptr, %n: i32 signext) : i32, cc "c", signext');
        EmitBody('    ' + R2 + ' = call @_SetSubset(' + RV.Reg + ', ' + LV.Reg + ', ' + IntToStr(SetSz) + ')');
        EmitBody('    ' + R + ' = cmp_ne.i32 ' + R2 + ', 0');
      end;
      Exit(MakeVal(R, 'i8', ResDef, False));
    end;
    Slot := EmitAlloca(SetSz, 8);
    if N.nodetype = addn then
    begin
      EnsureRtExtern('_SetUnion', '.proc extern @_SetUnion (%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"');
      EmitBody('    call @_SetUnion(' + Slot + ', ' + LV.Reg + ', ' + RV.Reg + ', ' + IntToStr(SetSz) + ')');
    end
    else if N.nodetype = muln then
    begin
      EnsureRtExtern('_SetInter', '.proc extern @_SetInter (%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"');
      EmitBody('    call @_SetInter(' + Slot + ', ' + LV.Reg + ', ' + RV.Reg + ', ' + IntToStr(SetSz) + ')');
    end
    else if N.nodetype = subn then
    begin
      EnsureRtExtern('_SetDiff', '.proc extern @_SetDiff (%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"');
      EmitBody('    call @_SetDiff(' + Slot + ', ' + LV.Reg + ', ' + RV.Reg + ', ' + IntToStr(SetSz) + ')');
    end
    else
    begin
      EnsureRtExtern('_SetSymDiff', '.proc extern @_SetSymDiff (%d: ptr, %a: ptr, %b: ptr, %n: i32 signext) : void, cc "c"');
      EmitBody('    call @_SetSymDiff(' + Slot + ', ' + LV.Reg + ', ' + RV.Reg + ', ' + IntToStr(SetSz) + ')');
    end;
    Exit(MakeVal(Slot, 'ptr', ResDef, True));
  end;

  { Small set (<=64 bits) binary ops }
  if (PirIsSmallSetDef(LDef) or PirIsSmallSetDef(RDef)) and
     (N.nodetype in [addn, subn, muln, symdifn, equaln, unequaln, lten, gten]) then
  begin
    LV := CoerceScalar(EmitExpr(N.left), 'i64', False, nil);
    RV := CoerceScalar(EmitExpr(N.right), 'i64', False, nil);
    LReg := LV.Reg; RReg := RV.Reg;
    if N.nodetype = addn then
    begin
      R := FW.FreshTmp('su');
      EmitBody('    ' + R + ' = or.i64 ' + LReg + ', ' + RReg);
      Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(ResDef), False, ResDef));
    end;
    if N.nodetype = muln then
    begin
      R := FW.FreshTmp('si');
      EmitBody('    ' + R + ' = and.i64 ' + LReg + ', ' + RReg);
      Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(ResDef), False, ResDef));
    end;
    if N.nodetype = subn then
    begin
      R2 := FW.FreshTmp('sn');
      R := FW.FreshTmp('sd');
      EmitBody('    ' + R2 + ' = not.i64 ' + RReg);
      EmitBody('    ' + R + ' = and.i64 ' + LReg + ', ' + R2);
      Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(ResDef), False, ResDef));
    end;
    if N.nodetype = symdifn then
    begin
      R := FW.FreshTmp('sx');
      EmitBody('    ' + R + ' = xor.i64 ' + LReg + ', ' + RReg);
      Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(ResDef), False, ResDef));
    end;
    if (N.nodetype = equaln) or (N.nodetype = unequaln) then
    begin
      R := FW.FreshTmp('sc');
      if N.nodetype = equaln then EmitBody('    ' + R + ' = cmp_eq.i64 ' + LReg + ', ' + RReg)
      else EmitBody('    ' + R + ' = cmp_ne.i64 ' + LReg + ', ' + RReg);
      Exit(MakeVal(R, 'i8', ResDef, False));
    end;
    if N.nodetype = lten then
    begin
      R2 := FW.FreshTmp('sn'); R3 := FW.FreshTmp('sa'); R := FW.FreshTmp('sl');
      EmitBody('    ' + R2 + ' = not.i64 ' + RReg);
      EmitBody('    ' + R3 + ' = and.i64 ' + LReg + ', ' + R2);
      EmitBody('    ' + R + ' = cmp_eq.i64 ' + R3 + ', 0');
      Exit(MakeVal(R, 'i8', ResDef, False));
    end;
    { gten }
    R2 := FW.FreshTmp('sn'); R3 := FW.FreshTmp('sa'); R := FW.FreshTmp('sg');
    EmitBody('    ' + R2 + ' = not.i64 ' + LReg);
    EmitBody('    ' + R3 + ' = and.i64 ' + RReg + ', ' + R2);
    EmitBody('    ' + R + ' = cmp_eq.i64 ' + R3 + ', 0');
    Exit(MakeVal(R, 'i8', ResDef, False));
  end;

  { Method pointer equality / inequality (16B compare) }
  if (PirIsMethodPtrDef(LDef) or PirIsMethodPtrDef(RDef)) and
     ((N.nodetype = equaln) or (N.nodetype = unequaln)) then
  begin
    LV := EmitExpr(N.left);
    RV := EmitExpr(N.right);
    if not LV.IsAddr then LV := CoerceToDef(LV, RDef);
    if not RV.IsAddr then RV := CoerceToDef(RV, LDef);
    LReg := FW.FreshTmp('mf1'); RReg := FW.FreshTmp('mf2');
    EmitBody('    ' + LReg + ' = load.ptr ' + LV.Reg + ', align 8');
    EmitBody('    ' + RReg + ' = load.ptr ' + RV.Reg + ', align 8');
    R2 := FW.FreshTmp('c1');
    EmitBody('    ' + R2 + ' = cmp_eq.ptr ' + LReg + ', ' + RReg);
    LReg := FW.FreshTmp('ms1'); RReg := FW.FreshTmp('ms2');
    EmitBody('    ' + LReg + ' = load.ptr ' + EmitPtrAdd(LV.Reg, 8) + ', align 8');
    EmitBody('    ' + RReg + ' = load.ptr ' + EmitPtrAdd(RV.Reg, 8) + ', align 8');
    R3 := FW.FreshTmp('c2');
    EmitBody('    ' + R3 + ' = cmp_eq.ptr ' + LReg + ', ' + RReg);
    R := FW.FreshTmp('meq');
    EmitBody('    ' + R + ' = and.i8 ' + R2 + ', ' + R3);
    if N.nodetype = unequaln then
    begin
      R2 := FW.FreshTmp('mne');
      EmitBody('    ' + R2 + ' = cmp_eq.i8 ' + R + ', 0');
      R := R2;
    end;
    Exit(MakeVal(R, 'i8', ResDef, False));
  end;

  { Pointer arithmetic: ptr +/- int, ptr - ptr }
  if (N.nodetype in [addn, subn]) and (PirIsPtrDef(LDef) or PirIsPtrDef(RDef)) and
     (not PirIsAnsiStrDef(LDef)) and (not PirIsAnsiStrDef(RDef)) and
     (not PirIsUnicodeStrDef(LDef)) and (not PirIsUnicodeStrDef(RDef)) then
  begin
    LV := EmitExpr(N.left);
    RV := EmitExpr(N.right);
    if (N.nodetype = subn) and (LV.PirTy = 'ptr') and (RV.PirTy = 'ptr') then
    begin
      LReg := FW.FreshTmp('p1'); RReg := FW.FreshTmp('p2'); R := FW.FreshTmp('pd');
      EmitBody('    ' + LReg + ' = ptrtoint.i64 ' + LV.Reg);
      EmitBody('    ' + RReg + ' = ptrtoint.i64 ' + RV.Reg);
      EmitBody('    ' + R + ' = sub.i64 ' + LReg + ', ' + RReg);
      Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(ResDef), True, ResDef));
    end;
    if LV.PirTy = 'ptr' then
    begin
      RReg := CoerceScalar(RV, 'i64', True, nil).Reg;
      if N.nodetype = subn then
      begin
        R2 := FW.FreshTmp('ng');
        EmitBody('    ' + R2 + ' = neg.i64 ' + RReg);
        RReg := R2;
      end;
      R := EmitPtrAddReg(LV.Reg, RReg);
      Exit(MakeVal(R, 'ptr', ResDef, False));
    end
    else
    begin
      LReg := CoerceScalar(LV, 'i64', True, nil).Reg;
      R := EmitPtrAddReg(RV.Reg, LReg);
      Exit(MakeVal(R, 'ptr', ResDef, False));
    end;
  end;

  { Evaluate both operands }
  LV := EmitExpr(N.left);
  RV := EmitExpr(N.right);

  { Comparisons }
  if N.nodetype in [equaln, unequaln, ltn, lten, gtn, gten] then
  begin
    IsFloat := PirIsFloatDef(LDef) or PirIsFloatDef(RDef);
    IsPtr := (not IsFloat) and ((LV.PirTy = 'ptr') or (RV.PirTy = 'ptr'));
    if IsFloat then
    begin
      if (LV.PirTy = 'f64') or (RV.PirTy = 'f64') then OpTy := 'f64' else OpTy := 'f32';
      LReg := CoerceScalar(LV, OpTy, True, nil).Reg;
      RReg := CoerceScalar(RV, OpTy, True, nil).Reg;
      case N.nodetype of
        equaln:   OpName := 'fcmp_oeq.';
        unequaln: OpName := 'fcmp_une.';
        ltn:      OpName := 'fcmp_olt.';
        lten:     OpName := 'fcmp_ole.';
        gtn:      OpName := 'fcmp_ogt.';
        gten:     OpName := 'fcmp_oge.';
      else OpName := 'fcmp_oeq.';
      end;
      R := FW.FreshTmp('fc');
      EmitBody('    ' + R + ' = ' + OpName + OpTy + ' ' + LReg + ', ' + RReg);
      Exit(MakeVal(R, 'i8', ResDef, False));
    end;
    if IsPtr then
    begin
      LReg := CoerceScalar(LV, 'ptr', False, nil).Reg;
      RReg := CoerceScalar(RV, 'ptr', False, nil).Reg;
      if (N.nodetype = equaln) or (N.nodetype = unequaln) then
      begin
        R := FW.FreshTmp('pc');
        if N.nodetype = equaln then EmitBody('    ' + R + ' = cmp_eq.ptr ' + LReg + ', ' + RReg)
        else EmitBody('    ' + R + ' = cmp_ne.ptr ' + LReg + ', ' + RReg);
        Exit(MakeVal(R, 'i8', ResDef, False));
      end;
      LReg := CoerceScalar(LV, 'i64', False, nil).Reg;
      RReg := CoerceScalar(RV, 'i64', False, nil).Reg;
      OpTy := 'i64';
      IsSigned := False;
    end
    else
    begin
      if (PirBitsOf(LV.PirTy) >= 64) or (PirBitsOf(RV.PirTy) >= 64) then OpTy := 'i64'
      else OpTy := 'i32';
      IsSigned := PirIsSignedDef(LDef) or PirIsSignedDef(RDef);
      LReg := CoerceScalar(LV, OpTy, IsSigned, nil).Reg;
      RReg := CoerceScalar(RV, OpTy, IsSigned, nil).Reg;
    end;
    case N.nodetype of
      equaln:   OpName := 'cmp_eq.';
      unequaln: OpName := 'cmp_ne.';
      ltn:      if IsSigned then OpName := 'cmp_lt_s.' else OpName := 'cmp_lt_u.';
      lten:     if IsSigned then OpName := 'cmp_le_s.' else OpName := 'cmp_le_u.';
      gtn:      if IsSigned then OpName := 'cmp_gt_s.' else OpName := 'cmp_gt_u.';
      gten:     if IsSigned then OpName := 'cmp_ge_s.' else OpName := 'cmp_ge_u.';
    else OpName := 'cmp_eq.';
    end;
    R := FW.FreshTmp('c');
    EmitBody('    ' + R + ' = ' + OpName + OpTy + ' ' + LReg + ', ' + RReg);
    Exit(MakeVal(R, 'i8', ResDef, False));
  end;

  { Floating-point arithmetic }
  if PirIsFloatDef(ResDef) or PirIsFloatDef(LDef) or PirIsFloatDef(RDef) or (N.nodetype = slashn) then
  begin
    if PirScalarType(ResDef) = 'f32' then OpTy := 'f32' else OpTy := 'f64';
    LReg := CoerceScalar(LV, OpTy, True, nil).Reg;
    RReg := CoerceScalar(RV, OpTy, True, nil).Reg;
    if N.nodetype = starstarn then
    begin
      EnsureRtExtern('fpc_pir_pow', '.proc extern @fpc_pir_pow (%a: f64, %b: f64) : f64, cc "c"');
      LReg := CoerceScalar(LV, 'f64', True, nil).Reg;
      RReg := CoerceScalar(RV, 'f64', True, nil).Reg;
      R := FW.FreshTmp('pw');
      EmitBody('    ' + R + ' = call @fpc_pir_pow(' + LReg + ', ' + RReg + ')');
      Exit(CoerceScalar(MakeVal(R, 'f64', nil, False), OpTy, True, ResDef));
    end;
    case N.nodetype of
      addn:   OpName := 'fadd.';
      subn:   OpName := 'fsub.';
      muln:   OpName := 'fmul.';
      slashn: OpName := 'fdiv.';
    else OpName := 'fadd.';
    end;
    R := FW.FreshTmp('fp');
    EmitBody('    ' + R + ' = ' + OpName + OpTy + ' ' + LReg + ', ' + RReg);
    Exit(MakeVal(R, OpTy, ResDef, False));
  end;

  { Integer arithmetic, bitwise, shifts }
  OpTy := PirScalarType(ResDef);
  if (OpTy <> 'i8') and (OpTy <> 'i16') and (OpTy <> 'i32') and (OpTy <> 'i64') then
    OpTy := 'i64';
  if (N.nodetype = shln) or (N.nodetype = shrn) then
  begin
    { Shift width is determined by LHS/result, never widened by shift-count width }
    if PirBitsOf(LV.PirTy) > PirBitsOf(OpTy) then
      OpTy := LV.PirTy;
  end
  else if (PirBitsOf(LV.PirTy) > PirBitsOf(OpTy)) or (PirBitsOf(RV.PirTy) > PirBitsOf(OpTy)) then
    OpTy := 'i64';
  IsSigned := PirIsSignedDef(ResDef) or PirIsSignedDef(LDef);
  LReg := CoerceScalar(LV, OpTy, IsSigned, nil).Reg;
  if (N.nodetype = shln) or (N.nodetype = shrn) then
    RReg := CoerceScalar(RV, OpTy, False, nil).Reg
  else
    RReg := CoerceScalar(RV, OpTy, IsSigned, nil).Reg;
  case N.nodetype of
    addn: OpName := 'add.';
    subn: OpName := 'sub.';
    muln: OpName := 'mul.';
    divn: if IsSigned then OpName := 'div_s.' else OpName := 'div_u.';
    modn: if IsSigned then OpName := 'rem_s.' else OpName := 'rem_u.';
    andn: OpName := 'and.';
    orn:  OpName := 'or.';
    xorn: OpName := 'xor.';
    shln: OpName := 'shl.';
    shrn: OpName := 'shr.';
  else OpName := 'add.';
  end;
  R := FW.FreshTmp('op');
  EmitBody('    ' + R + ' = ' + OpName + OpTy + ' ' + LReg + ', ' + RReg);
  Result := CoerceScalar(MakeVal(R, OpTy, ResDef, False), PirScalarType(ResDef), PirIsSignedDef(ResDef), ResDef);
end;

function TPirCodeGen.EmitCallNode(N: tcallnode): TPirVal;
var
  PD: tabstractprocdef;
  DirectPD: tprocdef;
  HasSret, IsVirtual, IsMethPtrCall, IsProcVarCall: Boolean;
  Sym, SigName, RetSlot, CallArgs, R, R2, ObjReg, VmtReg, FnPtrReg: AnsiString;
  NParas, I, VarArgCnt: LongInt;
  ParaRegs: array of AnsiString;
  ParaFilled: array of Boolean;
  VarArgRegs: array of AnsiString;
  P: tcallparanode;
  PSym: tparavarsym;
  AV, MPVal: TPirVal;
  VmtIdx: Int64;
  FirstArg: Boolean;
  RetPT: AnsiString;
  RetDestDef: tdef;
begin
  PD := N.procdefinition;
  if PD = nil then Exit(MakeZeroVal(N.resultdef));
  HasSret := PirProcHasSret(PD);

  NParas := 0;
  if PD.paras <> nil then NParas := PD.paras.Count;
  SetLength(ParaRegs, NParas);
  SetLength(ParaFilled, NParas);
  for I := 0 to NParas - 1 do
  begin
    ParaRegs[I] := '';
    ParaFilled[I] := False;
  end;
  VarArgCnt := 0;
  SetLength(VarArgRegs, 0);

  RetSlot := '';
  RetDestDef := nil;

  { Emit call-level temp initialization block if present }
  if N.callinitblock <> nil then
    EmitStmt(N.callinitblock);

  { Walk callparanode chain and evaluate each argument into its exact PD.paras slot }
  P := tcallparanode(N.left);
  while P <> nil do
  begin
    if P.fparainit <> nil then
      EmitStmt(P.fparainit);
    if (P.left <> nil) and (P.left.nodetype <> nothingn) then
    begin
      if (cpf_varargs_para in P.callparaflags) or (P.parasym = nil) then
      begin
        AV := EmitExpr(P.left);
        { C varargs default promotions: i8/i16 -> i32, f32 -> f64 }
        if (AV.PirTy = 'i8') or (AV.PirTy = 'i16') then
          AV := CoerceScalar(AV, 'i32', PirIsSignedDef(AV.Def), nil)
        else if AV.PirTy = 'f32' then
          AV := CoerceScalar(AV, 'f64', True, nil);
        SetLength(VarArgRegs, VarArgCnt + 1);
        VarArgRegs[VarArgCnt] := AV.Reg;
        VarArgCnt := VarArgCnt + 1;
      end
      else
      begin
        PSym := P.parasym;
        if (vo_is_funcret in PSym.varoptions) then
        begin
          RetSlot := EmitAddr(P.left).Reg;
          RetDestDef := P.left.resultdef;
        end
        else
        begin
          { Find PSym index in PD.paras }
          for I := 0 to NParas - 1 do
          begin
            if PD.paras[I] = PSym then
            begin
              if PirParamIsByRef(PSym) then
              begin
                if (vo_is_self in PSym.varoptions) and
                   (((PSym.vardef <> nil) and (PSym.vardef.typ = objectdef) and is_class(PSym.vardef)) or
                    PirIsPtrDef(P.left.resultdef)) then
                  ParaRegs[I] := CoerceScalar(EmitExpr(P.left), 'ptr', False, nil).Reg
                else if (vo_is_vmt in PSym.varoptions) or (vo_is_parentfp in PSym.varoptions) then
                  ParaRegs[I] := CoerceScalar(EmitExpr(P.left), 'ptr', False, nil).Reg
                else if PirIsOpenArrDef(PSym.vardef) and PirIsDynArrDef(P.left.resultdef) and (P.left.nodetype <> derefn) then
                  ParaRegs[I] := CoerceScalar(EmitExpr(P.left), 'ptr', False, nil).Reg
                else
                  ParaRegs[I] := EmitAddr(P.left).Reg;
              end
              else
              begin
                AV := EmitExpr(P.left);
                AV := CoerceToDef(AV, PSym.vardef);
                ParaRegs[I] := AV.Reg;
              end;
              ParaFilled[I] := True;
              Break;
            end;
          end;
        end;
      end;
    end;
    P := tcallparanode(P.right);
  end;

  { Ensure sret slot exists if HasSret }
  if HasSret and (RetSlot = '') then
  begin
    if N.funcretnode <> nil then
      RetSlot := EmitAddr(N.funcretnode).Reg
    else
      RetSlot := EmitAlloca(PirDefSize(PD.returndef), PirDefAlign(PD.returndef));
  end;

  { Fill any missing slots (e.g. default params, hidden self/vmt/parentfp) }
  ObjReg := '';
  IsProcVarCall := (N.right <> nil) or (PD.typ = procvardef);
  IsMethPtrCall := IsProcVarCall and
                   (((N.right <> nil) and PirIsMethodPtrDef(N.right.resultdef)) or
                    PirIsMethodPtrDef(PD));

  FnPtrReg := '';
  if IsProcVarCall then
  begin
    if N.right <> nil then
      MPVal := EmitExpr(N.right)
    else if N.methodpointer <> nil then
      MPVal := EmitExpr(N.methodpointer)
    else
      MPVal := MakeZeroVal(voidpointertype);
    if IsMethPtrCall then
    begin
      FnPtrReg := FW.FreshTmp('mfn');
      ObjReg := FW.FreshTmp('mslf');
      EmitBody('    ' + FnPtrReg + ' = load.ptr ' + MPVal.Reg + ', align 8');
      EmitBody('    ' + ObjReg + ' = load.ptr ' + EmitPtrAdd(MPVal.Reg, 8) + ', align 8');
    end
    else
      FnPtrReg := CoerceScalar(MPVal, 'ptr', False, nil).Reg;
  end
  else if (N.methodpointer <> nil) and (N.methodpointer.nodetype <> typen) then
  begin
    if (N.methodpointer.resultdef <> nil) and
       (((N.methodpointer.resultdef.typ = objectdef) and is_class(N.methodpointer.resultdef)) or
        (N.methodpointer.resultdef.typ = classrefdef) or
        is_interface(N.methodpointer.resultdef)) then
      ObjReg := CoerceScalar(EmitExpr(N.methodpointer), 'ptr', False, nil).Reg
    else
      ObjReg := EmitAddr(N.methodpointer).Reg;
  end;

  for I := 0 to NParas - 1 do
  begin
    PSym := tparavarsym(PD.paras[I]);
    if (vo_is_funcret in PSym.varoptions) then Continue;
    if not ParaFilled[I] then
    begin
      if (vo_is_self in PSym.varoptions) and (ObjReg <> '') then
        ParaRegs[I] := ObjReg
      else if (vo_is_self in PSym.varoptions) and (FCurSelfSlot <> '') then
      begin
        R := FW.FreshTmp('slf');
        EmitBody('    ' + R + ' = load.ptr ' + FCurSelfSlot + ', align 8');
        ParaRegs[I] := R;
      end
      else if (vo_is_parentfp in PSym.varoptions) and (FCurFrameSlot <> '') then
        ParaRegs[I] := FCurFrameSlot
      else if PirParamIsByRef(PSym) then
      begin
        R := FW.FreshTmp('nl');
        EmitBody('    ' + R + ' = const.ptr null');
        ParaRegs[I] := R;
      end
      else
        ParaRegs[I] := MakeZeroVal(PSym.vardef).Reg;
      ParaFilled[I] := True;
    end;
    if (vo_is_self in PSym.varoptions) and (ObjReg = '') then
      ObjReg := ParaRegs[I];
  end;

  { Build comma-separated PIR call argument list }
  CallArgs := '';
  FirstArg := True;
  if HasSret then
  begin
    CallArgs := RetSlot;
    FirstArg := False;
  end;
  for I := 0 to NParas - 1 do
  begin
    PSym := tparavarsym(PD.paras[I]);
    if (vo_is_funcret in PSym.varoptions) then Continue;
    if not FirstArg then CallArgs := CallArgs + ', ';
    FirstArg := False;
    CallArgs := CallArgs + ParaRegs[I];
  end;
  if IsMethPtrCall then
  begin
    { Check if PD.paras didn't already include vo_is_self }
    IsVirtual := False;
    for I := 0 to NParas - 1 do
      if vo_is_self in tparavarsym(PD.paras[I]).varoptions then IsVirtual := True;
    if not IsVirtual then
    begin
      if not FirstArg then CallArgs := CallArgs + ', ';
      FirstArg := False;
      CallArgs := CallArgs + ObjReg;
    end;
  end;
  { Append C varargs in source order (reverse of FPC callparanode chain) }
  for I := VarArgCnt - 1 downto 0 do
  begin
    if not FirstArg then CallArgs := CallArgs + ', ';
    FirstArg := False;
    CallArgs := CallArgs + VarArgRegs[I];
  end;

  if HasSret then RetPT := 'void' else RetPT := PirScalarType(PD.returndef);

  { Emit indirect call (procvar / methodptr / virtual method) or direct call }
  if IsProcVarCall then
  begin
    SigName := PirRegisterProcSig(FW, PD, IsMethPtrCall, False);
    if RetPT = 'void' then
      EmitBody('    call_indirect ' + PirSym(SigName) + ', ' + FnPtrReg + '(' + CallArgs + ')')
    else
    begin
      R := FW.FreshTmp('ic');
      EmitBody('    ' + R + ' = call_indirect ' + PirSym(SigName) + ', ' + FnPtrReg + '(' + CallArgs + ')');
    end;
  end
  else
  begin
    DirectPD := tprocdef(PD);
    IsVirtual := (po_virtualmethod in DirectPD.procoptions) and
                 (not (cnf_inherited in N.callnodeflags)) and
                 (N.methodpointer <> nil) and (N.methodpointer.nodetype <> typen) and
                 (DirectPD.struct <> nil) and (not is_objectpascal_helper(DirectPD.struct)) and
                 ((N.vmt_entry <> nil) or ((ObjReg <> '') and (DirectPD.extnumber >= 0) and is_class(DirectPD.struct)));
    if IsVirtual then
    begin
      if N.vmt_entry <> nil then
      begin
        VmtReg := EmitAddr(N.vmt_entry).Reg;
        FnPtrReg := FW.FreshTmp('vfn');
        EmitBody('    ' + FnPtrReg + ' = load.ptr ' + VmtReg + ', align 8');
      end
      else
      begin
        if (N.methodpointer <> nil) and (N.methodpointer.resultdef <> nil) and
           (N.methodpointer.resultdef.typ = classrefdef) then
          VmtReg := ObjReg
        else
        begin
          VmtReg := FW.FreshTmp('vmt');
          EmitBody('    ' + VmtReg + ' = load.ptr ' + ObjReg + ', align 8');
        end;
        VmtIdx := tobjectdef(DirectPD.struct).vmtmethodoffset(DirectPD.extnumber);
        FnPtrReg := FW.FreshTmp('vfn');
        EmitBody('    ' + FnPtrReg + ' = load.ptr ' + EmitPtrAdd(VmtReg, VmtIdx) + ', align 8');
      end;
      SigName := PirRegisterProcSig(FW, PD, False, False);
      if RetPT = 'void' then
        EmitBody('    call_indirect ' + PirSym(SigName) + ', ' + FnPtrReg + '(' + CallArgs + ')')
      else
      begin
        R := FW.FreshTmp('vc');
        EmitBody('    ' + R + ' = call_indirect ' + PirSym(SigName) + ', ' + FnPtrReg + '(' + CallArgs + ')');
      end;
    end
    else
    begin
      Sym := EnsureExternProc(DirectPD);
      if RetPT = 'void' then
        EmitBody('    call ' + PirSym(Sym) + '(' + CallArgs + ')')
      else
      begin
        R := FW.FreshTmp('c');
        EmitBody('    ' + R + ' = call ' + PirSym(Sym) + '(' + CallArgs + ')');
      end;
    end;
  end;

  { Execute any parameter copyback statements (e.g. out/var temp conversions) }
  P := tcallparanode(N.left);
  while P <> nil do
  begin
    if P.paracopyback <> nil then
      EmitStmt(P.paracopyback);
    P := tcallparanode(P.right);
  end;

  if HasSret then
    Result := MakeVal(RetSlot, 'ptr', N.resultdef, True)
  else if RetPT = 'void' then
    Result := MakeVoidVal
  else
    Result := MakeVal(R, RetPT, N.resultdef, False);

  if (not HasSret) and (RetPT <> 'void') then
  begin
    if (RetSlot <> '') and (RetDestDef <> nil) then
      StoreToAddr(RetSlot, RetDestDef, Result)
    else if N.funcretnode <> nil then
      StoreToAddr(EmitAddr(N.funcretnode).Reg, N.funcretnode.resultdef, Result);
  end;

  if N.callcleanupblock <> nil then
    EmitStmt(N.callcleanupblock);
end;

function TPirCodeGen.EmitInlineNode(N: tinlinenode): TPirVal;
var
  P1, P2: tnode;
  LV, RV, V: TPirVal;
  R, R2, R3, PT, Lbl1, Lbl2, Lbl3, Slot: AnsiString;
  SetSz: Int64;
  Para: tcallparanode;
begin
  case N.inlinenumber of
    in_succ_x, in_pred_x:
      begin
        LV := EmitExpr(N.left);
        PT := PirScalarType(N.resultdef);
        R2 := CoerceScalar(LV, PT, PirIsSignedDef(N.resultdef), N.resultdef).Reg;
        R := FW.FreshTmp('sp');
        if N.inlinenumber = in_succ_x then
          EmitBody('    ' + R + ' = add.' + PT + ' ' + R2 + ', 1')
        else
          EmitBody('    ' + R + ' = sub.' + PT + ' ' + R2 + ', 1');
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_ord_x, in_chr_byte:
      Exit(CoerceToDef(EmitExpr(N.left), N.resultdef));

    in_const_odd:
      begin
        LV := EmitExpr(N.left);
        R2 := FW.FreshTmp('oa');
        EmitBody('    ' + R2 + ' = and.' + LV.PirTy + ' ' + LV.Reg + ', 1');
        R := FW.FreshTmp('od');
        EmitBody('    ' + R + ' = cmp_ne.' + LV.PirTy + ' ' + R2 + ', 0');
        Exit(MakeVal(R, 'i8', N.resultdef, False));
      end;

    in_lo_word, in_lo_long, in_lo_qword:
      begin
        LV := EmitExpr(N.left);
        Exit(CoerceScalar(LV, PirScalarType(N.resultdef), False, N.resultdef));
      end;

    in_hi_word, in_hi_long, in_hi_qword:
      begin
        LV := EmitExpr(N.left);
        if N.inlinenumber = in_hi_word then SetSz := 8
        else if N.inlinenumber = in_hi_long then SetSz := 16
        else SetSz := 32;
        R2 := FW.FreshTmp('hs');
        EmitBody('    ' + R2 + ' = shr.' + LV.PirTy + ' ' + LV.Reg + ', ' + IntToStr(SetSz));
        Exit(CoerceScalar(MakeVal(R2, LV.PirTy, nil, False), PirScalarType(N.resultdef), False, N.resultdef));
      end;

    in_inc_x, in_dec_x:
      begin
        { tcallparanode: P1 = var (first in chain), P2 = optional delta (second in chain) }
        P1 := N.left; P2 := nil;
        if (P1 <> nil) and (P1.nodetype = callparan) then
        begin
          Para := tcallparanode(P1);
          P1 := Para.left;
          if Para.right <> nil then
            P2 := tcallparanode(Para.right).left;
        end;
        LV := EmitAddr(P1);
        V := LoadFromAddrAlign(LV.Reg, P1.resultdef, LV.Align);
        if P2 <> nil then
        begin
          if V.PirTy = 'ptr' then
            RV := CoerceScalar(EmitExpr(P2), 'i64', True, nil)
          else
            RV := CoerceScalar(EmitExpr(P2), V.PirTy, PirIsSignedDef(P1.resultdef), P1.resultdef);
        end
        else
        begin
          R2 := FW.FreshTmp('one');
          if V.PirTy = 'ptr' then
          begin
            EmitBody('    ' + R2 + ' = const.i64 1');
            RV := MakeVal(R2, 'i64', nil, False);
          end
          else
          begin
            EmitBody('    ' + R2 + ' = const.' + V.PirTy + ' 1');
            RV := MakeVal(R2, V.PirTy, P1.resultdef, False);
          end;
        end;
        if V.PirTy = 'ptr' then
        begin
          R2 := CoerceScalar(RV, 'i64', True, nil).Reg;
          if (P1.resultdef <> nil) and (P1.resultdef.typ = pointerdef) and
             (PirDefSize(tpointerdef(P1.resultdef).pointeddef) > 1) then
          begin
            R3 := FW.FreshTmp('ps');
            EmitBody('    ' + R3 + ' = mul.i64 ' + R2 + ', ' + IntToStr(PirDefSize(tpointerdef(P1.resultdef).pointeddef)));
            R2 := R3;
          end;
          if N.inlinenumber = in_dec_x then
          begin
            R3 := FW.FreshTmp('ng');
            EmitBody('    ' + R3 + ' = neg.i64 ' + R2);
            R2 := R3;
          end;
          R := EmitPtrAddReg(V.Reg, R2);
          StoreToAddrAlign(LV.Reg, P1.resultdef, MakeVal(R, 'ptr', P1.resultdef, False), LV.Align);
        end
        else
        begin
          R := FW.FreshTmp('id');
          if N.inlinenumber = in_inc_x then
            EmitBody('    ' + R + ' = add.' + V.PirTy + ' ' + V.Reg + ', ' + RV.Reg)
          else
            EmitBody('    ' + R + ' = sub.' + V.PirTy + ' ' + V.Reg + ', ' + RV.Reg);
          StoreToAddrAlign(LV.Reg, P1.resultdef, MakeVal(R, V.PirTy, P1.resultdef, False), LV.Align);
        end;
        Exit(MakeVoidVal);
      end;

    in_include_x_y, in_exclude_x_y:
      begin
        { tcallparanode: P1 = set var (first in chain), P2 = elem (second in chain) }
        Para := tcallparanode(N.left);
        P1 := Para.left;
        P2 := tcallparanode(Para.right).left;
        LV := EmitAddr(P1);
        RV := CoerceScalar(EmitExpr(P2), 'i64', False, nil);
        if (P1.resultdef <> nil) and (P1.resultdef.typ = setdef) and (tsetdef(P1.resultdef).setbase <> 0) then
        begin
          R2 := FW.FreshTmp('sb');
          EmitBody('    ' + R2 + ' = sub.i64 ' + RV.Reg + ', ' + IntToStr(tsetdef(P1.resultdef).setbase));
          RV := MakeVal(R2, 'i64', nil, False);
        end;
        if PirIsJumboSetDef(P1.resultdef) then
        begin
          SetSz := PirDefSize(P1.resultdef);
          R2 := CoerceScalar(RV, 'i32', True, nil).Reg;
          if N.inlinenumber = in_include_x_y then
          begin
            EnsureRtExtern('_SetInclude', '.proc extern @_SetInclude (%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"');
            EmitBody('    call @_SetInclude(' + LV.Reg + ', ' + R2 + ', ' + IntToStr(SetSz) + ')');
          end
          else
          begin
            EnsureRtExtern('_SetExclude', '.proc extern @_SetExclude (%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"');
            EmitBody('    call @_SetExclude(' + LV.Reg + ', ' + R2 + ', ' + IntToStr(SetSz) + ')');
          end;
        end
        else
        begin
          V := LoadFromAddrAlign(LV.Reg, P1.resultdef, LV.Align);
          R := CoerceScalar(V, 'i64', False, nil).Reg;
          { Guard against out-of-range ordinals wrapping mod 64 }
          Lbl1 := FW.FreshTmp('rng');
          EmitBody('    ' + Lbl1 + ' = cmp_lt_u.i64 ' + RV.Reg + ', 64');
          Lbl2 := FW.FreshTmp('om');
          EmitBody('    ' + Lbl2 + ' = and.i64 ' + RV.Reg + ', 63');
          Lbl3 := FW.FreshTmp('sh');
          EmitBody('    ' + Lbl3 + ' = shl.i64 1, ' + Lbl2);
          R2 := FW.FreshTmp('bit');
          EmitBody('    ' + R2 + ' = select.i64 ' + Lbl1 + ', ' + Lbl3 + ', 0');
          R3 := FW.FreshTmp('ns');
          if N.inlinenumber = in_include_x_y then
            EmitBody('    ' + R3 + ' = or.i64 ' + R + ', ' + R2)
          else
          begin
            PT := FW.FreshTmp('nb');
            EmitBody('    ' + PT + ' = not.i64 ' + R2);
            EmitBody('    ' + R3 + ' = and.i64 ' + R + ', ' + PT);
          end;
          StoreToAddrAlign(LV.Reg, P1.resultdef, CoerceScalar(MakeVal(R3, 'i64', nil, False), PirScalarType(P1.resultdef), False, P1.resultdef), LV.Align);
        end;
        Exit(MakeVoidVal);
      end;

    in_length_x:
      begin
        if PirIsShortStrDef(N.left.resultdef) then
        begin
          LV := EmitAddr(N.left);
          R := FW.FreshTmp('sl');
          EmitBody('    ' + R + ' = load.i8 ' + LV.Reg + ', align 1');
          Exit(CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(N.resultdef), False, N.resultdef));
        end;
        if PirIsAnsiStrDef(N.left.resultdef) then
        begin
          LV := EmitExpr(N.left);
          EnsureRtExtern('fpc_pir_ansi_len', '.proc extern @fpc_pir_ansi_len (%s: ptr) : i64, cc "c"');
          R := FW.FreshTmp('al');
          EmitBody('    ' + R + ' = call @fpc_pir_ansi_len(' + LV.Reg + ')');
          Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(N.resultdef), True, N.resultdef));
        end;
        if PirIsUnicodeStrDef(N.left.resultdef) then
        begin
          LV := EmitExpr(N.left);
          EnsureRtExtern('fpc_pir_ustr_len', '.proc extern @fpc_pir_ustr_len (%s: ptr) : i64, cc "c"');
          R := FW.FreshTmp('ul');
          EmitBody('    ' + R + ' = call @fpc_pir_ustr_len(' + LV.Reg + ')');
          Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(N.resultdef), True, N.resultdef));
        end;
        if PirIsDynArrDef(N.left.resultdef) then
        begin
          LV := EmitExpr(N.left);
          EnsureRtExtern('fpc_pir_dynarr_len', '.proc extern @fpc_pir_dynarr_len (%a: ptr) : i64, cc "c"');
          R := FW.FreshTmp('dl');
          EmitBody('    ' + R + ' = call @fpc_pir_dynarr_len(' + LV.Reg + ')');
          Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(N.resultdef), True, N.resultdef));
        end;
        Exit(MakeZeroVal(N.resultdef));
      end;

    in_assigned_x:
      begin
        LV := EmitExpr(N.left);
        if PirIsMethodPtrDef(N.left.resultdef) then
        begin
          R2 := FW.FreshTmp('mf');
          EmitBody('    ' + R2 + ' = load.ptr ' + LV.Reg + ', align 8');
          R := FW.FreshTmp('asg');
          EmitBody('    ' + R + ' = cmp_ne.ptr ' + R2 + ', null');
          Exit(MakeVal(R, 'i8', N.resultdef, False));
        end;
        R := FW.FreshTmp('asg');
        EmitBody('    ' + R + ' = cmp_ne.ptr ' + CoerceScalar(LV, 'ptr', False, nil).Reg + ', null');
        Exit(MakeVal(R, 'i8', N.resultdef, False));
      end;

    in_abs_long:
      begin
        PT := PirScalarType(N.resultdef);
        LV := CoerceScalar(EmitExpr(N.left), PT, True, N.resultdef);
        R := FW.FreshTmp('abs');
        EmitBody('    ' + R + ' = abs.' + PT + ' ' + LV.Reg);
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_abs_real:
      begin
        PT := PirScalarType(N.resultdef);
        if (PT <> 'f32') and (PT <> 'f64') then PT := 'f64';
        LV := CoerceScalar(EmitExpr(N.left), PT, True, N.resultdef);
        R := FW.FreshTmp('fa');
        EmitBody('    ' + R + ' = fabs.' + PT + ' ' + LV.Reg);
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_sqr_real:
      begin
        LV := EmitExpr(N.left);
        PT := PirScalarType(N.resultdef);
        R2 := CoerceScalar(LV, PT, True, nil).Reg;
        R := FW.FreshTmp('sq');
        EmitBody('    ' + R + ' = fmul.' + PT + ' ' + R2 + ', ' + R2);
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_sqrt_real:
      begin
        PT := PirScalarType(N.resultdef);
        if (PT <> 'f32') and (PT <> 'f64') then PT := 'f64';
        LV := CoerceScalar(EmitExpr(N.left), PT, True, N.resultdef);
        R := FW.FreshTmp('sr');
        EmitBody('    ' + R + ' = fsqrt.' + PT + ' ' + LV.Reg);
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_round_real:
      begin
        LV := CoerceScalar(EmitExpr(N.left), 'f64', True, nil);
        EnsureRtExtern('fpc_pir_round', '.proc extern @fpc_pir_round (%x: f64) : i64, cc "c"');
        R := FW.FreshTmp('rn');
        EmitBody('    ' + R + ' = call @fpc_pir_round(' + LV.Reg + ')');
        Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(N.resultdef), True, N.resultdef));
      end;

    in_trunc_real:
      begin
        LV := CoerceScalar(EmitExpr(N.left), 'f64', True, nil);
        R := FW.FreshTmp('tr');
        EmitBody('    ' + R + ' = fptosi.i64 ' + LV.Reg);
        Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(N.resultdef), True, N.resultdef));
      end;

    in_unaligned_x:
      begin
        if (N.left <> nil) and (N.left.nodetype = callparan) then
          P1 := tcallparanode(N.left).left
        else
          P1 := N.left;
        if (P1 <> nil) and (P1.nodetype in [loadn, subscriptn, vecn, derefn, temprefn]) then
        begin
          LV := EmitAddr(P1);
          if PirIsAggDef(N.resultdef) then
            Exit(MakeAddrVal(LV.Reg, N.resultdef, 1))
          else
            Exit(LoadFromAddrAlign(LV.Reg, N.resultdef, 1));
        end;
        Exit(EmitExpr(P1));
      end;

    in_aligned_x:
      begin
        if (N.left <> nil) and (N.left.nodetype = callparan) then
          Exit(EmitExpr(tcallparanode(N.left).left))
        else
          Exit(EmitExpr(N.left));
      end;

    in_get_frame, in_get_caller_addr, in_get_caller_frame:
      begin
        R := FW.FreshTmp('gf');
        EmitBody('    ' + R + ' = const.ptr null');
        Exit(MakeVal(R, 'ptr', N.resultdef, False));
      end;

    in_prefetch_var:
      Exit(MakeVoidVal);

    in_default_x:
      Exit(MakeZeroVal(N.resultdef));

    in_sar_x, in_sar_x_y:
      begin
        if N.left.nodetype = callparan then
        begin
          Para := tcallparanode(N.left);
          if Para.right <> nil then
          begin
            P2 := Para.left;
            P1 := tcallparanode(Para.right).left;
          end
          else
          begin
            P1 := Para.left; P2 := nil;
          end;
        end
        else
        begin
          P1 := N.left; P2 := nil;
        end;
        PT := PirScalarType(N.resultdef);
        LV := CoerceScalar(EmitExpr(P1), PT, True, N.resultdef);
        if P2 <> nil then RV := CoerceScalar(EmitExpr(P2), PT, False, nil)
        else
        begin
          R2 := FW.FreshTmp('one');
          EmitBody('    ' + R2 + ' = const.' + PT + ' 1');
          RV := MakeVal(R2, PT, nil, False);
        end;
        R := FW.FreshTmp('sar');
        EmitBody('    ' + R + ' = sar.' + PT + ' ' + LV.Reg + ', ' + RV.Reg);
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_rol_x, in_rol_x_y, in_ror_x, in_ror_x_y:
      begin
        if N.left.nodetype = callparan then
        begin
          Para := tcallparanode(N.left);
          if Para.right <> nil then begin P2 := Para.left; P1 := tcallparanode(Para.right).left; end
          else begin P1 := Para.left; P2 := nil; end;
        end
        else begin P1 := N.left; P2 := nil; end;
        PT := PirScalarType(N.resultdef);
        LV := CoerceScalar(EmitExpr(P1), PT, False, N.resultdef);
        if P2 <> nil then RV := CoerceScalar(EmitExpr(P2), PT, False, nil)
        else
        begin
          R2 := FW.FreshTmp('one');
          EmitBody('    ' + R2 + ' = const.' + PT + ' 1');
          RV := MakeVal(R2, PT, nil, False);
        end;
        R := FW.FreshTmp('rot');
        if (N.inlinenumber = in_rol_x) or (N.inlinenumber = in_rol_x_y) then
          EmitBody('    ' + R + ' = rotl.' + PT + ' ' + LV.Reg + ', ' + RV.Reg)
        else
          EmitBody('    ' + R + ' = rotr.' + PT + ' ' + LV.Reg + ', ' + RV.Reg);
        Exit(MakeVal(R, PT, N.resultdef, False));
      end;

    in_bsf_x, in_bsr_x, in_popcnt_x:
      begin
        LV := CoerceScalar(EmitExpr(N.left), 'i64', False, nil);
        if N.inlinenumber = in_bsf_x then
        begin
          R2 := FW.FreshTmp('bz');
          EmitBody('    ' + R2 + ' = cmp_eq.i64 ' + LV.Reg + ', 0');
          R3 := FW.FreshTmp('ctz');
          EmitBody('    ' + R3 + ' = ctz.i64 ' + LV.Reg);
          R := FW.FreshTmp('bsf');
          EmitBody('    ' + R + ' = select.i64 ' + R2 + ', 255, ' + R3);
        end
        else if N.inlinenumber = in_bsr_x then
        begin
          R2 := FW.FreshTmp('bz');
          EmitBody('    ' + R2 + ' = cmp_eq.i64 ' + LV.Reg + ', 0');
          R3 := FW.FreshTmp('clz');
          EmitBody('    ' + R3 + ' = clz.i64 ' + LV.Reg);
          Slot := FW.FreshTmp('bs');
          EmitBody('    ' + Slot + ' = sub.i64 63, ' + R3);
          R := FW.FreshTmp('bsr');
          EmitBody('    ' + R + ' = select.i64 ' + R2 + ', 255, ' + Slot);
        end
        else
        begin
          R := FW.FreshTmp('pop');
          EmitBody('    ' + R + ' = popcnt.i64 ' + LV.Reg);
        end;
        Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(N.resultdef), False, N.resultdef));
      end;

    in_const_swap_word, in_const_swap_long, in_const_swap_qword:
      begin
        if N.inlinenumber = in_const_swap_word then PT := 'i16'
        else if N.inlinenumber = in_const_swap_long then PT := 'i32'
        else PT := 'i64';
        LV := CoerceScalar(EmitExpr(N.left), PT, False, nil);
        R := FW.FreshTmp('bsw');
        EmitBody('    ' + R + ' = bswap.' + PT + ' ' + LV.Reg);
        Exit(CoerceScalar(MakeVal(R, PT, nil, False), PirScalarType(N.resultdef), False, N.resultdef));
      end;
  end;

  { Default fallback for any other inline node }
  if N.left <> nil then EmitExpr(N.left);
  Result := MakeZeroVal(N.resultdef);
end;

procedure TPirCodeGen.EmitCaseNode(N: tcasenode);
var
  SelV: TPirVal;
  SelReg, SelTy, ElseLbl, EndLbl: AnsiString;
  IsSigned, IsStrCase: Boolean;
  BlkLbls: array of AnsiString;
  I, NB: LongInt;
  CB: pcaseblock;

  procedure EmitCaseTree(L: pcaselabel);
  var
    LoR, HiR, CmpLo, CmpHi, Both, NextLbl, StrSym, CmpR, SVal: AnsiString;
    SC: tstringconstnode;
  begin
    if L = nil then Exit;
    if L^.less <> nil then EmitCaseTree(L^.less);
    NextLbl := FW.FreshLabel('Lc_nx_');
    if IsStrCase then
    begin
      SC := L^._low_str;
      SVal := '';
      if (SC <> nil) and (SC.len > 0) and (SC.value_str <> nil) then
      begin
        SetLength(SVal, SC.len);
        Move(SC.value_str^, PAnsiChar(SVal)^, SC.len);
      end;
      StrSym := FW.InternAnsiString(SVal);
      LoR := FW.FreshTmp('csa');
      EmitBody('    ' + LoR + ' = addr @' + StrSym);
      HiR := EmitPtrAdd(LoR, 24);
      EnsureRtExtern('fpc_pir_ansi_cmp', '.proc extern @fpc_pir_ansi_cmp (%a: ptr, %b: ptr) : i32, cc "c", signext');
      CmpR := FW.FreshTmp('sc');
      EmitBody('    ' + CmpR + ' = call @fpc_pir_ansi_cmp(' + SelReg + ', ' + HiR + ')');
      Both := FW.FreshTmp('seq');
      EmitBody('    ' + Both + ' = cmp_eq.i32 ' + CmpR + ', 0');
      EmitBr(Both, BlkLbls[L^.blockid], NextLbl);
      EmitLabel(NextLbl);
    end
    else if L^._low = L^._high then
    begin
      Both := FW.FreshTmp('ceq');
      EmitBody('    ' + Both + ' = cmp_eq.' + SelTy + ' ' + SelReg + ', ' + IntToStr(L^._low.svalue));
      EmitBr(Both, BlkLbls[L^.blockid], NextLbl);
      EmitLabel(NextLbl);
    end
    else
    begin
      CmpLo := FW.FreshTmp('clo');
      CmpHi := FW.FreshTmp('chi');
      Both := FW.FreshTmp('cin');
      if IsSigned then
      begin
        EmitBody('    ' + CmpLo + ' = cmp_ge_s.' + SelTy + ' ' + SelReg + ', ' + IntToStr(L^._low.svalue));
        EmitBody('    ' + CmpHi + ' = cmp_le_s.' + SelTy + ' ' + SelReg + ', ' + IntToStr(L^._high.svalue));
      end
      else
      begin
        EmitBody('    ' + CmpLo + ' = cmp_ge_u.' + SelTy + ' ' + SelReg + ', ' + IntToStr(L^._low.svalue));
        EmitBody('    ' + CmpHi + ' = cmp_le_u.' + SelTy + ' ' + SelReg + ', ' + IntToStr(L^._high.svalue));
      end;
      EmitBody('    ' + Both + ' = and.i8 ' + CmpLo + ', ' + CmpHi);
      EmitBr(Both, BlkLbls[L^.blockid], NextLbl);
      EmitLabel(NextLbl);
    end;
    if L^.greater <> nil then EmitCaseTree(L^.greater);
  end;

begin
  IsStrCase := PirIsAnsiStrDef(N.left.resultdef) or PirIsShortStrDef(N.left.resultdef);
  if IsStrCase then
  begin
    SelV := EmitExpr(N.left);
    if PirIsShortStrDef(N.left.resultdef) then
    begin
      EnsureRtExtern('fpc_pir_sstr_to_ansi', '.proc extern @fpc_pir_sstr_to_ansi (%s: ptr) : ptr, cc "c"');
      SelReg := FW.FreshTmp('csa');
      EmitBody('    ' + SelReg + ' = call @fpc_pir_sstr_to_ansi(' + SelV.Reg + ')');
    end
    else
      SelReg := SelV.Reg;
    SelTy := 'ptr';
    IsSigned := False;
  end
  else
  begin
    IsSigned := PirIsSignedDef(N.left.resultdef);
    SelV := CoerceScalar(EmitExpr(N.left), 'i64', IsSigned, nil);
    SelReg := SelV.Reg;
    SelTy := 'i64';
  end;

  NB := 0;
  if N.blocks <> nil then NB := N.blocks.Count;
  SetLength(BlkLbls, NB);
  for I := 0 to NB - 1 do
    BlkLbls[I] := FW.FreshLabel('Lc_b_');
  ElseLbl := FW.FreshLabel('Lc_else_');
  EndLbl := FW.FreshLabel('Lc_end_');

  EmitCaseTree(N.labels);
  EmitJmp(ElseLbl);

  for I := 0 to NB - 1 do
  begin
    EmitLabel(BlkLbls[I]);
    CB := pcaseblock(N.blocks[I]);
    if (CB <> nil) and (CB^.statement <> nil) then
      EmitStmt(CB^.statement);
    EmitJmp(EndLbl);
  end;

  EmitLabel(ElseLbl);
  if N.elseblock <> nil then
    EmitStmt(N.elseblock);
  EmitJmp(EndLbl);
  EmitLabel(EndLbl);
end;

procedure TPirCodeGen.EmitTryExceptNode(N: ttryexceptnode);
var
  FrameSlot, JmpBufPtr, ExcObjSlot, SJRes, IsExc, ExcObj, VmtSym, VmtAddr, IsMatch, IsNotNil: AnsiString;
  LblTry, LblExc, LblEnd, LblNext, LblHit: AnsiString;
  OnNode: tnode;
  ONC: tonnode;
  ExcVar: tlocalvarsym;
  SlotIdx: LongInt;
begin
  { Frame layout matching fpc_pir_rt.c: [0] jmpbuf, [384/656] obj, [392/664] prev }
  FrameSlot := EmitAlloca(672, 16);
  JmpBufPtr := FrameSlot;
  ExcObjSlot := EmitAlloca(8, 8);
  EmitBody('    store.ptr null, ' + ExcObjSlot + ', align 8');
  EnsureRtExtern('_PushExcFrame', '.proc extern @_PushExcFrame (%f: ptr) : void, cc "c"');
  EnsureRtExtern('_PopExcFrame', '.proc extern @_PopExcFrame () : void, cc "c"');
  EnsureRtExtern('_CurrentException', '.proc extern @_CurrentException () : ptr, cc "c"');
  EnsureRtExtern('_IsInstance', '.proc extern @_IsInstance (%o: ptr, %v: ptr) : i32, cc "c", signext');
  EnsureRtExtern('_Reraise', '.proc extern @_Reraise (%o: ptr) : void, cc "c"');
  EnsureRtExtern('__pir_setjmp', '.proc extern @__pir_setjmp (%buf: ptr) : i32, cc "c", signext, returns_twice');

  EmitBody('    call @_PushExcFrame(' + FrameSlot + ')');
  SJRes := FW.FreshTmp('sj');
  EmitBody('    ' + SJRes + ' = call @__pir_setjmp(' + JmpBufPtr + ')');
  IsExc := FW.FreshTmp('ie');
  EmitBody('    ' + IsExc + ' = cmp_ne.i32 ' + SJRes + ', 0');

  LblTry := FW.FreshLabel('Ltry_');
  LblExc := FW.FreshLabel('Lexc_');
  LblEnd := FW.FreshLabel('Ltryend_');
  EmitBr(IsExc, LblExc, LblTry);

  EmitLabel(LblTry);
  FTryStack[FTryStackLen].Kind := tkTryExcept;
  FTryStack[FTryStackLen].ActionSlot := '';
  FTryStack[FTryStackLen].LblFin := '';
  FTryStack[FTryStackLen].InTryBody := True;
  FTryStackLen := FTryStackLen + 1;
  if N.left <> nil then EmitStmt(N.left);
  FTryStackLen := FTryStackLen - 1;
  if not FCurTerm then
  begin
    EmitBody('    call @_PopExcFrame()');
    EmitJmp(LblEnd);
  end;

  EmitLabel(LblExc);
  { Save current exception object in per-try local slot immediately upon landing
    so nested try/except blocks cannot overwrite it via TLS g_cur_exc. }
  ExcObj := FW.FreshTmp('eo');
  EmitBody('    ' + ExcObj + ' = call @_CurrentException()');
  EmitBody('    store.ptr ' + ExcObj + ', ' + ExcObjSlot + ', align 8');
  FExcObjSlots[FExcObjDepth] := ExcObjSlot;
  FExcObjDepth := FExcObjDepth + 1;

  if N.right <> nil then
  begin
    { Chain of on-handlers in N.right, fallback in N.t1 }
    OnNode := N.right;
    while (OnNode <> nil) and (OnNode.nodetype = onn) do
    begin
      ONC := tonnode(OnNode);
      LblNext := FW.FreshLabel('Lon_nx_');
      ExcObj := FW.FreshTmp('eo');
      EmitBody('    ' + ExcObj + ' = load.ptr ' + ExcObjSlot + ', align 8');
      if ONC.excepttype <> nil then
      begin
        VmtSym := PirVmtSymName(ONC.excepttype);
        if not FW.HasGlobal(VmtSym) then
          FW.DeclareExternGlobal(VmtSym, '.data extern ' + PirSym(VmtSym) + ', ptr');
        VmtAddr := FW.FreshTmp('vm');
        EmitBody('    ' + VmtAddr + ' = addr ' + PirSym(VmtSym));
        IsMatch := FW.FreshTmp('im');
        EmitBody('    ' + IsMatch + ' = call @_IsInstance(' + ExcObj + ', ' + VmtAddr + ')');
        IsNotNil := FW.FreshTmp('ib');
        EmitBody('    ' + IsNotNil + ' = cmp_ne.i32 ' + IsMatch + ', 0');
        LblHit := FW.FreshLabel('Lon_hit_');
        EmitBr(IsNotNil, LblHit, LblNext);
        EmitLabel(LblHit);
      end;
      { Bind exception variable if present in excepTSymtable }
      if (ONC.excepTSymtable <> nil) and (ONC.excepTSymtable.SymList.Count > 0) then
      begin
        ExcVar := tlocalvarsym(ONC.excepTSymtable.SymList[0]);
        SlotIdx := FindSymSlot(Pointer(ExcVar));
        if SlotIdx < 0 then
        begin
          VmtAddr := EmitAlloca(8, 8);
          AddSymSlot(Pointer(ExcVar), VmtAddr, ExcVar.vardef, False, -1);
          SlotIdx := FSymCount - 1;
        end;
        EmitBody('    store.ptr ' + ExcObj + ', ' + FSyms[SlotIdx].SlotReg + ', align 8');
      end;
      if ONC.right <> nil then EmitStmt(ONC.right);
      EmitJmp(LblEnd);
      if ONC.excepttype <> nil then EmitLabel(LblNext);
      OnNode := ONC.left;
    end;
    if N.t1 <> nil then
    begin
      EmitStmt(N.t1);
      EmitJmp(LblEnd);
    end
    else
    begin
      ExcObj := FW.FreshTmp('eo');
      EmitBody('    ' + ExcObj + ' = load.ptr ' + ExcObjSlot + ', align 8');
      EmitBody('    call @_Reraise(' + ExcObj + ')');
      EmitUnreachable;
    end;
  end
  else if N.t1 <> nil then
  begin
    EmitStmt(N.t1);
    EmitJmp(LblEnd);
  end
  else
    EmitJmp(LblEnd);

  FExcObjDepth := FExcObjDepth - 1;
  EmitLabel(LblEnd);
end;

procedure TPirCodeGen.EmitTryFinallyNode(N: ttryfinallynode);
var
  FrameSlot, JmpBufPtr, SJRes, IsExc, ActionSlot, ExcObjSlot, ActVal, CmpA, ExcObj: AnsiString;
  LblTry, LblCaught, LblFin, LblReraise, LblEnd, LblDisp, LblNext: AnsiString;
  MyFrameIdx, I, SavedPend, PendEnd, Dst: LongInt;
  PE: TPendingExitEntry;
begin
  FrameSlot := EmitAlloca(672, 16);
  JmpBufPtr := FrameSlot;
  ActionSlot := EmitAlloca(4, 4);
  EmitBody('    store.i32 0, ' + ActionSlot + ', align 4');
  ExcObjSlot := EmitAlloca(8, 8);
  EmitBody('    store.ptr null, ' + ExcObjSlot + ', align 8');
  EnsureRtExtern('_PushExcFrame', '.proc extern @_PushExcFrame (%f: ptr) : void, cc "c"');
  EnsureRtExtern('_PopExcFrame', '.proc extern @_PopExcFrame () : void, cc "c"');
  EnsureRtExtern('_CurrentException', '.proc extern @_CurrentException () : ptr, cc "c"');
  EnsureRtExtern('_Reraise', '.proc extern @_Reraise (%o: ptr) : void, cc "c"');
  EnsureRtExtern('__pir_setjmp', '.proc extern @__pir_setjmp (%buf: ptr) : i32, cc "c", signext, returns_twice');

  EmitBody('    call @_PushExcFrame(' + FrameSlot + ')');
  SJRes := FW.FreshTmp('sj');
  EmitBody('    ' + SJRes + ' = call @__pir_setjmp(' + JmpBufPtr + ')');
  IsExc := FW.FreshTmp('ie');
  EmitBody('    ' + IsExc + ' = cmp_ne.i32 ' + SJRes + ', 0');

  LblTry := FW.FreshLabel('Ltf_try_');
  LblCaught := FW.FreshLabel('Ltf_exc_');
  LblFin := FW.FreshLabel('Ltf_fin_');
  LblReraise := FW.FreshLabel('Ltf_re_');
  LblEnd := FW.FreshLabel('Ltf_end_');

  EmitBr(IsExc, LblCaught, LblTry);

  EmitLabel(LblTry);
  MyFrameIdx := FTryStackLen;
  SavedPend := FPendingExitCount;
  FTryStack[MyFrameIdx].Kind := tkTryFinally;
  FTryStack[MyFrameIdx].ActionSlot := ActionSlot;
  FTryStack[MyFrameIdx].LblFin := LblFin;
  FTryStack[MyFrameIdx].InTryBody := True;
  FTryStackLen := FTryStackLen + 1;
  if N.left <> nil then EmitStmt(N.left);
  FTryStackLen := FTryStackLen - 1;
  if not FCurTerm then
  begin
    EmitBody('    call @_PopExcFrame()');
    EmitJmp(LblFin);
  end;

  EmitLabel(LblCaught);
  EmitBody('    store.i32 1, ' + ActionSlot + ', align 4');
  ExcObj := FW.FreshTmp('eo');
  EmitBody('    ' + ExcObj + ' = call @_CurrentException()');
  EmitBody('    store.ptr ' + ExcObj + ', ' + ExcObjSlot + ', align 8');
  EmitJmp(LblFin);

  EmitLabel(LblFin);
  if N.right <> nil then EmitStmt(N.right);
  if not FCurTerm then
  begin
    ActVal := FW.FreshTmp('act');
    EmitBody('    ' + ActVal + ' = load.i32 ' + ActionSlot + ', align 4');
    CmpA := FW.FreshTmp('ae');
    EmitBody('    ' + CmpA + ' = cmp_eq.i32 ' + ActVal + ', 1');
    LblNext := FW.FreshLabel('Ltf_ck_');
    EmitBr(CmpA, LblReraise, LblNext);

    EmitLabel(LblNext);
    PendEnd := FPendingExitCount;
    for I := SavedPend to PendEnd - 1 do
    begin
      if FPendingExits[I].FrameIdx = MyFrameIdx then
      begin
        PE := FPendingExits[I];
        CmpA := FW.FreshTmp('ad');
        EmitBody('    ' + CmpA + ' = cmp_eq.i32 ' + ActVal + ', ' + IntToStr(PE.ActionCode));
        LblDisp := FW.FreshLabel('Ltf_dp_');
        LblNext := FW.FreshLabel('Ltf_nx_');
        EmitBr(CmpA, LblDisp, LblNext);
        EmitLabel(LblDisp);
        EmitUnwindJump(PE.Kind, PE.TargetLbl, PE.TargetDepth);
        EmitLabel(LblNext);
      end;
    end;
    EmitJmp(LblEnd);
  end;
  Dst := SavedPend;
  for I := SavedPend to FPendingExitCount - 1 do
    if FPendingExits[I].FrameIdx <> MyFrameIdx then
    begin
      if Dst <> I then FPendingExits[Dst] := FPendingExits[I];
      Dst := Dst + 1;
    end;
  FPendingExitCount := Dst;

  EmitLabel(LblReraise);
  ExcObj := FW.FreshTmp('eo');
  EmitBody('    ' + ExcObj + ' = load.ptr ' + ExcObjSlot + ', align 8');
  EmitBody('    call @_Reraise(' + ExcObj + ')');
  EmitUnreachable;

  EmitLabel(LblEnd);
end;

procedure TPirCodeGen.EmitRaiseNode(N: traisenode);
var
  EV: TPirVal;
  ExcObj: AnsiString;
begin
  EnsureRtExtern('_Raise', '.proc extern @_Raise (%o: ptr) : void, cc "c"');
  EnsureRtExtern('_Reraise', '.proc extern @_Reraise (%o: ptr) : void, cc "c"');
  EnsureRtExtern('_CurrentException', '.proc extern @_CurrentException () : ptr, cc "c"');
  if N.left <> nil then
  begin
    EV := EmitExpr(N.left);
    EmitBody('    call @_Raise(' + EV.Reg + ')');
  end
  else
  begin
    ExcObj := FW.FreshTmp('eo');
    if FExcObjDepth > 0 then
      EmitBody('    ' + ExcObj + ' = load.ptr ' + FExcObjSlots[FExcObjDepth - 1] + ', align 8')
    else
      EmitBody('    ' + ExcObj + ' = call @_CurrentException()');
    EmitBody('    call @_Reraise(' + ExcObj + ')');
  end;
  EmitUnreachable;
end;

function TPirCodeGen.EmitExpr(N: tnode): TPirVal;
var
  Def: tdef;
  LV, RV: TPirVal;
  R, R2, R3, R4, R5, R6, PT, Sym, Slot: AnsiString;
  SC: tstringconstnode;
  SVal: AnsiString;
  Idx, I, Bytes: LongInt;
  Bits: QWord;
  PS: pconstset;
  VN: tloadvmtaddrnode;
  OD: tobjectdef;
  TargetPD: tabstractprocdef;
  WalkPI: tprocinfo;
begin
  if N = nil then Exit(MakeVoidVal);
  Def := N.resultdef;

  case N.nodetype of
    nothingn, errorn:
      Exit(MakeVoidVal);

    ordconstn:
      begin
        PT := PirScalarType(Def);
        if PT = 'void' then Exit(MakeVoidVal);
        R := FW.FreshTmp('c');
        if PT = 'ptr' then
        begin
          if tordconstnode(N).value.svalue = 0 then
            EmitBody('    ' + R + ' = const.ptr null')
          else
          begin
            R2 := FW.FreshTmp('ci');
            EmitBody('    ' + R2 + ' = const.i64 ' + IntToStr(tordconstnode(N).value.svalue));
            EmitBody('    ' + R + ' = inttoptr.ptr ' + R2);
          end;
        end
        else
          EmitBody('    ' + R + ' = const.' + PT + ' ' + IntToStr(tordconstnode(N).value.svalue));
        Exit(MakeVal(R, PT, Def, False));
      end;

    realconstn:
      begin
        PT := PirScalarType(Def);
        if (PT <> 'f32') and (PT <> 'f64') then PT := 'f64';
        R := FW.FreshTmp('cf');
        if PT = 'f32' then
          EmitBody('    ' + R + ' = const.f32 ' + PirFormatFloat32(Single(trealconstnode(N).value_real)))
        else
          EmitBody('    ' + R + ' = const.f64 ' + PirFormatFloat(trealconstnode(N).value_real));
        Exit(MakeVal(R, PT, Def, False));
      end;

    niln:
      begin
        R := FW.FreshTmp('nl');
        EmitBody('    ' + R + ' = const.ptr null');
        Exit(MakeVal(R, 'ptr', Def, False));
      end;

    pointerconstn:
      begin
        R := FW.FreshTmp('pc');
        if tpointerconstnode(N).value = 0 then
          EmitBody('    ' + R + ' = const.ptr null')
        else
        begin
          R2 := FW.FreshTmp('pi');
          EmitBody('    ' + R2 + ' = const.i64 ' + IntToStr(Int64(tpointerconstnode(N).value)));
          EmitBody('    ' + R + ' = inttoptr.ptr ' + R2);
        end;
        Exit(MakeVal(R, 'ptr', Def, False));
      end;

    stringconstn:
      begin
        SC := tstringconstnode(N);
        SVal := '';
        if (SC.len > 0) and (SC.value_str <> nil) then
        begin
          if SC.cst_type in [cst_widestring, cst_unicodestring] then
          begin
            { For wide/unicode string constants, SC.value_str is pcompilerwidestring:
              first field is data: ^Word (UTF-16 code units). }
            SetLength(SVal, SC.len);
            if PPointer(SC.value_str)^ <> nil then
              for I := 0 to SC.len - 1 do
              begin
                Idx := PWord(PPointer(SC.value_str)^)[I];
                if Idx < 256 then
                  SVal[I + 1] := AnsiChar(Byte(Idx))
                else
                  SVal[I + 1] := '?';
              end;
          end
          else
          begin
            SetLength(SVal, SC.len);
            Move(SC.value_str^, PAnsiChar(SVal)^, SC.len);
          end;
        end;
        if PirIsShortStrDef(Def) then
        begin
          Sym := FW.InternShortString(SVal);
          R := FW.FreshTmp('ss');
          EmitBody('    ' + R + ' = addr @' + Sym);
          Exit(MakeVal(R, 'ptr', Def, True));
        end;
        if PirIsAnsiStrDef(Def) then
        begin
          if Length(SVal) = 0 then
          begin
            R := FW.FreshTmp('as');
            EmitBody('    ' + R + ' = const.ptr null');
            Exit(MakeVal(R, 'ptr', Def, False));
          end;
          Sym := FW.InternAnsiString(SVal);
          R2 := FW.FreshTmp('ash');
          EmitBody('    ' + R2 + ' = addr @' + Sym);
          R := EmitPtrAdd(R2, 24);
          Exit(MakeVal(R, 'ptr', Def, False));
        end;
        if PirIsUnicodeStrDef(Def) then
        begin
          Sym := FW.InternAnsiString(SVal);
          R2 := FW.FreshTmp('ash');
          EmitBody('    ' + R2 + ' = addr @' + Sym);
          R3 := EmitPtrAdd(R2, 24);
          EnsureRtExtern('fpc_pir_ustr_from_ansi', '.proc extern @fpc_pir_ustr_from_ansi (%s: ptr) : ptr, cc "c"');
          R := FW.FreshTmp('us');
          EmitBody('    ' + R + ' = call @fpc_pir_ustr_from_ansi(' + R3 + ')');
          Exit(MakeVal(R, 'ptr', Def, False));
        end;
        Sym := FW.InternCString(SVal);
        R := FW.FreshTmp('cs');
        EmitBody('    ' + R + ' = addr @' + Sym);
        Exit(MakeVal(R, 'ptr', Def, False));
      end;

    setconstn:
      begin
        PS := tsetconstnode(N).value_set;
        Bytes := LongInt(PirDefSize(Def));
        if Bytes < 1 then Bytes := 4;
        if PirIsJumboSetDef(Def) then
        begin
          Slot := EmitAlloca(Bytes, 8);
          EmitZeroInit(Slot, Bytes, 8);
          if PS <> nil then
          begin
            for I := 0 to Bytes - 1 do
              if (I < 32) and (PByte(PS)[I] <> 0) then
                EmitBody('    store.i8 ' + IntToStr(PByte(PS)[I]) + ', ' + EmitPtrAdd(Slot, I) + ', align 1');
          end;
          Exit(MakeVal(Slot, 'ptr', Def, True));
        end;
        Bits := 0;
        if PS <> nil then
        begin
          for I := 0 to Bytes - 1 do
            if I < 8 then
              Bits := Bits or (QWord(PByte(PS)[I]) shl (I * 8));
        end;
        PT := PirScalarType(Def);
        R := FW.FreshTmp('set');
        EmitBody('    ' + R + ' = const.' + PT + ' ' + IntToStr(Int64(Bits)));
        Exit(MakeVal(R, PT, Def, False));
      end;

    setelementn:
      begin
        { [a] or [a..b] }
        LV := CoerceScalar(EmitExpr(tsetelementnode(N).left), 'i64', True, nil);
        if (Def <> nil) and (Def.typ = setdef) and (tsetdef(Def).setbase <> 0) then
        begin
          R2 := FW.FreshTmp('sb');
          EmitBody('    ' + R2 + ' = sub.i64 ' + LV.Reg + ', ' + IntToStr(tsetdef(Def).setbase));
          LV := MakeVal(R2, 'i64', nil, False);
        end;
        if PirIsJumboSetDef(Def) then
        begin
          Bytes := LongInt(PirDefSize(Def));
          Slot := EmitAlloca(Bytes, 8);
          EmitZeroInit(Slot, Bytes, 8);
          if tsetelementnode(N).right <> nil then
          begin
            RV := CoerceScalar(EmitExpr(tsetelementnode(N).right), 'i64', True, nil);
            if (Def <> nil) and (Def.typ = setdef) and (tsetdef(Def).setbase <> 0) then
            begin
              R2 := FW.FreshTmp('sb');
              EmitBody('    ' + R2 + ' = sub.i64 ' + RV.Reg + ', ' + IntToStr(tsetdef(Def).setbase));
              RV := MakeVal(R2, 'i64', nil, False);
            end;
            EnsureRtExtern('_SetIncludeRange', '.proc extern @_SetIncludeRange (%s: ptr, %lo: i32 signext, %hi: i32 signext, %n: i32 signext) : void, cc "c"');
            EmitBody('    call @_SetIncludeRange(' + Slot + ', ' + CoerceScalar(LV, 'i32', True, nil).Reg + ', ' + CoerceScalar(RV, 'i32', True, nil).Reg + ', ' + IntToStr(Bytes) + ')');
          end
          else
          begin
            EnsureRtExtern('_SetInclude', '.proc extern @_SetInclude (%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"');
            EmitBody('    call @_SetInclude(' + Slot + ', ' + CoerceScalar(LV, 'i32', True, nil).Reg + ', ' + IntToStr(Bytes) + ')');
          end;
          Exit(MakeVal(Slot, 'ptr', Def, True));
        end;
        { Small set (<=64 bits), guarded against out-of-range ordinals wrapping mod 64 }
        if tsetelementnode(N).right <> nil then
        begin
          RV := CoerceScalar(EmitExpr(tsetelementnode(N).right), 'i64', True, nil);
          if (Def <> nil) and (Def.typ = setdef) and (tsetdef(Def).setbase <> 0) then
          begin
            R2 := FW.FreshTmp('sb');
            EmitBody('    ' + R2 + ' = sub.i64 ' + RV.Reg + ', ' + IntToStr(tsetdef(Def).setbase));
            RV := MakeVal(R2, 'i64', nil, False);
          end;
          { Clamp lo >= 0, hi <= 63; empty if lo_c > hi_c or lo_c >= 64 or hi_c < 0 }
          R2 := FW.FreshTmp('lo0');
          EmitBody('    ' + R2 + ' = cmp_lt_s.i64 ' + LV.Reg + ', 0');
          R3 := FW.FreshTmp('loc');
          EmitBody('    ' + R3 + ' = select.i64 ' + R2 + ', 0, ' + LV.Reg);
          R2 := FW.FreshTmp('hi63');
          EmitBody('    ' + R2 + ' = cmp_gt_s.i64 ' + RV.Reg + ', 63');
          R4 := FW.FreshTmp('hic');
          EmitBody('    ' + R4 + ' = select.i64 ' + R2 + ', 63, ' + RV.Reg);
          R2 := FW.FreshTmp('v1');
          EmitBody('    ' + R2 + ' = cmp_le_s.i64 ' + R3 + ', ' + R4);
          R5 := FW.FreshTmp('v2');
          EmitBody('    ' + R5 + ' = cmp_lt_s.i64 ' + R3 + ', 64');
          R6 := FW.FreshTmp('v3');
          EmitBody('    ' + R6 + ' = cmp_ge_s.i64 ' + R4 + ', 0');
          Slot := FW.FreshTmp('va');
          EmitBody('    ' + Slot + ' = and.i8 ' + R2 + ', ' + R5);
          R5 := FW.FreshTmp('val');
          EmitBody('    ' + R5 + ' = and.i8 ' + Slot + ', ' + R6);
          { Safe masked shifts: ((~0 >> ((63 - hi_c) & 63)) & (~0 << (lo_c & 63))) }
          R2 := FW.FreshTmp('hr');
          EmitBody('    ' + R2 + ' = sub.i64 63, ' + R4);
          R6 := FW.FreshTmp('hrm');
          EmitBody('    ' + R6 + ' = and.i64 ' + R2 + ', 63');
          R4 := FW.FreshTmp('mhi');
          EmitBody('    ' + R4 + ' = shr.i64 -1, ' + R6);
          R6 := FW.FreshTmp('lom');
          EmitBody('    ' + R6 + ' = and.i64 ' + R3 + ', 63');
          R2 := FW.FreshTmp('mlo');
          EmitBody('    ' + R2 + ' = shl.i64 -1, ' + R6);
          R3 := FW.FreshTmp('msk');
          EmitBody('    ' + R3 + ' = and.i64 ' + R4 + ', ' + R2);
          R := FW.FreshTmp('sr');
          EmitBody('    ' + R + ' = select.i64 ' + R5 + ', ' + R3 + ', 0');
        end
        else
        begin
          R2 := FW.FreshTmp('rng');
          EmitBody('    ' + R2 + ' = cmp_lt_u.i64 ' + LV.Reg + ', 64');
          R3 := FW.FreshTmp('om');
          EmitBody('    ' + R3 + ' = and.i64 ' + LV.Reg + ', 63');
          R4 := FW.FreshTmp('sh');
          EmitBody('    ' + R4 + ' = shl.i64 1, ' + R3);
          R := FW.FreshTmp('se');
          EmitBody('    ' + R + ' = select.i64 ' + R2 + ', ' + R4 + ', 0');
        end;
        Exit(CoerceScalar(MakeVal(R, 'i64', nil, False), PirScalarType(Def), False, Def));
      end;

    loadn:
      Exit(EmitLoadNode(tloadnode(N), False));

    subscriptn:
      Exit(EmitSubscriptNode(tsubscriptnode(N), False));

    vecn:
      Exit(EmitVecNode(tvecnode(N), False));

    derefn:
      begin
        LV := EmitExpr(tderefnode(N).left);
        if PirIsAggDef(Def) then
          Exit(MakeVal(LV.Reg, 'ptr', Def, True))
        else
          Exit(LoadFromAddr(LV.Reg, Def));
      end;

    addrn:
      begin
        LV := EmitAddr(taddrnode(N).left);
        Exit(MakeVal(LV.Reg, 'ptr', Def, False));
      end;

    temprefn:
      begin
        Idx := FindTempSlot(Pointer(ttemprefnode(N).tempinfo));
        if Idx < 0 then
        begin
          Slot := EmitAlloca(PirDefSize(Def), PirDefAlign(Def));
          EmitZeroInit(Slot, PirDefSize(Def), PirDefAlign(Def));
          AddTempSlot(Pointer(ttemprefnode(N).tempinfo), Slot, Def);
          Idx := FTempCount - 1;
        end;
        if PirIsAggDef(Def) then
          Exit(MakeVal(FTemps[Idx].SlotReg, 'ptr', Def, True))
        else
          Exit(LoadFromAddr(FTemps[Idx].SlotReg, Def));
      end;

    loadvmtaddrn:
      begin
        VN := tloadvmtaddrnode(N);
        if (VN.left <> nil) and (VN.left.resultdef <> nil) and (VN.left.resultdef.typ = objectdef) then
        begin
          OD := tobjectdef(VN.left.resultdef);
          Sym := PirVmtSymName(OD);
          if not FW.HasGlobal(Sym) then
            FW.DeclareExternGlobal(Sym, '.data extern ' + PirSym(Sym) + ', ptr');
          R := FW.FreshTmp('vmt');
          EmitBody('    ' + R + ' = addr ' + PirSym(Sym));
          Exit(MakeVal(R, 'ptr', Def, False));
        end;
        Exit(MakeZeroVal(Def));
      end;

    rttin:
      begin
        if (trttinode(N).rttidef <> nil) and (RTTIWriter <> nil) then
        begin
          case trttinode(N).rttidatatype of
            rdt_normal:  SVal := RTTIWriter.get_rtti_label(trttinode(N).rttidef, trttinode(N).rttitype, False).name;
            rdt_ord2str: SVal := RTTIWriter.get_rtti_label_ord2str(trttinode(N).rttidef, trttinode(N).rttitype, False).name;
            rdt_str2ord: SVal := RTTIWriter.get_rtti_label_str2ord(trttinode(N).rttidef, trttinode(N).rttitype, False).name;
          else
            SVal := '';
          end;
          if SVal <> '' then
          begin
            Sym := PirSanitizeName(PirStripLeadingUnderscore(SVal));
            if not FW.HasGlobal(Sym) then
              FW.DeclareExternGlobal(Sym, '.data extern ' + PirSym(Sym) + ', ptr');
            R := FW.FreshTmp('rtti');
            EmitBody('    ' + R + ' = addr ' + PirSym(Sym));
            Exit(MakeVal(R, 'ptr', Def, True));
          end;
        end;
        Exit(MakeZeroVal(Def));
      end;

    loadparentfpn:
      begin
        TargetPD := tloadparentfpnode(N).parentpd;
        if (TargetPD = FCurPD) or (TargetPD = nil) then
        begin
          if FCurFrameSlot <> '' then
            Exit(MakeVal(FCurFrameSlot, 'ptr', Def, False));
        end;
        if FCurParentFpSlot <> '' then
        begin
          R := FW.FreshTmp('pfp');
          EmitBody('    ' + R + ' = load.ptr ' + FCurParentFpSlot + ', align 8');
          WalkPI := FCurPI.parent;
          while (WalkPI <> nil) and (TargetPD <> nil) and (WalkPI.procdef <> TargetPD) do
          begin
            R2 := FW.FreshTmp('pfp');
            EmitBody('    ' + R2 + ' = load.ptr ' + R + ', align 8');
            R := R2;
            WalkPI := WalkPI.parent;
          end;
          Exit(MakeVal(R, 'ptr', Def, False));
        end;
        Exit(MakeZeroVal(Def));
      end;

    guidconstn:
      Exit(MakeZeroVal(Def));

    asn:
      begin
        if tasnode(N).call <> nil then
          Exit(EmitExpr(tasnode(N).call));
        LV := EmitExpr(tasnode(N).left);
        RV := EmitExpr(tasnode(N).right);
        EnsureRtExtern('fpc_pir_as_class', '.proc extern @fpc_pir_as_class (%o: ptr, %v: ptr) : ptr, cc "c"');
        R := FW.FreshTmp('as');
        EmitBody('    ' + R + ' = call @fpc_pir_as_class(' + LV.Reg + ', ' + RV.Reg + ')');
        Exit(MakeVal(R, 'ptr', Def, False));
      end;

    isn:
      begin
        LV := EmitExpr(tisnode(N).left);
        RV := EmitExpr(tisnode(N).right);
        EnsureRtExtern('fpc_pir_is_class', '.proc extern @fpc_pir_is_class (%o: ptr, %v: ptr) : i32, cc "c", signext');
        R2 := FW.FreshTmp('is');
        EmitBody('    ' + R2 + ' = call @fpc_pir_is_class(' + LV.Reg + ', ' + RV.Reg + ')');
        R := FW.FreshTmp('isb');
        EmitBody('    ' + R + ' = cmp_ne.i32 ' + R2 + ', 0');
        Exit(MakeVal(R, 'i8', Def, False));
      end;

    unaryplusn:
      Exit(EmitExpr(tunarynode(N).left));

    unaryminusn:
      begin
        LV := EmitExpr(tunarynode(N).left);
        PT := PirScalarType(Def);
        R2 := CoerceScalar(LV, PT, True, Def).Reg;
        R := FW.FreshTmp('neg');
        if (PT = 'f32') or (PT = 'f64') then
          EmitBody('    ' + R + ' = fneg.' + PT + ' ' + R2)
        else
          EmitBody('    ' + R + ' = neg.' + PT + ' ' + R2);
        Exit(MakeVal(R, PT, Def, False));
      end;

    notn:
      begin
        LV := EmitExpr(tunarynode(N).left);
        if PirIsBoolDef(Def) then
        begin
          R2 := ToBoolI8(LV);
          R := FW.FreshTmp('nb');
          EmitBody('    ' + R + ' = cmp_eq.i8 ' + R2 + ', 0');
          Exit(CoerceScalar(MakeVal(R, 'i8', nil, False), PirScalarType(Def), False, Def));
        end;
        PT := PirScalarType(Def);
        R2 := CoerceScalar(LV, PT, PirIsSignedDef(Def), Def).Reg;
        R := FW.FreshTmp('not');
        EmitBody('    ' + R + ' = not.' + PT + ' ' + R2);
        Exit(MakeVal(R, PT, Def, False));
      end;

    addn, subn, muln, slashn, divn, modn, shln, shrn,
    andn, orn, xorn, symdifn, ltn, lten, gtn, gten, equaln, unequaln,
    inn, starstarn:
      Exit(EmitBinOpNode(tbinarynode(N)));

    typeconvn:
      Exit(EmitTypeConvNode(ttypeconvnode(N)));

    calln:
      Exit(EmitCallNode(tcallnode(N)));

    callparan:
      Exit(EmitExpr(tcallparanode(N).left));

    inlinen:
      Exit(EmitInlineNode(tinlinenode(N)));

    arrayconstructorn:
      begin
        { Open array / array-of-const literal [e1, e2, ...] }
        if (N.resultdef <> nil) and (N.resultdef.typ = arraydef) then
        begin
          Bytes := 0;
          VN := tloadvmtaddrnode(N); { reuse loop walk via tarrayconstructornode }
          while VN <> nil do
          begin
            if tarrayconstructornode(VN).left <> nil then Bytes := Bytes + 1;
            VN := tloadvmtaddrnode(tarrayconstructornode(VN).right);
          end;
          if is_array_of_const(N.resultdef) or
             (ado_IsVariant in tarraydef(N.resultdef).arrayoptions) or
             ((tarraydef(N.resultdef).elementdef <> nil) and
              (tarraydef(N.resultdef).elementdef.typ = recorddef) and
              (trecorddef(tarraydef(N.resultdef).elementdef).objname <> nil) and
              (UpperCase(trecorddef(tarraydef(N.resultdef).elementdef).objname^) = 'TVARREC')) then
          begin
            Idx := 16;
            if Bytes < 1 then
              Slot := EmitAlloca(16, 8)
            else
              Slot := EmitAlloca(Int64(Bytes) * 16, 8);
            I := 0;
            VN := tloadvmtaddrnode(N);
            while VN <> nil do
            begin
              if tarrayconstructornode(VN).left <> nil then
              begin
                R2 := EmitPtrAdd(Slot, Int64(I) * 16);
                EmitZeroInit(R2, 16, 8);
                LV := EmitExpr(tarrayconstructornode(VN).left);
                if LV.Def = nil then
                  EmitBody('    store.i8 5, ' + EmitPtrAdd(R2, 8) + ', align 1')
                else if PirIsAnsiStrDef(LV.Def) then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 11, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if PirIsUnicodeStrDef(LV.Def) then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 18, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if PirIsShortStrDef(LV.Def) then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 4, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if PirIsFloatDef(LV.Def) then
                begin
                  R3 := EmitAlloca(8, 8);
                  EmitBody('    store.f64 ' + CoerceScalar(LV, 'f64', True, nil).Reg + ', ' + R3 + ', align 8');
                  EmitBody('    store.ptr ' + R3 + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 3, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if (LV.Def.typ = orddef) and is_boolean(LV.Def) then
                begin
                  EmitBody('    store.i8 ' + CoerceScalar(LV, 'i8', False, nil).Reg + ', ' + R2 + ', align 1');
                  EmitBody('    store.i8 1, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if (LV.Def.typ = orddef) and (torddef(LV.Def).ordtype = uchar) then
                begin
                  EmitBody('    store.i8 ' + CoerceScalar(LV, 'i8', False, nil).Reg + ', ' + R2 + ', align 1');
                  EmitBody('    store.i8 2, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if (LV.Def.typ = orddef) and (PirDefSize(LV.Def) = 8) then
                begin
                  R3 := EmitAlloca(8, 8);
                  EmitBody('    store.i64 ' + CoerceScalar(LV, 'i64', PirIsSignedDef(LV.Def), nil).Reg + ', ' + R3 + ', align 8');
                  EmitBody('    store.ptr ' + R3 + ', ' + R2 + ', align 8');
                  if PirIsSignedDef(LV.Def) then
                    EmitBody('    store.i8 16, ' + EmitPtrAdd(R2, 8) + ', align 1')
                  else
                    EmitBody('    store.i8 17, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if (LV.Def.typ = objectdef) and is_class(LV.Def) then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 7, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if LV.Def.typ = classrefdef then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 8, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if is_pchar(LV.Def) then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 6, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else if PirIsPtrDef(LV.Def) then
                begin
                  EmitBody('    store.ptr ' + LV.Reg + ', ' + R2 + ', align 8');
                  EmitBody('    store.i8 5, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end
                else
                begin
                  EmitBody('    store.i32 ' + CoerceScalar(LV, 'i32', PirIsSignedDef(LV.Def), nil).Reg + ', ' + R2 + ', align 4');
                  EmitBody('    store.i8 0, ' + EmitPtrAdd(R2, 8) + ', align 1');
                end;
                I := I + 1;
              end;
              VN := tloadvmtaddrnode(tarrayconstructornode(VN).right);
            end;
            Exit(MakeVal(Slot, 'ptr', Def, True));
          end;
          Idx := LongInt(PirDefSize(tarraydef(N.resultdef).elementdef));
          if Idx < 1 then Idx := 8;
          if Bytes < 1 then
            Slot := EmitAlloca(Idx, PirDefAlign(tarraydef(N.resultdef).elementdef))
          else
            Slot := EmitAlloca(Int64(Bytes) * Int64(Idx), PirDefAlign(tarraydef(N.resultdef).elementdef));
          I := 0;
          VN := tloadvmtaddrnode(N);
          while VN <> nil do
          begin
            if tarrayconstructornode(VN).left <> nil then
            begin
              LV := EmitExpr(tarrayconstructornode(VN).left);
              StoreToAddr(EmitPtrAdd(Slot, Int64(I) * Int64(Idx)), tarraydef(N.resultdef).elementdef, LV);
              I := I + 1;
            end;
            VN := tloadvmtaddrnode(tarrayconstructornode(VN).right);
          end;
          Exit(MakeVal(Slot, 'ptr', Def, True));
        end;
        Exit(MakeZeroVal(Def));
      end;

    blockn:
      begin
        if nf_block_with_exit in N.flags then
        begin
          R := FW.FreshLabel('Lblk_ex_');
          FExitLabels[FExitDepth] := R;
          FExitTryDepth[FExitDepth] := FTryStackLen;
          FExitDepth := FExitDepth + 1;
          if tblocknode(N).left <> nil then
            RV := EmitExpr(tblocknode(N).left)
          else
            RV := MakeVoidVal;
          FExitDepth := FExitDepth - 1;
          EmitJmp(R);
          EmitLabel(R);
          Exit(RV);
        end;
        if tblocknode(N).left <> nil then
          Exit(EmitExpr(tblocknode(N).left))
        else
          Exit(MakeVoidVal);
      end;

    statementn:
      begin
        RV := MakeVoidVal;
        VN := tloadvmtaddrnode(N);
        while VN <> nil do
        begin
          if tstatementnode(VN).left <> nil then
          begin
            if (tstatementnode(VN).left.resultdef <> nil) and
               (not ((tstatementnode(VN).left.resultdef.typ = orddef) and
                     (torddef(tstatementnode(VN).left.resultdef).ordtype = uvoid))) and
               (not (tstatementnode(VN).left.nodetype in [assignn, tempcreaten, tempdeleten, ifn, whilerepeatn, forn, casen, breakn, continuen, exitn, goton, labeln, raisen, tryexceptn, tryfinallyn, asmn, nothingn, errorn])) then
              RV := EmitExpr(tstatementnode(VN).left)
            else
              EmitStmt(tstatementnode(VN).left);
          end;
          if (tstatementnode(VN).right <> nil) and (tstatementnode(VN).right.nodetype = statementn) then
            VN := tloadvmtaddrnode(tstatementnode(VN).right)
          else
          begin
            if tstatementnode(VN).right <> nil then
              RV := EmitExpr(tstatementnode(VN).right);
            VN := nil;
          end;
        end;
        if (RV.PirTy = 'void') and (Def <> nil) and (PirScalarType(Def) <> 'void') then
          Exit(MakeZeroVal(Def));
        Exit(RV);
      end;
  end;

  Result := MakeZeroVal(Def);
end;

procedure TPirCodeGen.EmitStmt(N: tnode);
var
  S: tstatementnode;
  LV, RV, CV: TPirVal;
  CondR, L1, L2, L3, LCond, LBody, LEnd, CurV, LimV, CmpR, NextV, Slot: AnsiString;
  LoopVarAddr: TPirVal;
  TC: ttempcreatenode;
  WR: twhilerepeatnode;
  FN: tfornode;
  IsSigned, IsBack: Boolean;
  VT: AnsiString;
  Idx: LongInt;
begin
  if N = nil then Exit;

  case N.nodetype of
    nothingn, errorn, tempdeleten:
      Exit;

    asmn:
      begin
        { Internal FPC position markers have p_asm = nil; user inline asm has p_asm <> nil.
          Reject user inline asm cleanly per PIR v1.0.0 spec (docs/PIR.md §1.3). }
        if (tasmnode(N).p_asm <> nil) and
           (current_module <> nil) and (not (cs_compilesystem in current_settings.moduleswitches)) then
        begin
          FHasError := True;
          WriteLn(StdErr, 'fpc-pir: error: inline asm blocks are not supported by PIR v1.0.0');
        end;
        Exit;
      end;

    blockn:
      begin
        if nf_block_with_exit in N.flags then
        begin
          L1 := FW.FreshLabel('Lblk_ex_');
          FExitLabels[FExitDepth] := L1;
          FExitTryDepth[FExitDepth] := FTryStackLen;
          FExitDepth := FExitDepth + 1;
          EmitStmt(tblocknode(N).left);
          FExitDepth := FExitDepth - 1;
          EmitJmp(L1);
          EmitLabel(L1);
        end
        else
          EmitStmt(tblocknode(N).left);
        Exit;
      end;

    statementn:
      begin
        S := tstatementnode(N);
        while S <> nil do
        begin
          if S.left <> nil then EmitStmt(S.left);
          if (S.right <> nil) and (S.right.nodetype = statementn) then
            S := tstatementnode(S.right)
          else
          begin
            if S.right <> nil then EmitStmt(S.right);
            S := nil;
          end;
        end;
        Exit;
      end;

    tempcreaten:
      begin
        TC := ttempcreatenode(N);
        Idx := FindTempSlot(Pointer(TC.tempinfo));
        if Idx < 0 then
        begin
          Slot := EmitAlloca(PirDefSize(TC.tempinfo^.typedef), PirDefAlign(TC.tempinfo^.typedef));
          EmitZeroInit(Slot, PirDefSize(TC.tempinfo^.typedef), PirDefAlign(TC.tempinfo^.typedef));
          AddTempSlot(Pointer(TC.tempinfo), Slot, TC.tempinfo^.typedef);
        end;
        if TC.tempinfo^.tempinitcode <> nil then EmitStmt(TC.tempinfo^.tempinitcode);
        Exit;
      end;

    assignn:
      begin
        LV := EmitAddr(tassignmentnode(N).left);
        RV := EmitExpr(tassignmentnode(N).right);
        StoreToAddrAlign(LV.Reg, tassignmentnode(N).left.resultdef, RV, LV.Align);
        Exit;
      end;

    ifn:
      begin
        CondR := ToBoolI8(EmitExpr(tifnode(N).left));
        L1 := FW.FreshLabel('Lif_t_');
        L2 := FW.FreshLabel('Lif_e_');
        L3 := FW.FreshLabel('Lif_end_');
        if tifnode(N).t1 <> nil then
        begin
          EmitBr(CondR, L1, L2);
          EmitLabel(L1);
          EmitStmt(tifnode(N).right);
          EmitJmp(L3);
          EmitLabel(L2);
          EmitStmt(tifnode(N).t1);
          EmitJmp(L3);
          EmitLabel(L3);
        end
        else
        begin
          EmitBr(CondR, L1, L3);
          EmitLabel(L1);
          EmitStmt(tifnode(N).right);
          EmitJmp(L3);
          EmitLabel(L3);
        end;
        Exit;
      end;

    whilerepeatn:
      begin
        WR := twhilerepeatnode(N);
        LCond := FW.FreshLabel('Llp_c_');
        LBody := FW.FreshLabel('Llp_b_');
        LEnd := FW.FreshLabel('Llp_e_');
        FLoopBreak[FLoopDepth] := LEnd;
        FLoopCont[FLoopDepth] := LCond;
        FLoopTryDepth[FLoopDepth] := FTryStackLen;
        FLoopDepth := FLoopDepth + 1;

        if lnf_testatbegin in WR.loopflags then
        begin
          EmitJmp(LCond);
          EmitLabel(LCond);
          CondR := ToBoolI8(EmitExpr(WR.left));
          if lnf_checknegate in WR.loopflags then
            EmitBr(CondR, LEnd, LBody)
          else
            EmitBr(CondR, LBody, LEnd);
          EmitLabel(LBody);
          EmitStmt(WR.right);
          EmitJmp(LCond);
        end
        else
        begin
          EmitJmp(LBody);
          EmitLabel(LBody);
          EmitStmt(WR.right);
          EmitJmp(LCond);
          EmitLabel(LCond);
          CondR := ToBoolI8(EmitExpr(WR.left));
          if lnf_checknegate in WR.loopflags then
            EmitBr(CondR, LEnd, LBody)
          else
            EmitBr(CondR, LBody, LEnd);
        end;

        FLoopDepth := FLoopDepth - 1;
        EmitLabel(LEnd);
        Exit;
      end;

    forn:
      begin
        { tfornode: left = loopvar, right = start, t1 = end, t2 = body }
        FN := tfornode(N);
        IsSigned := PirIsSignedDef(FN.left.resultdef);
        IsBack := lnf_backward in FN.loopflags;
        VT := PirScalarType(FN.left.resultdef);
        LoopVarAddr := EmitAddr(FN.left);
        RV := CoerceScalar(EmitExpr(FN.right), VT, IsSigned, FN.left.resultdef);
        CV := CoerceScalar(EmitExpr(FN.t1), VT, IsSigned, FN.left.resultdef);
        LimV := EmitAlloca(PirDefSize(FN.left.resultdef), PirDefAlign(FN.left.resultdef));
        StoreToAddr(LimV, FN.left.resultdef, CV);

        { Check initial condition before entering loop (avoid wraparound) }
        LBody := FW.FreshLabel('Lfor_b_');
        LCond := FW.FreshLabel('Lfor_n_');
        LEnd := FW.FreshLabel('Lfor_e_');

        CmpR := FW.FreshTmp('fi');
        if IsBack then
        begin
          if IsSigned then EmitBody('    ' + CmpR + ' = cmp_ge_s.' + VT + ' ' + RV.Reg + ', ' + CV.Reg)
          else EmitBody('    ' + CmpR + ' = cmp_ge_u.' + VT + ' ' + RV.Reg + ', ' + CV.Reg);
        end
        else
        begin
          if IsSigned then EmitBody('    ' + CmpR + ' = cmp_le_s.' + VT + ' ' + RV.Reg + ', ' + CV.Reg)
          else EmitBody('    ' + CmpR + ' = cmp_le_u.' + VT + ' ' + RV.Reg + ', ' + CV.Reg);
        end;
        StoreToAddrAlign(LoopVarAddr.Reg, FN.left.resultdef, RV, LoopVarAddr.Align);
        EmitBr(CmpR, LBody, LEnd);

        FLoopBreak[FLoopDepth] := LEnd;
        FLoopCont[FLoopDepth] := LCond;
        FLoopTryDepth[FLoopDepth] := FTryStackLen;
        FLoopDepth := FLoopDepth + 1;

        EmitLabel(LBody);
        EmitStmt(FN.t2);
        EmitJmp(LCond);

        EmitLabel(LCond);
        CurV := LoadFromAddrAlign(LoopVarAddr.Reg, FN.left.resultdef, LoopVarAddr.Align).Reg;
        NextV := LoadFromAddr(LimV, FN.left.resultdef).Reg;
        CmpR := FW.FreshTmp('fd');
        EmitBody('    ' + CmpR + ' = cmp_eq.' + VT + ' ' + CurV + ', ' + NextV);
        L1 := FW.FreshLabel('Lfor_s_');
        EmitBr(CmpR, LEnd, L1);
        EmitLabel(L1);
        NextV := FW.FreshTmp('fn');
        if IsBack then EmitBody('    ' + NextV + ' = sub.' + VT + ' ' + CurV + ', 1')
        else EmitBody('    ' + NextV + ' = add.' + VT + ' ' + CurV + ', 1');
        StoreToAddrAlign(LoopVarAddr.Reg, FN.left.resultdef, MakeVal(NextV, VT, FN.left.resultdef, False), LoopVarAddr.Align);
        EmitJmp(LBody);

        FLoopDepth := FLoopDepth - 1;
        EmitLabel(LEnd);
        Exit;
      end;

    casen:
      begin
        EmitCaseNode(tcasenode(N));
        Exit;
      end;

    breakn:
      begin
        if FLoopDepth > 0 then
          EmitUnwindJump(ukJump, FLoopBreak[FLoopDepth - 1], FLoopTryDepth[FLoopDepth - 1]);
        Exit;
      end;

    continuen:
      begin
        if FLoopDepth > 0 then
          EmitUnwindJump(ukJump, FLoopCont[FLoopDepth - 1], FLoopTryDepth[FLoopDepth - 1]);
        Exit;
      end;

    exitn:
      begin
        if FExitDepth > 0 then
        begin
          if texitnode(N).left <> nil then
            EmitStmt(texitnode(N).left);
          EmitUnwindJump(ukJump, FExitLabels[FExitDepth - 1], FExitTryDepth[FExitDepth - 1]);
          Exit;
        end;
        if (texitnode(N).left <> nil) and (FCurRetSlot <> '') then
        begin
          RV := EmitExpr(texitnode(N).left);
          StoreToAddr(FCurRetSlot, FCurRetDef, RV);
        end;
        EmitUnwindJump(ukExitProc, '', 0);
        Exit;
      end;

    labeln:
      begin
        L1 := GetOrCreateLabel(Pointer(tlabelnode(N).labsym));
        EmitLabel(L1);
        if tlabelnode(N).left <> nil then EmitStmt(tlabelnode(N).left);
        Exit;
      end;

    goton:
      begin
        if tgotonode(N).labelsym <> nil then
          EmitUnwindJump(ukJump, GetOrCreateLabel(Pointer(tgotonode(N).labelsym)),
                         GetLabelTryDepth(Pointer(tgotonode(N).labelsym)));
        Exit;
      end;

    tryexceptn:
      begin
        EmitTryExceptNode(ttryexceptnode(N));
        Exit;
      end;

    tryfinallyn:
      begin
        EmitTryFinallyNode(ttryfinallynode(N));
        Exit;
      end;

    raisen:
      begin
        EmitRaiseNode(traisenode(N));
        Exit;
      end;
  end;

  { Expression statement (calln, inlinen, etc.) }
  EmitExpr(N);
end;

{ ---- Procedure Emission ---- }

procedure TPirCodeGen.EmitProcedure(PI: tprocinfo; Body: tnode);
var
  PD: tprocdef;
  Sym, ParamsStr, FwdArgs, RetStr, RetAttr, PT, ArgName, Slot, FrameSlot, AliasSym: AnsiString;
  I, ArgIdx, FrameIdx: LongInt;
  VS: tparavarsym;
  LVS: tlocalvarsym;
  First, HasNested: Boolean;
  SymObj: tsym;
  AliasItem: TCmdStrListItem;
begin
  if (not FEnabled) or (PI = nil) or (PI.procdef = nil) then Exit;
  if Pointer(current_module) <> FCurModule then
    BeginModule(current_module);
  PD := PI.procdef;
  if (po_external in PD.procoptions) or (po_abstractmethod in PD.procoptions) then Exit;
  if PD.proctypeoption = potype_mainstub then Exit;

  if FDumpAst and (Body <> nil) then
  begin
    WriteLn('=== FPC AST: ', PD.mangledname, ' ===');
    printnode(Output, Body);
  end;

  Sym := PirMangledProcName(PD);
  if FW.HasGlobal('__defproc_' + Sym) then Exit;
  FW.NoteGlobal('__defproc_' + Sym);

  if PD.proctypeoption = potype_proginit then
    FMainProcSym := Sym;

  FCurPI := PI;
  FCurPD := PD;
  FW.ResetFuncCounters;
  PirBufClear(FEntryBuf);
  PirBufClear(FBodyBuf);
  FCurTerm := False;
  FSymCount := 0;
  FTempCount := 0;
  FLabelCount := 0;
  FLoopDepth := 0;
  FTryStackLen := 0;
  FPendingExitCount := 0;
  FExcObjDepth := 0;
  FExitDepth := 0;

  FCurHasSret := PirProcHasSret(PD);
  FCurRetDef := PD.returndef;
  FCurRetSlot := '';
  FCurSelfSlot := '';
  FCurParentFpSlot := '';
  FCurFrameSlot := '';
  FCurFrameSize := 0;

  { Build PIR .proc header }
  ParamsStr := '';
  FwdArgs := '';
  First := True;
  ArgIdx := 0;

  if FCurHasSret then
  begin
    ParamsStr := '%__ret: ptr';
    FwdArgs := '%__ret';
    FCurRetSlot := '%__ret';
    First := False;
  end;

  if PD.paras <> nil then
  begin
    for I := 0 to PD.paras.Count - 1 do
    begin
      VS := tparavarsym(PD.paras[I]);
      if (vo_is_funcret in VS.varoptions) then
      begin
        if FCurHasSret then
        begin
          Slot := EmitAlloca(8, 8);
          EmitBody('    store.ptr %__ret, ' + Slot + ', align 8');
          AddSymSlot(Pointer(VS), Slot, VS.vardef, True, -1);
        end
        else
        begin
          Slot := EmitAlloca(PirDefSize(VS.vardef), PirDefAlign(VS.vardef));
          EmitZeroInit(Slot, PirDefSize(VS.vardef), PirDefAlign(VS.vardef));
          FCurRetSlot := Slot;
          AddSymSlot(Pointer(VS), Slot, VS.vardef, False, -1);
        end;
        Continue;
      end;
      if not First then
      begin
        ParamsStr := ParamsStr + ', ';
        FwdArgs := FwdArgs + ', ';
      end;
      First := False;
      ArgName := '%arg_' + IntToStr(ArgIdx);
      ArgIdx := ArgIdx + 1;
      FwdArgs := FwdArgs + ArgName;

      if PirParamIsByRef(VS) then
      begin
        ParamsStr := ParamsStr + ArgName + ': ptr';
        if (VS.varspez = vs_value) and PirIsAggDef(VS.vardef) and (not PirIsOpenArrDef(VS.vardef)) then
        begin
          { Value aggregate parameter: copy into local stack slot }
          Slot := EmitAlloca(PirDefSize(VS.vardef), PirDefAlign(VS.vardef));
          EmitCopyMem(Slot, ArgName, PirDefSize(VS.vardef), PirDefAlign(VS.vardef));
          AddSymSlot(Pointer(VS), Slot, VS.vardef, False, -1);
        end
        else
        begin
          Slot := EmitAlloca(8, 8);
          EmitBody('    store.ptr ' + ArgName + ', ' + Slot + ', align 8');
          if (vo_is_parentfp in VS.varoptions) then
          begin
            FCurParentFpSlot := Slot;
            AddSymSlot(Pointer(VS), Slot, VS.vardef, False, -1);
          end
          else if (vo_is_vmt in VS.varoptions) then
            AddSymSlot(Pointer(VS), Slot, VS.vardef, False, -1)
          else
          begin
            if (vo_is_self in VS.varoptions) then
              FCurSelfSlot := Slot;
            AddSymSlot(Pointer(VS), Slot, VS.vardef, True, -1);
          end;
        end;
      end
      else
      begin
        PT := PirScalarType(VS.vardef);
        ParamsStr := ParamsStr + ArgName + ': ' + PT + PirSmallIntParamAttr(VS.vardef);
        Slot := EmitAlloca(PirDefSize(VS.vardef), PirDefAlign(VS.vardef));
        EmitBody('    store.' + PT + ' ' + ArgName + ', ' + Slot + ', align ' + IntToStr(PirDefAlign(VS.vardef)));
        if (vo_is_self in VS.varoptions) then
          FCurSelfSlot := Slot;
        AddSymSlot(Pointer(VS), Slot, VS.vardef, False, -1);
      end;
    end;
  end;

  { Allocate local variables in PD.localst }
  if PD.localst <> nil then
  begin
    for I := 0 to PD.localst.SymList.Count - 1 do
    begin
      SymObj := tsym(PD.localst.SymList[I]);
      if SymObj.typ = localvarsym then
      begin
        LVS := tlocalvarsym(SymObj);
        if (vo_is_funcret in LVS.varoptions) and FCurHasSret then
        begin
          Slot := EmitAlloca(8, 8);
          EmitBody('    store.ptr %__ret, ' + Slot + ', align 8');
          AddSymSlot(Pointer(LVS), Slot, LVS.vardef, True, -1);
          Continue;
        end;
        if (vo_is_funcret in LVS.varoptions) and (PD.proctypeoption = potype_constructor) and
           (PD.struct <> nil) and is_class(PD.struct) and (FCurSelfSlot <> '') then
        begin
          FCurRetSlot := FCurSelfSlot;
          AddSymSlot(Pointer(LVS), FCurSelfSlot, LVS.vardef, False, -1);
          Continue;
        end;
        if (vo_is_funcret in LVS.varoptions) and (PD.proctypeoption = potype_constructor) and
           (PD.struct <> nil) and is_object(PD.struct) and (FCurSelfSlot <> '') then
          Continue;
        Slot := EmitAlloca(PirDefSize(LVS.vardef), PirDefAlign(LVS.vardef));
        EmitZeroInit(Slot, PirDefSize(LVS.vardef), PirDefAlign(LVS.vardef));
        if (vo_is_funcret in LVS.varoptions) then
          FCurRetSlot := Slot;
        AddSymSlot(Pointer(LVS), Slot, LVS.vardef, False, -1);
      end;
    end;
  end;

  { Class constructors return Self; object constructors return Self via EmitReturnValue }
  if (PD.proctypeoption = potype_constructor) and (PD.struct <> nil) and
     is_class(PD.struct) and (FCurSelfSlot <> '') then
    FCurRetSlot := FCurSelfSlot;

  { Ensure function result slot exists for non-void scalar returns (except object constructors returning Self) }
  if (not FCurHasSret) and (FCurRetDef <> nil) and
     (not ((FCurRetDef.typ = orddef) and (torddef(FCurRetDef).ordtype = uvoid))) and
     (not ((PD.proctypeoption = potype_constructor) and (PD.struct <> nil) and is_object(PD.struct) and (FCurSelfSlot <> ''))) and
     (FCurRetSlot = '') then
  begin
    FCurRetSlot := EmitAlloca(PirDefSize(FCurRetDef), PirDefAlign(FCurRetDef));
    EmitZeroInit(FCurRetSlot, PirDefSize(FCurRetDef), PirDefAlign(FCurRetDef));
  end;

  { Build nested parentfp frame table if needed: [0] = outer parentfp, [1..] = pointers to param/local slots }
  HasNested := (PI.get_first_nestedproc <> nil);
  if HasNested then
  begin
    FrameIdx := 1;
    if PD.parast <> nil then
      for I := 0 to PD.parast.SymList.Count - 1 do
        if tsym(PD.parast.SymList[I]).typ = paravarsym then FrameIdx := FrameIdx + 1;
    if PD.localst <> nil then
      for I := 0 to PD.localst.SymList.Count - 1 do
        if tsym(PD.localst.SymList[I]).typ = localvarsym then FrameIdx := FrameIdx + 1;
    FrameSlot := EmitAlloca(Int64(FrameIdx) * 8, 8);
    FCurFrameSlot := FrameSlot;
    if FCurParentFpSlot <> '' then
    begin
      ArgName := FW.FreshTmp('opfp');
      EmitBody('    ' + ArgName + ' = load.ptr ' + FCurParentFpSlot + ', align 8');
      EmitBody('    store.ptr ' + ArgName + ', ' + FrameSlot + ', align 8');
    end
    else
      EmitBody('    store.ptr null, ' + FrameSlot + ', align 8');

    FrameIdx := 1;
    if PD.parast <> nil then
      for I := 0 to PD.parast.SymList.Count - 1 do
      begin
        SymObj := tsym(PD.parast.SymList[I]);
        if SymObj.typ = paravarsym then
        begin
          ArgIdx := FindSymSlot(Pointer(SymObj));
          if ArgIdx >= 0 then
          begin
            if FSyms[ArgIdx].IsByRefPtr then
            begin
              ArgName := FW.FreshTmp('pr');
              EmitBody('    ' + ArgName + ' = load.ptr ' + FSyms[ArgIdx].SlotReg + ', align 8');
              EmitBody('    store.ptr ' + ArgName + ', ' + EmitPtrAdd(FrameSlot, Int64(FrameIdx) * 8) + ', align 8');
            end
            else
              EmitBody('    store.ptr ' + FSyms[ArgIdx].SlotReg + ', ' + EmitPtrAdd(FrameSlot, Int64(FrameIdx) * 8) + ', align 8');
          end;
          FrameIdx := FrameIdx + 1;
        end;
      end;
    if PD.localst <> nil then
      for I := 0 to PD.localst.SymList.Count - 1 do
      begin
        SymObj := tsym(PD.localst.SymList[I]);
        if SymObj.typ = localvarsym then
        begin
          ArgIdx := FindSymSlot(Pointer(SymObj));
          if ArgIdx >= 0 then
          begin
            if FSyms[ArgIdx].IsByRefPtr then
            begin
              ArgName := FW.FreshTmp('lr');
              EmitBody('    ' + ArgName + ' = load.ptr ' + FSyms[ArgIdx].SlotReg + ', align 8');
              EmitBody('    store.ptr ' + ArgName + ', ' + EmitPtrAdd(FrameSlot, Int64(FrameIdx) * 8) + ', align 8');
            end
            else
              EmitBody('    store.ptr ' + FSyms[ArgIdx].SlotReg + ', ' + EmitPtrAdd(FrameSlot, Int64(FrameIdx) * 8) + ', align 8');
          end;
          FrameIdx := FrameIdx + 1;
        end;
      end;
  end;

  { Pre-scan label try-depths so forward gotos out of try/finally unwind cleanly }
  if Body <> nil then
  begin
    ScanLabelTryDepths(Body, 0);
    EmitStmt(Body);
  end;
  if not FCurTerm then
    EmitReturnValue;

  if FCurHasSret then
  begin
    RetStr := 'void';
    RetAttr := '';
  end
  else
  begin
    RetStr := PirScalarType(FCurRetDef);
    RetAttr := PirSmallIntRetAttr(FCurRetDef);
  end;

  FW.EmitFunc('.proc export ' + PirSym(Sym) + ' (' + ParamsStr + ') : ' + RetStr + ', cc "c"' + RetAttr);
  FW.EmitFunc('entry:');
  if FEntryBuf.Len > 0 then
    FW.EmitFuncRaw(PirBufToStr(FEntryBuf));
  if FBodyBuf.Len > 0 then
    FW.EmitFuncRaw(PirBufToStr(FBodyBuf));
  FW.EmitFunc('.endproc');
  FW.EmitFuncBlank;

  { Emit forwarding aliases from PD.aliasnames (e.g. INIT$_$<UNIT>, FINALIZE$_$<UNIT>, public name) }
  if PD.aliasnames <> nil then
  begin
    AliasItem := TCmdStrListItem(PD.aliasnames.First);
    while AliasItem <> nil do
    begin
      AliasSym := PirSanitizeName(PirStripLeadingUnderscore(AliasItem.Str));
      if (AliasSym <> '') and (AliasSym <> Sym) and (not FW.HasGlobal('__defproc_' + AliasSym)) then
      begin
        FW.NoteGlobal('__defproc_' + AliasSym);
        FW.EmitFunc('.proc export ' + PirSym(AliasSym) + ' (' + ParamsStr + ') : ' + RetStr + ', cc "c"' + RetAttr);
        FW.EmitFunc('entry:');
        if RetStr = 'void' then
        begin
          FW.EmitFunc('    call ' + PirSym(Sym) + '(' + FwdArgs + ')');
          FW.EmitFunc('    ret');
        end
        else
        begin
          FW.EmitFunc('    %ar = call ' + PirSym(Sym) + '(' + FwdArgs + ')');
          FW.EmitFunc('    ret %ar');
        end;
        FW.EmitFunc('.endproc');
        FW.EmitFuncBlank;
      end;
      AliasItem := TCmdStrListItem(AliasItem.Next);
    end;
  end;
end;

procedure TPirCodeGen.EmitIntfWrapper(PD: tprocdef; const LabelName: AnsiString; IOffset: LongInt);
var
  WrapSym, ParamsStr, CallArgs, RetStr, RetAttr, ArgName, PT, SelfArg, AdjReg, VmtReg, FnPtrReg, SigName, TargetSym, ResReg: AnsiString;
  I, ArgIdx: LongInt;
  VS: tparavarsym;
  First, HasSret, IsVirt: Boolean;
  VmtIdx: Int64;
begin
  if (not FEnabled) or (PD = nil) then Exit;
  if Pointer(current_module) <> FCurModule then
    BeginModule(current_module);

  WrapSym := PirSanitizeName(PirStripLeadingUnderscore(LabelName));
  if FW.HasGlobal('__defproc_' + WrapSym) then Exit;
  FW.NoteGlobal('__defproc_' + WrapSym);

  HasSret := PirProcHasSret(PD);
  ParamsStr := '';
  CallArgs := '';
  SelfArg := '';
  First := True;
  ArgIdx := 0;

  if HasSret then
  begin
    ParamsStr := '%__ret: ptr';
    CallArgs := '%__ret';
    First := False;
  end;

  if PD.paras <> nil then
  begin
    for I := 0 to PD.paras.Count - 1 do
    begin
      VS := tparavarsym(PD.paras[I]);
      if (vo_is_funcret in VS.varoptions) then Continue;
      if not First then
      begin
        ParamsStr := ParamsStr + ', ';
        CallArgs := CallArgs + ', ';
      end;
      First := False;
      ArgName := '%arg_' + IntToStr(ArgIdx);
      ArgIdx := ArgIdx + 1;
      if PirParamIsByRef(VS) then
        ParamsStr := ParamsStr + ArgName + ': ptr'
      else
      begin
        PT := PirScalarType(VS.vardef);
        ParamsStr := ParamsStr + ArgName + ': ' + PT + PirSmallIntParamAttr(VS.vardef);
      end;
      if (vo_is_self in VS.varoptions) then
      begin
        SelfArg := ArgName;
        CallArgs := CallArgs + '%adj_self';
      end
      else
        CallArgs := CallArgs + ArgName;
    end;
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

  FW.EmitFunc('.proc export ' + PirSym(WrapSym) + ' (' + ParamsStr + ') : ' + RetStr + ', cc "c"' + RetAttr);
  FW.EmitFunc('entry:');
  if SelfArg <> '' then
  begin
    if IOffset <> 0 then
      FW.EmitFunc('    %adj_self = ptr_add.i64 ' + SelfArg + ', ' + IntToStr(-Int64(IOffset)))
    else
      FW.EmitFunc('    %adj_self = ptr_add.i64 ' + SelfArg + ', 0');
    AdjReg := '%adj_self';
  end
  else
    AdjReg := '';

  IsVirt := (po_virtualmethod in PD.procoptions) and (AdjReg <> '') and
            (PD.extnumber >= 0) and (PD.struct <> nil) and
            is_class(PD.struct) and (not is_objectpascal_helper(PD.struct));

  if IsVirt then
  begin
    VmtReg := '%vmt';
    FnPtrReg := '%vfn';
    VmtIdx := tobjectdef(PD.struct).vmtmethodoffset(PD.extnumber);
    FW.EmitFunc('    ' + VmtReg + ' = load.ptr ' + AdjReg + ', align 8');
    FW.EmitFunc('    %vslot = ptr_add.i64 ' + VmtReg + ', ' + IntToStr(VmtIdx));
    FW.EmitFunc('    ' + FnPtrReg + ' = load.ptr %vslot, align 8');
    SigName := PirRegisterProcSig(FW, PD, False, False);
    if RetStr = 'void' then
    begin
      FW.EmitFunc('    call_indirect ' + PirSym(SigName) + ', ' + FnPtrReg + '(' + CallArgs + ')');
      FW.EmitFunc('    ret');
    end
    else
    begin
      ResReg := '%res';
      FW.EmitFunc('    ' + ResReg + ' = call_indirect ' + PirSym(SigName) + ', ' + FnPtrReg + '(' + CallArgs + ')');
      FW.EmitFunc('    ret ' + ResReg);
    end;
  end
  else
  begin
    TargetSym := EnsureExternProc(PD);
    if RetStr = 'void' then
    begin
      FW.EmitFunc('    call ' + PirSym(TargetSym) + '(' + CallArgs + ')');
      FW.EmitFunc('    ret');
    end
    else
    begin
      ResReg := '%res';
      FW.EmitFunc('    ' + ResReg + ' = call ' + PirSym(TargetSym) + '(' + CallArgs + ')');
      FW.EmitFunc('    ret ' + ResReg);
    end;
  end;
  FW.EmitFunc('.endproc');
  FW.EmitFuncBlank;
end;

{ ---- Static Data, Typed Consts, VMTs, RTTI from TAsmList ---- }

procedure TPirCodeGen.EmitAsmListData(List: TAsmList; IsReadOnly: Boolean);
var
  Item: tai;
  InBlock, HasData: Boolean;
  CurSym, TargetSym, EndSym, SectKind, SVal, ExportStr, ModPref, SymExpr: AnsiString;
  CurAlign, SymOfs, BlockOfs, Al, Pad: Int64;
  DB: tai_datablock;
  TS: tai_symbol;
  TL: tai_label;
  TC: tai_const;
  TSt: tai_string;
  TR: tai_realconst;
  TA: tai_align_abstract;
  F64: Double;
  F32: Single;
  Bits64: Int64;
  Bits32: LongInt;

  function FormatAsmSym(S: tasmsymbol): AnsiString;
  var
    Raw: AnsiString;
  begin
    Raw := S.name;
    Result := PirSanitizeName(PirStripLeadingUnderscore(Raw));
    if FCombinedMode and (S.bind in [AB_LOCAL, AB_TEMP]) and (ModPref <> '') then
    begin
      if (Pos('__fpclocal_', Raw) > 0) or
         (Copy(Raw, 1, 2) = '.L') or (Copy(Raw, 1, 3) = '_.L') or
         (Copy(Raw, 1, 2) = 'Ld') or (Copy(Raw, 1, 3) = '_Ld') then
        Result := ModPref + '_' + Result;
    end;
  end;

  procedure CloseBlock;
  begin
    if InBlock then
    begin
      if not HasData then
        FW.EmitGlobal('    .zero 1');
      FW.EmitGlobal('.enddata');
      InBlock := False;
      HasData := False;
      BlockOfs := 0;
    end;
  end;

begin
  if List = nil then Exit;
  InBlock := False;
  HasData := False;
  CurAlign := 8;
  BlockOfs := 0;
  if IsReadOnly then SectKind := '.rodata' else SectKind := '.data';
  ModPref := '';
  if (FCurModule <> nil) and (tmodule(FCurModule).modulename <> nil) then
    ModPref := '__m_' + PirSanitizeName(LowerCase(tmodule(FCurModule).modulename^));

  Item := tai(List.First);
  while Item <> nil do
  begin
    case Item.typ of
      ait_align:
        begin
          TA := tai_align_abstract(Item);
          if InBlock then
          begin
            Al := TA.aligntype;
            if Al > 1 then
            begin
              Pad := (Al - (BlockOfs mod Al)) mod Al;
              if Pad > 0 then
              begin
                HasData := True;
                FW.EmitGlobal('    .zero ' + IntToStr(Pad));
                BlockOfs := BlockOfs + Pad;
              end;
            end;
          end
          else
          begin
            if TA.aligntype > CurAlign then CurAlign := TA.aligntype;
            if CurAlign > 8 then CurAlign := 8;
          end;
        end;

      ait_datablock:
        begin
          CloseBlock;
          DB := tai_datablock(Item);
          if (DB.sym <> nil) and (DB.sym.name <> '') then
          begin
            CurSym := FormatAsmSym(DB.sym);
            if not FW.HasGlobal(CurSym) then
            begin
              FW.NoteGlobal(CurSym);
              if DB.sym.bind in [AB_LOCAL, AB_TEMP] then ExportStr := '' else ExportStr := ' export';
              if DB.size < 1 then
              begin
                FW.EmitGlobal('.data' + ExportStr + ' ' + PirSym(CurSym) + ', align 8');
                FW.EmitGlobal('    .zero 8');
                FW.EmitGlobal('.enddata');
              end
              else
              begin
                FW.EmitGlobal('.data' + ExportStr + ' ' + PirSym(CurSym) + ', align ' + IntToStr(CurAlign));
                FW.EmitGlobal('    .zero ' + IntToStr(DB.size));
                FW.EmitGlobal('.enddata');
              end;
            end;
          end;
          CurAlign := 8;
        end;

      ait_symbol:
        begin
          CloseBlock;
          TS := tai_symbol(Item);
          if (TS.sym <> nil) and (TS.sym.name <> '') then
          begin
            CurSym := FormatAsmSym(TS.sym);
            if not FW.HasGlobal(CurSym) then
            begin
              FW.NoteGlobal(CurSym);
              if TS.sym.bind in [AB_LOCAL, AB_TEMP] then ExportStr := '' else ExportStr := ' export';
              FW.EmitGlobal(SectKind + ExportStr + ' ' + PirSym(CurSym) + ', align ' + IntToStr(CurAlign));
              InBlock := True;
              HasData := False;
              BlockOfs := 0;
            end;
          end;
          CurAlign := 8;
        end;

      ait_label:
        begin
          CloseBlock;
          TL := tai_label(Item);
          if (TL.labsym <> nil) and (TL.labsym.name <> '') then
          begin
            CurSym := FormatAsmSym(TL.labsym);
            if not FW.HasGlobal(CurSym) then
            begin
              FW.NoteGlobal(CurSym);
              if TL.labsym.bind in [AB_LOCAL, AB_TEMP] then ExportStr := '' else ExportStr := ' export';
              FW.EmitGlobal(SectKind + ExportStr + ' ' + PirSym(CurSym) + ', align ' + IntToStr(CurAlign));
              InBlock := True;
              HasData := False;
              BlockOfs := 0;
            end;
          end;
          CurAlign := 8;
        end;

      ait_symbol_end:
        CloseBlock;

      ait_const:
        begin
          if InBlock then
          begin
            HasData := True;
            TC := tai_const(Item);
            if TC.sym <> nil then
            begin
              TargetSym := FormatAsmSym(TC.sym);
              if (not FW.HasGlobal(TargetSym)) and (not FW.HasGlobal('__defproc_' + TargetSym)) then
                FW.DeclareExternGlobal(TargetSym, '.data extern ' + PirSym(TargetSym) + ', ptr');
              SymOfs := TC.symofs;
              if SymOfs = 0 then SymOfs := TC.value;
              if SymOfs > 0 then
                SymExpr := PirSym(TargetSym) + ' + ' + IntToStr(SymOfs)
              else if SymOfs < 0 then
                SymExpr := PirSym(TargetSym) + ' - ' + IntToStr(-SymOfs)
              else
                SymExpr := PirSym(TargetSym);
              if (TC.endsym <> nil) and
                 (TC.consttype in [aitconst_32bit, aitconst_32bit_unaligned]) then
              begin
                EndSym := FormatAsmSym(TC.endsym);
                if (not FW.HasGlobal(EndSym)) and (not FW.HasGlobal('__defproc_' + EndSym)) then
                  FW.DeclareExternGlobal(EndSym, '.data extern ' + PirSym(EndSym) + ', ptr');
                FW.EmitGlobal('    .rel32 ' + SymExpr + ' - ' + PirSym(EndSym));
                BlockOfs := BlockOfs + 4;
              end
              else
              begin
                FW.EmitGlobal('    .ptr ' + SymExpr);
                BlockOfs := BlockOfs + 8;
              end;
            end
            else
            begin
              case TC.consttype of
                aitconst_8bit:
                  begin
                    FW.EmitGlobal('    .i8 ' + IntToStr(TC.value and $FF));
                    BlockOfs := BlockOfs + 1;
                  end;
                aitconst_16bit, aitconst_16bit_unaligned:
                  begin
                    FW.EmitGlobal('    .i16 ' + IntToStr(TC.value and $FFFF));
                    BlockOfs := BlockOfs + 2;
                  end;
                aitconst_32bit, aitconst_32bit_unaligned:
                  begin
                    FW.EmitGlobal('    .i32 ' + IntToStr(TC.value and $FFFFFFFF));
                    BlockOfs := BlockOfs + 4;
                  end;
              else
                begin
                  FW.EmitGlobal('    .i64 ' + IntToStr(TC.value));
                  BlockOfs := BlockOfs + 8;
                end;
              end;
            end;
          end;
        end;

      ait_string:
        begin
          if InBlock then
          begin
            TSt := tai_string(Item);
            if (TSt.len > 0) and (TSt.str <> nil) then
            begin
              HasData := True;
              SetLength(SVal, TSt.len);
              Move(TSt.str^, PAnsiChar(SVal)^, TSt.len);
              FW.EmitGlobal('    .bytes "' + PirEscapeBytes(SVal) + '"');
              BlockOfs := BlockOfs + TSt.len;
            end;
          end;
        end;

      ait_realconst:
        begin
          if InBlock then
          begin
            HasData := True;
            TR := tai_realconst(Item);
            if TR.realtyp = aitrealconst_s32bit then
            begin
              F32 := TR.value.s32val;
              Move(F32, Bits32, 4);
              FW.EmitGlobal('    .i32 ' + IntToStr(Bits32));
              BlockOfs := BlockOfs + 4;
            end
            else
            begin
              F64 := Double(TR.value.s64val);
              Move(F64, Bits64, 8);
              FW.EmitGlobal('    .i64 ' + IntToStr(Bits64));
              BlockOfs := BlockOfs + 8;
            end;
          end;
        end;
    end;
    Item := tai(Item.Next);
  end;
  CloseBlock;
end;

procedure TPirCodeGen.EmitModuleData(M: tmodule);
begin
  if (not FEnabled) or (current_asmdata = nil) then Exit;
  EmitAsmListData(current_asmdata.AsmLists[al_globals], False);
  EmitAsmListData(current_asmdata.AsmLists[al_typedconsts], False);
  EmitAsmListData(current_asmdata.AsmLists[al_rotypedconsts], True);
  EmitAsmListData(current_asmdata.AsmLists[al_const], True);
  EmitAsmListData(current_asmdata.AsmLists[al_rtti], True);
  EmitAsmListData(current_asmdata.AsmLists[al_resourcestrings], False);
  EmitAsmListData(current_asmdata.AsmLists[al_indirectglobals], False);
end;

procedure TPirCodeGen.CollectUnitInitFini(M: tmodule);
var
  HP: tused_unit;
  U: tmodule;
  InitSym, FiniSym: AnsiString;
  N: LongInt;
begin
  SetLength(FUnitInitProcs, 0);
  SetLength(FUnitFiniProcs, 0);
  if usedunits <> nil then
  begin
    HP := tused_unit(usedunits.First);
    while HP <> nil do
    begin
      U := HP.u;
      if (U <> nil) and U.is_unit then
      begin
        if (U.flags and uf_init) <> 0 then
        begin
          InitSym := PirSanitizeName('INIT$_$' + UpperCase(U.modulename^));
          N := Length(FUnitInitProcs);
          SetLength(FUnitInitProcs, N + 1);
          FUnitInitProcs[N] := InitSym;
        end;
        if (U.flags and uf_finalize) <> 0 then
        begin
          FiniSym := PirSanitizeName('FINALIZE$_$' + UpperCase(U.modulename^));
          N := Length(FUnitFiniProcs);
          SetLength(FUnitFiniProcs, N + 1);
          FUnitFiniProcs[N] := FiniSym;
        end;
      end;
      HP := tused_unit(HP.Next);
    end;
  end;
end;

procedure TPirCodeGen.EmitMainWrapper(M: tmodule);
var
  I: LongInt;
  InitSym, FiniSym, MainSym: AnsiString;
begin
  CollectUnitInitFini(M);
  EnsureRtExtern('fpc_pir_set_args', '.proc extern @fpc_pir_set_args (%argc: i32 signext, %argv: ptr) : void, cc "c"');
  EnsureRtExtern('fpc_pir_get_exitcode', '.proc extern @fpc_pir_get_exitcode () : i32, cc "c", signext');

  MainSym := FMainProcSym;
  if MainSym = '' then MainSym := 'PASCALMAIN';

  for I := 0 to Length(FUnitInitProcs) - 1 do
  begin
    InitSym := FUnitInitProcs[I];
    if not FW.HasGlobal('__defproc_' + InitSym) then
      FW.DeclareExternFunc(InitSym, '.proc extern ' + PirSym(InitSym) + ' () : void, cc "c"');
  end;
  for I := 0 to Length(FUnitFiniProcs) - 1 do
  begin
    FiniSym := FUnitFiniProcs[I];
    if not FW.HasGlobal('__defproc_' + FiniSym) then
      FW.DeclareExternFunc(FiniSym, '.proc extern ' + PirSym(FiniSym) + ' () : void, cc "c"');
  end;
  if not FW.HasGlobal('__defproc_' + MainSym) then
    FW.DeclareExternFunc(MainSym, '.proc extern ' + PirSym(MainSym) + ' () : void, cc "c"');

  FW.EmitFunc('.proc export @main (%argc: i32 signext, %argv: ptr) : i32, cc "c", signext');
  FW.EmitFunc('entry:');
  FW.EmitFunc('    call @fpc_pir_set_args(%argc, %argv)');
  for I := 0 to Length(FUnitInitProcs) - 1 do
    FW.EmitFunc('    call ' + PirSym(FUnitInitProcs[I]) + '()');
  FW.EmitFunc('    call ' + PirSym(MainSym) + '()');
  for I := Length(FUnitFiniProcs) - 1 downto 0 do
    FW.EmitFunc('    call ' + PirSym(FUnitFiniProcs[I]) + '()');
  FW.EmitFunc('    %ec = call @fpc_pir_get_exitcode()');
  FW.EmitFunc('    ret %ec');
  FW.EmitFunc('.endproc');
  FW.EmitFuncBlank;
end;

procedure TPirCodeGen.FinishModule(M: tmodule);
var
  PirPath, BaseName: AnsiString;
  N: LongInt;
begin
  if (not FEnabled) or (M = nil) then Exit;
  if Pointer(M) <> FCurModule then
    BeginModule(M);
  EmitModuleData(M);

  if not M.is_unit then
    EmitMainWrapper(M);

  if (not FCombinedMode) or M.is_unit then
  begin
    if (not M.is_unit) and (FMainPirPath <> '') then
      PirPath := FMainPirPath
    else
    begin
      BaseName := LowerCase(M.modulename^);
      if FOutDir <> '' then
        PirPath := FOutDir + '/' + BaseName + '.pir'
      else
        PirPath := BaseName + '.pir';
    end;
    FW.WriteToFile(PirPath);
    N := Length(FUnitPirFiles);
    SetLength(FUnitPirFiles, N + 1);
    FUnitPirFiles[N] := PirPath;
    FCurModule := nil;
    FW.Reset;
  end;
end;

function TPirCodeGen.GetCombinedPir: AnsiString;
begin
  Result := FW.BuildOutput;
end;

function TPirCodeGen.WriteCombinedPir(const Path: AnsiString): Boolean;
begin
  Result := FW.WriteToFile(Path);
end;

function TPirCodeGen.UnitPirCount: LongInt;
begin
  Result := Length(FUnitPirFiles);
end;

function TPirCodeGen.GetUnitPirFile(Idx: LongInt): AnsiString;
begin
  if (Idx >= 0) and (Idx < Length(FUnitPirFiles)) then
    Result := FUnitPirFiles[Idx]
  else
    Result := '';
end;

initialization
  PirCG := TPirCodeGen.Create;
finalization
  PirCG.Free;
end.
