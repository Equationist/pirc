{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT

  p5_to_pir: Pascal-P5 intermediate code (.p5) -> PIR v1.0.0 HIR compiler.
  Written in strict ISO/IEC 7185 Standard Pascal for full self-hosting.

  Protocol:
    prd    (P5_PRD): input .p5 intermediate code file
    prr    (P5_PRR): output PIR v1.0.0 HIR file
    input  (stdin):  3 configuration lines:
                       line 1: '1' (checks enabled) or '0' (--no-checks)
                       line 2: target triple (may be empty)
                       line 3: '1' (host big-endian fallback) or '0'
    output (stdout): error messages only (empty on success)
}

program p5topir(input, output, prd, prr);

label 99;

const
  maxVstk       = 128;
  maxVstkIdx    = 127;
  maxMst        = 32;
  maxMstIdx     = 31;
  maxLabelId    = 16777216;
  maxVtabCnt    = 1048576;
  maxTargetLen  = 256;

  instChunkSz   = 512;
  instChunkHi   = 511;
  maxInstChunks = 4096;
  maxInstChHi   = 4095;

  mainChunkSz   = 256;
  mainChunkHi   = 255;
  maxMainChunks = 64;
  maxMainChHi   = 63;

  lblChunkSz    = 1024;
  lblChunkHi    = 1023;
  maxLblChHi    = 16383;

  byteChunkSz   = 4096;
  byteChunkHi   = 4095;
  maxByteChunks = 4096;
  maxByteChHi   = 4095;

  strChunkSz    = 256;
  strChunkHi    = 255;
  maxStrChunks  = 1024;
  maxStrChHi    = 1023;

  setChunkSz    = 256;
  setChunkHi    = 255;
  maxSetChunks  = 1024;
  maxSetChHi    = 1023;

  vvalChunkSz   = 1024;
  vvalChunkHi   = 1023;
  maxVvalChunks = 4096;
  maxVvalChHi   = 4095;

  vtabChunkSz   = 256;
  vtabChunkHi   = 255;
  maxVtabChunks = 1024;
  maxVtabChHi   = 1023;

  procChunkSz   = 128;
  procChunkHi   = 127;
  maxProcChunks = 1024;
  maxProcChHi   = 1023;

  plblChunkSz   = 64;
  plblChunkHi   = 63;
  maxPlblChunks = 1024;
  maxPlblChHi   = 1023;

  promoChunkSz  = 128;
  promoChunkHi  = 127;
  maxPromoChunks = 512;
  maxPromoChHi  = 511;

type
  P5Op = (
    opInvalid,
    opLabel,
    opEnts, opEnte,
    opRetp, opReti, opRetr, opRetb, opRetc, opReta, opRetx,
    opLodi, opLoda, opLodr, opLods, opLodb, opLodc, opLodx,
    opLdoi, opLdoa, opLdor, opLdos, opLdob, opLdoc, opLdox,
    opStri, opStra, opStrr, opStrs, opStrb, opStrc, opStrx,
    opSroi, opSroa, opSror, opSros, opSrob, opSroc, opSrox,
    opLda, opLao, opLca,
    opIndi, opInda, opIndr, opInds, opIndb, opIndc, opIndx,
    opStoi, opStoa, opStor, opStos, opStob, opStoc, opStox,
    opLdci, opLdcr, opLdcn, opLdcb, opLdcc, opLdcs,
    opAdi, opAdr, opSbi, opSbr, opMpi, opMpr, opDvi, opDvr, opMod,
    opNgi, opNgr, opAbi, opAbr, opSqi, opSqr,
    opFlt, opFlo, opTrc, opRnd,
    opOdd, opAnd, opIor, opNot,
    opInci, opInca, opIncb, opIncc, opIncx,
    opDeci, opDecb, opDecc, opDecx,
    opOrd, opOrdi, opOrdb, opOrdc, opOrdx, opChr,
    opIxa, opMov, opPck, opUpk,
    opSgs, opRgs, opUni, opInt, opDif, opInn,
    opEqua, opEqui, opEqur, opEqub, opEquc, opEqus, opEqum,
    opNeqa, opNeqi, opNeqr, opNeqb, opNeqc, opNeqs, opNeqm,
    opGeqi, opGeqr, opGeqb, opGeqc, opGeqs, opGeqm,
    opGrti, opGrtr, opGrtb, opGrtc, opGrts, opGrtm,
    opLeqi, opLeqr, opLeqb, opLeqc, opLeqs, opLeqm,
    opLesi, opLesr, opLesb, opLesc, opLess, opLesm,
    opUjp, opFjp, opTjp, opXjp, opUjc, opIpj, opStp,
    opMst, opCup, opCip, opLpa, opLip, opCsp,
    opDmp, opSwp,
    opDupi, opDupa, opDupr, opDups, opDupb, opDupc,
    opChki, opChka, opCkla, opChks, opChkb, opChkc, opChkx,
    opCks, opCkvi, opCkvx, opCkvb, opCkvc, opCke,
    opCta, opCtp,
    opIvti, opIvtx, opIvtb, opIvtc,
    opCvbi, opCvbx, opCvbb, opCvbc,
    opInv, opVbs, opVbe, opWbs, opWbe
  );

  CspKind = (
    cspUnknown,
    cspWri, cspWrc, cspWrb, cspWrs, cspWrr, cspWrf, cspWln, cspPag,
    cspRln, cspRdi, cspRib, cspRdr, cspRdc, cspRcb,
    cspGet, cspPut, cspRsf, cspRwf, cspEof, cspEln, cspFbv,
    cspRsb, cspRwb, cspGbf, cspPbf, cspFvb, cspEfb,
    cspWbf, cspWbi, cspWbx, cspWbr, cspWbc, cspWbb,
    cspRbf, cspRbr,
    cspNew, cspNwl, cspDsp, cspDsl,
    cspSin, cspCos, cspExp, cspLog, cspSqt, cspAtn
  );

  RetKind = (retVoid, retI64, retF64, retPtr);

  ValKind = (vkI64, vkF64, vkPtr, vkSet, vkProc, vkRetbuf);

  P5Set = set of 0..255;

  InstRec = record
    op: P5Op;
    p: integer;
    q: integer;
    q1: integer;
    lbl: integer;
    strId: integer;
    csp: CspKind;
    inXjpTable: boolean
  end;

  InstChunkPtr = ^InstChunk;
  InstChunk = array [0..instChunkHi] of InstRec;

  MainChunkPtr = ^MainChunk;
  MainChunk = array [0..mainChunkHi] of InstRec;

  LblEntry = record
    constVal: integer;
    constSet: boolean;
    codeInst: integer;
    labelProc: integer
  end;

  LblChunkPtr = ^LblChunk;
  LblChunk = array [0..lblChunkHi] of LblEntry;

  ByteChunkPtr = ^ByteChunk;
  ByteChunk = array [0..byteChunkHi] of char;

  StrDesc = record
    off: integer;
    len: integer
  end;

  StrChunkPtr = ^StrChunk;
  StrChunk = array [0..strChunkHi] of StrDesc;

  SetChunkPtr = ^SetChunk;
  SetChunk = array [0..setChunkHi] of P5Set;

  VvalChunkPtr = ^VvalChunk;
  VvalChunk = array [0..vvalChunkHi] of integer;

  VtabDesc = record
    lbl: integer;
    off: integer;
    cnt: integer
  end;

  VtabChunkPtr = ^VtabChunk;
  VtabChunk = array [0..vtabChunkHi] of VtabDesc;

  IpjNodePtr = ^IpjNode;
  IpjNode = record
    lbl: integer;
    next: IpjNodePtr
  end;

  ParamSlotPtr = ^ParamSlot;
  ParamSlot = record
    off: integer;
    sawByte: boolean;
    sawNonByte: boolean;
    next: ParamSlotPtr
  end;

  ProcInfo = record
    entryLabel: integer;
    frameNeg: integer;
    retK: RetKind;
    retIsBc: boolean;
    startIdx: integer;
    endIdx: integer;
    hasIpjTarget: boolean;
    ipjHead: IpjNodePtr;
    ipjTail: IpjNodePtr;
    maxCallArgs: integer;
    maxInArgs: integer;
    addrTaken: boolean;
    hasChildSl: boolean;
    minLda0Off: integer;
    usesSets: boolean;
    usesTags: boolean;
    maxNwlTags: integer;
    usesCalls: boolean;
    usesCup: boolean;
    usesCip: boolean;
    usesProcs: boolean;
    paramHead: ParamSlotPtr;
    paramTail: ParamSlotPtr
  end;

  ProcChunkPtr = ^ProcChunk;
  ProcChunk = array [0..procChunkHi] of ProcInfo;

  VSlot = record
    kind: ValKind;
    reg: integer;
    poolSlot: integer;
    isConst: boolean;
    constVal: integer
  end;

  MstEntry = record
    slReg: integer;
    resSize: integer
  end;

  LblStack = record
    lblId: integer;
    visited: boolean;
    sp: integer;
    kinds: array [0..maxVstkIdx] of ValKind;
    mstSp: integer;
    mstRes: array [0..maxMstIdx] of integer
  end;

  PlblChunkPtr = ^PlblChunk;
  PlblChunk = array [0..plblChunkHi] of LblStack;

  PromoLocal = record
    off: integer;
    size: integer;
    kind: char;
    eligible: boolean;
    allocaReg: integer
  end;

  PromoChunkPtr = ^PromoChunk;
  PromoChunk = array [0..promoChunkHi] of PromoLocal;

  VkStack = array [0..maxVstkIdx] of ValKind;
  MstResArr = array [0..maxMstIdx] of integer;
  BoolStack = array [0..maxVstkIdx] of boolean;

var
#ifndef SELF_COMPILE
  prd, prr: text;
#endif

  { Configuration read from stdin }
  cfgChecks: boolean;
  cfgHostBe: boolean;
  cfgBigEndian: boolean;
  cfgTarget: array [1..maxTargetLen] of char;
  cfgTargetLen: integer;

  { Module tables }
  instChunks: array [0..maxInstChHi] of InstChunkPtr;
  nInsts: integer;

  mainChunks: array [0..maxMainChHi] of MainChunkPtr;
  nMainInsts: integer;

  lblChunks: array [0..maxLblChHi] of LblChunkPtr;

  byteChunks: array [0..maxByteChHi] of ByteChunkPtr;
  nBytes: integer;

  strChunks: array [0..maxStrChHi] of StrChunkPtr;
  nStrings: integer;

  setChunks: array [0..maxSetChHi] of SetChunkPtr;
  nSetConsts: integer;

  vvalChunks: array [0..maxVvalChHi] of VvalChunkPtr;
  nVvals: integer;

  vtabChunks: array [0..maxVtabChHi] of VtabChunkPtr;
  nVtabs: integer;

  procChunks: array [0..maxProcChHi] of ProcChunkPtr;
  nProcs: integer;

  modGbsiz: integer;
  modMainEntryLabel: integer;
  modFaults: integer;
  modHasAnyIpj: boolean;

  { Streaming parser state }
  curCh: char;
  atEol: boolean;
  atEof: boolean;
  fileLine: integer;

  { Emitter state (single active procedure at a time) }
  emProcIdx: integer;
  emNextReg: integer;
  emNextBlk: integer;
  emBlkTerm: boolean;

  emStk: array [0..maxVstkIdx] of VSlot;
  emSp: integer;
  emMst: array [0..maxMstIdx] of MstEntry;
  emMstSp: integer;

  emMpReg: integer;
  emCallArgsReg: integer;
  emCupRetReg: integer;
  emCipRetPoolReg: integer;
  emCipRetPoolCap: integer;
  emTagBufReg: integer;
  emSetPoolReg: integer;
  emSetPoolCap: integer;
  emProcPoolReg: integer;
  emProcPoolCap: integer;

  emSpillI64: array [0..maxVstkIdx] of integer;
  emSpillF64: array [0..maxVstkIdx] of integer;
  emSpillPtr: array [0..maxVstkIdx] of integer;
  emSpillSet: array [0..maxVstkIdx] of integer;
  emSpillProc: array [0..maxVstkIdx] of integer;
  emSpillRetbuf: array [0..maxVstkIdx] of integer;
  emNSpills: integer;
  emHasSpills: boolean;

  plblChunks: array [0..maxPlblChHi] of PlblChunkPtr;
  nPlbls: integer;
  nPlblChunksAlloc: integer;

  promoChunks: array [0..maxPromoChHi] of PromoChunkPtr;
  nPromos: integer;
  nPromoChunksAlloc: integer;

  hexChars: array [0..15] of char;

{ ========================================================================= }
{ Fatal Error Helper                                                        }
{ ========================================================================= }

procedure dieCode(code: integer);
begin
  write('p5_to_pir: error: ');
  case code of
    1:  writeln('instruction table overflow');
    2:  writeln('main instruction table overflow');
    3:  writeln('label number out of range');
    4:  writeln('byte pool overflow');
    5:  writeln('string table overflow');
    6:  writeln('set constant table overflow');
    7:  writeln('vtab value pool overflow');
    8:  writeln('vtab table overflow');
    9:  writeln('procedure table overflow');
    10: writeln('expected integer');
    11: writeln('expected label reference');
    12: writeln('vtab label out of range');
    13: writeln('vtab count out of range');
    14: writeln('unknown opcode');
    15: writeln('expected ''('' in ldcs');
    16: writeln('expected quote in lca');
    17: writeln('ents not preceded by entry label');
    18: writeln('missing frame size constant for ents');
    19: writeln('invalid nwl/dsl tag count');
    20: writeln('unexpected opcode in opTypeChar');
    21: writeln('virtual stack exceeds spill slots');
    22: writeln('missing set spill slot');
    23: writeln('missing proc spill slot');
    24: writeln('missing retbuf spill slot');
    25: writeln('virtual stack overflow at label');
    26: writeln('virtual stack overflow in analysis');
    27: writeln('virtual stack overflow');
    28: writeln('virtual stack underflow');
    29: writeln('expected i64 on stack');
    30: writeln('expected f64 on stack');
    31: writeln('expected ptr on stack');
    32: writeln('expected set on stack');
    33: writeln('invalid pool kind');
    34: writeln('scratch pool exhausted');
    35: writeln('unknown load kind');
    36: writeln('unknown store kind');
    37: writeln('call arg size mismatch');
    38: writeln('nwl/dsl tag count must be constant');
    39: writeln('nwl/dsl tag count out of range');
    40: writeln('unsupported csp');
    41: writeln('local label table overflow');
    42: writeln('promoted locals table overflow');
    43: writeln('spill slot overflow at label reload');
    44: writeln('stack overflow on dup');
    45: writeln('mst stack overflow');
    46: writeln('cup without matching mst');
    47: writeln('cip without matching mst');
    48: writeln('source program had compile errors');
    49: writeln('expected real literal in ldcr')
  end;
  goto 99
end;

{ ========================================================================= }
{ Paged Table Initialization & Access Helpers                               }
{ ========================================================================= }

procedure initGlobals;
var i: integer;
begin
  for i := 0 to maxInstChHi do instChunks[i] := nil;
  for i := 0 to maxMainChHi do mainChunks[i] := nil;
  for i := 0 to maxLblChHi do lblChunks[i] := nil;
  for i := 0 to maxByteChHi do byteChunks[i] := nil;
  for i := 0 to maxStrChHi do strChunks[i] := nil;
  for i := 0 to maxSetChHi do setChunks[i] := nil;
  for i := 0 to maxVvalChHi do vvalChunks[i] := nil;
  for i := 0 to maxVtabChHi do vtabChunks[i] := nil;
  for i := 0 to maxProcChHi do procChunks[i] := nil;
  for i := 0 to maxPlblChHi do plblChunks[i] := nil;
  for i := 0 to maxPromoChHi do promoChunks[i] := nil;

  nInsts := 0;
  nMainInsts := 0;
  nBytes := 0;
  nStrings := 0;
  nSetConsts := 0;
  nVvals := 0;
  nVtabs := 0;
  nProcs := 0;
  nPlbls := 0;
  nPlblChunksAlloc := 0;
  nPromos := 0;
  nPromoChunksAlloc := 0;

  modGbsiz := 0;
  modMainEntryLabel := -1;
  modFaults := 0;
  modHasAnyIpj := false;

  hexChars[0] := '0';  hexChars[1] := '1';  hexChars[2] := '2';  hexChars[3] := '3';
  hexChars[4] := '4';  hexChars[5] := '5';  hexChars[6] := '6';  hexChars[7] := '7';
  hexChars[8] := '8';  hexChars[9] := '9';  hexChars[10] := 'a'; hexChars[11] := 'b';
  hexChars[12] := 'c'; hexChars[13] := 'd'; hexChars[14] := 'e'; hexChars[15] := 'f'
end;

function pushInst(isMain: boolean): integer;
var idx, c, o: integer;
begin
  if not isMain then begin
    idx := nInsts;
    c := idx div instChunkSz;
    o := idx mod instChunkSz;
    if c >= maxInstChunks then dieCode(1);
    if instChunks[c] = nil then new(instChunks[c]);
    instChunks[c]^[o].op := opInvalid;
    instChunks[c]^[o].p := 0;
    instChunks[c]^[o].q := 0;
    instChunks[c]^[o].q1 := 0;
    instChunks[c]^[o].lbl := 0;
    instChunks[c]^[o].strId := -1;
    instChunks[c]^[o].csp := cspUnknown;
    instChunks[c]^[o].inXjpTable := false;
    nInsts := nInsts + 1;
    pushInst := idx
  end else begin
    idx := nMainInsts;
    c := idx div mainChunkSz;
    o := idx mod mainChunkSz;
    if c >= maxMainChunks then dieCode(2);
    if mainChunks[c] = nil then new(mainChunks[c]);
    mainChunks[c]^[o].op := opInvalid;
    mainChunks[c]^[o].p := 0;
    mainChunks[c]^[o].q := 0;
    mainChunks[c]^[o].q1 := 0;
    mainChunks[c]^[o].lbl := 0;
    mainChunks[c]^[o].strId := -1;
    mainChunks[c]^[o].csp := cspUnknown;
    mainChunks[c]^[o].inXjpTable := false;
    nMainInsts := nMainInsts + 1;
    pushInst := idx
  end
end;

procedure lblEnsure(lbl: integer);
var c, i: integer;
begin
  if (lbl < 0) or (lbl >= maxLabelId) then dieCode(3);
  c := lbl div lblChunkSz;
  if lblChunks[c] = nil then begin
    new(lblChunks[c]);
    for i := 0 to lblChunkHi do begin
      lblChunks[c]^[i].constVal := 0;
      lblChunks[c]^[i].constSet := false;
      lblChunks[c]^[i].codeInst := -1;
      lblChunks[c]^[i].labelProc := -1
    end
  end
end;

function lblHasConst(lbl: integer): boolean;
var c, o: integer;
begin
  if (lbl < 0) or (lbl >= maxLabelId) then
    lblHasConst := false
  else begin
    c := lbl div lblChunkSz;
    if lblChunks[c] = nil then
      lblHasConst := false
    else begin
      o := lbl mod lblChunkSz;
      lblHasConst := lblChunks[c]^[o].constSet
    end
  end
end;

function lblGetConst(lbl: integer): integer;
var c, o: integer;
begin
  c := lbl div lblChunkSz;
  o := lbl mod lblChunkSz;
  lblGetConst := lblChunks[c]^[o].constVal
end;

function lblGetCodeInst(lbl: integer): integer;
var c, o: integer;
begin
  if (lbl < 0) or (lbl >= maxLabelId) then
    lblGetCodeInst := -1
  else begin
    c := lbl div lblChunkSz;
    if lblChunks[c] = nil then
      lblGetCodeInst := -1
    else begin
      o := lbl mod lblChunkSz;
      lblGetCodeInst := lblChunks[c]^[o].codeInst
    end
  end
end;

function lblGetProc(lbl: integer): integer;
var c, o: integer;
begin
  if (lbl < 0) or (lbl >= maxLabelId) then
    lblGetProc := -1
  else begin
    c := lbl div lblChunkSz;
    if lblChunks[c] = nil then
      lblGetProc := -1
    else begin
      o := lbl mod lblChunkSz;
      lblGetProc := lblChunks[c]^[o].labelProc
    end
  end
end;

procedure appendByte(ch: char);
var c, o: integer;
begin
  c := nBytes div byteChunkSz;
  o := nBytes mod byteChunkSz;
  if c >= maxByteChunks then dieCode(4);
  if byteChunks[c] = nil then new(byteChunks[c]);
  byteChunks[c]^[o] := ch;
  nBytes := nBytes + 1
end;

function getByte(idx: integer): char;
begin
  getByte := byteChunks[idx div byteChunkSz]^[idx mod byteChunkSz]
end;

function addStrDesc(off, slen: integer): integer;
var id, c, o: integer;
begin
  id := nStrings;
  c := id div strChunkSz;
  o := id mod strChunkSz;
  if c >= maxStrChunks then dieCode(5);
  if strChunks[c] = nil then new(strChunks[c]);
  strChunks[c]^[o].off := off;
  strChunks[c]^[o].len := slen;
  nStrings := nStrings + 1;
  addStrDesc := id
end;

function addSetConst(s: P5Set): integer;
var i, id, c, o: integer;
    found: boolean;
begin
  found := false;
  id := 0;
  i := 0;
  while (i < nSetConsts) and (not found) do begin
    if setChunks[i div setChunkSz]^[i mod setChunkSz] = s then begin
      found := true;
      id := i
    end else
      i := i + 1
  end;
  if found then
    addSetConst := id
  else begin
    id := nSetConsts;
    c := id div setChunkSz;
    o := id mod setChunkSz;
    if c >= maxSetChunks then dieCode(6);
    if setChunks[c] = nil then new(setChunks[c]);
    setChunks[c]^[o] := s;
    nSetConsts := nSetConsts + 1;
    addSetConst := id
  end
end;

procedure appendVval(v: integer);
var c, o: integer;
begin
  c := nVvals div vvalChunkSz;
  o := nVvals mod vvalChunkSz;
  if c >= maxVvalChunks then dieCode(7);
  if vvalChunks[c] = nil then new(vvalChunks[c]);
  vvalChunks[c]^[o] := v;
  nVvals := nVvals + 1
end;

function getVval(idx: integer): integer;
begin
  getVval := vvalChunks[idx div vvalChunkSz]^[idx mod vvalChunkSz]
end;

function addVtab(lbl, off, cnt: integer): integer;
var id, c, o: integer;
begin
  id := nVtabs;
  c := id div vtabChunkSz;
  o := id mod vtabChunkSz;
  if c >= maxVtabChunks then dieCode(8);
  if vtabChunks[c] = nil then new(vtabChunks[c]);
  vtabChunks[c]^[o].lbl := lbl;
  vtabChunks[c]^[o].off := off;
  vtabChunks[c]^[o].cnt := cnt;
  nVtabs := nVtabs + 1;
  addVtab := id
end;

function findVtab(lbl: integer): integer;
var i, res: integer;
begin
  res := -1;
  i := 0;
  while (i < nVtabs) and (res < 0) do begin
    if vtabChunks[i div vtabChunkSz]^[i mod vtabChunkSz].lbl = lbl then
      res := i
    else
      i := i + 1
  end;
  findVtab := res
end;

function addProc: integer;
var id, c, o: integer;
begin
  id := nProcs;
  c := id div procChunkSz;
  o := id mod procChunkSz;
  if c >= maxProcChunks then dieCode(9);
  if procChunks[c] = nil then new(procChunks[c]);
  procChunks[c]^[o].entryLabel := 0;
  procChunks[c]^[o].frameNeg := 56;
  procChunks[c]^[o].retK := retVoid;
  procChunks[c]^[o].retIsBc := false;
  procChunks[c]^[o].startIdx := 0;
  procChunks[c]^[o].endIdx := 0;
  procChunks[c]^[o].hasIpjTarget := false;
  procChunks[c]^[o].ipjHead := nil;
  procChunks[c]^[o].ipjTail := nil;
  procChunks[c]^[o].maxCallArgs := 0;
  procChunks[c]^[o].maxInArgs := 0;
  procChunks[c]^[o].addrTaken := false;
  procChunks[c]^[o].hasChildSl := false;
  procChunks[c]^[o].minLda0Off := maxint;
  procChunks[c]^[o].usesSets := false;
  procChunks[c]^[o].usesTags := false;
  procChunks[c]^[o].maxNwlTags := 0;
  procChunks[c]^[o].usesCalls := false;
  procChunks[c]^[o].usesCup := false;
  procChunks[c]^[o].usesCip := false;
  procChunks[c]^[o].usesProcs := false;
  procChunks[c]^[o].paramHead := nil;
  procChunks[c]^[o].paramTail := nil;
  nProcs := nProcs + 1;
  addProc := id
end;

function findProcByEntry(entryLbl: integer): integer;
var i, res: integer;
begin
  res := -1;
  i := 0;
  while (i < nProcs) and (res < 0) do begin
    if procChunks[i div procChunkSz]^[i mod procChunkSz].entryLabel = entryLbl then
      res := i
    else
      i := i + 1
  end;
  findProcByEntry := res
end;

procedure markParamSlot(pi, off: integer; isByte: boolean);
var c, o: integer;
    cur, nd: ParamSlotPtr;
    found: boolean;
begin
  if off > -64 then
    { not a param slot }
  else if ((-56 - off) mod 8) <> 0 then
    { unaligned }
  else begin
    c := pi div procChunkSz;
    o := pi mod procChunkSz;
    cur := procChunks[c]^[o].paramHead;
    found := false;
    while (cur <> nil) and (not found) do begin
      if cur^.off = off then begin
        if isByte then cur^.sawByte := true
        else cur^.sawNonByte := true;
        found := true
      end else
        cur := cur^.next
    end;
    if not found then begin
      new(nd);
      nd^.off := off;
      nd^.sawByte := isByte;
      nd^.sawNonByte := not isByte;
      nd^.next := nil;
      if procChunks[c]^[o].paramTail = nil then begin
        procChunks[c]^[o].paramHead := nd;
        procChunks[c]^[o].paramTail := nd
      end else begin
        procChunks[c]^[o].paramTail^.next := nd;
        procChunks[c]^[o].paramTail := nd
      end
    end
  end
end;

procedure addProcIpjLabel(pi, lbl: integer);
var c, o: integer;
    cur, nd: IpjNodePtr;
    found: boolean;
begin
  c := pi div procChunkSz;
  o := pi mod procChunkSz;
  cur := procChunks[c]^[o].ipjHead;
  found := false;
  while (cur <> nil) and (not found) do begin
    if cur^.lbl = lbl then found := true
    else cur := cur^.next
  end;
  if not found then begin
    new(nd);
    nd^.lbl := lbl;
    nd^.next := nil;
    if procChunks[c]^[o].ipjTail = nil then begin
      procChunks[c]^[o].ipjHead := nd;
      procChunks[c]^[o].ipjTail := nd
    end else begin
      procChunks[c]^[o].ipjTail^.next := nd;
      procChunks[c]^[o].ipjTail := nd
    end;
    procChunks[c]^[o].hasIpjTarget := true
  end
end;

{ ========================================================================= }
{ Configuration & Target Endianness                                         }
{ ========================================================================= }

function archEq3(c1, c2, c3: char; alen: integer): boolean;
begin
  if alen <> 3 then archEq3 := false
  else if cfgTarget[1] <> c1 then archEq3 := false
  else if cfgTarget[2] <> c2 then archEq3 := false
  else archEq3 := cfgTarget[3] = c3
end;

function archEq4(c1, c2, c3, c4: char; alen: integer): boolean;
begin
  if alen <> 4 then archEq4 := false
  else if cfgTarget[1] <> c1 then archEq4 := false
  else if cfgTarget[2] <> c2 then archEq4 := false
  else if cfgTarget[3] <> c3 then archEq4 := false
  else archEq4 := cfgTarget[4] = c4
end;

function archEq5(c1, c2, c3, c4, c5: char; alen: integer): boolean;
begin
  if alen <> 5 then archEq5 := false
  else if cfgTarget[1] <> c1 then archEq5 := false
  else if cfgTarget[2] <> c2 then archEq5 := false
  else if cfgTarget[3] <> c3 then archEq5 := false
  else if cfgTarget[4] <> c4 then archEq5 := false
  else archEq5 := cfgTarget[5] = c5
end;

function archEq6(c1, c2, c3, c4, c5, c6: char; alen: integer): boolean;
begin
  if alen <> 6 then archEq6 := false
  else if cfgTarget[1] <> c1 then archEq6 := false
  else if cfgTarget[2] <> c2 then archEq6 := false
  else if cfgTarget[3] <> c3 then archEq6 := false
  else if cfgTarget[4] <> c4 then archEq6 := false
  else if cfgTarget[5] <> c5 then archEq6 := false
  else archEq6 := cfgTarget[6] = c6
end;

function archEq7(c1, c2, c3, c4, c5, c6, c7: char; alen: integer): boolean;
begin
  if alen <> 7 then archEq7 := false
  else if cfgTarget[1] <> c1 then archEq7 := false
  else if cfgTarget[2] <> c2 then archEq7 := false
  else if cfgTarget[3] <> c3 then archEq7 := false
  else if cfgTarget[4] <> c4 then archEq7 := false
  else if cfgTarget[5] <> c5 then archEq7 := false
  else if cfgTarget[6] <> c6 then archEq7 := false
  else archEq7 := cfgTarget[7] = c7
end;

function archEq9(c1, c2, c3, c4, c5, c6, c7, c8, c9: char; alen: integer): boolean;
begin
  if alen <> 9 then archEq9 := false
  else if cfgTarget[1] <> c1 then archEq9 := false
  else if cfgTarget[2] <> c2 then archEq9 := false
  else if cfgTarget[3] <> c3 then archEq9 := false
  else if cfgTarget[4] <> c4 then archEq9 := false
  else if cfgTarget[5] <> c5 then archEq9 := false
  else if cfgTarget[6] <> c6 then archEq9 := false
  else if cfgTarget[7] <> c7 then archEq9 := false
  else if cfgTarget[8] <> c8 then archEq9 := false
  else archEq9 := cfgTarget[9] = c9
end;

function archEq11(c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11: char; alen: integer): boolean;
begin
  if alen <> 11 then archEq11 := false
  else if cfgTarget[1] <> c1 then archEq11 := false
  else if cfgTarget[2] <> c2 then archEq11 := false
  else if cfgTarget[3] <> c3 then archEq11 := false
  else if cfgTarget[4] <> c4 then archEq11 := false
  else if cfgTarget[5] <> c5 then archEq11 := false
  else if cfgTarget[6] <> c6 then archEq11 := false
  else if cfgTarget[7] <> c7 then archEq11 := false
  else if cfgTarget[8] <> c8 then archEq11 := false
  else if cfgTarget[9] <> c9 then archEq11 := false
  else if cfgTarget[10] <> c10 then archEq11 := false
  else archEq11 := cfgTarget[11] = c11
end;

function targetIsBigEndian: boolean;
var alen: integer;
    done: boolean;
begin
  if cfgTargetLen = 0 then
    targetIsBigEndian := cfgHostBe
  else begin
    alen := 0;
    done := false;
    while (alen < cfgTargetLen) and (not done) do begin
      if cfgTarget[alen + 1] = '-' then done := true
      else alen := alen + 1
    end;
    if archEq5('s', '3', '9', '0', 'x', alen) then targetIsBigEndian := true
    else if archEq9('p', 'o', 'w', 'e', 'r', 'p', 'c', '6', '4', alen) then targetIsBigEndian := true
    else if archEq5('p', 'p', 'c', '6', '4', alen) then targetIsBigEndian := true
    else if archEq11('p', 'o', 'w', 'e', 'r', 'p', 'c', '6', '4', 'b', 'e', alen) then targetIsBigEndian := true
    else if archEq7('p', 'p', 'c', '6', '4', 'b', 'e', alen) then targetIsBigEndian := true
    else if archEq7('p', 'o', 'w', 'e', 'r', 'p', 'c', alen) then targetIsBigEndian := true
    else if archEq3('p', 'p', 'c', alen) then targetIsBigEndian := true
    else if archEq5('p', 'p', 'c', '3', '2', alen) then targetIsBigEndian := true
    else if archEq7('s', 'p', 'a', 'r', 'c', '6', '4', alen) then targetIsBigEndian := true
    else if archEq7('s', 'p', 'a', 'r', 'c', 'v', '9', alen) then targetIsBigEndian := true
    else if archEq5('s', 'p', 'a', 'r', 'c', alen) then targetIsBigEndian := true
    else if archEq7('s', 'p', 'a', 'r', 'c', 'v', '8', alen) then targetIsBigEndian := true
    else if archEq6('m', 'i', 'p', 's', '6', '4', alen) then targetIsBigEndian := true
    else if archEq4('m', 'i', 'p', 's', alen) then targetIsBigEndian := true
    else if archEq4('m', '6', '8', 'k', alen) then targetIsBigEndian := true
    else if archEq4('s', 't', 'm', '8', alen) then targetIsBigEndian := true
    else if archEq5('s', 't', 'm', '8', 's', alen) then targetIsBigEndian := true
    else if archEq5('s', 't', 'm', '8', 'l', alen) then targetIsBigEndian := true
    else targetIsBigEndian := false
  end
end;

procedure readConfig;
var ch: char;
    done: boolean;
    firstCh: char;
    hasFirst: boolean;
begin
  cfgChecks := true;
  cfgHostBe := false;
  cfgTargetLen := 0;

  { Line 1: checks ('0' or '1') }
  if not eof(input) then begin
    hasFirst := false;
    firstCh := '1';
    done := false;
    while not done do begin
      if eof(input) then done := true
      else if eoln(input) then done := true
      else begin
        read(input, ch);
        if (not hasFirst) and (ch <> ' ') and (ch <> chr(13)) then begin
          firstCh := ch;
          hasFirst := true
        end
      end
    end;
    if not eof(input) then readln(input);
    if hasFirst and (firstCh = '0') then cfgChecks := false
  end;

  { Line 2: target triple }
  if not eof(input) then begin
    done := false;
    while not done do begin
      if eof(input) then done := true
      else if eoln(input) then done := true
      else begin
        read(input, ch);
        if ch <> chr(13) then begin
          if cfgTargetLen < maxTargetLen then begin
            cfgTargetLen := cfgTargetLen + 1;
            cfgTarget[cfgTargetLen] := ch
          end
        end
      end
    end;
    if not eof(input) then readln(input)
  end;

  { Line 3: host big-endian fallback ('0' or '1') }
  if not eof(input) then begin
    hasFirst := false;
    firstCh := '0';
    done := false;
    while not done do begin
      if eof(input) then done := true
      else if eoln(input) then done := true
      else begin
        read(input, ch);
        if (not hasFirst) and (ch <> ' ') and (ch <> chr(13)) then begin
          firstCh := ch;
          hasFirst := true
        end
      end
    end;
    if not eof(input) then readln(input);
    if hasFirst and (firstCh = '1') then cfgHostBe := true
  end;

  cfgBigEndian := targetIsBigEndian
end;

{ ========================================================================= }
{ Opcode & CSP Name Lookup                                                  }
{ ========================================================================= }

function lookupOp(c1, c2, c3, c4: char; olen: integer): P5Op;
var res: P5Op;
begin
  res := opInvalid;
  if olen = 3 then begin
    if c1 = 'a' then begin
      if (c2 = 'b') and (c3 = 'i') then res := opAbi
      else if (c2 = 'b') and (c3 = 'r') then res := opAbr
      else if (c2 = 'd') and (c3 = 'i') then res := opAdi
      else if (c2 = 'd') and (c3 = 'r') then res := opAdr
      else if (c2 = 'n') and (c3 = 'd') then res := opAnd
    end else if c1 = 'c' then begin
      if (c2 = 'h') and (c3 = 'r') then res := opChr
      else if (c2 = 'i') and (c3 = 'p') then res := opCip
      else if (c2 = 'k') and (c3 = 'e') then res := opCke
      else if (c2 = 'k') and (c3 = 's') then res := opCks
      else if (c2 = 's') and (c3 = 'p') then res := opCsp
      else if (c2 = 't') and (c3 = 'a') then res := opCta
      else if (c2 = 't') and (c3 = 'p') then res := opCtp
      else if (c2 = 'u') and (c3 = 'p') then res := opCup
    end else if c1 = 'd' then begin
      if (c2 = 'i') and (c3 = 'f') then res := opDif
      else if (c2 = 'm') and (c3 = 'p') then res := opDmp
      else if (c2 = 'v') and (c3 = 'i') then res := opDvi
      else if (c2 = 'v') and (c3 = 'r') then res := opDvr
    end else if c1 = 'f' then begin
      if (c2 = 'j') and (c3 = 'p') then res := opFjp
      else if (c2 = 'l') and (c3 = 'o') then res := opFlo
      else if (c2 = 'l') and (c3 = 't') then res := opFlt
    end else if c1 = 'i' then begin
      if (c2 = 'n') and (c3 = 'n') then res := opInn
      else if (c2 = 'n') and (c3 = 't') then res := opInt
      else if (c2 = 'n') and (c3 = 'v') then res := opInv
      else if (c2 = 'o') and (c3 = 'r') then res := opIor
      else if (c2 = 'p') and (c3 = 'j') then res := opIpj
      else if (c2 = 'x') and (c3 = 'a') then res := opIxa
    end else if c1 = 'l' then begin
      if (c2 = 'a') and (c3 = 'o') then res := opLao
      else if (c2 = 'c') and (c3 = 'a') then res := opLca
      else if (c2 = 'd') and (c3 = 'a') then res := opLda
      else if (c2 = 'i') and (c3 = 'p') then res := opLip
      else if (c2 = 'p') and (c3 = 'a') then res := opLpa
    end else if c1 = 'm' then begin
      if (c2 = 'o') and (c3 = 'd') then res := opMod
      else if (c2 = 'o') and (c3 = 'v') then res := opMov
      else if (c2 = 'p') and (c3 = 'i') then res := opMpi
      else if (c2 = 'p') and (c3 = 'r') then res := opMpr
      else if (c2 = 's') and (c3 = 't') then res := opMst
    end else if c1 = 'n' then begin
      if (c2 = 'g') and (c3 = 'i') then res := opNgi
      else if (c2 = 'g') and (c3 = 'r') then res := opNgr
      else if (c2 = 'o') and (c3 = 't') then res := opNot
    end else if c1 = 'o' then begin
      if (c2 = 'd') and (c3 = 'd') then res := opOdd
      else if (c2 = 'r') and (c3 = 'd') then res := opOrd
    end else if c1 = 'p' then begin
      if (c2 = 'c') and (c3 = 'k') then res := opPck
    end else if c1 = 'r' then begin
      if (c2 = 'g') and (c3 = 's') then res := opRgs
      else if (c2 = 'n') and (c3 = 'd') then res := opRnd
    end else if c1 = 's' then begin
      if (c2 = 'b') and (c3 = 'i') then res := opSbi
      else if (c2 = 'b') and (c3 = 'r') then res := opSbr
      else if (c2 = 'g') and (c3 = 's') then res := opSgs
      else if (c2 = 'q') and (c3 = 'i') then res := opSqi
      else if (c2 = 'q') and (c3 = 'r') then res := opSqr
      else if (c2 = 't') and (c3 = 'p') then res := opStp
      else if (c2 = 'w') and (c3 = 'p') then res := opSwp
    end else if c1 = 't' then begin
      if (c2 = 'j') and (c3 = 'p') then res := opTjp
      else if (c2 = 'r') and (c3 = 'c') then res := opTrc
    end else if c1 = 'u' then begin
      if (c2 = 'j') and (c3 = 'c') then res := opUjc
      else if (c2 = 'j') and (c3 = 'p') then res := opUjp
      else if (c2 = 'n') and (c3 = 'i') then res := opUni
      else if (c2 = 'p') and (c3 = 'k') then res := opUpk
    end else if c1 = 'v' then begin
      if (c2 = 'b') and (c3 = 'e') then res := opVbe
      else if (c2 = 'b') and (c3 = 's') then res := opVbs
    end else if c1 = 'w' then begin
      if (c2 = 'b') and (c3 = 'e') then res := opWbe
      else if (c2 = 'b') and (c3 = 's') then res := opWbs
    end else if c1 = 'x' then begin
      if (c2 = 'j') and (c3 = 'p') then res := opXjp
    end
  end else if olen = 4 then begin
    if c1 = 'c' then begin
      if (c2 = 'h') and (c3 = 'k') then begin
        if c4 = 'a' then res := opChka
        else if c4 = 'b' then res := opChkb
        else if c4 = 'c' then res := opChkc
        else if c4 = 'i' then res := opChki
        else if c4 = 's' then res := opChks
        else if c4 = 'x' then res := opChkx
      end else if (c2 = 'k') and (c3 = 'l') and (c4 = 'a') then
        res := opCkla
      else if (c2 = 'k') and (c3 = 'v') then begin
        if c4 = 'b' then res := opCkvb
        else if c4 = 'c' then res := opCkvc
        else if c4 = 'i' then res := opCkvi
        else if c4 = 'x' then res := opCkvx
      end else if (c2 = 'v') and (c3 = 'b') then begin
        if c4 = 'b' then res := opCvbb
        else if c4 = 'c' then res := opCvbc
        else if c4 = 'i' then res := opCvbi
        else if c4 = 'x' then res := opCvbx
      end
    end else if c1 = 'd' then begin
      if (c2 = 'e') and (c3 = 'c') then begin
        if c4 = 'b' then res := opDecb
        else if c4 = 'c' then res := opDecc
        else if c4 = 'i' then res := opDeci
        else if c4 = 'x' then res := opDecx
      end else if (c2 = 'u') and (c3 = 'p') then begin
        if c4 = 'a' then res := opDupa
        else if c4 = 'b' then res := opDupb
        else if c4 = 'c' then res := opDupc
        else if c4 = 'i' then res := opDupi
        else if c4 = 'r' then res := opDupr
        else if c4 = 's' then res := opDups
      end
    end else if c1 = 'e' then begin
      if (c2 = 'n') and (c3 = 't') then begin
        if c4 = 'e' then res := opEnte
        else if c4 = 's' then res := opEnts
      end else if (c2 = 'q') and (c3 = 'u') then begin
        if c4 = 'a' then res := opEqua
        else if c4 = 'b' then res := opEqub
        else if c4 = 'c' then res := opEquc
        else if c4 = 'i' then res := opEqui
        else if c4 = 'm' then res := opEqum
        else if c4 = 'r' then res := opEqur
        else if c4 = 's' then res := opEqus
      end
    end else if c1 = 'g' then begin
      if (c2 = 'e') and (c3 = 'q') then begin
        if c4 = 'b' then res := opGeqb
        else if c4 = 'c' then res := opGeqc
        else if c4 = 'i' then res := opGeqi
        else if c4 = 'm' then res := opGeqm
        else if c4 = 'r' then res := opGeqr
        else if c4 = 's' then res := opGeqs
      end else if (c2 = 'r') and (c3 = 't') then begin
        if c4 = 'b' then res := opGrtb
        else if c4 = 'c' then res := opGrtc
        else if c4 = 'i' then res := opGrti
        else if c4 = 'm' then res := opGrtm
        else if c4 = 'r' then res := opGrtr
        else if c4 = 's' then res := opGrts
      end
    end else if c1 = 'i' then begin
      if (c2 = 'n') and (c3 = 'c') then begin
        if c4 = 'a' then res := opInca
        else if c4 = 'b' then res := opIncb
        else if c4 = 'c' then res := opIncc
        else if c4 = 'i' then res := opInci
        else if c4 = 'x' then res := opIncx
      end else if (c2 = 'n') and (c3 = 'd') then begin
        if c4 = 'a' then res := opInda
        else if c4 = 'b' then res := opIndb
        else if c4 = 'c' then res := opIndc
        else if c4 = 'i' then res := opIndi
        else if c4 = 'r' then res := opIndr
        else if c4 = 's' then res := opInds
        else if c4 = 'x' then res := opIndx
      end else if (c2 = 'v') and (c3 = 't') then begin
        if c4 = 'b' then res := opIvtb
        else if c4 = 'c' then res := opIvtc
        else if c4 = 'i' then res := opIvti
        else if c4 = 'x' then res := opIvtx
      end
    end else if c1 = 'l' then begin
      if (c2 = 'd') and (c3 = 'c') then begin
        if c4 = 'b' then res := opLdcb
        else if c4 = 'c' then res := opLdcc
        else if c4 = 'i' then res := opLdci
        else if c4 = 'n' then res := opLdcn
        else if c4 = 'r' then res := opLdcr
        else if c4 = 's' then res := opLdcs
      end else if (c2 = 'd') and (c3 = 'o') then begin
        if c4 = 'a' then res := opLdoa
        else if c4 = 'b' then res := opLdob
        else if c4 = 'c' then res := opLdoc
        else if c4 = 'i' then res := opLdoi
        else if c4 = 'r' then res := opLdor
        else if c4 = 's' then res := opLdos
        else if c4 = 'x' then res := opLdox
      end else if (c2 = 'e') and (c3 = 'q') then begin
        if c4 = 'b' then res := opLeqb
        else if c4 = 'c' then res := opLeqc
        else if c4 = 'i' then res := opLeqi
        else if c4 = 'm' then res := opLeqm
        else if c4 = 'r' then res := opLeqr
        else if c4 = 's' then res := opLeqs
      end else if (c2 = 'e') and (c3 = 's') then begin
        if c4 = 'b' then res := opLesb
        else if c4 = 'c' then res := opLesc
        else if c4 = 'i' then res := opLesi
        else if c4 = 'm' then res := opLesm
        else if c4 = 'r' then res := opLesr
        else if c4 = 's' then res := opLess
      end else if (c2 = 'o') and (c3 = 'd') then begin
        if c4 = 'a' then res := opLoda
        else if c4 = 'b' then res := opLodb
        else if c4 = 'c' then res := opLodc
        else if c4 = 'i' then res := opLodi
        else if c4 = 'r' then res := opLodr
        else if c4 = 's' then res := opLods
        else if c4 = 'x' then res := opLodx
      end
    end else if c1 = 'n' then begin
      if (c2 = 'e') and (c3 = 'q') then begin
        if c4 = 'a' then res := opNeqa
        else if c4 = 'b' then res := opNeqb
        else if c4 = 'c' then res := opNeqc
        else if c4 = 'i' then res := opNeqi
        else if c4 = 'm' then res := opNeqm
        else if c4 = 'r' then res := opNeqr
        else if c4 = 's' then res := opNeqs
      end
    end else if c1 = 'o' then begin
      if (c2 = 'r') and (c3 = 'd') then begin
        if c4 = 'b' then res := opOrdb
        else if c4 = 'c' then res := opOrdc
        else if c4 = 'i' then res := opOrdi
        else if c4 = 'x' then res := opOrdx
      end
    end else if c1 = 'r' then begin
      if (c2 = 'e') and (c3 = 't') then begin
        if c4 = 'a' then res := opReta
        else if c4 = 'b' then res := opRetb
        else if c4 = 'c' then res := opRetc
        else if c4 = 'i' then res := opReti
        else if c4 = 'p' then res := opRetp
        else if c4 = 'r' then res := opRetr
        else if c4 = 'x' then res := opRetx
      end
    end else if c1 = 's' then begin
      if (c2 = 'r') and (c3 = 'o') then begin
        if c4 = 'a' then res := opSroa
        else if c4 = 'b' then res := opSrob
        else if c4 = 'c' then res := opSroc
        else if c4 = 'i' then res := opSroi
        else if c4 = 'r' then res := opSror
        else if c4 = 's' then res := opSros
        else if c4 = 'x' then res := opSrox
      end else if (c2 = 't') and (c3 = 'o') then begin
        if c4 = 'a' then res := opStoa
        else if c4 = 'b' then res := opStob
        else if c4 = 'c' then res := opStoc
        else if c4 = 'i' then res := opStoi
        else if c4 = 'r' then res := opStor
        else if c4 = 's' then res := opStos
        else if c4 = 'x' then res := opStox
      end else if (c2 = 't') and (c3 = 'r') then begin
        if c4 = 'a' then res := opStra
        else if c4 = 'b' then res := opStrb
        else if c4 = 'c' then res := opStrc
        else if c4 = 'i' then res := opStri
        else if c4 = 'r' then res := opStrr
        else if c4 = 's' then res := opStrs
        else if c4 = 'x' then res := opStrx
      end
    end
  end;
  lookupOp := res
end;

function lookupCsp(c1, c2, c3: char; clen: integer): CspKind;
var res: CspKind;
begin
  res := cspUnknown;
  if clen = 3 then begin
    if c1 = 'a' then begin
      if (c2 = 't') and (c3 = 'n') then res := cspAtn
    end else if c1 = 'c' then begin
      if (c2 = 'o') and (c3 = 's') then res := cspCos
    end else if c1 = 'd' then begin
      if (c2 = 's') and (c3 = 'l') then res := cspDsl
      else if (c2 = 's') and (c3 = 'p') then res := cspDsp
    end else if c1 = 'e' then begin
      if (c2 = 'f') and (c3 = 'b') then res := cspEfb
      else if (c2 = 'l') and (c3 = 'n') then res := cspEln
      else if (c2 = 'o') and (c3 = 'f') then res := cspEof
      else if (c2 = 'x') and (c3 = 'p') then res := cspExp
    end else if c1 = 'f' then begin
      if (c2 = 'b') and (c3 = 'v') then res := cspFbv
      else if (c2 = 'v') and (c3 = 'b') then res := cspFvb
    end else if c1 = 'g' then begin
      if (c2 = 'b') and (c3 = 'f') then res := cspGbf
      else if (c2 = 'e') and (c3 = 't') then res := cspGet
    end else if c1 = 'l' then begin
      if (c2 = 'o') and (c3 = 'g') then res := cspLog
    end else if c1 = 'n' then begin
      if (c2 = 'e') and (c3 = 'w') then res := cspNew
      else if (c2 = 'w') and (c3 = 'l') then res := cspNwl
    end else if c1 = 'p' then begin
      if (c2 = 'a') and (c3 = 'g') then res := cspPag
      else if (c2 = 'b') and (c3 = 'f') then res := cspPbf
      else if (c2 = 'u') and (c3 = 't') then res := cspPut
    end else if c1 = 'r' then begin
      if (c2 = 'b') and (c3 = 'f') then res := cspRbf
      else if (c2 = 'b') and (c3 = 'r') then res := cspRbr
      else if (c2 = 'c') and (c3 = 'b') then res := cspRcb
      else if (c2 = 'd') and (c3 = 'c') then res := cspRdc
      else if (c2 = 'd') and (c3 = 'i') then res := cspRdi
      else if (c2 = 'd') and (c3 = 'r') then res := cspRdr
      else if (c2 = 'i') and (c3 = 'b') then res := cspRib
      else if (c2 = 'l') and (c3 = 'n') then res := cspRln
      else if (c2 = 's') and (c3 = 'b') then res := cspRsb
      else if (c2 = 's') and (c3 = 'f') then res := cspRsf
      else if (c2 = 'w') and (c3 = 'b') then res := cspRwb
      else if (c2 = 'w') and (c3 = 'f') then res := cspRwf
    end else if c1 = 's' then begin
      if (c2 = 'i') and (c3 = 'n') then res := cspSin
      else if (c2 = 'q') and (c3 = 't') then res := cspSqt
    end else if c1 = 'w' then begin
      if (c2 = 'b') and (c3 = 'b') then res := cspWbb
      else if (c2 = 'b') and (c3 = 'c') then res := cspWbc
      else if (c2 = 'b') and (c3 = 'f') then res := cspWbf
      else if (c2 = 'b') and (c3 = 'i') then res := cspWbi
      else if (c2 = 'b') and (c3 = 'r') then res := cspWbr
      else if (c2 = 'b') and (c3 = 'x') then res := cspWbx
      else if (c2 = 'l') and (c3 = 'n') then res := cspWln
      else if (c2 = 'r') and (c3 = 'b') then res := cspWrb
      else if (c2 = 'r') and (c3 = 'c') then res := cspWrc
      else if (c2 = 'r') and (c3 = 'f') then res := cspWrf
      else if (c2 = 'r') and (c3 = 'i') then res := cspWri
      else if (c2 = 'r') and (c3 = 'r') then res := cspWrr
      else if (c2 = 'r') and (c3 = 's') then res := cspWrs
    end
  end;
  lookupCsp := res
end;

{ ========================================================================= }
{ Streaming P5-IR Parser                                                    }
{ ========================================================================= }

function isAlpha(ch: char): boolean;
begin
  isAlpha := ((ch >= 'a') and (ch <= 'z')) or ((ch >= 'A') and (ch <= 'Z'))
end;

function isDigit(ch: char): boolean;
begin
  isDigit := (ch >= '0') and (ch <= '9')
end;

procedure nextCh;
var ch: char;
    done: boolean;
begin
  if atEol or atEof then begin
    curCh := ' ';
    atEol := true
  end else begin
    done := false;
    while not done do begin
      if eof(prd) then begin
        atEof := true;
        atEol := true;
        curCh := ' ';
        done := true
      end else if eoln(prd) then begin
        atEol := true;
        curCh := ' ';
        done := true
      end else begin
        read(prd, ch);
        if ch <> chr(13) then begin
          curCh := ch;
          done := true
        end
      end
    end
  end
end;

procedure beginLine;
begin
  if eof(prd) then begin
    atEof := true;
    atEol := true;
    curCh := ' '
  end else begin
    atEof := false;
    atEol := false;
    fileLine := fileLine + 1;
    nextCh
  end
end;

procedure endLine;
begin
  if not atEof then begin
    if not eof(prd) then readln(prd)
  end;
  atEol := true;
  curCh := ' '
end;

procedure skipWs;
var done: boolean;
begin
  done := false;
  while not done do begin
    if atEol then done := true
    else if (curCh = ' ') or (curCh = chr(9)) then nextCh
    else done := true
  end
end;

function parseI64: integer;
var neg, gotDigit, done: boolean;
    acc, d: integer;
begin
  skipWs;
  neg := false;
  if not atEol then begin
    if curCh = '-' then begin
      neg := true;
      nextCh
    end else if curCh = '+' then
      nextCh
  end;
  acc := 0;
  gotDigit := false;
  done := false;
  while not done do begin
    if atEol then done := true
    else if isDigit(curCh) then begin
      gotDigit := true;
      d := ord(curCh) - ord('0');
      acc := acc * 10 - d;
      nextCh
    end else
      done := true
  end;
  if not gotDigit then dieCode(10);
  if neg then parseI64 := acc
  else parseI64 := -acc
end;

function parseLabelRef: integer;
begin
  skipWs;
  if atEol then dieCode(11);
  if curCh <> 'l' then dieCode(11);
  nextCh;
  parseLabelRef := parseI64
end;

procedure parseP5File;
var qCount: integer;
    c0, c1, c2, c3, c4: char;
    olen, clen: integer;
    cc1, cc2, cc3: char;
    op: P5Op;
    isMain, done, isLabelLine: boolean;
    idx, c, o: integer;
    lbl, cnt, voff, vcnt, val, slen, pos, off, v: integer;
    sval: P5Set;
    hasDotOrExp, prevDot: boolean;
    rlen: integer;
begin
  fileLine := 0;
  qCount := 0;
  atEof := false;
  atEol := true;

  while (not eof(prd)) and (qCount < 2) do begin
    beginLine;
    if atEol then begin
      endLine
    end else begin
      c0 := curCh;
      if (c0 = '!') or (c0 = 'o') or (c0 = ':') then begin
        endLine
      end else if c0 = 'g' then begin
        nextCh;
        modGbsiz := parseI64;
        endLine
      end else if c0 = 'f' then begin
        nextCh;
        modFaults := modFaults + parseI64;
        endLine
      end else if c0 = 'q' then begin
        qCount := qCount + 1;
        endLine
      end else if c0 = 'v' then begin
        nextCh;
        lbl := parseLabelRef;
        if (lbl < 0) or (lbl >= maxLabelId) then dieCode(12);
        cnt := parseI64;
        if (cnt < 0) or (cnt > maxVtabCnt) then dieCode(13);
        voff := nVvals;
        appendVval(cnt);
        vcnt := 1;
        done := false;
        while not done do begin
          skipWs;
          if atEol then done := true
          else begin
            val := parseI64;
            appendVval(val);
            vcnt := vcnt + 1
          end
        end;
        val := addVtab(lbl, voff, vcnt);
        endLine
      end else begin
        isLabelLine := false;
        if c0 = 'l' then begin
          nextCh;
          if not atEol then begin
            if (curCh = ' ') or isDigit(curCh) then isLabelLine := true
          end
        end;

        if isLabelLine then begin
          lbl := parseI64;
          lblEnsure(lbl);
          skipWs;
          if not atEol then begin
            if curCh = '=' then begin
              nextCh;
              val := parseI64;
              lblChunks[lbl div lblChunkSz]^[lbl mod lblChunkSz].constVal := val;
              lblChunks[lbl div lblChunkSz]^[lbl mod lblChunkSz].constSet := true
            end else if qCount = 0 then begin
              idx := pushInst(false);
              instChunks[idx div instChunkSz]^[idx mod instChunkSz].op := opLabel;
              instChunks[idx div instChunkSz]^[idx mod instChunkSz].lbl := lbl;
              lblChunks[lbl div lblChunkSz]^[lbl mod lblChunkSz].codeInst := idx
            end
          end else if qCount = 0 then begin
            idx := pushInst(false);
            instChunks[idx div instChunkSz]^[idx mod instChunkSz].op := opLabel;
            instChunks[idx div instChunkSz]^[idx mod instChunkSz].lbl := lbl;
            lblChunks[lbl div lblChunkSz]^[lbl mod lblChunkSz].codeInst := idx
          end;
          endLine
        end else begin
          { Instruction line }
          c1 := ' '; c2 := ' '; c3 := ' '; c4 := ' ';
          olen := 0;
          if c0 = 'l' then begin
            c1 := 'l';
            olen := 1
          end else begin
            skipWs
          end;

          done := false;
          while not done do begin
            if atEol then done := true
            else if isAlpha(curCh) then begin
              olen := olen + 1;
              if olen = 1 then c1 := curCh
              else if olen = 2 then c2 := curCh
              else if olen = 3 then c3 := curCh
              else if olen = 4 then c4 := curCh;
              nextCh
            end else
              done := true
          end;

          if olen > 0 then begin
            op := lookupOp(c1, c2, c3, c4, olen);
            if op = opInvalid then dieCode(14);
            isMain := qCount > 0;
            idx := pushInst(isMain);
            if not isMain then begin
              c := idx div instChunkSz;
              o := idx mod instChunkSz;
              instChunks[c]^[o].op := op
            end else begin
              c := idx div mainChunkSz;
              o := idx mod mainChunkSz;
              mainChunks[c]^[o].op := op
            end;

            case op of
              opLodi, opLoda, opLodr, opLods, opLodb, opLodc, opLodx,
              opStri, opStra, opStrr, opStrs, opStrb, opStrc, opStrx,
              opLda, opLip: begin
                val := parseI64;
                v := parseI64;
                if not isMain then begin
                  instChunks[c]^[o].p := val;
                  instChunks[c]^[o].q := v
                end else begin
                  mainChunks[c]^[o].p := val;
                  mainChunks[c]^[o].q := v
                end
              end;

              opLdoi, opLdoa, opLdor, opLdos, opLdob, opLdoc, opLdox,
              opSroi, opSroa, opSror, opSros, opSrob, opSroc, opSrox,
              opLao,
              opIndi, opInda, opIndr, opInds, opIndb, opIndc, opIndx,
              opInci, opInca, opIncb, opIncc, opIncx,
              opDeci, opDecb, opDecc, opDecx,
              opIxa, opMov, opDmp, opSwp,
              opEqum, opNeqm, opGeqm, opGrtm, opLeqm, opLesm,
              opCkvi, opCkvx, opCkvb, opCkvc,
              opVbs, opCip, opLdci, opLdcb: begin
                v := parseI64;
                if not isMain then instChunks[c]^[o].q := v
                else mainChunks[c]^[o].q := v
              end;

              opLdcr: begin
                skipWs;
                if atEol then dieCode(49);
                if curCh = '+' then nextCh;
                off := nBytes;
                rlen := 0;
                hasDotOrExp := false;
                prevDot := false;
                done := false;
                while not done do begin
                  if atEol then done := true
                  else if (curCh = ' ') or (curCh = chr(9)) then done := true
                  else begin
                    if (curCh = 'e') or (curCh = 'E') then begin
                      if prevDot then begin
                        appendByte('0');
                        rlen := rlen + 1
                      end;
                      hasDotOrExp := true;
                      prevDot := false
                    end else if curCh = '.' then begin
                      hasDotOrExp := true;
                      prevDot := true
                    end else
                      prevDot := false;
                    appendByte(curCh);
                    rlen := rlen + 1;
                    nextCh
                  end
                end;
                if rlen = 0 then dieCode(49);
                if prevDot then begin
                  appendByte('0');
                  rlen := rlen + 1
                end else if not hasDotOrExp then begin
                  appendByte('.');
                  appendByte('0');
                  rlen := rlen + 2
                end;
                if not isMain then begin
                  instChunks[c]^[o].p := off;
                  instChunks[c]^[o].q := rlen
                end else begin
                  mainChunks[c]^[o].p := off;
                  mainChunks[c]^[o].q := rlen
                end
              end;

              opLdcc: begin
                skipWs;
                if not atEol then begin
                  if curCh = '''' then begin
                    nextCh;
                    if not atEol then v := ord(curCh)
                    else v := 0
                  end else
                    v := parseI64
                end else
                  v := 0;
                if not isMain then instChunks[c]^[o].q := v
                else mainChunks[c]^[o].q := v
              end;

              opLdcs: begin
                skipWs;
                if atEol then dieCode(15);
                if curCh <> '(' then dieCode(15);
                nextCh;
                sval := [];
                done := false;
                while not done do begin
                  skipWs;
                  if atEol then done := true
                  else if curCh = ')' then done := true
                  else begin
                    v := parseI64;
                    if (v >= 0) and (v <= 255) then sval := sval + [v]
                  end
                end;
                val := addSetConst(sval);
                if not isMain then instChunks[c]^[o].strId := val
                else mainChunks[c]^[o].strId := val
              end;

              opLca: begin
                slen := parseI64;
                skipWs;
                if atEol then dieCode(16);
                if curCh <> '''' then dieCode(16);
                nextCh;
                off := nBytes;
                pos := 0;
                done := false;
                while not done do begin
                  if atEol then done := true
                  else if curCh = '''' then begin
                    nextCh;
                    if not atEol then begin
                      if curCh = '''' then begin
                        if pos < slen then begin
                          appendByte('''');
                          pos := pos + 1
                        end;
                        nextCh
                      end else
                        done := true
                    end else
                      done := true
                  end else begin
                    if pos < slen then begin
                      appendByte(curCh);
                      pos := pos + 1
                    end;
                    nextCh
                  end
                end;
                while pos < slen do begin
                  appendByte(' ');
                  pos := pos + 1
                end;
                val := addStrDesc(off, slen);
                if not isMain then begin
                  instChunks[c]^[o].q := slen;
                  instChunks[c]^[o].strId := val
                end else begin
                  mainChunks[c]^[o].q := slen;
                  mainChunks[c]^[o].strId := val
                end
              end;

              opPck, opUpk,
              opChki, opChka, opCkla, opChks, opChkb, opChkc, opChkx: begin
                v := parseI64;
                val := parseI64;
                if not isMain then begin
                  instChunks[c]^[o].q := v;
                  instChunks[c]^[o].q1 := val
                end else begin
                  mainChunks[c]^[o].q := v;
                  mainChunks[c]^[o].q1 := val
                end
              end;

              opCta,
              opIvti, opIvtx, opIvtb, opIvtc,
              opCvbi, opCvbx, opCvbb, opCvbc: begin
                v := parseI64;
                val := parseI64;
                lbl := parseLabelRef;
                if not isMain then begin
                  instChunks[c]^[o].q := v;
                  instChunks[c]^[o].q1 := val;
                  instChunks[c]^[o].lbl := lbl
                end else begin
                  mainChunks[c]^[o].q := v;
                  mainChunks[c]^[o].q1 := val;
                  mainChunks[c]^[o].lbl := lbl
                end
              end;

              opMst, opCup, opIpj, opLpa: begin
                v := parseI64;
                lbl := parseLabelRef;
                if not isMain then begin
                  instChunks[c]^[o].p := v;
                  instChunks[c]^[o].lbl := lbl
                end else begin
                  mainChunks[c]^[o].p := v;
                  mainChunks[c]^[o].lbl := lbl
                end
              end;

              opEnts, opEnte, opUjp, opFjp, opTjp, opXjp: begin
                lbl := parseLabelRef;
                if not isMain then instChunks[c]^[o].lbl := lbl
                else mainChunks[c]^[o].lbl := lbl
              end;

              opCsp: begin
                skipWs;
                cc1 := ' '; cc2 := ' '; cc3 := ' ';
                clen := 0;
                done := false;
                while not done do begin
                  if atEol then done := true
                  else if isAlpha(curCh) then begin
                    clen := clen + 1;
                    if clen = 1 then cc1 := curCh
                    else if clen = 2 then cc2 := curCh
                    else if clen = 3 then cc3 := curCh;
                    nextCh
                  end else
                    done := true
                end;
                if not isMain then
                  instChunks[c]^[o].csp := lookupCsp(cc1, cc2, cc3, clen)
                else
                  mainChunks[c]^[o].csp := lookupCsp(cc1, cc2, cc3, clen)
              end;

              opLabel, opInvalid,
              opRetp, opReti, opRetr, opRetb, opRetc, opReta, opRetx,
              opStoi, opStoa, opStor, opStos, opStob, opStoc, opStox,
              opLdcn,
              opAdi, opAdr, opSbi, opSbr, opMpi, opMpr,
              opDvi, opDvr, opMod, opNgi, opNgr, opAbi, opAbr,
              opSqi, opSqr, opFlt, opFlo, opTrc, opRnd,
              opOdd, opAnd, opIor, opNot,
              opOrd, opOrdi, opOrdb, opOrdc, opOrdx, opChr,
              opSgs, opRgs, opUni, opInt, opDif, opInn,
              opEqua, opEqui, opEqur, opEqub, opEquc, opEqus,
              opNeqa, opNeqi, opNeqr, opNeqb, opNeqc, opNeqs,
              opGeqi, opGeqr, opGeqb, opGeqc, opGeqs,
              opGrti, opGrtr, opGrtb, opGrtc, opGrts,
              opLeqi, opLeqr, opLeqb, opLeqc, opLeqs,
              opLesi, opLesr, opLesb, opLesc, opLess,
              opUjc, opStp,
              opDupi, opDupa, opDupr, opDups, opDupb, opDupc,
              opCks, opCke, opCtp, opInv, opVbe, opWbs, opWbe:
                { no operands }
            end
          end;
          endLine
        end
      end
    end
  end
end;

{ ========================================================================= }
{ Pass 1: Procedure & Control-Flow Analysis                                 }
{ ========================================================================= }

procedure analyzeModule;
var i, pi, pc, po, ic, io, flbl, fn, callee, tidx, k, owner, nt: integer;
    inOp: P5Op;
    done: boolean;
begin
  if modFaults > 0 then dieCode(48);

  { 1. Discover procedures by finding `ents` instructions }
  for i := 0 to nInsts - 1 do begin
    ic := i div instChunkSz;
    io := i mod instChunkSz;
    if instChunks[ic]^[io].op = opEnts then begin
      if i = 0 then dieCode(17);
      if instChunks[(i - 1) div instChunkSz]^[(i - 1) mod instChunkSz].op <> opLabel then
        dieCode(17);
      pi := addProc;
      pc := pi div procChunkSz;
      po := pi mod procChunkSz;
      procChunks[pc]^[po].entryLabel :=
        instChunks[(i - 1) div instChunkSz]^[(i - 1) mod instChunkSz].lbl;
      flbl := instChunks[ic]^[io].lbl;
      lblEnsure(flbl);
      if not lblHasConst(flbl) then dieCode(18);
      fn := -lblGetConst(flbl);
      if fn < 56 then fn := 56;
      fn := ((fn + 7) div 8) * 8;
      procChunks[pc]^[po].frameNeg := fn;
      procChunks[pc]^[po].startIdx := i - 1;
      if nProcs >= 2 then begin
        procChunks[(nProcs - 2) div procChunkSz]^[(nProcs - 2) mod procChunkSz].endIdx := i - 1
      end
    end
  end;
  if nProcs > 0 then begin
    procChunks[(nProcs - 1) div procChunkSz]^[(nProcs - 1) mod procChunkSz].endIdx := nInsts
  end;

  { 2. Record label -> owning proc, return kinds, call/set usage, escape info, xjp tables }
  for pi := 0 to nProcs - 1 do begin
    pc := pi div procChunkSz;
    po := pi mod procChunkSz;
    procChunks[pc]^[po].retK := retVoid;
    procChunks[pc]^[po].minLda0Off := maxint;
    for i := procChunks[pc]^[po].startIdx to procChunks[pc]^[po].endIdx - 1 do begin
      ic := i div instChunkSz;
      io := i mod instChunkSz;
      inOp := instChunks[ic]^[io].op;
      case inOp of
        opLabel: begin
          flbl := instChunks[ic]^[io].lbl;
          lblEnsure(flbl);
          lblChunks[flbl div lblChunkSz]^[flbl mod lblChunkSz].labelProc := pi
        end;
        opRetp:
          procChunks[pc]^[po].retK := retVoid;
        opReti, opRetx:
          procChunks[pc]^[po].retK := retI64;
        opRetb, opRetc: begin
          procChunks[pc]^[po].retK := retI64;
          procChunks[pc]^[po].retIsBc := true
        end;
        opRetr:
          procChunks[pc]^[po].retK := retF64;
        opReta:
          procChunks[pc]^[po].retK := retPtr;
        opMst: begin
          if instChunks[ic]^[io].p = 0 then
            procChunks[pc]^[po].hasChildSl := true
        end;
        opLpa: begin
          procChunks[pc]^[po].usesProcs := true;
          if instChunks[ic]^[io].p = 0 then
            procChunks[pc]^[po].hasChildSl := true;
          callee := findProcByEntry(instChunks[ic]^[io].lbl);
          if callee >= 0 then
            procChunks[callee div procChunkSz]^[callee mod procChunkSz].addrTaken := true
        end;
        opLip: begin
          procChunks[pc]^[po].usesProcs := true;
          if instChunks[ic]^[io].p = 0 then
            markParamSlot(pi, instChunks[ic]^[io].q, false)
        end;
        opLda: begin
          if instChunks[ic]^[io].p = 0 then begin
            if instChunks[ic]^[io].q < procChunks[pc]^[po].minLda0Off then
              procChunks[pc]^[po].minLda0Off := instChunks[ic]^[io].q
          end
        end;
        opCup: begin
          procChunks[pc]^[po].usesCalls := true;
          procChunks[pc]^[po].usesCup := true;
          if instChunks[ic]^[io].p > procChunks[pc]^[po].maxCallArgs then
            procChunks[pc]^[po].maxCallArgs := instChunks[ic]^[io].p;
          callee := findProcByEntry(instChunks[ic]^[io].lbl);
          if callee >= 0 then begin
            if instChunks[ic]^[io].p > procChunks[callee div procChunkSz]^[callee mod procChunkSz].maxInArgs then
              procChunks[callee div procChunkSz]^[callee mod procChunkSz].maxInArgs := instChunks[ic]^[io].p
          end
        end;
        opCip: begin
          procChunks[pc]^[po].usesCalls := true;
          procChunks[pc]^[po].usesCip := true;
          if instChunks[ic]^[io].q > procChunks[pc]^[po].maxCallArgs then
            procChunks[pc]^[po].maxCallArgs := instChunks[ic]^[io].q
        end;
        opLodb, opLodc, opLodx, opStrb, opStrc, opStrx: begin
          if instChunks[ic]^[io].p = 0 then
            markParamSlot(pi, instChunks[ic]^[io].q, true)
        end;
        opLodi, opLoda, opLodr, opStri, opStra, opStrr: begin
          if instChunks[ic]^[io].p = 0 then
            markParamSlot(pi, instChunks[ic]^[io].q, false)
        end;
        opLods, opStrs: begin
          procChunks[pc]^[po].usesSets := true;
          if instChunks[ic]^[io].p = 0 then
            markParamSlot(pi, instChunks[ic]^[io].q, false)
        end;
        opLdcs, opLdos, opInds, opSros, opStos,
        opSgs, opRgs, opUni, opInt, opDif, opInn,
        opEqus, opNeqs, opGeqs, opLeqs, opChks, opDups:
          procChunks[pc]^[po].usesSets := true;
        opCsp: begin
          if (instChunks[ic]^[io].csp = cspNwl) or (instChunks[ic]^[io].csp = cspDsl) then begin
            procChunks[pc]^[po].usesTags := true;
            if i >= procChunks[pc]^[po].startIdx + 2 then begin
              if (instChunks[(i - 2) div instChunkSz]^[(i - 2) mod instChunkSz].op = opLdci) and
                 (instChunks[(i - 1) div instChunkSz]^[(i - 1) mod instChunkSz].op = opLdci) then begin
                nt := instChunks[(i - 2) div instChunkSz]^[(i - 2) mod instChunkSz].q;
                if (nt < 0) or (nt > maxVtabCnt) then dieCode(19);
                if nt > procChunks[pc]^[po].maxNwlTags then
                  procChunks[pc]^[po].maxNwlTags := nt
              end
            end
          end
        end;
        opXjp: begin
          flbl := instChunks[ic]^[io].lbl;
          lblEnsure(flbl);
          tidx := lblGetCodeInst(flbl);
          if tidx >= 0 then begin
            k := tidx + 1;
            done := false;
            while (k < procChunks[pc]^[po].endIdx) and (not done) do begin
              if (instChunks[k div instChunkSz]^[k mod instChunkSz].op = opUjp) or
                 (instChunks[k div instChunkSz]^[k mod instChunkSz].op = opUjc) then begin
                instChunks[k div instChunkSz]^[k mod instChunkSz].inXjpTable := true;
                k := k + 1
              end else
                done := true
            end
          end
        end;
        opInvalid, opEnts, opEnte,
        opLdoi, opLdoa, opLdor, opLdob, opLdoc, opLdox,
        opSroi, opSroa, opSror, opSrob, opSroc, opSrox,
        opLao, opLca,
        opIndi, opInda, opIndr, opIndb, opIndc, opIndx,
        opStoi, opStoa, opStor, opStob, opStoc, opStox,
        opLdci, opLdcr, opLdcn, opLdcb, opLdcc,
        opAdi, opAdr, opSbi, opSbr, opMpi, opMpr, opDvi, opDvr, opMod,
        opNgi, opNgr, opAbi, opAbr, opSqi, opSqr,
        opFlt, opFlo, opTrc, opRnd,
        opOdd, opAnd, opIor, opNot,
        opInci, opInca, opIncb, opIncc, opIncx,
        opDeci, opDecb, opDecc, opDecx,
        opOrd, opOrdi, opOrdb, opOrdc, opOrdx, opChr,
        opIxa, opMov, opPck, opUpk,
        opEqua, opEqui, opEqur, opEqub, opEquc, opEqum,
        opNeqa, opNeqi, opNeqr, opNeqb, opNeqc, opNeqm,
        opGeqi, opGeqr, opGeqb, opGeqc, opGeqm,
        opGrti, opGrtr, opGrtb, opGrtc, opGrts, opGrtm,
        opLeqi, opLeqr, opLeqb, opLeqc, opLeqm,
        opLesi, opLesr, opLesb, opLesc, opLess, opLesm,
        opUjp, opFjp, opTjp, opUjc, opIpj, opStp,
        opDmp, opSwp,
        opDupi, opDupa, opDupr, opDupb, opDupc,
        opChki, opChka, opCkla, opChkb, opChkc, opChkx,
        opCks, opCkvi, opCkvx, opCkvb, opCkvc, opCke,
        opCta, opCtp,
        opIvti, opIvtx, opIvtb, opIvtc,
        opCvbi, opCvbx, opCvbb, opCvbc,
        opInv, opVbs, opVbe, opWbs, opWbe:
          { nothing }
      end
    end
  end;

  { 3. Find all ipj targets and mark their owning procedures }
  for i := 0 to nInsts - 1 do begin
    ic := i div instChunkSz;
    io := i mod instChunkSz;
    if instChunks[ic]^[io].op = opIpj then begin
      modHasAnyIpj := true;
      flbl := instChunks[ic]^[io].lbl;
      lblEnsure(flbl);
      owner := lblGetProc(flbl);
      if (owner >= 0) and (owner < nProcs) then
        addProcIpjLabel(owner, flbl)
    end
  end;

  { 4. Find main entry label from startup preamble }
  modMainEntryLabel := -1;
  i := 0;
  while (i < nMainInsts) and (modMainEntryLabel < 0) do begin
    if mainChunks[i div mainChunkSz]^[i mod mainChunkSz].op = opCup then
      modMainEntryLabel := mainChunks[i div mainChunkSz]^[i mod mainChunkSz].lbl
    else
      i := i + 1
  end;
  if (modMainEntryLabel < 0) and (nProcs > 0) then begin
    modMainEntryLabel :=
      procChunks[(nProcs - 1) div procChunkSz]^[(nProcs - 1) mod procChunkSz].entryLabel
  end
end;

function slotByteSize(k: ValKind): integer;
begin
  case k of
    vkI64, vkF64, vkPtr, vkRetbuf: slotByteSize := 8;
    vkSet:  slotByteSize := 32;
    vkProc: slotByteSize := 16
  end
end;

procedure simStep(instIdx: integer; var stk: VkStack; var sp: integer;
                  var mstRes: MstResArr; var mstSp: integer);
var ic, io, top, rsz, rem, callee: integer;
    inOp: P5Op;
    tmp, k: ValKind;
    rk: RetKind;
    cs: CspKind;
begin
  ic := instIdx div instChunkSz;
  io := instIdx mod instChunkSz;
  inOp := instChunks[ic]^[io].op;
  top := sp;

  case inOp of
    opLabel, opEnts, opEnte,
    opOrd, opOrdi, opOrdb, opOrdc, opOrdx, opChr,
    opVbe, opWbs, opWbe,
    opChki, opChka, opCkla, opChks, opChkb, opChkc, opChkx,
    opCta, opCtp,
    opIvti, opIvtx, opIvtb, opIvtc,
    opCvbi, opCvbx, opCvbb, opCvbc,
    opNgi, opNgr, opAbi, opAbr, opSqi, opSqr,
    opOdd, opNot,
    opInci, opInca, opIncb, opIncc, opIncx,
    opDeci, opDecb, opDecc, opDecx,
    opUjp, opUjc, opIpj, opStp,
    opRetp, opReti, opRetr, opRetb, opRetc, opReta, opRetx,
    opCkvi, opCkvx, opCkvb, opCkvc,
    opInvalid:
      { no stack shape change };

    opLodi, opLodb, opLodc, opLodx,
    opLdoi, opLdob, opLdoc, opLdox,
    opLdci, opLdcb, opLdcc, opCks: begin
      if top >= maxVstk then dieCode(26);
      stk[top] := vkI64;
      top := top + 1
    end;

    opLoda, opLdoa, opLda, opLao, opLca, opLdcn: begin
      if top >= maxVstk then dieCode(26);
      stk[top] := vkPtr;
      top := top + 1
    end;

    opLodr, opLdor, opLdcr: begin
      if top >= maxVstk then dieCode(26);
      stk[top] := vkF64;
      top := top + 1
    end;

    opLods, opLdos, opLdcs: begin
      if top >= maxVstk then dieCode(26);
      stk[top] := vkSet;
      top := top + 1
    end;

    opLpa, opLip: begin
      if top >= maxVstk then dieCode(26);
      stk[top] := vkProc;
      top := top + 1
    end;

    opIndi, opIndb, opIndc, opIndx: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkI64;
      top := top + 1
    end;

    opInda: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkPtr;
      top := top + 1
    end;

    opIndr: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkF64;
      top := top + 1
    end;

    opInds: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkSet;
      top := top + 1
    end;

    opStri, opStra, opStrr, opStrs, opStrb, opStrc, opStrx,
    opSroi, opSroa, opSror, opSros, opSrob, opSroc, opSrox,
    opVbs, opInv, opDmp, opFjp, opTjp, opXjp: begin
      if top > 0 then top := top - 1
    end;

    opStoi, opStoa, opStor, opStos, opStob, opStoc, opStox,
    opMov, opCke: begin
      top := top - 2;
      if top < 0 then top := 0
    end;

    opPck, opUpk: begin
      top := top - 3;
      if top < 0 then top := 0
    end;

    opAdi, opSbi, opMpi, opDvi, opMod,
    opAnd, opIor, opInn,
    opEqua, opEqui, opEqur, opEqub, opEquc, opEqus, opEqum,
    opNeqa, opNeqi, opNeqr, opNeqb, opNeqc, opNeqs, opNeqm,
    opGeqi, opGeqr, opGeqb, opGeqc, opGeqs, opGeqm,
    opGrti, opGrtr, opGrtb, opGrtc, opGrts, opGrtm,
    opLeqi, opLeqr, opLeqb, opLeqc, opLeqs, opLeqm,
    opLesi, opLesr, opLesb, opLesc, opLess, opLesm: begin
      top := top - 2;
      if top < 0 then top := 0;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkI64;
      top := top + 1
    end;

    opAdr, opSbr, opMpr, opDvr: begin
      top := top - 2;
      if top < 0 then top := 0;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkF64;
      top := top + 1
    end;

    opIxa: begin
      top := top - 2;
      if top < 0 then top := 0;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkPtr;
      top := top + 1
    end;

    opFlt: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkF64;
      top := top + 1
    end;

    opFlo: begin
      top := top - 2;
      if top < 0 then top := 0;
      if top + 2 > maxVstk then dieCode(26);
      stk[top] := vkF64;
      stk[top + 1] := vkF64;
      top := top + 2
    end;

    opTrc, opRnd: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkI64;
      top := top + 1
    end;

    opSgs: begin
      if top > 0 then top := top - 1;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkSet;
      top := top + 1
    end;

    opRgs, opUni, opInt, opDif: begin
      top := top - 2;
      if top < 0 then top := 0;
      if top >= maxVstk then dieCode(26);
      stk[top] := vkSet;
      top := top + 1
    end;

    opSwp: begin
      if (top >= 2) and (top <= maxVstk) then begin
        tmp := stk[top - 1];
        stk[top - 1] := stk[top - 2];
        stk[top - 2] := tmp
      end
    end;

    opDupi, opDupa, opDupr, opDups, opDupb, opDupc: begin
      if top >= 1 then begin
        if top >= maxVstk then dieCode(26);
        stk[top] := stk[top - 1];
        top := top + 1
      end
    end;

    opMst: begin
      if lblHasConst(instChunks[ic]^[io].lbl) then
        rsz := lblGetConst(instChunks[ic]^[io].lbl)
      else
        rsz := 0;
      if mstSp < maxMst then begin
        mstRes[mstSp] := rsz;
        mstSp := mstSp + 1
      end
    end;

    opCup: begin
      if mstSp > 0 then begin
        mstSp := mstSp - 1;
        rsz := mstRes[mstSp]
      end else
        rsz := 0;
      rem := instChunks[ic]^[io].p;
      while (rem > 0) and (top > 0) do begin
        k := stk[top - 1];
        rem := rem - slotByteSize(k);
        top := top - 1
      end;
      if rsz > 0 then begin
        callee := findProcByEntry(instChunks[ic]^[io].lbl);
        if callee >= 0 then
          rk := procChunks[callee div procChunkSz]^[callee mod procChunkSz].retK
        else
          rk := retI64;
        if top >= maxVstk then dieCode(26);
        if rk = retF64 then stk[top] := vkF64
        else if rk = retPtr then stk[top] := vkPtr
        else stk[top] := vkI64;
        top := top + 1
      end
    end;

    opCip: begin
      if mstSp > 0 then begin
        mstSp := mstSp - 1;
        rsz := mstRes[mstSp]
      end else
        rsz := 0;
      if top > 0 then top := top - 1;
      rem := instChunks[ic]^[io].q;
      while (rem > 0) and (top > 0) do begin
        k := stk[top - 1];
        rem := rem - slotByteSize(k);
        top := top - 1
      end;
      if rsz > 0 then begin
        if top >= maxVstk then dieCode(26);
        stk[top] := vkRetbuf;
        top := top + 1
      end
    end;

    opCsp: begin
      cs := instChunks[ic]^[io].csp;
      case cs of
        cspWri, cspWrc, cspWrb, cspWrr,
        cspWbf, cspRbf, cspGbf, cspPbf, cspNew, cspDsp: begin
          top := top - 2;
          if top < 0 then top := 0
        end;
        cspWrs, cspWrf, cspRib, cspRcb: begin
          top := top - 3;
          if top < 0 then top := 0
        end;
        cspRbr: begin
          top := top - 4;
          if top < 0 then top := 0
        end;
        cspRdi, cspRdr, cspRdc, cspFvb,
        cspWbi, cspWbx, cspWbr, cspWbc, cspWbb,
        cspGet, cspPut, cspRsf, cspRwf, cspPag, cspRsb, cspRwb: begin
          if top > 0 then top := top - 1
        end;
        cspEof, cspEln, cspEfb: begin
          if top > 0 then top := top - 1;
          if top >= maxVstk then dieCode(26);
          stk[top] := vkI64;
          top := top + 1
        end;
        cspSin, cspCos, cspExp, cspLog, cspSqt, cspAtn: begin
          if top > 0 then top := top - 1;
          if top >= maxVstk then dieCode(26);
          stk[top] := vkF64;
          top := top + 1
        end;
        cspNwl, cspDsl:
          top := 0;
        cspWln, cspRln, cspFbv, cspUnknown:
          { leaves file ptr unchanged }
      end
    end
  end;

  sp := top
end;

function opProducesDefiniteBc(instIdx: integer): boolean;
var ic, io, callee: integer;
    inOp: P5Op;
    cs: CspKind;
begin
  ic := instIdx div instChunkSz;
  io := instIdx mod instChunkSz;
  inOp := instChunks[ic]^[io].op;
  case inOp of
    opLodb, opLodc, opLdob, opLdoc,
    opIndb, opIndc, opLdcb, opLdcc,
    opIncb, opIncc, opDecb, opDecc,
    opChr, opOdd, opAnd, opIor, opNot, opInn,
    opEqua, opEqui, opEqur, opEqub, opEquc, opEqus, opEqum,
    opNeqa, opNeqi, opNeqr, opNeqb, opNeqc, opNeqs, opNeqm,
    opGeqi, opGeqr, opGeqb, opGeqc, opGeqs, opGeqm,
    opGrti, opGrtr, opGrtb, opGrtc, opGrts, opGrtm,
    opLeqi, opLeqr, opLeqb, opLeqc, opLeqs, opLeqm,
    opLesi, opLesr, opLesb, opLesc, opLess, opLesm,
    opChkb, opChkc, opChkx:
      opProducesDefiniteBc := true;
    opCsp: begin
      cs := instChunks[ic]^[io].csp;
      opProducesDefiniteBc := (cs = cspEof) or (cs = cspEln) or (cs = cspEfb)
    end;
    opCup: begin
      callee := findProcByEntry(instChunks[ic]^[io].lbl);
      if callee >= 0 then
        opProducesDefiniteBc := procChunks[callee div procChunkSz]^[callee mod procChunkSz].retIsBc
      else
        opProducesDefiniteBc := false
    end;
    opInvalid, opLabel, opEnts, opEnte,
    opRetp, opReti, opRetr, opRetb, opRetc, opReta, opRetx,
    opLodi, opLoda, opLodr, opLods, opLodx,
    opLdoi, opLdoa, opLdor, opLdos, opLdox,
    opStri, opStra, opStrr, opStrs, opStrb, opStrc, opStrx,
    opSroi, opSroa, opSror, opSros, opSrob, opSroc, opSrox,
    opLda, opLao, opLca,
    opIndi, opInda, opIndr, opInds, opIndx,
    opStoi, opStoa, opStor, opStos, opStob, opStoc, opStox,
    opLdci, opLdcr, opLdcn, opLdcs,
    opAdi, opAdr, opSbi, opSbr, opMpi, opMpr, opDvi, opDvr, opMod,
    opNgi, opNgr, opAbi, opAbr, opSqi, opSqr,
    opFlt, opFlo, opTrc, opRnd,
    opInci, opInca, opIncx, opDeci, opDecx,
    opOrd, opOrdi, opOrdb, opOrdc, opOrdx,
    opIxa, opMov, opPck, opUpk,
    opSgs, opRgs, opUni, opInt, opDif,
    opUjp, opFjp, opTjp, opXjp, opUjc, opIpj, opStp,
    opMst, opCip, opLpa, opLip,
    opDmp, opSwp,
    opDupi, opDupa, opDupr, opDups, opDupb, opDupc,
    opChki, opChka, opCkla, opChks,
    opCks, opCkvi, opCkvx, opCkvb, opCkvc, opCke,
    opCta, opCtp,
    opIvti, opIvtx, opIvtb, opIvtc,
    opCvbi, opCvbx, opCvbb, opCvbc,
    opInv, opVbs, opVbe, opWbs, opWbe:
      opProducesDefiniteBc := false
  end
end;

procedure analyzeCupByteParams;
var pi, pc, po, i, ic, io, k, ssp, smstSp, prevSp, callee, off, sz: integer;
    sstk: VkStack;
    defBc: BoolStack;
    smst: MstResArr;
    inOp: P5Op;
    tmp, bc, isPassthrough: boolean;
begin
  for pi := 0 to nProcs - 1 do begin
    pc := pi div procChunkSz;
    po := pi mod procChunkSz;
    ssp := 0;
    smstSp := 0;
    for k := 0 to maxVstkIdx do defBc[k] := false;

    for i := procChunks[pc]^[po].startIdx + 1 to procChunks[pc]^[po].endIdx - 1 do begin
      ic := i div instChunkSz;
      io := i mod instChunkSz;
      if not instChunks[ic]^[io].inXjpTable then begin
        inOp := instChunks[ic]^[io].op;
        if inOp = opLabel then begin
          ssp := 0;
          smstSp := 0
        end else begin
          if (inOp = opCup) and (instChunks[ic]^[io].p > 0) then begin
            callee := findProcByEntry(instChunks[ic]^[io].lbl);
            if callee >= 0 then begin
              off := 0;
              k := ssp - 1;
              while (off < instChunks[ic]^[io].p) and (k >= 0) do begin
                sz := slotByteSize(sstk[k]);
                if (sz = 8) and defBc[k] then
                  markParamSlot(callee, -56 - instChunks[ic]^[io].p + off, true);
                off := off + sz;
                k := k - 1
              end
            end
          end;
          prevSp := ssp;
          if (inOp = opSwp) and (ssp >= 2) then begin
            tmp := defBc[ssp - 1];
            defBc[ssp - 1] := defBc[ssp - 2];
            defBc[ssp - 2] := tmp
          end;
          simStep(i, sstk, ssp, smst, smstSp);
          if (inOp = opDupi) or (inOp = opDupa) or (inOp = opDupr) or
             (inOp = opDups) or (inOp = opDupb) or (inOp = opDupc) then begin
            if ssp >= 2 then defBc[ssp - 1] := defBc[ssp - 2]
          end else if (inOp = opChkb) or (inOp = opChkc) or (inOp = opChkx) then begin
            if ssp > 0 then defBc[ssp - 1] := true
          end else begin
            isPassthrough :=
              (inOp = opSwp) or (inOp = opChki) or (inOp = opChka) or
              (inOp = opCkla) or (inOp = opChks) or (inOp = opCta) or (inOp = opCtp) or
              (inOp = opIvti) or (inOp = opIvtx) or (inOp = opIvtb) or (inOp = opIvtc) or
              (inOp = opCvbi) or (inOp = opCvbx) or (inOp = opCvbb) or (inOp = opCvbc) or
              (inOp = opOrd) or (inOp = opOrdi) or (inOp = opOrdb) or
              (inOp = opOrdc) or (inOp = opOrdx) or
              (inOp = opWbs) or (inOp = opWbe) or (inOp = opVbe);
            if (ssp > prevSp) or ((ssp > 0) and (not isPassthrough)) then begin
              bc := opProducesDefiniteBc(i);
              if ssp > 0 then defBc[ssp - 1] := bc
            end
          end
        end
      end
    end
  end
end;

{ ========================================================================= }
{ Pass 2: PIR v1.0.0 HIR Code Generator Helpers                             }
{ ========================================================================= }

function opTypeChar(op: P5Op): char;
begin
  if (op = opLodi) or (op = opLdoi) or (op = opStri) or (op = opSroi) or (op = opIndi) then
    opTypeChar := 'i'
  else if (op = opLoda) or (op = opLdoa) or (op = opStra) or (op = opSroa) or (op = opInda) then
    opTypeChar := 'a'
  else if (op = opLodr) or (op = opLdor) or (op = opStrr) or (op = opSror) or (op = opIndr) then
    opTypeChar := 'r'
  else if (op = opLods) or (op = opLdos) or (op = opStrs) or (op = opSros) or (op = opInds) then
    opTypeChar := 's'
  else if (op = opLodb) or (op = opLdob) or (op = opStrb) or (op = opSrob) or (op = opIndb) then
    opTypeChar := 'b'
  else if (op = opLodc) or (op = opLdoc) or (op = opStrc) or (op = opSroc) or (op = opIndc) then
    opTypeChar := 'c'
  else if (op = opLodx) or (op = opLdox) or (op = opStrx) or (op = opSrox) or (op = opIndx) then
    opTypeChar := 'x'
  else begin
    dieCode(20);
    opTypeChar := 'i'
  end
end;

function canonicalScalarKind(k: char; var outSz: integer): char;
begin
  if k = 'i' then begin outSz := 8; canonicalScalarKind := 'i' end
  else if k = 'r' then begin outSz := 8; canonicalScalarKind := 'r' end
  else if k = 'a' then begin outSz := 8; canonicalScalarKind := 'a' end
  else if (k = 'b') or (k = 'c') or (k = 'x') then begin outSz := 1; canonicalScalarKind := 'b' end
  else begin outSz := 32; canonicalScalarKind := 's' end
end;

function findPromo(off: integer; kind: char): integer;
var sz, i, c, o, res: integer;
    ck: char;
begin
  ck := canonicalScalarKind(kind, sz);
  res := -1;
  i := 0;
  while (i < nPromos) and (res < 0) do begin
    c := i div promoChunkSz;
    o := i mod promoChunkSz;
    if promoChunks[c]^[o].eligible and
       (promoChunks[c]^[o].off = off) and
       (promoChunks[c]^[o].kind = ck) then
      res := i
    else
      i := i + 1
  end;
  findPromo := res
end;

procedure collectPromoLocals(pi: integer);
var pc, po, i, ic, io, k, c, o, found, sz, j, jc, jo: integer;
    a0, a1, b0, b1: integer;
    rawK, ck: char;
    inOp: P5Op;
    overlap: boolean;
begin
  nPromos := 0;
  pc := pi div procChunkSz;
  po := pi mod procChunkSz;
  if procChunks[pc]^[po].hasChildSl or procChunks[pc]^[po].hasIpjTarget then
    { cannot promote }
  else begin
    for i := procChunks[pc]^[po].startIdx + 1 to procChunks[pc]^[po].endIdx - 1 do begin
      ic := i div instChunkSz;
      io := i mod instChunkSz;
      if not instChunks[ic]^[io].inXjpTable then begin
        inOp := instChunks[ic]^[io].op;
        rawK := ' ';
        if (inOp = opLodi) or (inOp = opStri) then rawK := 'i'
        else if (inOp = opLodr) or (inOp = opStrr) then rawK := 'r'
        else if (inOp = opLoda) or (inOp = opStra) then rawK := 'a'
        else if (inOp = opLodb) or (inOp = opStrb) or
                (inOp = opLodc) or (inOp = opStrc) or
                (inOp = opLodx) or (inOp = opStrx) then rawK := 'b'
        else if (inOp = opLods) or (inOp = opStrs) then rawK := 's'
        else if inOp = opLip then rawK := 'p';

        if (rawK <> ' ') and (instChunks[ic]^[io].p = 0) and (instChunks[ic]^[io].q < 0) then begin
          if rawK = 'p' then begin
            sz := 16;
            ck := 'p'
          end else
            ck := canonicalScalarKind(rawK, sz);
          found := -1;
          k := 0;
          while (k < nPromos) and (found < 0) do begin
            if promoChunks[k div promoChunkSz]^[k mod promoChunkSz].off = instChunks[ic]^[io].q then
              found := k
            else
              k := k + 1
          end;
          if found >= 0 then begin
            c := found div promoChunkSz;
            o := found mod promoChunkSz;
            if (promoChunks[c]^[o].kind <> ck) or (promoChunks[c]^[o].size <> sz) then begin
              promoChunks[c]^[o].eligible := false;
              if sz > promoChunks[c]^[o].size then promoChunks[c]^[o].size := sz
            end
          end else begin
            c := nPromos div promoChunkSz;
            o := nPromos mod promoChunkSz;
            if c >= maxPromoChunks then dieCode(42);
            if promoChunks[c] = nil then begin
              new(promoChunks[c]);
              nPromoChunksAlloc := nPromoChunksAlloc + 1
            end;
            promoChunks[c]^[o].off := instChunks[ic]^[io].q;
            promoChunks[c]^[o].size := sz;
            promoChunks[c]^[o].kind := ck;
            promoChunks[c]^[o].eligible :=
              ((ck = 'i') or (ck = 'r') or (ck = 'a') or (ck = 'b')) and
              (instChunks[ic]^[io].q + sz <= procChunks[pc]^[po].minLda0Off);
            promoChunks[c]^[o].allocaReg := -1;
            nPromos := nPromos + 1
          end
        end
      end
    end;

    { Disqualify any pair of local slots whose byte ranges overlap }
    for i := 0 to nPromos - 1 do begin
      c := i div promoChunkSz;
      o := i mod promoChunkSz;
      if promoChunks[c]^[o].eligible then begin
        a0 := promoChunks[c]^[o].off;
        a1 := a0 + promoChunks[c]^[o].size;
        overlap := false;
        j := 0;
        while (j < nPromos) and (not overlap) do begin
          if j <> i then begin
            jc := j div promoChunkSz;
            jo := j mod promoChunkSz;
            b0 := promoChunks[jc]^[jo].off;
            b1 := b0 + promoChunks[jc]^[jo].size;
            if (a0 < b1) and (b0 < a1) then begin
              promoChunks[c]^[o].eligible := false;
              overlap := true
            end
          end;
          j := j + 1
        end
      end
    end
  end
end;

function freshReg: integer;
begin
  freshReg := emNextReg;
  emNextReg := emNextReg + 1
end;

function freshBlk: integer;
begin
  freshBlk := emNextBlk;
  emNextBlk := emNextBlk + 1
end;

procedure emitSpillStack;
var k: integer;
    s: VSlot;
begin
  if emSp > emNSpills then dieCode(21);
  for k := 0 to emSp - 1 do begin
    s := emStk[k];
    case s.kind of
      vkI64:
        writeln(prr, '    store.i64 %v', s.reg:1, ', %v', emSpillI64[k]:1, ', align 8');
      vkF64:
        writeln(prr, '    store.f64 %v', s.reg:1, ', %v', emSpillF64[k]:1, ', align 8');
      vkPtr:
        writeln(prr, '    store.ptr %v', s.reg:1, ', %v', emSpillPtr[k]:1, ', align 8');
      vkSet: begin
        if emSpillSet[k] < 0 then dieCode(22);
        writeln(prr, '    memcpy %v', emSpillSet[k]:1, ', %v', s.reg:1, ', 32, align 8')
      end;
      vkProc: begin
        if emSpillProc[k] < 0 then dieCode(23);
        writeln(prr, '    memcpy %v', emSpillProc[k]:1, ', %v', s.reg:1, ', 16, align 8')
      end;
      vkRetbuf: begin
        if emSpillRetbuf[k] < 0 then dieCode(24);
        writeln(prr, '    memcpy %v', emSpillRetbuf[k]:1, ', %v', s.reg:1, ', 8, align 8')
      end
    end
  end
end;

function lblLocalIndex(target: integer): integer;
var i, res: integer;
begin
  res := -1;
  i := 0;
  while (i < nPlbls) and (res < 0) do begin
    if plblChunks[i div plblChunkSz]^[i mod plblChunkSz].lblId = target then
      res := i
    else
      i := i + 1
  end;
  lblLocalIndex := res
end;

procedure recordLblState(idx, ssp: integer; var sstk: VkStack;
                         smstSp: integer; var smst: MstResArr;
                         var maxLblSp: integer; var changed: boolean);
var c, o, k: integer;
begin
  if idx >= 0 then begin
    c := idx div plblChunkSz;
    o := idx mod plblChunkSz;
    if not plblChunks[c]^[o].visited then begin
      if ssp > maxVstk then dieCode(25);
      plblChunks[c]^[o].visited := true;
      plblChunks[c]^[o].sp := ssp;
      for k := 0 to ssp - 1 do
        plblChunks[c]^[o].kinds[k] := sstk[k];
      plblChunks[c]^[o].mstSp := smstSp;
      for k := 0 to smstSp - 1 do
        plblChunks[c]^[o].mstRes[k] := smst[k];
      if ssp > maxLblSp then maxLblSp := ssp;
      changed := true
    end
  end
end;

procedure pushPoolSlot(k: ValKind; reg, pslot: integer);
begin
  if emSp >= maxVstk then dieCode(27);
  emStk[emSp].kind := k;
  emStk[emSp].reg := reg;
  emStk[emSp].poolSlot := pslot;
  emStk[emSp].isConst := false;
  emStk[emSp].constVal := 0;
  emSp := emSp + 1
end;

procedure pushSlot(k: ValKind; reg: integer);
begin
  pushPoolSlot(k, reg, -1)
end;

procedure pushI64Const(val: integer);
var r: integer;
begin
  r := freshReg;
  writeln(prr, '    %v', r:1, ' = const.i64 ', val:1);
  pushSlot(vkI64, r);
  emStk[emSp - 1].isConst := true;
  emStk[emSp - 1].constVal := val
end;

procedure peekSlot(depth: integer; var outSlot: VSlot);
begin
  if (depth < 0) or (emSp - 1 - depth < 0) then dieCode(28);
  outSlot := emStk[emSp - 1 - depth]
end;

procedure popRaw(var outSlot: VSlot);
begin
  if emSp <= 0 then dieCode(28);
  emSp := emSp - 1;
  outSlot := emStk[emSp]
end;

function slotAsI64(s: VSlot): integer;
var r: integer;
begin
  if s.kind = vkI64 then
    slotAsI64 := s.reg
  else if s.kind = vkRetbuf then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = load.i64 %v', s.reg:1, ', align 8');
    slotAsI64 := r
  end else if s.kind = vkPtr then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = ptrtoint.i64 %v', s.reg:1);
    slotAsI64 := r
  end else begin
    dieCode(29);
    slotAsI64 := 0
  end
end;

function slotAsF64(s: VSlot): integer;
var r: integer;
begin
  if s.kind = vkF64 then
    slotAsF64 := s.reg
  else if s.kind = vkRetbuf then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = load.f64 %v', s.reg:1, ', align 8');
    slotAsF64 := r
  end else begin
    dieCode(30);
    slotAsF64 := 0
  end
end;

function slotAsPtr(s: VSlot): integer;
var r: integer;
begin
  if s.kind = vkPtr then
    slotAsPtr := s.reg
  else if s.kind = vkRetbuf then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = load.ptr %v', s.reg:1, ', align 8');
    slotAsPtr := r
  end else if s.kind = vkI64 then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = inttoptr.ptr %v', s.reg:1);
    slotAsPtr := r
  end else begin
    dieCode(31);
    slotAsPtr := 0
  end
end;

function slotAsSet(s: VSlot): integer;
begin
  if s.kind <> vkSet then dieCode(32);
  slotAsSet := s.reg
end;

function popI64: integer;
var s: VSlot;
begin
  popRaw(s);
  popI64 := slotAsI64(s)
end;

function popF64: integer;
var s: VSlot;
begin
  popRaw(s);
  popF64 := slotAsF64(s)
end;

function popPtr: integer;
var s: VSlot;
begin
  popRaw(s);
  popPtr := slotAsPtr(s)
end;

function popSet: integer;
var s: VSlot;
begin
  popRaw(s);
  popSet := slotAsSet(s)
end;

function emitBasePtr(p: integer): integer;
var cur, i, slAddr, nxt: integer;
begin
  cur := emMpReg;
  for i := 1 to p do begin
    slAddr := freshReg;
    nxt := freshReg;
    writeln(prr, '    %v', slAddr:1, ' = ptr_add.i64 %v', cur:1, ', -8');
    writeln(prr, '    %v', nxt:1, ' = load.ptr %v', slAddr:1, ', align 8');
    cur := nxt
  end;
  emitBasePtr := cur
end;

function emitAddrOffset(base, off: integer): integer;
var r: integer;
begin
  if off = 0 then
    emitAddrOffset := base
  else begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = ptr_add.i64 %v', base:1, ', ', off:1);
    emitAddrOffset := r
  end
end;

function allocPoolSlot(kind: ValKind; var outIdx: integer): integer;
var poolReg, cap, elemSz, idx, k: integer;
    used, found: boolean;
begin
  if kind = vkSet then begin
    poolReg := emSetPoolReg;
    cap := emSetPoolCap;
    elemSz := 32
  end else if kind = vkProc then begin
    poolReg := emProcPoolReg;
    cap := emProcPoolCap;
    elemSz := 16
  end else if kind = vkRetbuf then begin
    poolReg := emCipRetPoolReg;
    cap := emCipRetPoolCap;
    elemSz := 8
  end else begin
    dieCode(33);
    poolReg := 0; cap := 0; elemSz := 8
  end;

  idx := 0;
  found := false;
  while (idx < cap) and (not found) do begin
    used := false;
    k := 0;
    while (k < emSp) and (not used) do begin
      if (emStk[k].kind = kind) and (emStk[k].poolSlot = idx) then
        used := true
      else
        k := k + 1
    end;
    if not used then found := true
    else idx := idx + 1
  end;
  if not found then dieCode(34);
  outIdx := idx;
  allocPoolSlot := emitAddrOffset(poolReg, idx * elemSz)
end;

procedure emitTrapIf(condI8, code: integer);
var bBad, bOk: integer;
begin
  bBad := freshBlk;
  bOk := freshBlk;
  writeln(prr, '    br %v', condI8:1, ', T', bBad:1, ', T', bOk:1);
  writeln(prr, 'T', bBad:1, ':');
  writeln(prr, '    call @__p5_trap_code(', code:1, ')');
  writeln(prr, '    trap');
  writeln(prr, 'T', bOk:1, ':')
end;

procedure emitRangeCheck(v, lo, hi: integer);
var c1, c2, bad: integer;
begin
  c1 := freshReg;
  c2 := freshReg;
  bad := freshReg;
  writeln(prr, '    %v', c1:1, ' = cmp_lt_s.i64 %v', v:1, ', ', lo:1);
  writeln(prr, '    %v', c2:1, ' = cmp_gt_s.i64 %v', v:1, ', ', hi:1);
  writeln(prr, '    %v', bad:1, ' = or.i8 %v', c1:1, ', %v', c2:1);
  emitTrapIf(bad, 1)
end;

procedure emitPackBoundsCheck(offReg, copyLen, arrLen: integer);
var alwaysReg, maxOff, bad: integer;
begin
  if (copyLen < 0) or (arrLen < 0) or (copyLen > arrLen) then begin
    alwaysReg := freshReg;
    writeln(prr, '    %v', alwaysReg:1, ' = const.i8 1');
    emitTrapIf(alwaysReg, 10)
  end else begin
    maxOff := arrLen - copyLen;
    bad := freshReg;
    writeln(prr, '    %v', bad:1, ' = cmp_gt_u.i64 %v', offReg:1, ', ', maxOff:1);
    emitTrapIf(bad, 10)
  end
end;

procedure emitLoadTyped(addr: integer; kind: char);
var r, b, pidx, slot: integer;
begin
  if kind = 'i' then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = load.i64 %v', addr:1, ', align 1');
    pushSlot(vkI64, r)
  end else if kind = 'a' then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = load.ptr %v', addr:1, ', align 1');
    pushSlot(vkPtr, r)
  end else if kind = 'r' then begin
    r := freshReg;
    writeln(prr, '    %v', r:1, ' = load.f64 %v', addr:1, ', align 1');
    pushSlot(vkF64, r)
  end else if (kind = 'b') or (kind = 'c') or (kind = 'x') then begin
    b := freshReg;
    r := freshReg;
    writeln(prr, '    %v', b:1, ' = load.i8 %v', addr:1, ', align 1');
    writeln(prr, '    %v', r:1, ' = zext.i64 %v', b:1);
    pushSlot(vkI64, r)
  end else if kind = 's' then begin
    pidx := -1;
    slot := allocPoolSlot(vkSet, pidx);
    writeln(prr, '    memcpy %v', slot:1, ', %v', addr:1, ', 32, align 1');
    pushPoolSlot(vkSet, slot, pidx)
  end else
    dieCode(35)
end;

procedure emitStoreTyped(addr: integer; kind: char);
var v, b, src: integer;
begin
  if kind = 'i' then begin
    v := popI64;
    writeln(prr, '    store.i64 %v', v:1, ', %v', addr:1, ', align 1')
  end else if kind = 'a' then begin
    v := popPtr;
    writeln(prr, '    store.ptr %v', v:1, ', %v', addr:1, ', align 1')
  end else if kind = 'r' then begin
    v := popF64;
    writeln(prr, '    store.f64 %v', v:1, ', %v', addr:1, ', align 1')
  end else if (kind = 'b') or (kind = 'c') or (kind = 'x') then begin
    v := popI64;
    b := freshReg;
    writeln(prr, '    %v', b:1, ' = trunc.i8 %v', v:1);
    writeln(prr, '    store.i8 %v', b:1, ', %v', addr:1, ', align 1')
  end else if kind = 's' then begin
    src := popSet;
    writeln(prr, '    memcpy %v', addr:1, ', %v', src:1, ', 32, align 1')
  end else
    dieCode(36)
end;

procedure emitPackCallArgs(pBytes: integer);
var off, sz, dst: integer;
    s: VSlot;
begin
  if pBytes > 0 then begin
    off := 0;
    while off < pBytes do begin
      popRaw(s);
      sz := slotByteSize(s.kind);
      dst := emitAddrOffset(emCallArgsReg, off);
      case s.kind of
        vkI64:    writeln(prr, '    store.i64 %v', s.reg:1, ', %v', dst:1, ', align 1');
        vkF64:    writeln(prr, '    store.f64 %v', s.reg:1, ', %v', dst:1, ', align 1');
        vkPtr:    writeln(prr, '    store.ptr %v', s.reg:1, ', %v', dst:1, ', align 1');
        vkSet:    writeln(prr, '    memcpy %v', dst:1, ', %v', s.reg:1, ', 32, align 1');
        vkProc:   writeln(prr, '    memcpy %v', dst:1, ', %v', s.reg:1, ', 16, align 1');
        vkRetbuf: writeln(prr, '    memcpy %v', dst:1, ', %v', s.reg:1, ', 8, align 1')
      end;
      off := off + sz
    end;
    if off <> pBytes then dieCode(37)
  end
end;

procedure emitCsp(cs: CspKind);
var w, v, f, l, s, r, fr, dst, mx, mn, sz, src, ptr, nt, k, tv, slot, x: integer;
    ntagsS: VSlot;
    pc, po: integer;
begin
  pc := emProcIdx div procChunkSz;
  po := emProcIdx mod procChunkSz;
  case cs of
    cspWri: begin
      w := popI64; v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wri(%v', f:1, ', %v', v:1, ', %v', w:1, ')')
    end;
    cspWrc: begin
      w := popI64; v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wrc(%v', f:1, ', %v', v:1, ', %v', w:1, ')')
    end;
    cspWrb: begin
      w := popI64; v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wrb(%v', f:1, ', %v', v:1, ', %v', w:1, ')')
    end;
    cspWrs: begin
      l := popI64; w := popI64; s := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wrs(%v', f:1, ', %v', s:1, ', %v', w:1, ', %v', l:1, ')')
    end;
    cspWrr: begin
      w := popI64; r := popF64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wrr(%v', f:1, ', %v', r:1, ', %v', w:1, ')')
    end;
    cspWrf: begin
      fr := popI64; w := popI64; r := popF64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wrf(%v', f:1, ', %v', r:1, ', %v', w:1, ', %v', fr:1, ')')
    end;
    cspWln: begin
      f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wln(%v', f:1, ')')
    end;
    cspPag: begin
      f := popPtr;
      writeln(prr, '    call @__p5_pag(%v', f:1, ')')
    end;
    cspRln: begin
      f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rln(%v', f:1, ')')
    end;
    cspRdi: begin
      dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rdi(%v', f:1, ', %v', dst:1, ')')
    end;
    cspRib: begin
      mx := popI64; mn := popI64; dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rib(%v', f:1, ', %v', dst:1, ', %v', mn:1, ', %v', mx:1, ')')
    end;
    cspRdr: begin
      dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rdr(%v', f:1, ', %v', dst:1, ')')
    end;
    cspRdc: begin
      dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rdc(%v', f:1, ', %v', dst:1, ')')
    end;
    cspRcb: begin
      mx := popI64; mn := popI64; dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rcb(%v', f:1, ', %v', dst:1, ', %v', mn:1, ', %v', mx:1, ')')
    end;
    cspGet: begin
      f := popPtr;
      writeln(prr, '    call @__p5_get(%v', f:1, ')')
    end;
    cspPut: begin
      f := popPtr;
      writeln(prr, '    call @__p5_put(%v', f:1, ')')
    end;
    cspRsf: begin
      f := popPtr;
      writeln(prr, '    call @__p5_rsf(%v', f:1, ')')
    end;
    cspRwf: begin
      f := popPtr;
      writeln(prr, '    call @__p5_rwf(%v', f:1, ')')
    end;
    cspEof: begin
      f := popPtr; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_eof(%v', f:1, ')');
      pushSlot(vkI64, r)
    end;
    cspEln: begin
      f := popPtr; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_eln(%v', f:1, ')');
      pushSlot(vkI64, r)
    end;
    cspFbv: begin
      f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_fbv(%v', f:1, ')')
    end;
    cspRsb: begin
      f := popPtr;
      writeln(prr, '    call @__p5_rsb(%v', f:1, ')')
    end;
    cspRwb: begin
      f := popPtr;
      writeln(prr, '    call @__p5_rwb(%v', f:1, ')')
    end;
    cspGbf: begin
      sz := popI64; f := popPtr;
      writeln(prr, '    call @__p5_gbf(%v', f:1, ', %v', sz:1, ')')
    end;
    cspPbf: begin
      sz := popI64; f := popPtr;
      writeln(prr, '    call @__p5_pbf(%v', f:1, ', %v', sz:1, ')')
    end;
    cspFvb: begin
      sz := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_fvb(%v', f:1, ', %v', sz:1, ')')
    end;
    cspEfb: begin
      f := popPtr; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_efb(%v', f:1, ')');
      pushSlot(vkI64, r)
    end;
    cspWbf: begin
      l := popI64; src := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wbf(%v', f:1, ', %v', src:1, ', %v', l:1, ')')
    end;
    cspWbi: begin
      v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wbi(%v', f:1, ', %v', v:1, ')')
    end;
    cspWbx: begin
      v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wbx(%v', f:1, ', %v', v:1, ')')
    end;
    cspWbr: begin
      r := popF64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wbr(%v', f:1, ', %v', r:1, ')')
    end;
    cspWbc: begin
      v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wbc(%v', f:1, ', %v', v:1, ')')
    end;
    cspWbb: begin
      v := popI64; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_wbb(%v', f:1, ', %v', v:1, ')')
    end;
    cspRbf: begin
      l := popI64; dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rbf(%v', f:1, ', %v', dst:1, ', %v', l:1, ')')
    end;
    cspRbr: begin
      mx := popI64; mn := popI64; l := popI64; dst := popPtr; f := popPtr;
      pushSlot(vkPtr, f);
      writeln(prr, '    call @__p5_rbr(%v', f:1, ', %v', dst:1, ', %v', l:1, ', %v', mn:1, ', %v', mx:1, ')')
    end;
    cspNew: begin
      sz := popI64; dst := popPtr; ptr := freshReg;
      writeln(prr, '    %v', ptr:1, ' = call @__p5_new(%v', sz:1, ')');
      writeln(prr, '    store.ptr %v', ptr:1, ', %v', dst:1, ', align 1')
    end;
    cspNwl: begin
      sz := popI64;
      popRaw(ntagsS);
      if not ntagsS.isConst then dieCode(38);
      nt := ntagsS.constVal;
      if (nt < 0) or (nt > procChunks[pc]^[po].maxNwlTags) then dieCode(39);
      for k := 0 to nt - 1 do begin
        tv := popI64;
        slot := emitAddrOffset(emTagBufReg, k * 8);
        writeln(prr, '    store.i64 %v', tv:1, ', %v', slot:1, ', align 8')
      end;
      dst := popPtr;
      ptr := freshReg;
      writeln(prr, '    %v', ptr:1, ' = call @__p5_nwl(%v', sz:1, ', ', nt:1, ', %v', emTagBufReg:1, ')');
      writeln(prr, '    store.ptr %v', ptr:1, ', %v', dst:1, ', align 1')
    end;
    cspDsp: begin
      sz := popI64; ptr := popPtr;
      writeln(prr, '    call @__p5_dsp(%v', ptr:1, ', %v', sz:1, ')')
    end;
    cspDsl: begin
      sz := popI64;
      popRaw(ntagsS);
      if not ntagsS.isConst then dieCode(38);
      nt := ntagsS.constVal;
      if (nt < 0) or (nt > procChunks[pc]^[po].maxNwlTags) then dieCode(39);
      for k := 0 to nt - 1 do begin
        tv := popI64;
        slot := emitAddrOffset(emTagBufReg, k * 8);
        writeln(prr, '    store.i64 %v', tv:1, ', %v', slot:1, ', align 8')
      end;
      ptr := popPtr;
      writeln(prr, '    call @__p5_dsl(%v', ptr:1, ', %v', sz:1, ', ', nt:1, ', %v', emTagBufReg:1, ')')
    end;
    cspSin: begin
      x := popF64; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_sin(%v', x:1, ')');
      pushSlot(vkF64, r)
    end;
    cspCos: begin
      x := popF64; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_cos(%v', x:1, ')');
      pushSlot(vkF64, r)
    end;
    cspExp: begin
      x := popF64; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_exp(%v', x:1, ')');
      pushSlot(vkF64, r)
    end;
    cspLog: begin
      x := popF64; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_log(%v', x:1, ')');
      pushSlot(vkF64, r)
    end;
    cspSqt: begin
      x := popF64; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_sqt(%v', x:1, ')');
      pushSlot(vkF64, r)
    end;
    cspAtn: begin
      x := popF64; r := freshReg;
      writeln(prr, '    %v', r:1, ' = call @__p5_atn(%v', x:1, ')');
      pushSlot(vkF64, r)
    end;
    cspUnknown:
      dieCode(40)
  end
end;

procedure trackLivePools(var sstk: VkStack; ssp: integer;
                         var maxSets, maxProcs, maxRetbufs: integer);
var k, ns, np, nr: integer;
begin
  ns := 0; np := 0; nr := 0;
  for k := 0 to ssp - 1 do begin
    if sstk[k] = vkSet then ns := ns + 1
    else if sstk[k] = vkProc then np := np + 1
    else if sstk[k] = vkRetbuf then nr := nr + 1
  end;
  if ns > maxSets then maxSets := ns;
  if np > maxProcs then maxProcs := np;
  if nr > maxRetbufs then maxRetbufs := nr
end;

procedure emitProc(pi: integer);
var pc, po, startIdx, endIdx, entryLabel, frameNeg: integer;
    i, ic, io, j, k, c, o, lidx, idx, tidx, ci, nsp: integer;
    maxLblSp, maxLiveSets, maxLiveProcs, maxLiveRetbufs: integer;
    sstk: VkStack;
    ssp, smstSp: integer;
    smst: MstResArr;
    sdead, changed, done, isXjpLbl: boolean;
    needSet, needProc, needRetbuf, mayBeParam: boolean;
    frameReg, totalFrame, slSlot, asz, tagBytes: integer;
    hasArgs, negNa, aoff, adst, minParamOff, srcB, bv, dstB: integer;
    areg, src, v, a, b, r, d, z, isMin, isM1, ovf: integer;
    remReg, negReg, adjReg, ba, bb, bc, baseReg, offReg: integer;
    a1, a2, a3, dst, pidx, slot, nslot, fall, ujcBlk, tf, exn: integer;
    sl, fn, slDst, cont, desc, fnPtr, slAddr, slPtr, rslot: integer;
    callee, acc, tag, eqReg, nzReg, okReg, vt, vtIdx, lo, hi: integer;
    mine, lid, piLoc: integer;
    inOp: P5Op;
    inP, inQ, inQ1, inLbl, inStrId: integer;
    inCsp: CspKind;
    kc: char;
    vk: ValKind;
    rk: RetKind;
    ipjCur: IpjNodePtr;
    psCur: ParamSlotPtr;
    sTop, sSec, sTmp: VSlot;
    me: MstEntry;
begin
  pc := pi div procChunkSz;
  po := pi mod procChunkSz;
  startIdx := procChunks[pc]^[po].startIdx;
  endIdx := procChunks[pc]^[po].endIdx;
  entryLabel := procChunks[pc]^[po].entryLabel;
  frameNeg := procChunks[pc]^[po].frameNeg;

  emProcIdx := pi;
  emNextReg := 0;
  emNextBlk := 0;
  emBlkTerm := false;
  emSp := 0;
  emMstSp := 0;
  emMpReg := 0;
  emCallArgsReg := 0;
  emCupRetReg := 0;
  emCipRetPoolReg := 0;
  emCipRetPoolCap := 0;
  emTagBufReg := 0;
  emSetPoolReg := 0;
  emSetPoolCap := 0;
  emProcPoolReg := 0;
  emProcPoolCap := 0;
  emNSpills := 0;
  emHasSpills := false;

  { Collect local code labels in this proc }
  nPlbls := 0;
  for i := startIdx + 1 to endIdx - 1 do begin
    ic := i div instChunkSz;
    io := i mod instChunkSz;
    if instChunks[ic]^[io].op = opLabel then begin
      c := nPlbls div plblChunkSz;
      o := nPlbls mod plblChunkSz;
      if c >= maxPlblChunks then dieCode(41);
      if plblChunks[c] = nil then begin
        new(plblChunks[c]);
        nPlblChunksAlloc := nPlblChunksAlloc + 1
      end;
      plblChunks[c]^[o].lblId := instChunks[ic]^[io].lbl;
      plblChunks[c]^[o].visited := false;
      plblChunks[c]^[o].sp := 0;
      plblChunks[c]^[o].mstSp := 0;
      nPlbls := nPlbls + 1
    end
  end;

  { Seed all interprocedural goto targets as reachable with empty stack }
  ipjCur := procChunks[pc]^[po].ipjHead;
  while ipjCur <> nil do begin
    idx := lblLocalIndex(ipjCur^.lbl);
    if idx >= 0 then begin
      c := idx div plblChunkSz;
      o := idx mod plblChunkSz;
      plblChunks[c]^[o].visited := true;
      plblChunks[c]^[o].sp := 0;
      plblChunks[c]^[o].mstSp := 0
    end;
    ipjCur := ipjCur^.next
  end;

  { Fixed-point CFG/stack analysis }
  maxLblSp := 0;
  maxLiveSets := 0;
  maxLiveProcs := 0;
  maxLiveRetbufs := 0;
  changed := true;
  while changed do begin
    ssp := 0;
    smstSp := 0;
    sdead := false;
    changed := false;
    maxLiveSets := 0;
    maxLiveProcs := 0;
    maxLiveRetbufs := 0;

    for i := startIdx + 1 to endIdx - 1 do begin
      ic := i div instChunkSz;
      io := i mod instChunkSz;
      if not instChunks[ic]^[io].inXjpTable then begin
        inOp := instChunks[ic]^[io].op;
        if inOp = opLabel then begin
          isXjpLbl := false;
          if i + 1 < endIdx then begin
            if instChunks[(i + 1) div instChunkSz]^[(i + 1) mod instChunkSz].inXjpTable then
              isXjpLbl := true
          end;
          if not isXjpLbl then begin
            idx := lblLocalIndex(instChunks[ic]^[io].lbl);
            if idx >= 0 then begin
              if not sdead then
                recordLblState(idx, ssp, sstk, smstSp, smst, maxLblSp, changed);
              c := idx div plblChunkSz;
              o := idx mod plblChunkSz;
              if plblChunks[c]^[o].visited then begin
                ssp := plblChunks[c]^[o].sp;
                for k := 0 to ssp - 1 do sstk[k] := plblChunks[c]^[o].kinds[k];
                smstSp := plblChunks[c]^[o].mstSp;
                for k := 0 to smstSp - 1 do smst[k] := plblChunks[c]^[o].mstRes[k];
                sdead := false;
                trackLivePools(sstk, ssp, maxLiveSets, maxLiveProcs, maxLiveRetbufs)
              end else
                sdead := true
            end
          end
        end else if not sdead then begin
          if inOp = opUjp then begin
            idx := lblLocalIndex(instChunks[ic]^[io].lbl);
            recordLblState(idx, ssp, sstk, smstSp, smst, maxLblSp, changed);
            sdead := true
          end else if (inOp = opFjp) or (inOp = opTjp) then begin
            simStep(i, sstk, ssp, smst, smstSp);
            idx := lblLocalIndex(instChunks[ic]^[io].lbl);
            recordLblState(idx, ssp, sstk, smstSp, smst, maxLblSp, changed)
          end else if inOp = opXjp then begin
            simStep(i, sstk, ssp, smst, smstSp);
            tidx := lblGetCodeInst(instChunks[ic]^[io].lbl);
            if tidx >= 0 then begin
              k := tidx + 1;
              done := false;
              while (k < endIdx) and (not done) do begin
                if instChunks[k div instChunkSz]^[k mod instChunkSz].inXjpTable then begin
                  if instChunks[k div instChunkSz]^[k mod instChunkSz].op = opUjp then begin
                    idx := lblLocalIndex(instChunks[k div instChunkSz]^[k mod instChunkSz].lbl);
                    recordLblState(idx, ssp, sstk, smstSp, smst, maxLblSp, changed)
                  end;
                  k := k + 1
                end else
                  done := true
              end
            end;
            sdead := true
          end else if (inOp = opUjc) or (inOp = opIpj) or (inOp = opStp) or
                      (inOp = opGrts) or (inOp = opLess) or
                      (inOp = opRetp) or (inOp = opReti) or (inOp = opRetr) or
                      (inOp = opRetb) or (inOp = opRetc) or (inOp = opReta) or (inOp = opRetx) then begin
            simStep(i, sstk, ssp, smst, smstSp);
            sdead := true
          end else begin
            simStep(i, sstk, ssp, smst, smstSp);
            trackLivePools(sstk, ssp, maxLiveSets, maxLiveProcs, maxLiveRetbufs)
          end
        end
      end
    end
  end;

  collectPromoLocals(pi);

  write(prr, '.proc @p5_L', entryLabel:1,
        ' (%sl: ptr, %args: ptr noalias, %nargs: i64, %ret_out: ptr noalias) : void, cc "internal"');
  if not modHasAnyIpj then write(prr, ', nounwind');
  writeln(prr);
  writeln(prr, 'entry:');

  frameReg := freshReg;
  totalFrame := frameNeg + 8;
  writeln(prr, '    %v', frameReg:1, ' = alloca array(', totalFrame:1, ', i8), align 8');
  writeln(prr, '    memset %v', frameReg:1, ', 0, ', totalFrame:1, ', align 8');
  emMpReg := freshReg;
  writeln(prr, '    %v', emMpReg:1, ' = ptr_add.i64 %v', frameReg:1, ', ', frameNeg:1);

  { Store static link at mp - 8 }
  slSlot := freshReg;
  writeln(prr, '    %v', slSlot:1, ' = ptr_add.i64 %v', emMpReg:1, ', -8');
  writeln(prr, '    store.ptr %sl, %v', slSlot:1, ', align 8');

  { Allocate dynamic stack spill slots if any reachable label is entered with sp > 0 }
  if maxLblSp > 0 then begin
    emHasSpills := true;
    emNSpills := maxLblSp;
    for k := 0 to maxLblSp - 1 do begin
      needSet := false;
      needProc := false;
      needRetbuf := false;
      for j := 0 to nPlbls - 1 do begin
        c := j div plblChunkSz;
        o := j mod plblChunkSz;
        if plblChunks[c]^[o].visited then begin
          if k < plblChunks[c]^[o].sp then begin
            if plblChunks[c]^[o].kinds[k] = vkSet then needSet := true
            else if plblChunks[c]^[o].kinds[k] = vkProc then needProc := true
            else if plblChunks[c]^[o].kinds[k] = vkRetbuf then needRetbuf := true
          end
        end
      end;
      emSpillI64[k] := freshReg;
      emSpillF64[k] := freshReg;
      emSpillPtr[k] := freshReg;
      writeln(prr, '    %v', emSpillI64[k]:1, ' = alloca i64, align 8');
      writeln(prr, '    %v', emSpillF64[k]:1, ' = alloca f64, align 8');
      writeln(prr, '    %v', emSpillPtr[k]:1, ' = alloca ptr, align 8');
      if needSet then begin
        emSpillSet[k] := freshReg;
        writeln(prr, '    %v', emSpillSet[k]:1, ' = alloca array(32, i8), align 8')
      end else
        emSpillSet[k] := -1;
      if needProc then begin
        emSpillProc[k] := freshReg;
        writeln(prr, '    %v', emSpillProc[k]:1, ' = alloca array(16, i8), align 8')
      end else
        emSpillProc[k] := -1;
      if needRetbuf then begin
        emSpillRetbuf[k] := freshReg;
        writeln(prr, '    %v', emSpillRetbuf[k]:1, ' = alloca array(8, i8), align 8')
      end else
        emSpillRetbuf[k] := -1
    end
  end;

  { Allocate call/set/proc/retbuf/tag scratch pools in entry block }
  if procChunks[pc]^[po].usesCalls then begin
    if procChunks[pc]^[po].maxCallArgs > 8 then asz := procChunks[pc]^[po].maxCallArgs
    else asz := 8;
    emCallArgsReg := freshReg;
    writeln(prr, '    %v', emCallArgsReg:1, ' = alloca array(', asz:1, ', i8), align 8')
  end;
  if procChunks[pc]^[po].usesCup then begin
    emCupRetReg := freshReg;
    writeln(prr, '    %v', emCupRetReg:1, ' = alloca i64, align 8')
  end;
  if procChunks[pc]^[po].usesCip and (maxLiveRetbufs > 0) then begin
    emCipRetPoolCap := maxLiveRetbufs + 1;
    emCipRetPoolReg := freshReg;
    writeln(prr, '    %v', emCipRetPoolReg:1, ' = alloca array(', (emCipRetPoolCap * 8):1, ', i8), align 8')
  end;
  if procChunks[pc]^[po].usesSets and (maxLiveSets > 0) then begin
    emSetPoolCap := maxLiveSets + 1;
    emSetPoolReg := freshReg;
    writeln(prr, '    %v', emSetPoolReg:1, ' = alloca array(', (emSetPoolCap * 32):1, ', i8), align 8')
  end;
  if procChunks[pc]^[po].usesProcs and (maxLiveProcs > 0) then begin
    emProcPoolCap := maxLiveProcs + 1;
    emProcPoolReg := freshReg;
    writeln(prr, '    %v', emProcPoolReg:1, ' = alloca array(', (emProcPoolCap * 16):1, ', i8), align 8')
  end;
  if procChunks[pc]^[po].usesTags then begin
    if procChunks[pc]^[po].maxNwlTags > 0 then tagBytes := procChunks[pc]^[po].maxNwlTags * 8
    else tagBytes := 8;
    emTagBufReg := freshReg;
    writeln(prr, '    %v', emTagBufReg:1, ' = alloca array(', tagBytes:1, ', i8), align 8')
  end;

  { Dedicated unescaped scalar allocas for non-escaped locals }
  for k := 0 to nPromos - 1 do begin
    c := k div promoChunkSz;
    o := k mod promoChunkSz;
    if promoChunks[c]^[o].eligible then begin
      promoChunks[c]^[o].allocaReg := freshReg;
      kc := promoChunks[c]^[o].kind;
      write(prr, '    %v', promoChunks[c]^[o].allocaReg:1, ' = alloca ');
      if kc = 'i' then writeln(prr, 'i64, align 8')
      else if kc = 'r' then writeln(prr, 'f64, align 8')
      else if kc = 'a' then writeln(prr, 'ptr, align 8')
      else writeln(prr, 'i8, align 1')
    end
  end;

  { Copy incoming arguments into [mp - 56 - nargs .. mp - 57] }
  hasArgs := freshReg;
  writeln(prr, '    %v', hasArgs:1, ' = cmp_gt_s.i64 %nargs, 0');
  writeln(prr, '    br %v', hasArgs:1, ', copy_args, body_start');
  writeln(prr, 'copy_args:');
  negNa := freshReg;
  aoff := freshReg;
  adst := freshReg;
  writeln(prr, '    %v', negNa:1, ' = sub.i64 0, %nargs');
  writeln(prr, '    %v', aoff:1, ' = add.i64 -56, %v', negNa:1);
  writeln(prr, '    %v', adst:1, ' = ptr_add.i64 %v', emMpReg:1, ', %v', aoff:1);
  writeln(prr, '    memcpy %v', adst:1, ', %args, %nargs, align 1');
  if cfgBigEndian then begin
    if procChunks[pc]^[po].addrTaken then minParamOff := -frameNeg
    else minParamOff := -56 - procChunks[pc]^[po].maxInArgs;
    psCur := procChunks[pc]^[po].paramHead;
    while psCur <> nil do begin
      if psCur^.sawByte and (not psCur^.sawNonByte) then begin
        if (psCur^.off >= minParamOff) and (psCur^.off <= -64) then begin
          srcB := emitAddrOffset(emMpReg, psCur^.off + 7);
          bv := freshReg;
          dstB := emitAddrOffset(emMpReg, psCur^.off);
          writeln(prr, '    %v', bv:1, ' = load.i8 %v', srcB:1, ', align 1');
          writeln(prr, '    store.i8 %v', bv:1, ', %v', dstB:1, ', align 1')
        end
      end;
      psCur := psCur^.next
    end
  end;
  writeln(prr, '    jmp body_start');
  writeln(prr, 'body_start:');

  { Initialize promoted scalar allocas }
  for k := 0 to nPromos - 1 do begin
    c := k div promoChunkSz;
    o := k mod promoChunkSz;
    if promoChunks[c]^[o].eligible then begin
      areg := promoChunks[c]^[o].allocaReg;
      kc := promoChunks[c]^[o].kind;
      mayBeParam := procChunks[pc]^[po].addrTaken or
                    (promoChunks[c]^[o].off >= -56 - procChunks[pc]^[po].maxInArgs);
      if not mayBeParam then begin
        if kc = 'i' then writeln(prr, '    store.i64 0, %v', areg:1, ', align 8')
        else if kc = 'r' then writeln(prr, '    store.f64 0.0, %v', areg:1, ', align 8')
        else if kc = 'a' then writeln(prr, '    store.ptr null, %v', areg:1, ', align 8')
        else writeln(prr, '    store.i8 0, %v', areg:1, ', align 1')
      end else begin
        src := emitAddrOffset(emMpReg, promoChunks[c]^[o].off);
        v := freshReg;
        if kc = 'i' then begin
          writeln(prr, '    %v', v:1, ' = load.i64 %v', src:1, ', align 1');
          writeln(prr, '    store.i64 %v', v:1, ', %v', areg:1, ', align 8')
        end else if kc = 'r' then begin
          writeln(prr, '    %v', v:1, ' = load.f64 %v', src:1, ', align 1');
          writeln(prr, '    store.f64 %v', v:1, ', %v', areg:1, ', align 8')
        end else if kc = 'a' then begin
          writeln(prr, '    %v', v:1, ' = load.ptr %v', src:1, ', align 1');
          writeln(prr, '    store.ptr %v', v:1, ', %v', areg:1, ', align 8')
        end else begin
          writeln(prr, '    %v', v:1, ' = load.i8 %v', src:1, ', align 1');
          writeln(prr, '    store.i8 %v', v:1, ', %v', areg:1, ', align 1')
        end
      end
    end
  end;

  emBlkTerm := false;

  for i := startIdx + 1 to endIdx - 1 do begin
    ic := i div instChunkSz;
    io := i mod instChunkSz;
    if not instChunks[ic]^[io].inXjpTable then begin
      inOp := instChunks[ic]^[io].op;
      inP := instChunks[ic]^[io].p;
      inQ := instChunks[ic]^[io].q;
      inQ1 := instChunks[ic]^[io].q1;
      inLbl := instChunks[ic]^[io].lbl;
      inStrId := instChunks[ic]^[io].strId;
      inCsp := instChunks[ic]^[io].csp;

      if inOp = opLabel then begin
        isXjpLbl := false;
        if i + 1 < endIdx then begin
          if instChunks[(i + 1) div instChunkSz]^[(i + 1) mod instChunkSz].inXjpTable then
            isXjpLbl := true
        end;
        if not isXjpLbl then begin
          lidx := lblLocalIndex(inLbl);
          if lidx < 0 then
            emBlkTerm := true
          else if not plblChunks[lidx div plblChunkSz]^[lidx mod plblChunkSz].visited then
            emBlkTerm := true
          else begin
            if not emBlkTerm then begin
              if (emSp > 0) and emHasSpills then emitSpillStack;
              writeln(prr, '    jmp L', inLbl:1)
            end;
            writeln(prr, 'L', inLbl:1, ':');
            emBlkTerm := false;
            emSp := 0;
            c := lidx div plblChunkSz;
            o := lidx mod plblChunkSz;
            nsp := plblChunks[c]^[o].sp;
            if nsp > 0 then begin
              if nsp > emNSpills then dieCode(43);
              for k := 0 to nsp - 1 do begin
                vk := plblChunks[c]^[o].kinds[k];
                case vk of
                  vkI64: begin
                    r := freshReg;
                    writeln(prr, '    %v', r:1, ' = load.i64 %v', emSpillI64[k]:1, ', align 8');
                    pushSlot(vkI64, r)
                  end;
                  vkF64: begin
                    r := freshReg;
                    writeln(prr, '    %v', r:1, ' = load.f64 %v', emSpillF64[k]:1, ', align 8');
                    pushSlot(vkF64, r)
                  end;
                  vkPtr: begin
                    r := freshReg;
                    writeln(prr, '    %v', r:1, ' = load.ptr %v', emSpillPtr[k]:1, ', align 8');
                    pushSlot(vkPtr, r)
                  end;
                  vkSet: begin
                    pidx := -1;
                    slot := allocPoolSlot(vkSet, pidx);
                    writeln(prr, '    memcpy %v', slot:1, ', %v', emSpillSet[k]:1, ', 32, align 8');
                    pushPoolSlot(vkSet, slot, pidx)
                  end;
                  vkProc: begin
                    pidx := -1;
                    slot := allocPoolSlot(vkProc, pidx);
                    writeln(prr, '    memcpy %v', slot:1, ', %v', emSpillProc[k]:1, ', 16, align 8');
                    pushPoolSlot(vkProc, slot, pidx)
                  end;
                  vkRetbuf: begin
                    pidx := -1;
                    slot := allocPoolSlot(vkRetbuf, pidx);
                    writeln(prr, '    memcpy %v', slot:1, ', %v', emSpillRetbuf[k]:1, ', 8, align 8');
                    pushPoolSlot(vkRetbuf, slot, pidx)
                  end
                end
              end
            end
          end
        end
      end else if not emBlkTerm then begin
        case inOp of
          opEnts, opEnte,
          opOrd, opOrdi, opOrdb, opOrdc, opOrdx,
          opVbe, opWbe, opWbs,
          opCvbi, opCvbx, opCvbb, opCvbc,
          opLabel, opInvalid:
            { no-op };

          opChr: begin
            if cfgChecks then begin
              peekSlot(0, sTmp);
              v := slotAsI64(sTmp);
              emitRangeCheck(v, 0, 255)
            end
          end;

          opVbs, opInv:
            v := popPtr;

          { Local/uplevel loads }
          opLodi, opLoda, opLodr, opLods, opLodb, opLodc, opLodx: begin
            kc := opTypeChar(inOp);
            if (inP = 0) and (kc <> 's') then piLoc := findPromo(inQ, kc)
            else piLoc := -1;
            if piLoc >= 0 then begin
              areg := promoChunks[piLoc div promoChunkSz]^[piLoc mod promoChunkSz].allocaReg;
              if kc = 'i' then begin
                r := freshReg;
                writeln(prr, '    %v', r:1, ' = load.i64 %v', areg:1, ', align 8');
                pushSlot(vkI64, r)
              end else if kc = 'a' then begin
                r := freshReg;
                writeln(prr, '    %v', r:1, ' = load.ptr %v', areg:1, ', align 8');
                pushSlot(vkPtr, r)
              end else if kc = 'r' then begin
                r := freshReg;
                writeln(prr, '    %v', r:1, ' = load.f64 %v', areg:1, ', align 8');
                pushSlot(vkF64, r)
              end else begin
                b := freshReg;
                r := freshReg;
                writeln(prr, '    %v', b:1, ' = load.i8 %v', areg:1, ', align 1');
                writeln(prr, '    %v', r:1, ' = zext.i64 %v', b:1);
                pushSlot(vkI64, r)
              end
            end else begin
              baseReg := emitBasePtr(inP);
              a := emitAddrOffset(baseReg, inQ);
              emitLoadTyped(a, kc)
            end
          end;

          { Global loads }
          opLdoi, opLdoa, opLdor, opLdos, opLdob, opLdoc, opLdox: begin
            baseReg := freshReg;
            writeln(prr, '    %v', baseReg:1, ' = addr @p5_globals');
            a := emitAddrOffset(baseReg, inQ);
            emitLoadTyped(a, opTypeChar(inOp))
          end;

          { Local/uplevel stores }
          opStri, opStra, opStrr, opStrs, opStrb, opStrc, opStrx: begin
            kc := opTypeChar(inOp);
            if (inP = 0) and (kc <> 's') then piLoc := findPromo(inQ, kc)
            else piLoc := -1;
            if piLoc >= 0 then begin
              areg := promoChunks[piLoc div promoChunkSz]^[piLoc mod promoChunkSz].allocaReg;
              if kc = 'i' then begin
                v := popI64;
                writeln(prr, '    store.i64 %v', v:1, ', %v', areg:1, ', align 8')
              end else if kc = 'a' then begin
                v := popPtr;
                writeln(prr, '    store.ptr %v', v:1, ', %v', areg:1, ', align 8')
              end else if kc = 'r' then begin
                v := popF64;
                writeln(prr, '    store.f64 %v', v:1, ', %v', areg:1, ', align 8')
              end else begin
                v := popI64;
                b := freshReg;
                writeln(prr, '    %v', b:1, ' = trunc.i8 %v', v:1);
                writeln(prr, '    store.i8 %v', b:1, ', %v', areg:1, ', align 1')
              end
            end else begin
              baseReg := emitBasePtr(inP);
              a := emitAddrOffset(baseReg, inQ);
              emitStoreTyped(a, kc)
            end
          end;

          { Global stores }
          opSroi, opSroa, opSror, opSros, opSrob, opSroc, opSrox: begin
            baseReg := freshReg;
            writeln(prr, '    %v', baseReg:1, ' = addr @p5_globals');
            a := emitAddrOffset(baseReg, inQ);
            emitStoreTyped(a, opTypeChar(inOp))
          end;

          { Address loads }
          opLda: begin
            baseReg := emitBasePtr(inP);
            pushSlot(vkPtr, emitAddrOffset(baseReg, inQ))
          end;
          opLao: begin
            baseReg := freshReg;
            writeln(prr, '    %v', baseReg:1, ' = addr @p5_globals');
            pushSlot(vkPtr, emitAddrOffset(baseReg, inQ))
          end;
          opLca: begin
            r := freshReg;
            writeln(prr, '    %v', r:1, ' = addr @p5_str_', inStrId:1);
            pushSlot(vkPtr, r)
          end;

          { Indirect loads }
          opIndi, opInda, opIndr, opInds, opIndb, opIndc, opIndx: begin
            baseReg := popPtr;
            a := emitAddrOffset(baseReg, inQ);
            emitLoadTyped(a, opTypeChar(inOp))
          end;

          { Indirect stores }
          opStoi: begin
            v := popI64; a := popPtr;
            writeln(prr, '    store.i64 %v', v:1, ', %v', a:1, ', align 1')
          end;
          opStoa: begin
            v := popPtr; a := popPtr;
            writeln(prr, '    store.ptr %v', v:1, ', %v', a:1, ', align 1')
          end;
          opStor: begin
            v := popF64; a := popPtr;
            writeln(prr, '    store.f64 %v', v:1, ', %v', a:1, ', align 1')
          end;
          opStob, opStoc, opStox: begin
            v := popI64; a := popPtr;
            b := freshReg;
            writeln(prr, '    %v', b:1, ' = trunc.i8 %v', v:1);
            writeln(prr, '    store.i8 %v', b:1, ', %v', a:1, ', align 1')
          end;
          opStos: begin
            src := popSet; a := popPtr;
            writeln(prr, '    memcpy %v', a:1, ', %v', src:1, ', 32, align 1')
          end;

          { Constants }
          opLdci, opLdcb, opLdcc:
            pushI64Const(inQ);
          opLdcn: begin
            r := freshReg;
            writeln(prr, '    %v', r:1, ' = const.ptr null');
            pushSlot(vkPtr, r)
          end;
          opLdcr: begin
            r := freshReg;
            write(prr, '    %v', r:1, ' = const.f64 ');
            for k := 0 to inQ - 1 do
              write(prr, getByte(inP + k));
            writeln(prr);
            pushSlot(vkF64, r)
          end;
          opLdcs: begin
            src := freshReg;
            writeln(prr, '    %v', src:1, ' = addr @p5_set_', inStrId:1);
            pidx := -1;
            slot := allocPoolSlot(vkSet, pidx);
            writeln(prr, '    memcpy %v', slot:1, ', %v', src:1, ', 32, align 8');
            pushPoolSlot(vkSet, slot, pidx)
          end;

          { Integer & real arithmetic }
          opAdi: begin
            b := popI64; a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = add.i64 %v', a:1, ', %v', b:1);
            pushSlot(vkI64, r)
          end;
          opSbi: begin
            b := popI64; a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = sub.i64 %v', a:1, ', %v', b:1);
            pushSlot(vkI64, r)
          end;
          opMpi: begin
            b := popI64; a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = mul.i64 %v', a:1, ', %v', b:1);
            pushSlot(vkI64, r)
          end;
          opDvi: begin
            b := popI64; a := popI64;
            if cfgChecks then begin
              z := freshReg;
              writeln(prr, '    %v', z:1, ' = cmp_eq.i64 %v', b:1, ', 0');
              emitTrapIf(z, 2);
              isMin := freshReg; isM1 := freshReg; ovf := freshReg;
              writeln(prr, '    %v', isMin:1, ' = cmp_eq.i64 %v', a:1, ', 0x8000000000000000');
              writeln(prr, '    %v', isM1:1, ' = cmp_eq.i64 %v', b:1, ', -1');
              writeln(prr, '    %v', ovf:1, ' = and.i8 %v', isMin:1, ', %v', isM1:1);
              emitTrapIf(ovf, 4)
            end;
            r := freshReg;
            writeln(prr, '    %v', r:1, ' = div_s.i64 %v', a:1, ', %v', b:1);
            pushSlot(vkI64, r)
          end;
          opMod: begin
            b := popI64; a := popI64;
            if cfgChecks then begin
              z := freshReg;
              writeln(prr, '    %v', z:1, ' = cmp_le_s.i64 %v', b:1, ', 0');
              emitTrapIf(z, 3)
            end;
            remReg := freshReg;
            negReg := freshReg;
            adjReg := freshReg;
            r := freshReg;
            writeln(prr, '    %v', remReg:1, ' = rem_s.i64 %v', a:1, ', %v', b:1);
            writeln(prr, '    %v', negReg:1, ' = cmp_lt_s.i64 %v', remReg:1, ', 0');
            writeln(prr, '    %v', adjReg:1, ' = add.i64 %v', remReg:1, ', %v', b:1);
            writeln(prr, '    %v', r:1, ' = select.i64 %v', negReg:1, ', %v', adjReg:1, ', %v', remReg:1);
            pushSlot(vkI64, r)
          end;
          opNgi: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = neg.i64 %v', a:1);
            pushSlot(vkI64, r)
          end;
          opAbi: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = abs.i64 %v', a:1);
            pushSlot(vkI64, r)
          end;
          opSqi: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = mul.i64 %v', a:1, ', %v', a:1);
            pushSlot(vkI64, r)
          end;
          opOdd: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = and.i64 %v', a:1, ', 1');
            pushSlot(vkI64, r)
          end;
          opAnd: begin
            b := popI64; a := popI64;
            ba := freshReg; bb := freshReg; bc := freshReg; r := freshReg;
            writeln(prr, '    %v', ba:1, ' = cmp_ne.i64 %v', a:1, ', 0');
            writeln(prr, '    %v', bb:1, ' = cmp_ne.i64 %v', b:1, ', 0');
            writeln(prr, '    %v', bc:1, ' = and.i8 %v', ba:1, ', %v', bb:1);
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', bc:1);
            pushSlot(vkI64, r)
          end;
          opIor: begin
            b := popI64; a := popI64;
            ba := freshReg; bb := freshReg; bc := freshReg; r := freshReg;
            writeln(prr, '    %v', ba:1, ' = cmp_ne.i64 %v', a:1, ', 0');
            writeln(prr, '    %v', bb:1, ' = cmp_ne.i64 %v', b:1, ', 0');
            writeln(prr, '    %v', bc:1, ' = or.i8 %v', ba:1, ', %v', bb:1);
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', bc:1);
            pushSlot(vkI64, r)
          end;
          opNot: begin
            a := popI64;
            b := freshReg; r := freshReg;
            writeln(prr, '    %v', b:1, ' = cmp_eq.i64 %v', a:1, ', 0');
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', b:1);
            pushSlot(vkI64, r)
          end;
          opInci, opIncb, opIncc, opIncx: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = add.i64 %v', a:1, ', ', inQ:1);
            pushSlot(vkI64, r)
          end;
          opDeci, opDecb, opDecc, opDecx: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = sub.i64 %v', a:1, ', ', inQ:1);
            pushSlot(vkI64, r)
          end;
          opInca: begin
            a := popPtr;
            pushSlot(vkPtr, emitAddrOffset(a, inQ))
          end;
          opAdr: begin
            b := popF64; a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = fadd.f64 %v', a:1, ', %v', b:1);
            pushSlot(vkF64, r)
          end;
          opSbr: begin
            b := popF64; a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = fsub.f64 %v', a:1, ', %v', b:1);
            pushSlot(vkF64, r)
          end;
          opMpr: begin
            b := popF64; a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = fmul.f64 %v', a:1, ', %v', b:1);
            pushSlot(vkF64, r)
          end;
          opDvr: begin
            b := popF64; a := popF64;
            if cfgChecks then begin
              z := freshReg;
              writeln(prr, '    %v', z:1, ' = fcmp_oeq.f64 %v', b:1, ', 0.0');
              emitTrapIf(z, 2)
            end;
            r := freshReg;
            writeln(prr, '    %v', r:1, ' = fdiv.f64 %v', a:1, ', %v', b:1);
            pushSlot(vkF64, r)
          end;
          opNgr: begin
            a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = fneg.f64 %v', a:1);
            pushSlot(vkF64, r)
          end;
          opAbr: begin
            a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = fabs.f64 %v', a:1);
            pushSlot(vkF64, r)
          end;
          opSqr: begin
            a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = fmul.f64 %v', a:1, ', %v', a:1);
            pushSlot(vkF64, r)
          end;
          opFlt: begin
            a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = sitofp.f64 %v', a:1);
            pushSlot(vkF64, r)
          end;
          opFlo: begin
            b := popF64; a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = sitofp.f64 %v', a:1);
            pushSlot(vkF64, r);
            pushSlot(vkF64, b)
          end;
          opTrc: begin
            a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = call @__p5_trunc(%v', a:1, ')');
            pushSlot(vkI64, r)
          end;
          opRnd: begin
            a := popF64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = call @__p5_round(%v', a:1, ')');
            pushSlot(vkI64, r)
          end;

          { Indexing, memory copy, pack/unpack }
          opIxa: begin
            v := popI64;
            baseReg := popPtr;
            offReg := v;
            if inQ <> 1 then begin
              offReg := freshReg;
              writeln(prr, '    %v', offReg:1, ' = mul.i64 %v', v:1, ', ', inQ:1)
            end;
            r := freshReg;
            writeln(prr, '    %v', r:1, ' = ptr_add.i64 %v', baseReg:1, ', %v', offReg:1);
            pushSlot(vkPtr, r)
          end;
          opMov: begin
            src := popPtr; dst := popPtr;
            if inQ > 0 then
              writeln(prr, '    memmove %v', dst:1, ', %v', src:1, ', ', inQ:1, ', align 1')
          end;
          opPck: begin
            a3 := popPtr; a2 := popI64; a1 := popPtr;
            if cfgChecks then emitPackBoundsCheck(a2, inQ, inQ1);
            src := freshReg;
            writeln(prr, '    %v', src:1, ' = ptr_add.i64 %v', a1:1, ', %v', a2:1);
            if inQ > 0 then
              writeln(prr, '    memmove %v', a3:1, ', %v', src:1, ', ', inQ:1, ', align 1')
          end;
          opUpk: begin
            a3 := popI64; a2 := popPtr; a1 := popPtr;
            if cfgChecks then emitPackBoundsCheck(a3, inQ, inQ1);
            dst := freshReg;
            writeln(prr, '    %v', dst:1, ' = ptr_add.i64 %v', a2:1, ', %v', a3:1);
            if inQ > 0 then
              writeln(prr, '    memmove %v', dst:1, ', %v', a1:1, ', ', inQ:1, ', align 1')
          end;

          { 256-bit Sets }
          opSgs: begin
            v := popI64;
            pidx := -1;
            slot := allocPoolSlot(vkSet, pidx);
            writeln(prr, '    call @__p5_set_elem_p(%v', slot:1, ', %v', v:1, ')');
            pushPoolSlot(vkSet, slot, pidx)
          end;
          opRgs: begin
            b := popI64; a := popI64;
            pidx := -1;
            slot := allocPoolSlot(vkSet, pidx);
            writeln(prr, '    call @__p5_set_range_p(%v', slot:1, ', %v', a:1, ', %v', b:1, ')');
            pushPoolSlot(vkSet, slot, pidx)
          end;
          opUni: begin
            pidx := -1;
            slot := allocPoolSlot(vkSet, pidx);
            b := popSet; a := popSet;
            writeln(prr, '    call @__p5_set_union_p(%v', slot:1, ', %v', a:1, ', %v', b:1, ')');
            pushPoolSlot(vkSet, slot, pidx)
          end;
          opInt: begin
            pidx := -1;
            slot := allocPoolSlot(vkSet, pidx);
            b := popSet; a := popSet;
            writeln(prr, '    call @__p5_set_inter_p(%v', slot:1, ', %v', a:1, ', %v', b:1, ')');
            pushPoolSlot(vkSet, slot, pidx)
          end;
          opDif: begin
            pidx := -1;
            slot := allocPoolSlot(vkSet, pidx);
            b := popSet; a := popSet;
            writeln(prr, '    call @__p5_set_diff_p(%v', slot:1, ', %v', a:1, ', %v', b:1, ')');
            pushPoolSlot(vkSet, slot, pidx)
          end;
          opInn: begin
            b := popSet; a := popI64; r := freshReg;
            writeln(prr, '    %v', r:1, ' = call @__p5_set_in_p(%v', a:1, ', %v', b:1, ')');
            pushSlot(vkI64, r)
          end;

          { Comparisons }
          opEqua, opNeqa: begin
            b := popPtr; a := popPtr;
            c := freshReg; r := freshReg;
            write(prr, '    %v', c:1, ' = ');
            if inOp = opEqua then write(prr, 'cmp_eq')
            else write(prr, 'cmp_ne');
            writeln(prr, '.ptr %v', a:1, ', %v', b:1);
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', c:1);
            pushSlot(vkI64, r)
          end;
          opEqui, opEqub, opEquc,
          opNeqi, opNeqb, opNeqc,
          opGeqi, opGeqb, opGeqc,
          opGrti, opGrtb, opGrtc,
          opLeqi, opLeqb, opLeqc,
          opLesi, opLesb, opLesc: begin
            b := popI64; a := popI64;
            c := freshReg; r := freshReg;
            write(prr, '    %v', c:1, ' = ');
            if (inOp = opEqui) or (inOp = opEqub) or (inOp = opEquc) then write(prr, 'cmp_eq')
            else if (inOp = opNeqi) or (inOp = opNeqb) or (inOp = opNeqc) then write(prr, 'cmp_ne')
            else if (inOp = opGeqi) or (inOp = opGeqb) or (inOp = opGeqc) then write(prr, 'cmp_ge_s')
            else if (inOp = opGrti) or (inOp = opGrtb) or (inOp = opGrtc) then write(prr, 'cmp_gt_s')
            else if (inOp = opLeqi) or (inOp = opLeqb) or (inOp = opLeqc) then write(prr, 'cmp_le_s')
            else write(prr, 'cmp_lt_s');
            writeln(prr, '.i64 %v', a:1, ', %v', b:1);
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', c:1);
            pushSlot(vkI64, r)
          end;
          opEqur, opNeqr, opGeqr, opGrtr, opLeqr, opLesr: begin
            b := popF64; a := popF64;
            c := freshReg; r := freshReg;
            write(prr, '    %v', c:1, ' = ');
            if inOp = opEqur then write(prr, 'fcmp_oeq')
            else if inOp = opNeqr then write(prr, 'fcmp_une')
            else if inOp = opGeqr then write(prr, 'fcmp_oge')
            else if inOp = opGrtr then write(prr, 'fcmp_ogt')
            else if inOp = opLeqr then write(prr, 'fcmp_ole')
            else write(prr, 'fcmp_olt');
            writeln(prr, '.f64 %v', a:1, ', %v', b:1);
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', c:1);
            pushSlot(vkI64, r)
          end;
          opEqus, opNeqs, opGeqs, opLeqs: begin
            b := popSet; a := popSet; r := freshReg;
            write(prr, '    %v', r:1, ' = call @');
            if inOp = opEqus then write(prr, '__p5_set_eq_p')
            else if inOp = opNeqs then write(prr, '__p5_set_ne_p')
            else if inOp = opGeqs then write(prr, '__p5_set_ge_p')
            else write(prr, '__p5_set_le_p');
            writeln(prr, '(%v', a:1, ', %v', b:1, ')');
            pushSlot(vkI64, r)
          end;
          opGrts, opLess: begin
            writeln(prr, '    call @__p5_trap_code(0)');
            writeln(prr, '    trap');
            emBlkTerm := true
          end;
          opEqum, opNeqm, opGeqm, opGrtm, opLeqm, opLesm: begin
            b := popPtr; a := popPtr;
            d := freshReg; c := freshReg; r := freshReg;
            writeln(prr, '    %v', d:1, ' = call @__p5_cmp_mem(%v', a:1, ', %v', b:1, ', ', inQ:1, ')');
            write(prr, '    %v', c:1, ' = ');
            if inOp = opEqum then write(prr, 'cmp_eq')
            else if inOp = opNeqm then write(prr, 'cmp_ne')
            else if inOp = opGeqm then write(prr, 'cmp_ge_s')
            else if inOp = opGrtm then write(prr, 'cmp_gt_s')
            else if inOp = opLeqm then write(prr, 'cmp_le_s')
            else write(prr, 'cmp_lt_s');
            writeln(prr, '.i64 %v', d:1, ', 0');
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', c:1);
            pushSlot(vkI64, r)
          end;

          { Stack manipulation }
          opDmp:
            popRaw(sTmp);
          opSwp: begin
            popRaw(sTop);
            popRaw(sSec);
            emStk[emSp] := sTop; emSp := emSp + 1;
            emStk[emSp] := sSec; emSp := emSp + 1
          end;
          opDupi, opDupa, opDupr, opDups, opDupb, opDupc: begin
            peekSlot(0, sTmp);
            if sTmp.kind = vkSet then begin
              pidx := -1;
              nslot := allocPoolSlot(vkSet, pidx);
              writeln(prr, '    memcpy %v', nslot:1, ', %v', sTmp.reg:1, ', 32, align 8');
              pushPoolSlot(vkSet, nslot, pidx)
            end else if sTmp.kind = vkProc then begin
              pidx := -1;
              nslot := allocPoolSlot(vkProc, pidx);
              writeln(prr, '    memcpy %v', nslot:1, ', %v', sTmp.reg:1, ', 16, align 8');
              pushPoolSlot(vkProc, nslot, pidx)
            end else if sTmp.kind = vkRetbuf then begin
              pidx := -1;
              nslot := allocPoolSlot(vkRetbuf, pidx);
              writeln(prr, '    memcpy %v', nslot:1, ', %v', sTmp.reg:1, ', 8, align 8');
              pushPoolSlot(vkRetbuf, nslot, pidx)
            end else begin
              if emSp >= maxVstk then dieCode(44);
              emStk[emSp] := sTmp;
              emSp := emSp + 1
            end
          end;

          { Control flow }
          opUjp: begin
            if (emSp > 0) and emHasSpills then emitSpillStack;
            writeln(prr, '    jmp L', inLbl:1);
            emBlkTerm := true
          end;
          opFjp: begin
            v := popI64;
            if (emSp > 0) and emHasSpills then emitSpillStack;
            c := freshReg;
            fall := freshBlk;
            writeln(prr, '    %v', c:1, ' = cmp_eq.i64 %v', v:1, ', 0');
            writeln(prr, '    br %v', c:1, ', L', inLbl:1, ', B', fall:1);
            writeln(prr, 'B', fall:1, ':')
          end;
          opTjp: begin
            v := popI64;
            if (emSp > 0) and emHasSpills then emitSpillStack;
            c := freshReg;
            fall := freshBlk;
            writeln(prr, '    %v', c:1, ' = cmp_ne.i64 %v', v:1, ', 0');
            writeln(prr, '    br %v', c:1, ', L', inLbl:1, ', B', fall:1);
            writeln(prr, 'B', fall:1, ':')
          end;
          opUjc: begin
            writeln(prr, '    call @__p5_trap_code(5)');
            writeln(prr, '    trap');
            emBlkTerm := true
          end;
          opXjp: begin
            v := popI64;
            if (emSp > 0) and emHasSpills then emitSpillStack;
            ujcBlk := freshBlk;
            tidx := lblGetCodeInst(inLbl);
            writeln(prr, '    switch.i64 %v', v:1, ', UJC', ujcBlk:1);
            if tidx >= 0 then begin
              ci := 0;
              k := tidx + 1;
              done := false;
              while (k < endIdx) and (not done) do begin
                if instChunks[k div instChunkSz]^[k mod instChunkSz].inXjpTable then begin
                  if instChunks[k div instChunkSz]^[k mod instChunkSz].op = opUjp then
                    writeln(prr, '        .case ', ci:1, ', L',
                            instChunks[k div instChunkSz]^[k mod instChunkSz].lbl:1);
                  k := k + 1;
                  ci := ci + 1
                end else
                  done := true
              end
            end;
            writeln(prr, '    .endswitch');
            writeln(prr, 'UJC', ujcBlk:1, ':');
            writeln(prr, '    call @__p5_trap_code(5)');
            writeln(prr, '    trap');
            emBlkTerm := true
          end;
          opIpj: begin
            tf := emitBasePtr(inP);
            exn := freshReg;
            writeln(prr, '    %v', exn:1, ' = call @__p5_ipj_make(%v', tf:1, ', ', inLbl:1, ')');
            writeln(prr, '    resume %v', exn:1);
            emBlkTerm := true
          end;
          opStp: begin
            writeln(prr, '    ret');
            emBlkTerm := true
          end;

          { Calls & procedural parameters }
          opLpa: begin
            sl := emitBasePtr(inP);
            fn := freshReg;
            pidx := -1;
            slot := allocPoolSlot(vkProc, pidx);
            slDst := emitAddrOffset(slot, 8);
            writeln(prr, '    %v', fn:1, ' = addr @p5_L', inLbl:1);
            writeln(prr, '    store.ptr %v', fn:1, ', %v', slot:1, ', align 8');
            writeln(prr, '    store.ptr %v', sl:1, ', %v', slDst:1, ', align 8');
            pushPoolSlot(vkProc, slot, pidx)
          end;
          opLip: begin
            baseReg := emitBasePtr(inP);
            src := emitAddrOffset(baseReg, inQ);
            pidx := -1;
            slot := allocPoolSlot(vkProc, pidx);
            writeln(prr, '    memcpy %v', slot:1, ', %v', src:1, ', 16, align 1');
            pushPoolSlot(vkProc, slot, pidx)
          end;
          opMst: begin
            if emMstSp >= maxMst then dieCode(45);
            sl := emitBasePtr(inP);
            if lblHasConst(inLbl) then v := lblGetConst(inLbl)
            else v := 0;
            emMst[emMstSp].slReg := sl;
            emMst[emMstSp].resSize := v;
            emMstSp := emMstSp + 1
          end;
          opCup: begin
            if emMstSp <= 0 then dieCode(46);
            emMstSp := emMstSp - 1;
            me := emMst[emMstSp];
            emitPackCallArgs(inP);
            if procChunks[pc]^[po].hasIpjTarget then begin
              cont := freshBlk;
              writeln(prr, '    invoke @p5_L', inLbl:1, '(%v', me.slReg:1, ', %v', emCallArgsReg:1,
                      ', ', inP:1, ', %v', emCupRetReg:1, '), then C', cont:1, ', unwind ipj_lpad(exn)');
              writeln(prr, 'C', cont:1, ':')
            end else begin
              writeln(prr, '    call @p5_L', inLbl:1, '(%v', me.slReg:1, ', %v', emCallArgsReg:1,
                      ', ', inP:1, ', %v', emCupRetReg:1, ')')
            end;
            if me.resSize > 0 then begin
              callee := findProcByEntry(inLbl);
              if callee >= 0 then
                rk := procChunks[callee div procChunkSz]^[callee mod procChunkSz].retK
              else
                rk := retI64;
              if rk = retF64 then begin
                r := freshReg;
                writeln(prr, '    %v', r:1, ' = load.f64 %v', emCupRetReg:1, ', align 8');
                pushSlot(vkF64, r)
              end else if rk = retPtr then begin
                r := freshReg;
                writeln(prr, '    %v', r:1, ' = load.ptr %v', emCupRetReg:1, ', align 8');
                pushSlot(vkPtr, r)
              end else begin
                r := freshReg;
                writeln(prr, '    %v', r:1, ' = load.i64 %v', emCupRetReg:1, ', align 8');
                pushSlot(vkI64, r)
              end
            end
          end;
          opCip: begin
            if emMstSp <= 0 then dieCode(47);
            emMstSp := emMstSp - 1;
            me := emMst[emMstSp];
            desc := popPtr;
            fnPtr := freshReg;
            slAddr := emitAddrOffset(desc, 8);
            slPtr := freshReg;
            writeln(prr, '    %v', fnPtr:1, ' = load.ptr %v', desc:1, ', align 1');
            writeln(prr, '    %v', slPtr:1, ' = load.ptr %v', slAddr:1, ', align 1');
            emitPackCallArgs(inQ);
            pidx := -1;
            if me.resSize > 0 then
              rslot := allocPoolSlot(vkRetbuf, pidx)
            else begin
              rslot := freshReg;
              writeln(prr, '    %v', rslot:1, ' = const.ptr null')
            end;
            if procChunks[pc]^[po].hasIpjTarget then begin
              cont := freshBlk;
              writeln(prr, '    invoke_indirect @sig_p5_proc, %v', fnPtr:1, '(%v', slPtr:1,
                      ', %v', emCallArgsReg:1, ', ', inQ:1, ', %v', rslot:1,
                      '), then C', cont:1, ', unwind ipj_lpad(exn)');
              writeln(prr, 'C', cont:1, ':')
            end else begin
              writeln(prr, '    call_indirect @sig_p5_proc, %v', fnPtr:1, '(%v', slPtr:1,
                      ', %v', emCallArgsReg:1, ', ', inQ:1, ', %v', rslot:1, ')')
            end;
            if me.resSize > 0 then
              pushPoolSlot(vkRetbuf, rslot, pidx)
          end;
          opCsp:
            emitCsp(inCsp);

          { Returns }
          opRetp: begin
            writeln(prr, '    ret');
            emBlkTerm := true
          end;
          opReti: begin
            v := freshReg;
            writeln(prr, '    %v', v:1, ' = load.i64 %v', emMpReg:1, ', align 8');
            writeln(prr, '    store.i64 %v', v:1, ', %ret_out, align 8');
            writeln(prr, '    ret');
            emBlkTerm := true
          end;
          opRetr: begin
            v := freshReg;
            writeln(prr, '    %v', v:1, ' = load.f64 %v', emMpReg:1, ', align 8');
            writeln(prr, '    store.f64 %v', v:1, ', %ret_out, align 8');
            writeln(prr, '    ret');
            emBlkTerm := true
          end;
          opReta: begin
            v := freshReg;
            writeln(prr, '    %v', v:1, ' = load.ptr %v', emMpReg:1, ', align 8');
            writeln(prr, '    store.ptr %v', v:1, ', %ret_out, align 8');
            writeln(prr, '    ret');
            emBlkTerm := true
          end;
          opRetb, opRetc, opRetx: begin
            b := freshReg; v := freshReg;
            writeln(prr, '    %v', b:1, ' = load.i8 %v', emMpReg:1, ', align 1');
            writeln(prr, '    %v', v:1, ' = zext.i64 %v', b:1);
            writeln(prr, '    store.i64 %v', v:1, ', %ret_out, align 8');
            writeln(prr, '    ret');
            emBlkTerm := true
          end;

          { Runtime Checks }
          opChki, opChkb, opChkc, opChkx: begin
            if cfgChecks then begin
              peekSlot(0, sTmp);
              v := slotAsI64(sTmp);
              emitRangeCheck(v, inQ, inQ1)
            end
          end;
          opChka, opCkla: begin
            if cfgChecks and (inQ <> 0) then begin
              peekSlot(0, sTmp);
              a := slotAsPtr(sTmp);
              c := freshReg;
              writeln(prr, '    %v', c:1, ' = cmp_eq.ptr %v', a:1, ', null');
              emitTrapIf(c, 6)
            end
          end;
          opChks: begin
            if cfgChecks then begin
              peekSlot(0, sTmp);
              a := slotAsSet(sTmp);
              writeln(prr, '    call @__p5_set_chk_p(%v', a:1, ', ', inQ:1, ', ', inQ1:1, ')')
            end
          end;
          opCks:
            pushI64Const(0);
          opCkvi, opCkvx, opCkvb, opCkvc: begin
            acc := popI64;
            tag := popI64;
            pushSlot(vkI64, tag);
            eqReg := freshReg; nzReg := freshReg; okReg := freshReg; r := freshReg;
            writeln(prr, '    %v', eqReg:1, ' = cmp_eq.i64 %v', tag:1, ', ', inQ:1);
            writeln(prr, '    %v', nzReg:1, ' = cmp_ne.i64 %v', acc:1, ', 0');
            writeln(prr, '    %v', okReg:1, ' = or.i8 %v', eqReg:1, ', %v', nzReg:1);
            writeln(prr, '    %v', r:1, ' = zext.i64 %v', okReg:1);
            pushSlot(vkI64, r)
          end;
          opCke: begin
            okReg := popI64;
            v := popI64;
            if cfgChecks then begin
              z := freshReg;
              writeln(prr, '    %v', z:1, ' = cmp_eq.i64 %v', okReg:1, ', 0');
              emitTrapIf(z, 8)
            end
          end;
          opCta: begin
            if cfgChecks then begin
              peekSlot(0, sTmp);
              v := slotAsI64(sTmp);
              peekSlot(1, sTmp);
              a := slotAsPtr(sTmp);
              vt := freshReg;
              writeln(prr, '    %v', vt:1, ' = addr @p5_vtab_', inLbl:1);
              writeln(prr, '    call @__p5_cta(%v', a:1, ', ', inQ:1, ', ', inQ1:1,
                      ', %v', v:1, ', %v', vt:1, ')')
            end
          end;
          opCtp: begin
            if cfgChecks then begin
              peekSlot(0, sTmp);
              a := slotAsPtr(sTmp);
              writeln(prr, '    call @__p5_ctp(%v', a:1, ')')
            end
          end;
          opIvti, opIvtx, opIvtb, opIvtc: begin
            if cfgChecks then begin
              vtIdx := findVtab(inLbl);
              if vtIdx >= 0 then begin
                c := vtIdx div vtabChunkSz;
                o := vtIdx mod vtabChunkSz;
                if vtabChunks[c]^[o].cnt >= 2 then begin
                  v := getVval(vtabChunks[c]^[o].off);
                  if v > 0 then begin
                    lo := getVval(vtabChunks[c]^[o].off + 1);
                    hi := lo + v - 1;
                    peekSlot(0, sTmp);
                    a := slotAsI64(sTmp);
                    emitRangeCheck(a, lo, hi)
                  end
                end
              end
            end
          end
        end
      end
    end
  end;

  if not emBlkTerm then
    writeln(prr, '    ret');

  if procChunks[pc]^[po].hasIpjTarget then begin
    writeln(prr, 'ipj_lpad (%exn: ptr):');
    tf := freshReg;
    mine := freshReg;
    writeln(prr, '    %v', tf:1, ' = call @__p5_ipj_frame(%exn)');
    writeln(prr, '    %v', mine:1, ' = cmp_eq.ptr %v', tf:1, ', %v', emMpReg:1);
    writeln(prr, '    br %v', mine:1, ', ipj_disp, ipj_rethrow');
    writeln(prr, 'ipj_disp:');
    lid := freshReg;
    writeln(prr, '    %v', lid:1, ' = call @__p5_ipj_label(%exn)');
    writeln(prr, '    switch.i64 %v', lid:1, ', ipj_rethrow');
    ipjCur := procChunks[pc]^[po].ipjHead;
    while ipjCur <> nil do begin
      writeln(prr, '        .case ', ipjCur^.lbl:1, ', L', ipjCur^.lbl:1);
      ipjCur := ipjCur^.next
    end;
    writeln(prr, '    .endswitch');
    writeln(prr, 'ipj_rethrow:');
    writeln(prr, '    resume %exn')
  end;

  writeln(prr, '.endproc');
  writeln(prr)
end;

procedure emitSetHexWord(s: P5Set; wordIdx: integer);
var nib, base, val: integer;
begin
  write(prr, '0x');
  for nib := 15 downto 0 do begin
    base := wordIdx * 64 + nib * 4;
    val := 0;
    if base in s then val := val + 1;
    if (base + 1) in s then val := val + 2;
    if (base + 2) in s then val := val + 4;
    if (base + 3) in s then val := val + 8;
    write(prr, hexChars[val])
  end
end;

procedure emitPirModule;
var i, j, gsz, c, o, slen, soff, n, bval, vcnt, voff, vlbl: integer;
    sv: P5Set;
begin
  writeln(prr, '; Generated by p5-pir (Pascal-P5 ISO/IEC 7185 -> PIR v1.0.0 HIR)');
  if cfgTargetLen > 0 then begin
    write(prr, '.target "');
    for i := 1 to cfgTargetLen do write(prr, cfgTarget[i]);
    writeln(prr, '"')
  end;
  writeln(prr);
  write(prr, '.sig @sig_p5_proc (ptr, ptr noalias, i64, ptr noalias) : void, cc "internal"');
  if not modHasAnyIpj then write(prr, ', nounwind');
  writeln(prr);
  writeln(prr);

  { Runtime extern declarations }
  writeln(prr, '.proc extern @__p5_init (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_fini () : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_trap_code (%p0: i64) : void, cc "c", noreturn, nounwind');
  writeln(prr, '.proc extern @__p5_ipj_make (%p0: ptr, %p1: i64) : ptr, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_ipj_frame (%p0: ptr) : ptr, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_ipj_label (%p0: ptr) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_cmp_mem (%p0: ptr, %p1: ptr, %p2: i64) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_new (%p0: i64) : ptr, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_nwl (%p0: i64, %p1: i64, %p2: ptr) : ptr, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_dsp (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_dsl (%p0: ptr, %p1: i64, %p2: i64, %p3: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_cta (%p0: ptr, %p1: i64, %p2: i64, %p3: i64, %p4: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_ctp (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_set_elem_p (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_set_range_p (%p0: ptr, %p1: i64, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_set_union_p (%p0: ptr, %p1: ptr, %p2: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_set_inter_p (%p0: ptr, %p1: ptr, %p2: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_set_diff_p (%p0: ptr, %p1: ptr, %p2: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_set_in_p (%p0: i64, %p1: ptr) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_set_eq_p (%p0: ptr, %p1: ptr) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_set_ne_p (%p0: ptr, %p1: ptr) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_set_le_p (%p0: ptr, %p1: ptr) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_set_ge_p (%p0: ptr, %p1: ptr) : i64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_set_chk_p (%p0: ptr, %p1: i64, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rsf (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rwf (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_get (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_put (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_fbv (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_eof (%p0: ptr) : i64, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_eln (%p0: ptr) : i64, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rln (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wln (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_pag (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wri (%p0: ptr, %p1: i64, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wrc (%p0: ptr, %p1: i64, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wrb (%p0: ptr, %p1: i64, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wrs (%p0: ptr, %p1: ptr, %p2: i64, %p3: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wrr (%p0: ptr, %p1: f64, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wrf (%p0: ptr, %p1: f64, %p2: i64, %p3: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rdi (%p0: ptr, %p1: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rib (%p0: ptr, %p1: ptr, %p2: i64, %p3: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rdr (%p0: ptr, %p1: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rdc (%p0: ptr, %p1: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rcb (%p0: ptr, %p1: ptr, %p2: i64, %p3: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rsb (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rwb (%p0: ptr) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_gbf (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_pbf (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_fvb (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_efb (%p0: ptr) : i64, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wbf (%p0: ptr, %p1: ptr, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wbi (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wbx (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wbr (%p0: ptr, %p1: f64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wbc (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_wbb (%p0: ptr, %p1: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rbf (%p0: ptr, %p1: ptr, %p2: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_rbr (%p0: ptr, %p1: ptr, %p2: i64, %p3: i64, %p4: i64) : void, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_sin (%p0: f64) : f64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_cos (%p0: f64) : f64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_exp (%p0: f64) : f64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_log (%p0: f64) : f64, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_sqt (%p0: f64) : f64, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_atn (%p0: f64) : f64, cc "c", readonly, nounwind');
  writeln(prr, '.proc extern @__p5_round (%p0: f64) : i64, cc "c", nounwind');
  writeln(prr, '.proc extern @__p5_trunc (%p0: f64) : i64, cc "c", nounwind');
  writeln(prr);

  { Globals data }
  if modGbsiz > 8 then gsz := modGbsiz else gsz := 8;
  gsz := ((gsz + 7) div 8) * 8;
  writeln(prr, '.data @p5_globals, array(', gsz:1, ', i8), align 8');
  writeln(prr, '    .zero ', gsz:1);
  writeln(prr, '.enddata');
  writeln(prr);

  { String constants (.rodata) }
  for i := 0 to nStrings - 1 do begin
    c := i div strChunkSz;
    o := i mod strChunkSz;
    soff := strChunks[c]^[o].off;
    slen := strChunks[c]^[o].len;
    if slen > 0 then n := slen else n := 1;
    writeln(prr, '.rodata @p5_str_', i:1, ', align 1');
    write(prr, '    .i8 ');
    for j := 0 to n - 1 do begin
      if j > 0 then write(prr, ', ');
      if j < slen then bval := ord(getByte(soff + j))
      else bval := 0;
      write(prr, bval:1)
    end;
    writeln(prr);
    writeln(prr, '.enddata')
  end;
  if nStrings > 0 then writeln(prr);

  { Set constants (.rodata) }
  for i := 0 to nSetConsts - 1 do begin
    sv := setChunks[i div setChunkSz]^[i mod setChunkSz];
    writeln(prr, '.rodata @p5_set_', i:1, ', align 8');
    write(prr, '    .i64 ');
    emitSetHexWord(sv, 0);
    write(prr, ', ');
    emitSetHexWord(sv, 1);
    write(prr, ', ');
    emitSetHexWord(sv, 2);
    write(prr, ', ');
    emitSetHexWord(sv, 3);
    writeln(prr);
    writeln(prr, '.enddata')
  end;
  if nSetConsts > 0 then writeln(prr);

  { Variant logical tables (.rodata) }
  for i := 0 to nVtabs - 1 do begin
    c := i div vtabChunkSz;
    o := i mod vtabChunkSz;
    vlbl := vtabChunks[c]^[o].lbl;
    voff := vtabChunks[c]^[o].off;
    vcnt := vtabChunks[c]^[o].cnt;
    writeln(prr, '.rodata @p5_vtab_', vlbl:1, ', align 8');
    write(prr, '    .i64 ');
    for j := 0 to vcnt - 1 do begin
      if j > 0 then write(prr, ', ');
      write(prr, getVval(voff + j):1)
    end;
    writeln(prr);
    writeln(prr, '.enddata')
  end;
  if nVtabs > 0 then writeln(prr);

  { Emit every P5 procedure }
  for i := 0 to nProcs - 1 do
    emitProc(i);

  { Emit C @main entrypoint }
  writeln(prr, '.proc export @main () : i32, cc "c"');
  writeln(prr, 'entry:');
  writeln(prr, '    %g = addr @p5_globals');
  writeln(prr, '    call @__p5_init(%g, ', gsz:1, ')');
  if modMainEntryLabel >= 0 then begin
    writeln(prr, '    %null_p = const.ptr null');
    writeln(prr, '    call @p5_L', modMainEntryLabel:1, '(%null_p, %null_p, 0, %null_p)')
  end;
  writeln(prr, '    call @__p5_fini()');
  writeln(prr, '    ret 0');
  writeln(prr, '.endproc')
end;

{ ========================================================================= }
{ Main Program                                                              }
{ ========================================================================= }

begin
  initGlobals;
  readConfig;
  reset(prd);
  parseP5File;
  analyzeModule;
  if cfgBigEndian then analyzeCupByteParams;
  rewrite(prr);
  emitPirModule;

  99:
end.
