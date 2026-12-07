(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Stage-0 Modula-2 (PIM4) -> PIR v1.0.0 HIR bootstrap compiler. *)
(* Written in the boot/m2.pml bootstrap subset. *)
(* CLI: m2_s0 [--target=<triple>] [-I <dir>]... <Main.MOD> -o <out.pir> *)

MODULE M2Stage0;

(* ========================================================================= *)
(* External C Runtime Declarations                                           *)
(* ========================================================================= *)

PROCEDURE c_fopen(path, mode: PCHAR): ADDRESS; EXTERNAL "fopen";
PROCEDURE c_fseek(fp: ADDRESS; off: LONGINT; whence: INTEGER): INTEGER; EXTERNAL "fseek";
PROCEDURE c_ftell(fp: ADDRESS): LONGINT; EXTERNAL "ftell";
PROCEDURE c_fread(buf: ADDRESS; sz, cnt: LONGINT; fp: ADDRESS): LONGINT; EXTERNAL "fread";
PROCEDURE c_fwrite(buf: ADDRESS; sz, cnt: LONGINT; fp: ADDRESS): LONGINT; EXTERNAL "fwrite";
PROCEDURE c_fclose(fp: ADDRESS): INTEGER; EXTERNAL "fclose";
PROCEDURE c_fprintf(fp: ADDRESS; fmt: PCHAR): INTEGER; EXTERNAL "fprintf" VARARGS;
PROCEDURE c_snprintf(buf: PCHAR; cap: LONGINT; fmt: PCHAR): INTEGER; EXTERNAL "snprintf" VARARGS;
PROCEDURE c_fdopen(fd: INTEGER; mode: PCHAR): ADDRESS; EXTERNAL "fdopen";
PROCEDURE c_malloc(sz: LONGINT): ADDRESS; EXTERNAL "malloc";
PROCEDURE c_calloc(n, sz: LONGINT): ADDRESS; EXTERNAL "calloc";
PROCEDURE c_realloc(p: ADDRESS; sz: LONGINT): ADDRESS; EXTERNAL "realloc";
PROCEDURE c_memcpy(dst, src: ADDRESS; n: LONGINT): ADDRESS; EXTERNAL "memcpy";
PROCEDURE c_strlen(s: PCHAR): LONGINT; EXTERNAL "strlen";
PROCEDURE c_strcmp(a, b: PCHAR): INTEGER; EXTERNAL "strcmp";
PROCEDURE c_strtod(s: PCHAR; endp: ADDRESS): LONGREAL; EXTERNAL "strtod";
PROCEDURE c_exit(code: INTEGER); EXTERNAL "exit";

(* ========================================================================= *)
(* Constants & Token / Type / Symbol Kinds                                   *)
(* ========================================================================= *)

CONST
  SEEK_SET = 0;
  SEEK_END = 2;

  MAX_STR_POOL  = 4194304;
  MAX_MODS      = 64;
  MAX_TYPES     = 4096;
  MAX_FIELDS    = 8192;
  MAX_PARAMS    = 8192;
  MAX_SYMS      = 16384;
  MAX_SCOPES    = 1024;
  MAX_PATHS     = 32;
  MAX_STRLITS   = 4096;
  MAX_SIGS      = 256;
  MAX_EXTS      = 512;
  MAX_WITH      = 16;
  MAX_LOOPS     = 32;
  MAX_CASES     = 256;
  MAX_CALL_ARGS = 48;
  MAX_FWD_PTRS  = 256;

  (* Token kinds *)
  TK_EOF        = 0;
  TK_IDENT      = 1;
  TK_INT        = 2;
  TK_LONGINT    = 3;
  TK_CHAR       = 4;
  TK_REAL       = 5;
  TK_LONGREAL   = 6;
  TK_STR        = 7;

  TK_PLUS       = 10;
  TK_MINUS      = 11;
  TK_STAR       = 12;
  TK_SLASH      = 13;
  TK_EQ         = 14;
  TK_NE         = 15;
  TK_LT         = 16;
  TK_LE         = 17;
  TK_GT         = 18;
  TK_GE         = 19;
  TK_LPAREN     = 20;
  TK_RPAREN     = 21;
  TK_LBRACK     = 22;
  TK_RBRACK     = 23;
  TK_LBRACE     = 24;
  TK_RBRACE     = 25;
  TK_CARET      = 26;
  TK_DOT        = 27;
  TK_DOTDOT     = 28;
  TK_COMMA      = 29;
  TK_COLON      = 30;
  TK_SEMI       = 31;
  TK_ASSIGN     = 32;
  TK_BAR        = 33;

  TK_AND        = 40;
  TK_ARRAY      = 41;
  TK_BEGIN      = 42;
  TK_BY         = 43;
  TK_CASE       = 44;
  TK_CONST      = 45;
  TK_DEFINITION = 46;
  TK_DIV        = 47;
  TK_DO         = 48;
  TK_ELSE       = 49;
  TK_ELSIF      = 50;
  TK_END        = 51;
  TK_EXIT       = 52;
  TK_EXPORT     = 53;
  TK_FOR        = 54;
  TK_FORWARD    = 55;
  TK_FROM       = 56;
  TK_IF         = 57;
  TK_IMPLEMENTATION = 58;
  TK_IMPORT     = 59;
  TK_IN         = 60;
  TK_LOOP       = 61;
  TK_MOD        = 62;
  TK_MODULE     = 63;
  TK_NOT        = 64;
  TK_OF         = 65;
  TK_OR         = 66;
  TK_POINTER    = 67;
  TK_PROCEDURE  = 68;
  TK_QUALIFIED  = 69;
  TK_RECORD     = 70;
  TK_REPEAT     = 71;
  TK_RETURN     = 72;
  TK_SET        = 73;
  TK_THEN       = 74;
  TK_TO         = 75;
  TK_TYPE       = 76;
  TK_UNTIL      = 77;
  TK_VAR        = 78;
  TK_WHILE      = 79;
  TK_WITH       = 80;

  (* Type kinds *)
  TY_VOID       = 0;
  TY_BOOL       = 1;
  TY_CHAR       = 2;
  TY_BYTE       = 3;
  TY_ENUM       = 4;
  TY_INT        = 5;   (* i16 *)
  TY_WORD       = 6;   (* i16 *)
  TY_SET        = 7;   (* i16 *)
  TY_LONGINT    = 8;   (* i32 *)
  TY_LONGCARD   = 9;   (* i32 *)
  TY_REAL       = 10;  (* f32 *)
  TY_LONGREAL   = 11;  (* f64 *)
  TY_PTR        = 12;  (* ptr *)
  TY_ADDR       = 13;  (* ptr / iptr *)
  TY_PROC       = 14;  (* ptr *)
  TY_OPAQUE     = 15;  (* ptr *)
  TY_RANGE      = 16;
  TY_ARRAY      = 17;
  TY_DYNARR     = 18;
  TY_RECORD     = 19;
  TY_STRING     = 20;

  (* Symbol kinds *)
  SK_CONST      = 1;
  SK_TYPE       = 2;
  SK_VAR        = 3;
  SK_PARAM      = 4;
  SK_PROC       = 5;
  SK_MOD        = 6;
  SK_STD        = 7;
  SK_FIELD      = 8;

  (* Standard proc IDs *)
  STD_ABS       = 1;
  STD_ADR       = 2;
  STD_CAP       = 3;
  STD_CHR       = 4;
  STD_DEC       = 5;
  STD_EXCL      = 6;
  STD_FLOAT     = 7;
  STD_FLOATD    = 8;
  STD_HALT      = 9;
  STD_HIGH      = 10;
  STD_INC       = 11;
  STD_INCL      = 12;
  STD_LONG      = 13;
  STD_MAX       = 14;
  STD_MIN       = 15;
  STD_ODD       = 16;
  STD_ORD       = 17;
  STD_SHORT     = 18;
  STD_SIZE      = 19;
  STD_TSIZE     = 20;
  STD_TRUNC     = 21;
  STD_TRUNCD    = 22;
  STD_VAL       = 23;
  STD_SQRT      = 24;
  STD_ENTIER    = 25;
  STD_ROUND     = 26;
  STD_ASH       = 27;
  STD_LSH       = 28;
  STD_ROT       = 29;
  STD_MSK       = 30;

  (* Value / Expression kinds *)
  VK_NONE       = 0;
  VK_CONST      = 1;
  VK_REG        = 2;
  VK_VAR        = 3;  (* lvalue: address in ptrReg *)
  VK_PROC       = 4;
  VK_STD        = 5;
  VK_TYPE       = 6;

TYPE
  TypeRec = RECORD
    kind:     INTEGER;
    size:     INTEGER;
    align:    INTEGER;
    baseTy:   INTEGER;  (* Range base, Ptr target, Array elem, Set base, Proc ret *)
    idxTy:    INTEGER;  (* Array index type *)
    lo:       INTEGER;  (* Range min *)
    hi:       INTEGER;  (* Range max / Enum count-1 *)
    fldStart: INTEGER;
    fldCount: INTEGER;
    parStart: INTEGER;
    parCount: INTEGER;
    symIdx:   INTEGER;  (* Type symbol index if named *)
  END;

  FieldRec = RECORD
    nameOff:  INTEGER;
    ty:       INTEGER;
    offset:   INTEGER;
  END;

  ParamRec = RECORD
    nameOff:  INTEGER;
    ty:       INTEGER;
    isVar:    INTEGER;
  END;

  SymRec = RECORD
    nameOff:  INTEGER;
    kind:     INTEGER;
    ty:       INTEGER;
    modIdx:   INTEGER;
    lev:      INTEGER;
    offset:   INTEGER;
    isVar:    INTEGER;
    isExp:    INTEGER;
    isFwd:    INTEGER;
    isDef:    INTEGER;
    procNum:  INTEGER;
    cInt:     LONGINT;
    cFlt:     LONGREAL;
    cStrId:   INTEGER;
    cStrLen:  INTEGER;
    parStart: INTEGER;
    parCount: INTEGER;
    next:     INTEGER;
  END;

  ScopeRec = RECORD
    parent:   INTEGER;
    firstSym: INTEGER;
    lastSym:  INTEGER;
    isMod:    INTEGER;
    withSlot: INTEGER;
    withTy:   INTEGER;
  END;

  ModRec = RECORD
    nameOff:  INTEGER;
    scopeIdx: INTEGER;
    dataSize: INTEGER;
    loaded:   INTEGER;   (* 0=none, 1=loading, 2=done *)
    hasImpl:  INTEGER;
    isMain:   INTEGER;
    isExtern: INTEGER;   (* TRUE for M2RT: no .MOD file *)
    impStart: INTEGER;
    impCount: INTEGER;
  END;

  ValRec = RECORD
    kind:     INTEGER;
    ty:       INTEGER;
    reg:      INTEGER;
    ptrReg:   INTEGER;
    slotReg:  INTEGER;  (* for open array: address of descriptor slot *)
    isDynArr: INTEGER;
    cInt:     LONGINT;
    cFlt:     LONGREAL;
    cStrId:   INTEGER;
    cStrLen:  INTEGER;
    symIdx:   INTEGER;
    condSlot: INTEGER;
    skipLbl:  INTEGER;
  END;

  CaseArmRec = RECORD
    lo:       INTEGER;
    hi:       INTEGER;
    lbl:      INTEGER;
  END;

  FwdPtrRec = RECORD
    ptrTy:    INTEGER;
    nameOff:  INTEGER;
    scopeIdx: INTEGER;
  END;

  OutBuf = RECORD
    data:     PCHAR;
    len:      LONGINT;
    cap:      LONGINT;
  END;

  (* Saved lexer/parser state for recursive module loading *)
  LexState = RECORD
    src:      PCHAR;
    srcLen:   LONGINT;
    pos:      LONGINT;
    line:     INTEGER;
    col:      INTEGER;
    fileOff:  INTEGER;
    tok:      INTEGER;
    tokOff:   INTEGER;
    tokLen:   INTEGER;
    tokInt:   LONGINT;
    tokFlt:   LONGREAL;
    tokChar:  INTEGER;
  END;

(* ========================================================================= *)
(* Global State                                                              *)
(* ========================================================================= *)

VAR
  gStderr:     ADDRESS;
  gTarget:     ARRAY [0..127] OF CHAR;
  gPtrSize:    INTEGER;
  gOutPath:    ARRAY [0..511] OF CHAR;
  gInPath:     ARRAY [0..511] OF CHAR;
  gPaths:      ARRAY [0..MAX_PATHS-1] OF INTEGER;
  gPathCount:  INTEGER;

  (* String pool *)
  gStrPool:    PCHAR;
  gStrLen:     INTEGER;

  (* Pools *)
  gTypes:      ARRAY [0..MAX_TYPES-1] OF TypeRec;
  gTypeCount:  INTEGER;
  gFields:     ARRAY [0..MAX_FIELDS-1] OF FieldRec;
  gFieldCount: INTEGER;
  gParams:     ARRAY [0..MAX_PARAMS-1] OF ParamRec;
  gParamCount: INTEGER;
  gSyms:       ARRAY [0..MAX_SYMS-1] OF SymRec;
  gSymCount:   INTEGER;
  gScopes:     ARRAY [0..MAX_SCOPES-1] OF ScopeRec;
  gScopeCount: INTEGER;
  gMods:       ARRAY [0..MAX_MODS-1] OF ModRec;
  gModCount:   INTEGER;
  gModOrder:   ARRAY [0..MAX_MODS-1] OF INTEGER;
  gModOrdCnt:  INTEGER;
  gModImps:    ARRAY [0..4095] OF INTEGER;
  gModImpCnt:  INTEGER;

  (* Built-in type indices *)
  tyVoid, tyBool, tyChar, tyByte, tyInt, tyCard, tyWord, tyBitset: INTEGER;
  tyLongInt, tyLongCard, tyReal, tyLongReal, tyAddr, tyProc, tyString: INTEGER;
  gSysMod:     INTEGER;
  gUniScope:   INTEGER;

  (* Current compilation state *)
  gLex:        LexState;
  gCurScope:   INTEGER;
  gCurMod:     INTEGER;
  gCurProc:    INTEGER;
  gCurLev:     INTEGER;
  gCurProcNum: INTEGER;
  gNextReg:    INTEGER;
  gNextLbl:    INTEGER;
  gNextStr:    INTEGER;
  gBlockTerm:  INTEGER;
  gFrameSize:  INTEGER;
  gInFunc:     INTEGER;
  gCurIsNest:  INTEGER;
  gLocInitCnt: INTEGER;
  gLocInits:   ARRAY [0..63] OF INTEGER;
  gLoopDepth:  INTEGER;
  gExitLbls:   ARRAY [0..MAX_LOOPS-1] OF INTEGER;
  gFwdPtrs:    ARRAY [0..MAX_FWD_PTRS-1] OF FwdPtrRec;
  gFwdPtrCnt:  INTEGER;

  (* Output PIR buffers *)
  gParSyms:    ARRAY [0..63] OF INTEGER;
  gDeclBuf:    OutBuf;
  gDataBuf:    OutBuf;
  gCodeBuf:    OutBuf;
  gHdrBuf:     OutBuf;
  gEntryBuf:   OutBuf;
  gFuncBuf:    OutBuf;
  gInEntry:    INTEGER;

  (* Dedup tables *)
  gExtKeys:    ARRAY [0..MAX_EXTS-1] OF INTEGER;
  gExtCount:   INTEGER;
  gSigStrs:    ARRAY [0..MAX_SIGS-1] OF INTEGER;
  gSigCount:   INTEGER;

(* ========================================================================= *)
(* Utility, String Pool & Dynamic Output Buffer Helpers                      *)
(* ========================================================================= *)

PROCEDURE Die(msg: PCHAR);
BEGIN
  c_fprintf(gStderr, "m2_s0:%s:%d:%d: error: %s\n",
            @gStrPool[gLex.fileOff], gLex.line, gLex.col, msg);
  c_exit(1);
END Die;

PROCEDURE Die2(msg, detail: PCHAR);
BEGIN
  c_fprintf(gStderr, "m2_s0:%s:%d:%d: error: %s (%s)\n",
            @gStrPool[gLex.fileOff], gLex.line, gLex.col, msg, detail);
  c_exit(1);
END Die2;

PROCEDURE PoolAddN(s: PCHAR; n: INTEGER): INTEGER;
  VAR off, i: INTEGER;
BEGIN
  IF gStrLen + n + 2 >= MAX_STR_POOL THEN
    Die("string pool exhausted");
  END;
  off := gStrLen;
  FOR i := 0 TO n - 1 DO
    gStrPool[off + i] := s[i];
  END;
  gStrPool[off + n] := CHAR(0);
  gStrLen := off + n + 1;
  RETURN off;
END PoolAddN;

PROCEDURE PoolAddS(s: PCHAR): INTEGER;
  VAR n: INTEGER;
BEGIN
  n := INTEGER(c_strlen(s));
  RETURN PoolAddN(s, n);
END PoolAddS;

PROCEDURE PoolEq(offA, offB: INTEGER): BOOLEAN;
BEGIN
  RETURN c_strcmp(@gStrPool[offA], @gStrPool[offB]) = 0;
END PoolEq;

PROCEDURE PoolEqS(offA: INTEGER; s: PCHAR): BOOLEAN;
BEGIN
  RETURN c_strcmp(@gStrPool[offA], s) = 0;
END PoolEqS;

PROCEDURE BufInit(VAR b: OutBuf; cap: LONGINT);
BEGIN
  b.data := PCHAR(c_malloc(cap));
  b.len := 0;
  b.cap := cap;
END BufInit;

PROCEDURE BufReset(VAR b: OutBuf);
BEGIN
  b.len := 0;
END BufReset;

PROCEDURE BufEnsure(VAR b: OutBuf; extra: LONGINT);
  VAR ncap: LONGINT;
BEGIN
  IF b.len + extra + 1 <= b.cap THEN RETURN END;
  ncap := b.cap * 2;
  WHILE ncap < b.len + extra + 1 DO
    ncap := ncap * 2;
  END;
  b.data := PCHAR(c_realloc(ADDRESS(b.data), ncap));
  b.cap := ncap;
END BufEnsure;

PROCEDURE BufCh(VAR b: OutBuf; ch: CHAR);
BEGIN
  BufEnsure(b, 1);
  b.data[b.len] := ch;
  b.len := b.len + 1;
END BufCh;

PROCEDURE BufStrN(VAR b: OutBuf; s: PCHAR; n: LONGINT);
BEGIN
  IF n <= 0 THEN RETURN END;
  BufEnsure(b, n);
  c_memcpy(ADDRESS(@b.data[b.len]), ADDRESS(s), n);
  b.len := b.len + n;
END BufStrN;

PROCEDURE BufStr(VAR b: OutBuf; s: PCHAR);
BEGIN
  BufStrN(b, s, c_strlen(s));
END BufStr;

PROCEDURE BufPool(VAR b: OutBuf; off: INTEGER);
BEGIN
  BufStr(b, @gStrPool[off]);
END BufPool;

PROCEDURE BufInt(VAR b: OutBuf; v: LONGINT);
  VAR tmp: ARRAY [0..31] OF CHAR;
      n: INTEGER;
BEGIN
  n := c_snprintf(@tmp[0], 32, "%lld", v);
  BufStrN(b, @tmp[0], LONGINT(n));
END BufInt;

PROCEDURE BufF32Bits(VAR b: OutBuf; x: LONGREAL);
  VAR f: REAL;
      u: CARDINAL;
      tmp: ARRAY [0..31] OF CHAR;
      n: INTEGER;
BEGIN
  f := REAL(x);
  c_memcpy(ADDRESS(@u), ADDRESS(@f), 4);
  n := c_snprintf(@tmp[0], 32, "f32:0x%08X", u);
  BufStrN(b, @tmp[0], LONGINT(n));
END BufF32Bits;

PROCEDURE BufF64Bits(VAR b: OutBuf; x: LONGREAL);
  VAR u: UINT64;
      tmp: ARRAY [0..31] OF CHAR;
      n: INTEGER;
BEGIN
  c_memcpy(ADDRESS(@u), ADDRESS(@x), 8);
  n := c_snprintf(@tmp[0], 32, "f64:0x%016llX", u);
  BufStrN(b, @tmp[0], LONGINT(n));
END BufF64Bits;

PROCEDURE BufAppend(VAR dst, src: OutBuf);
BEGIN
  BufStrN(dst, src.data, src.len);
END BufAppend;

(* Current-function emitters *)
PROCEDURE ECh(ch: CHAR);
BEGIN
  IF gInEntry # 0 THEN BufCh(gEntryBuf, ch) ELSE BufCh(gFuncBuf, ch) END;
END ECh;

PROCEDURE EStr(s: PCHAR);
BEGIN
  IF gInEntry # 0 THEN BufStr(gEntryBuf, s) ELSE BufStr(gFuncBuf, s) END;
END EStr;

PROCEDURE EPool(off: INTEGER);
BEGIN
  IF gInEntry # 0 THEN BufPool(gEntryBuf, off) ELSE BufPool(gFuncBuf, off) END;
END EPool;

PROCEDURE EInt(v: LONGINT);
BEGIN
  IF gInEntry # 0 THEN BufInt(gEntryBuf, v) ELSE BufInt(gFuncBuf, v) END;
END EInt;

PROCEDURE EReg(r: INTEGER);
BEGIN
  ECh('%'); EInt(LONGINT(r));
END EReg;

PROCEDURE ELbl(l: INTEGER);
BEGIN
  EStr(".L"); EInt(LONGINT(l));
END ELbl;

PROCEDURE ELn;
BEGIN
  ECh(CHAR(10));
END ELn;

PROCEDURE NewReg(): INTEGER;
  VAR r: INTEGER;
BEGIN
  r := gNextReg;
  gNextReg := gNextReg + 1;
  RETURN r;
END NewReg;

PROCEDURE NewLbl(): INTEGER;
  VAR l: INTEGER;
BEGIN
  l := gNextLbl;
  gNextLbl := gNextLbl + 1;
  RETURN l;
END NewLbl;

PROCEDURE AlignUp(v, al: INTEGER): INTEGER;
BEGIN
  IF al <= 1 THEN RETURN v END;
  RETURN ((v + al - 1) DIV al) * al;
END AlignUp;

PROCEDURE AllocFrame(sz, al: INTEGER): INTEGER;
  VAR off: INTEGER;
BEGIN
  IF al < 1 THEN al := 1 END;
  IF sz < 1 THEN sz := 1 END;
  off := AlignUp(gFrameSize, al);
  gFrameSize := off + sz;
  RETURN off;
END AllocFrame;

PROCEDURE EnsureOpen;
  VAR dl: INTEGER;
BEGIN
  IF gBlockTerm # 0 THEN
    dl := NewLbl();
    BufStr(gFuncBuf, ".L"); BufInt(gFuncBuf, LONGINT(dl)); BufStr(gFuncBuf, ":\n");
    gBlockTerm := 0;
  END;
END EnsureOpen;

PROCEDURE EmitLblDef(l: INTEGER);
BEGIN
  IF gBlockTerm = 0 THEN
    BufStr(gFuncBuf, "    jmp .L"); BufInt(gFuncBuf, LONGINT(l)); BufCh(gFuncBuf, CHAR(10));
  END;
  BufStr(gFuncBuf, ".L"); BufInt(gFuncBuf, LONGINT(l)); BufStr(gFuncBuf, ":\n");
  gBlockTerm := 0;
END EmitLblDef;

(* ========================================================================= *)
(* File Reading & Modula-2 Lexer                                             *)
(* ========================================================================= *)

PROCEDURE ReadWholeFile(path: PCHAR; VAR outLen: LONGINT): PCHAR;
  VAR fp: ADDRESS;
      sz: LONGINT;
      buf: PCHAR;
BEGIN
  fp := c_fopen(path, "rb");
  IF fp = NIL THEN
    outLen := -1;
    RETURN PCHAR(NIL);
  END;
  c_fseek(fp, 0, SEEK_END);
  sz := c_ftell(fp);
  c_fseek(fp, 0, SEEK_SET);
  buf := PCHAR(c_malloc(sz + 2));
  IF sz > 0 THEN
    c_fread(ADDRESS(buf), 1, sz, fp);
  END;
  buf[sz] := CHAR(0);
  buf[sz + 1] := CHAR(0);
  c_fclose(fp);
  outLen := sz;
  RETURN buf;
END ReadWholeFile;

PROCEDURE FindModFile(modNameOff: INTEGER; ext: PCHAR; VAR outPathOff: INTEGER; VAR outLen: LONGINT): PCHAR;
  VAR buf: ARRAY [0..511] OF CHAR;
      i: INTEGER;
      src: PCHAR;
      slen: LONGINT;
BEGIN
  FOR i := 0 TO gPathCount - 1 DO
    c_snprintf(@buf[0], 512, "%s/%s%s", @gStrPool[gPaths[i]], @gStrPool[modNameOff], ext);
    src := ReadWholeFile(@buf[0], slen);
    IF src # PCHAR(NIL) THEN
      outPathOff := PoolAddS(@buf[0]);
      outLen := slen;
      RETURN src;
    END;
  END;
  c_snprintf(@buf[0], 512, "%s%s", @gStrPool[modNameOff], ext);
  src := ReadWholeFile(@buf[0], slen);
  IF src # PCHAR(NIL) THEN
    outPathOff := PoolAddS(@buf[0]);
    outLen := slen;
    RETURN src;
  END;
  outLen := 0;
  RETURN PCHAR(NIL);
END FindModFile;

PROCEDURE IsAlpha(c: INTEGER): BOOLEAN;
BEGIN
  RETURN ((c >= 65) AND (c <= 90)) OR ((c >= 97) AND (c <= 122)) OR (c = 95);
END IsAlpha;

PROCEDURE IsDigit(c: INTEGER): BOOLEAN;
BEGIN
  RETURN (c >= 48) AND (c <= 57);
END IsDigit;

PROCEDURE IsHexDigit(c: INTEGER): BOOLEAN;
BEGIN
  RETURN ((c >= 48) AND (c <= 57)) OR ((c >= 65) AND (c <= 70));
END IsHexDigit;

PROCEDURE HexVal(c: INTEGER): INTEGER;
BEGIN
  IF (c >= 48) AND (c <= 57) THEN RETURN c - 48 END;
  RETURN c - 55;
END HexVal;

PROCEDURE PeekCh(): INTEGER;
BEGIN
  IF gLex.pos >= gLex.srcLen THEN RETURN 0 END;
  RETURN INTEGER(gLex.src[gLex.pos]);
END PeekCh;

PROCEDURE PeekCh2(): INTEGER;
BEGIN
  IF gLex.pos + 1 >= gLex.srcLen THEN RETURN 0 END;
  RETURN INTEGER(gLex.src[gLex.pos + 1]);
END PeekCh2;

PROCEDURE AdvCh(): INTEGER;
  VAR c: INTEGER;
BEGIN
  IF gLex.pos >= gLex.srcLen THEN RETURN 0 END;
  c := INTEGER(gLex.src[gLex.pos]);
  gLex.pos := gLex.pos + 1;
  IF c = 10 THEN
    gLex.line := gLex.line + 1;
    gLex.col := 1;
  ELSE
    gLex.col := gLex.col + 1;
  END;
  RETURN c;
END AdvCh;

PROCEDURE SkipComment;
  VAR depth: INTEGER;
      c: INTEGER;
BEGIN
  AdvCh(); AdvCh(); (* skip '(' '*' *)
  depth := 1;
  WHILE (depth > 0) AND (gLex.pos < gLex.srcLen) DO
    c := PeekCh();
    IF (c = 40) AND (PeekCh2() = 42) THEN
      AdvCh(); AdvCh();
      depth := depth + 1;
    ELSIF (c = 42) AND (PeekCh2() = 41) THEN
      AdvCh(); AdvCh();
      depth := depth - 1;
    ELSE
      AdvCh();
    END;
  END;
END SkipComment;

PROCEDURE CheckKeyword(off: INTEGER): INTEGER;
  VAR s: PCHAR;
BEGIN
  s := @gStrPool[off];
  IF c_strcmp(s, "AND") = 0 THEN RETURN TK_AND END;
  IF c_strcmp(s, "ARRAY") = 0 THEN RETURN TK_ARRAY END;
  IF c_strcmp(s, "BEGIN") = 0 THEN RETURN TK_BEGIN END;
  IF c_strcmp(s, "BY") = 0 THEN RETURN TK_BY END;
  IF c_strcmp(s, "CASE") = 0 THEN RETURN TK_CASE END;
  IF c_strcmp(s, "CONST") = 0 THEN RETURN TK_CONST END;
  IF c_strcmp(s, "DEFINITION") = 0 THEN RETURN TK_DEFINITION END;
  IF c_strcmp(s, "DIV") = 0 THEN RETURN TK_DIV END;
  IF c_strcmp(s, "DO") = 0 THEN RETURN TK_DO END;
  IF c_strcmp(s, "ELSE") = 0 THEN RETURN TK_ELSE END;
  IF c_strcmp(s, "ELSIF") = 0 THEN RETURN TK_ELSIF END;
  IF c_strcmp(s, "END") = 0 THEN RETURN TK_END END;
  IF c_strcmp(s, "EXIT") = 0 THEN RETURN TK_EXIT END;
  IF c_strcmp(s, "EXPORT") = 0 THEN RETURN TK_EXPORT END;
  IF c_strcmp(s, "FOR") = 0 THEN RETURN TK_FOR END;
  IF c_strcmp(s, "FORWARD") = 0 THEN RETURN TK_FORWARD END;
  IF c_strcmp(s, "FROM") = 0 THEN RETURN TK_FROM END;
  IF c_strcmp(s, "IF") = 0 THEN RETURN TK_IF END;
  IF c_strcmp(s, "IMPLEMENTATION") = 0 THEN RETURN TK_IMPLEMENTATION END;
  IF c_strcmp(s, "IMPORT") = 0 THEN RETURN TK_IMPORT END;
  IF c_strcmp(s, "IN") = 0 THEN RETURN TK_IN END;
  IF c_strcmp(s, "LOOP") = 0 THEN RETURN TK_LOOP END;
  IF c_strcmp(s, "MOD") = 0 THEN RETURN TK_MOD END;
  IF c_strcmp(s, "MODULE") = 0 THEN RETURN TK_MODULE END;
  IF c_strcmp(s, "NOT") = 0 THEN RETURN TK_NOT END;
  IF c_strcmp(s, "OF") = 0 THEN RETURN TK_OF END;
  IF c_strcmp(s, "OR") = 0 THEN RETURN TK_OR END;
  IF c_strcmp(s, "POINTER") = 0 THEN RETURN TK_POINTER END;
  IF c_strcmp(s, "PROCEDURE") = 0 THEN RETURN TK_PROCEDURE END;
  IF c_strcmp(s, "QUALIFIED") = 0 THEN RETURN TK_QUALIFIED END;
  IF c_strcmp(s, "RECORD") = 0 THEN RETURN TK_RECORD END;
  IF c_strcmp(s, "REPEAT") = 0 THEN RETURN TK_REPEAT END;
  IF c_strcmp(s, "RETURN") = 0 THEN RETURN TK_RETURN END;
  IF c_strcmp(s, "SET") = 0 THEN RETURN TK_SET END;
  IF c_strcmp(s, "THEN") = 0 THEN RETURN TK_THEN END;
  IF c_strcmp(s, "TO") = 0 THEN RETURN TK_TO END;
  IF c_strcmp(s, "TYPE") = 0 THEN RETURN TK_TYPE END;
  IF c_strcmp(s, "UNTIL") = 0 THEN RETURN TK_UNTIL END;
  IF c_strcmp(s, "VAR") = 0 THEN RETURN TK_VAR END;
  IF c_strcmp(s, "WHILE") = 0 THEN RETURN TK_WHILE END;
  IF c_strcmp(s, "WITH") = 0 THEN RETURN TK_WITH END;
  RETURN TK_IDENT;
END CheckKeyword;

PROCEDURE NextTok;
  VAR c, c2, start, n, i, lastC, isLong: INTEGER;
      v: LONGINT;
      nbuf: ARRAY [0..127] OF CHAR;
      q: INTEGER;
BEGIN
  LOOP
    c := PeekCh();
    IF (c > 0) AND (c <= 32) THEN
      AdvCh();
    ELSIF (c = 40) AND (PeekCh2() = 42) THEN
      SkipComment();
    ELSE
      EXIT;
    END;
  END;

  IF c = 0 THEN
    gLex.tok := TK_EOF;
    RETURN;
  END;

  (* Identifier or keyword *)
  IF IsAlpha(c) THEN
    start := INTEGER(gLex.pos);
    WHILE IsAlpha(PeekCh()) OR IsDigit(PeekCh()) DO
      AdvCh();
    END;
    n := INTEGER(gLex.pos) - start;
    gLex.tokOff := PoolAddN(@gLex.src[start], n);
    gLex.tokLen := n;
    gLex.tok := CheckKeyword(gLex.tokOff);
    RETURN;
  END;

  (* Number or char constant *)
  IF IsDigit(c) THEN
    start := INTEGER(gLex.pos);
    WHILE IsDigit(PeekCh()) OR ((PeekCh() >= 65) AND (PeekCh() <= 72)) DO
      AdvCh();
    END;
    IF (PeekCh() = 46) AND (PeekCh2() # 46) THEN
      (* Real / LongReal literal *)
      AdvCh(); (* '.' *)
      WHILE IsDigit(PeekCh()) DO AdvCh() END;
      isLong := 0;
      IF (PeekCh() = 69) OR (PeekCh() = 68) THEN
        IF PeekCh() = 68 THEN isLong := 1 END;
        AdvCh();
        IF (PeekCh() = 43) OR (PeekCh() = 45) THEN AdvCh() END;
        WHILE IsDigit(PeekCh()) DO AdvCh() END;
      END;
      n := INTEGER(gLex.pos) - start;
      IF n > 120 THEN n := 120 END;
      FOR i := 0 TO n - 1 DO
        nbuf[i] := gLex.src[start + i];
        IF nbuf[i] = 'D' THEN nbuf[i] := 'E' END;
      END;
      nbuf[n] := CHAR(0);
      gLex.tokFlt := c_strtod(@nbuf[0], NIL);
      IF isLong # 0 THEN gLex.tok := TK_LONGREAL ELSE gLex.tok := TK_REAL END;
      RETURN;
    END;
    n := INTEGER(gLex.pos) - start;
    lastC := INTEGER(gLex.src[start + n - 1]);
    IF lastC = 67 THEN (* 'C' octal char *)
      v := 0;
      FOR i := 0 TO n - 2 DO
        v := v * 8 + LONGINT(INTEGER(gLex.src[start + i]) - 48);
      END;
      gLex.tokInt := v;
      gLex.tokChar := INTEGER(v);
      gLex.tok := TK_CHAR;
    ELSIF lastC = 66 THEN (* 'B' octal int *)
      v := 0;
      FOR i := 0 TO n - 2 DO
        v := v * 8 + LONGINT(INTEGER(gLex.src[start + i]) - 48);
      END;
      gLex.tokInt := v;
      IF v <= 65535 THEN
        IF v > 32767 THEN gLex.tokInt := v - 65536 END;
        gLex.tok := TK_INT;
      ELSE
        gLex.tok := TK_LONGINT;
      END;
    ELSIF lastC = 72 THEN (* 'H' hex int *)
      v := 0;
      FOR i := 0 TO n - 2 DO
        v := v * 16 + LONGINT(HexVal(INTEGER(gLex.src[start + i])));
      END;
      IF n - 1 <= 4 THEN
        IF v > 32767 THEN v := v - 65536 END;
        gLex.tokInt := v;
        gLex.tok := TK_INT;
      ELSE
        IF v > 2147483647 THEN v := v - 4294967296 END;
        gLex.tokInt := v;
        gLex.tok := TK_LONGINT;
      END;
    ELSIF lastC = 68 THEN (* 'D' LONGINT decimal *)
      v := 0;
      FOR i := 0 TO n - 2 DO
        v := v * 10 + LONGINT(INTEGER(gLex.src[start + i]) - 48);
      END;
      gLex.tokInt := v;
      gLex.tok := TK_LONGINT;
    ELSE
      v := 0;
      FOR i := 0 TO n - 1 DO
        v := v * 10 + LONGINT(INTEGER(gLex.src[start + i]) - 48);
      END;
      gLex.tokInt := v;
      IF v <= 32767 THEN gLex.tok := TK_INT ELSE gLex.tok := TK_LONGINT END;
    END;
    RETURN;
  END;

  (* String or single-char literal *)
  IF (c = 34) OR (c = 39) THEN
    q := AdvCh();
    start := INTEGER(gLex.pos);
    WHILE (PeekCh() # q) AND (PeekCh() # 0) DO
      AdvCh();
    END;
    n := INTEGER(gLex.pos) - start;
    IF PeekCh() = q THEN AdvCh() END;
    IF n = 1 THEN
      gLex.tokChar := INTEGER(gLex.src[start]);
      gLex.tokInt := LONGINT(gLex.tokChar);
      gLex.tokOff := PoolAddN(@gLex.src[start], 1);
      gLex.tokLen := 1;
      gLex.tok := TK_CHAR;
    ELSE
      gLex.tokOff := PoolAddN(@gLex.src[start], n);
      gLex.tokLen := n;
      gLex.tok := TK_STR;
    END;
    RETURN;
  END;

  (* Operators & punctuators *)
  AdvCh();
  c2 := PeekCh();
  CASE c OF
    43: gLex.tok := TK_PLUS
  | 45: gLex.tok := TK_MINUS
  | 42: gLex.tok := TK_STAR
  | 47: gLex.tok := TK_SLASH
  | 61: gLex.tok := TK_EQ
  | 35: gLex.tok := TK_NE
  | 38: gLex.tok := TK_AND
  | 126: gLex.tok := TK_NOT
  | 40: gLex.tok := TK_LPAREN
  | 41: gLex.tok := TK_RPAREN
  | 91: gLex.tok := TK_LBRACK
  | 93: gLex.tok := TK_RBRACK
  | 123: gLex.tok := TK_LBRACE
  | 125: gLex.tok := TK_RBRACE
  | 94: gLex.tok := TK_CARET
  | 44: gLex.tok := TK_COMMA
  | 59: gLex.tok := TK_SEMI
  | 124: gLex.tok := TK_BAR
  | 46: IF c2 = 46 THEN AdvCh(); gLex.tok := TK_DOTDOT ELSE gLex.tok := TK_DOT END
  | 58: IF c2 = 61 THEN AdvCh(); gLex.tok := TK_ASSIGN ELSE gLex.tok := TK_COLON END
  | 60: IF c2 = 61 THEN AdvCh(); gLex.tok := TK_LE
        ELSIF c2 = 62 THEN AdvCh(); gLex.tok := TK_NE
        ELSE gLex.tok := TK_LT END
  | 62: IF c2 = 61 THEN AdvCh(); gLex.tok := TK_GE ELSE gLex.tok := TK_GT END
  ELSE
    Die("unexpected character");
  END;
END NextTok;

PROCEDURE Expect(tk: INTEGER);
  VAR msg: ARRAY [0..63] OF CHAR;
BEGIN
  IF gLex.tok # tk THEN
    c_snprintf(@msg[0], 64, "expected token %d, got %d", tk, gLex.tok);
    Die(@msg[0]);
  END;
  NextTok();
END Expect;

(* ========================================================================= *)
(* Type, Scope & Symbol Tables                                               *)
(* ========================================================================= *)

PROCEDURE NewType(kind, sz, al: INTEGER): INTEGER;
  VAR t: INTEGER;
BEGIN
  IF gTypeCount >= MAX_TYPES THEN Die("too many types") END;
  t := gTypeCount;
  gTypeCount := gTypeCount + 1;
  gTypes[t].kind := kind;
  gTypes[t].size := sz;
  gTypes[t].align := al;
  gTypes[t].baseTy := 0;
  gTypes[t].idxTy := 0;
  gTypes[t].lo := 0;
  gTypes[t].hi := 0;
  gTypes[t].fldStart := 0;
  gTypes[t].fldCount := 0;
  gTypes[t].parStart := 0;
  gTypes[t].parCount := 0;
  gTypes[t].symIdx := -1;
  RETURN t;
END NewType;

PROCEDURE BaseTy(t: INTEGER): INTEGER;
BEGIN
  WHILE (t > 0) AND (gTypes[t].kind = TY_RANGE) DO
    t := gTypes[t].baseTy;
  END;
  RETURN t;
END BaseTy;

PROCEDURE IsPtrLike(t: INTEGER): BOOLEAN;
  VAR k: INTEGER;
BEGIN
  k := gTypes[BaseTy(t)].kind;
  RETURN (k = TY_PTR) OR (k = TY_ADDR) OR (k = TY_PROC) OR (k = TY_OPAQUE) OR (k = TY_STRING);
END IsPtrLike;

PROCEDURE IsFloatTy(t: INTEGER): BOOLEAN;
  VAR k: INTEGER;
BEGIN
  k := gTypes[BaseTy(t)].kind;
  RETURN (k = TY_REAL) OR (k = TY_LONGREAL);
END IsFloatTy;

PROCEDURE IsSignedTy(t: INTEGER): BOOLEAN;
  VAR k: INTEGER;
BEGIN
  IF gTypes[t].kind = TY_RANGE THEN
    RETURN gTypes[t].lo < 0;
  END;
  k := gTypes[t].kind;
  RETURN (k = TY_INT) OR (k = TY_LONGINT);
END IsSignedTy;

PROCEDURE BitWidth(t: INTEGER): INTEGER;
  VAR k: INTEGER;
BEGIN
  k := gTypes[BaseTy(t)].kind;
  IF (k = TY_BOOL) OR (k = TY_CHAR) OR (k = TY_BYTE) OR (k = TY_ENUM) THEN RETURN 8 END;
  IF (k = TY_INT) OR (k = TY_WORD) OR (k = TY_SET) THEN RETURN 16 END;
  IF (k = TY_LONGINT) OR (k = TY_LONGCARD) OR (k = TY_REAL) THEN RETURN 32 END;
  IF k = TY_LONGREAL THEN RETURN 64 END;
  RETURN gPtrSize * 8;
END BitWidth;

PROCEDURE PirTyStr(t: INTEGER): PCHAR;
  VAR k: INTEGER;
BEGIN
  IF t <= 0 THEN RETURN "void" END;
  k := gTypes[BaseTy(t)].kind;
  IF k = TY_VOID THEN RETURN "void" END;
  IF (k = TY_BOOL) OR (k = TY_CHAR) OR (k = TY_BYTE) OR (k = TY_ENUM) THEN RETURN "i8" END;
  IF (k = TY_INT) OR (k = TY_WORD) OR (k = TY_SET) THEN RETURN "i16" END;
  IF (k = TY_LONGINT) OR (k = TY_LONGCARD) THEN RETURN "i32" END;
  IF k = TY_REAL THEN RETURN "f32" END;
  IF k = TY_LONGREAL THEN RETURN "f64" END;
  RETURN "ptr";
END PirTyStr;

PROCEDURE PushScope(isMod: INTEGER): INTEGER;
  VAR s: INTEGER;
BEGIN
  IF gScopeCount >= MAX_SCOPES THEN Die("too many scopes") END;
  s := gScopeCount;
  gScopeCount := gScopeCount + 1;
  gScopes[s].parent := gCurScope;
  gScopes[s].firstSym := -1;
  gScopes[s].lastSym := -1;
  gScopes[s].isMod := isMod;
  gScopes[s].withSlot := -1;
  gScopes[s].withTy := -1;
  gCurScope := s;
  RETURN s;
END PushScope;

PROCEDURE PopScope;
BEGIN
  gCurScope := gScopes[gCurScope].parent;
END PopScope;

PROCEDURE AddSymTo(sc, nameOff, kind, ty: INTEGER): INTEGER;
  VAR idx: INTEGER;
BEGIN
  IF gSymCount >= MAX_SYMS THEN Die("too many symbols") END;
  idx := gSymCount;
  gSymCount := gSymCount + 1;
  gSyms[idx].nameOff := nameOff;
  gSyms[idx].kind := kind;
  gSyms[idx].ty := ty;
  gSyms[idx].modIdx := gCurMod;
  gSyms[idx].lev := gCurLev;
  gSyms[idx].offset := 0;
  gSyms[idx].isVar := 0;
  gSyms[idx].isExp := 0;
  gSyms[idx].isFwd := 0;
  gSyms[idx].isDef := 0;
  gSyms[idx].procNum := 0;
  gSyms[idx].cInt := 0;
  gSyms[idx].cFlt := 0.0;
  gSyms[idx].cStrId := -1;
  gSyms[idx].cStrLen := 0;
  gSyms[idx].parStart := 0;
  gSyms[idx].parCount := 0;
  gSyms[idx].next := -1;
  IF gScopes[sc].firstSym < 0 THEN
    gScopes[sc].firstSym := idx;
    gScopes[sc].lastSym := idx;
  ELSE
    gSyms[gScopes[sc].lastSym].next := idx;
    gScopes[sc].lastSym := idx;
  END;
  RETURN idx;
END AddSymTo;

PROCEDURE LookupInScope(sc, nameOff: INTEGER): INTEGER;
  VAR s: INTEGER;
BEGIN
  s := gScopes[sc].firstSym;
  WHILE s >= 0 DO
    IF PoolEq(gSyms[s].nameOff, nameOff) THEN RETURN s END;
    s := gSyms[s].next;
  END;
  RETURN -1;
END LookupInScope;

PROCEDURE LookupField(recTy, nameOff: INTEGER): INTEGER;
  VAR i, st, cnt: INTEGER;
BEGIN
  st := gTypes[recTy].fldStart;
  cnt := gTypes[recTy].fldCount;
  FOR i := 0 TO cnt - 1 DO
    IF PoolEq(gFields[st + i].nameOff, nameOff) THEN
      RETURN st + i;
    END;
  END;
  RETURN -1;
END LookupField;

PROCEDURE Lookup(nameOff: INTEGER; VAR outWithSlot: INTEGER; VAR outFldIdx: INTEGER): INTEGER;
  VAR sc, s, f: INTEGER;
BEGIN
  outWithSlot := -1;
  outFldIdx := -1;
  sc := gCurScope;
  WHILE sc >= 0 DO
    IF gScopes[sc].withTy >= 0 THEN
      f := LookupField(gScopes[sc].withTy, nameOff);
      IF f >= 0 THEN
        outWithSlot := gScopes[sc].withSlot;
        outFldIdx := f;
        RETURN -2; (* field via WITH *)
      END;
    ELSE
      s := LookupInScope(sc, nameOff);
      IF s >= 0 THEN RETURN s END;
    END;
    sc := gScopes[sc].parent;
  END;
  RETURN LookupInScope(gUniScope, nameOff);
END Lookup;

PROCEDURE InternString(strOff, strLen: INTEGER): INTEGER;
  VAR id, i, ch: INTEGER;
      hex: ARRAY [0..7] OF CHAR;
BEGIN
  id := gNextStr;
  gNextStr := gNextStr + 1;
  BufStr(gDataBuf, "@__str_"); BufInt(gDataBuf, LONGINT(id));
  BufStr(gDataBuf, " = data align 1 { \"");
  FOR i := 0 TO strLen - 1 DO
    ch := INTEGER(gStrPool[strOff + i]);
    IF ch = 34 THEN BufStr(gDataBuf, "\\\"")
    ELSIF ch = 92 THEN BufStr(gDataBuf, "\\\\")
    ELSIF (ch >= 32) AND (ch < 127) THEN BufCh(gDataBuf, CHAR(ch))
    ELSE
      c_snprintf(@hex[0], 8, "\\x%02X", ch);
      BufStr(gDataBuf, @hex[0]);
    END;
  END;
  BufStr(gDataBuf, "\", 0 }\n");
  RETURN id;
END InternString;

PROCEDURE InternCharStr(ch: INTEGER): INTEGER;
  VAR buf: ARRAY [0..3] OF CHAR;
      off: INTEGER;
BEGIN
  buf[0] := CHAR(ch);
  buf[1] := CHAR(0);
  off := PoolAddN(@buf[0], 1);
  RETURN InternString(off, 1);
END InternCharStr;

PROCEDURE HasExtKey(keyOff: INTEGER): BOOLEAN;
  VAR i: INTEGER;
BEGIN
  FOR i := 0 TO gExtCount - 1 DO
    IF PoolEq(gExtKeys[i], keyOff) THEN RETURN TRUE END;
  END;
  IF gExtCount < MAX_EXTS THEN
    gExtKeys[gExtCount] := keyOff;
    gExtCount := gExtCount + 1;
  END;
  RETURN FALSE;
END HasExtKey;

PROCEDURE FormatParamTypes(VAR b: OutBuf; parStart, parCount, withNames, isNested: INTEGER);
  VAR i, pty, first: INTEGER;
BEGIN
  first := 1;
  IF isNested # 0 THEN
    IF withNames # 0 THEN BufStr(b, "%sl: ptr") ELSE BufStr(b, "ptr") END;
    first := 0;
  END;
  FOR i := 0 TO parCount - 1 DO
    IF first = 0 THEN BufStr(b, ", ") END;
    first := 0;
    pty := gParams[parStart + i].ty;
    IF gTypes[pty].kind = TY_DYNARR THEN
      IF withNames # 0 THEN
        BufStr(b, "%p"); BufInt(b, LONGINT(i)); BufStr(b, ": ptr, %p");
        BufInt(b, LONGINT(i)); BufStr(b, "_hi: i32");
      ELSE
        BufStr(b, "ptr, i32");
      END;
    ELSIF (gParams[parStart + i].isVar # 0) OR
          (gTypes[pty].kind = TY_ARRAY) OR (gTypes[pty].kind = TY_RECORD) THEN
      IF withNames # 0 THEN
        BufStr(b, "%p"); BufInt(b, LONGINT(i)); BufStr(b, ": ptr");
      ELSE
        BufStr(b, "ptr");
      END;
    ELSE
      IF withNames # 0 THEN
        BufStr(b, "%p"); BufInt(b, LONGINT(i)); BufStr(b, ": ");
        BufStr(b, PirTyStr(pty));
      ELSE
        BufStr(b, PirTyStr(pty));
      END;
    END;
  END;
END FormatParamTypes;

PROCEDURE EnsureExternProc(symIdx: INTEGER);
  VAR buf: ARRAY [0..255] OF CHAR;
      keyOff, mIdx: INTEGER;
BEGIN
  mIdx := gSyms[symIdx].modIdx;
  c_snprintf(@buf[0], 256, "M2__%s__%s", @gStrPool[gMods[mIdx].nameOff], @gStrPool[gSyms[symIdx].nameOff]);
  keyOff := PoolAddS(@buf[0]);
  IF HasExtKey(keyOff) THEN RETURN END;
  BufStr(gDeclBuf, "extern func @M2__");
  BufPool(gDeclBuf, gMods[mIdx].nameOff);
  BufStr(gDeclBuf, "__");
  BufPool(gDeclBuf, gSyms[symIdx].nameOff);
  BufCh(gDeclBuf, '(');
  FormatParamTypes(gDeclBuf, gSyms[symIdx].parStart, gSyms[symIdx].parCount, 1, 0);
  BufStr(gDeclBuf, ") -> ");
  BufStr(gDeclBuf, PirTyStr(gSyms[symIdx].ty));
  BufStr(gDeclBuf, " cc \"c\"\n");
END EnsureExternProc;

PROCEDURE EnsureRtExtern(name, sig: PCHAR);
  VAR keyOff: INTEGER;
BEGIN
  keyOff := PoolAddS(name);
  IF HasExtKey(keyOff) THEN RETURN END;
  BufStr(gDeclBuf, "extern func @");
  BufStr(gDeclBuf, name);
  BufStr(gDeclBuf, sig);
  BufCh(gDeclBuf, CHAR(10));
END EnsureRtExtern;

PROCEDURE InternSig(parStart, parCount, retTy: INTEGER): INTEGER;
  VAR tmp: OutBuf;
      sOff, i: INTEGER;
BEGIN
  BufInit(tmp, 128);
  BufCh(tmp, '(');
  FormatParamTypes(tmp, parStart, parCount, 0, 0);
  BufStr(tmp, ") -> ");
  BufStr(tmp, PirTyStr(retTy));
  BufStr(tmp, " cc \"c\"");
  BufCh(tmp, CHAR(0));
  sOff := PoolAddS(tmp.data);
  FOR i := 0 TO gSigCount - 1 DO
    IF PoolEq(gSigStrs[i], sOff) THEN RETURN i END;
  END;
  i := gSigCount;
  IF gSigCount < MAX_SIGS THEN
    gSigStrs[gSigCount] := sOff;
    gSigCount := gSigCount + 1;
  END;
  BufStr(gDeclBuf, "sig @__sig_"); BufInt(gDeclBuf, LONGINT(i));
  BufStr(gDeclBuf, " = "); BufPool(gDeclBuf, sOff); BufCh(gDeclBuf, CHAR(10));
  RETURN i;
END InternSig;

PROCEDURE InitUniverse;
  VAR s, sysSc: INTEGER;
BEGIN
  gCurScope := -1;
  gUniScope := PushScope(1);
  gCurMod := -1;
  gCurLev := 0;

  tyVoid     := NewType(TY_VOID, 0, 1);
  tyBool     := NewType(TY_BOOL, 1, 1);
  tyChar     := NewType(TY_CHAR, 1, 1);
  tyByte     := NewType(TY_BYTE, 1, 1);
  tyInt      := NewType(TY_INT, 2, 2);
  tyCard     := NewType(TY_RANGE, 2, 2);
  gTypes[tyCard].baseTy := tyInt;
  gTypes[tyCard].lo := 0;
  gTypes[tyCard].hi := 32767;
  tyWord     := NewType(TY_WORD, 2, 2);
  tyBitset   := NewType(TY_SET, 2, 2);
  gTypes[tyBitset].baseTy := tyInt;
  gTypes[tyBitset].lo := 0;
  gTypes[tyBitset].hi := 15;
  tyLongInt  := NewType(TY_LONGINT, 4, 4);
  tyLongCard := NewType(TY_LONGCARD, 4, 4);
  tyReal     := NewType(TY_REAL, 4, 4);
  tyLongReal := NewType(TY_LONGREAL, 8, 8);
  tyAddr     := NewType(TY_ADDR, gPtrSize, gPtrSize);
  tyProc     := NewType(TY_PROC, gPtrSize, gPtrSize);
  gTypes[tyProc].baseTy := tyVoid;
  tyString   := NewType(TY_STRING, gPtrSize, gPtrSize);

  AddSymTo(gUniScope, PoolAddS("BOOLEAN"), SK_TYPE, tyBool);
  AddSymTo(gUniScope, PoolAddS("CHAR"), SK_TYPE, tyChar);
  AddSymTo(gUniScope, PoolAddS("INTEGER"), SK_TYPE, tyInt);
  AddSymTo(gUniScope, PoolAddS("CARDINAL"), SK_TYPE, tyCard);
  AddSymTo(gUniScope, PoolAddS("BITSET"), SK_TYPE, tyBitset);
  AddSymTo(gUniScope, PoolAddS("LONGINT"), SK_TYPE, tyLongInt);
  AddSymTo(gUniScope, PoolAddS("REAL"), SK_TYPE, tyReal);
  AddSymTo(gUniScope, PoolAddS("LONGREAL"), SK_TYPE, tyLongReal);
  AddSymTo(gUniScope, PoolAddS("PROC"), SK_TYPE, tyProc);

  s := AddSymTo(gUniScope, PoolAddS("FALSE"), SK_CONST, tyBool); gSyms[s].cInt := 0;
  s := AddSymTo(gUniScope, PoolAddS("TRUE"), SK_CONST, tyBool); gSyms[s].cInt := 1;
  s := AddSymTo(gUniScope, PoolAddS("NIL"), SK_CONST, tyAddr); gSyms[s].cInt := 0;

  s := AddSymTo(gUniScope, PoolAddS("ABS"), SK_STD, tyInt); gSyms[s].offset := STD_ABS;
  s := AddSymTo(gUniScope, PoolAddS("CAP"), SK_STD, tyChar); gSyms[s].offset := STD_CAP;
  s := AddSymTo(gUniScope, PoolAddS("CHR"), SK_STD, tyChar); gSyms[s].offset := STD_CHR;
  s := AddSymTo(gUniScope, PoolAddS("DEC"), SK_STD, tyVoid); gSyms[s].offset := STD_DEC;
  s := AddSymTo(gUniScope, PoolAddS("EXCL"), SK_STD, tyVoid); gSyms[s].offset := STD_EXCL;
  s := AddSymTo(gUniScope, PoolAddS("FLOAT"), SK_STD, tyReal); gSyms[s].offset := STD_FLOAT;
  s := AddSymTo(gUniScope, PoolAddS("FLOATD"), SK_STD, tyLongReal); gSyms[s].offset := STD_FLOATD;
  s := AddSymTo(gUniScope, PoolAddS("HALT"), SK_STD, tyVoid); gSyms[s].offset := STD_HALT;
  s := AddSymTo(gUniScope, PoolAddS("HIGH"), SK_STD, tyInt); gSyms[s].offset := STD_HIGH;
  s := AddSymTo(gUniScope, PoolAddS("INC"), SK_STD, tyVoid); gSyms[s].offset := STD_INC;
  s := AddSymTo(gUniScope, PoolAddS("INCL"), SK_STD, tyVoid); gSyms[s].offset := STD_INCL;
  s := AddSymTo(gUniScope, PoolAddS("LONG"), SK_STD, tyLongInt); gSyms[s].offset := STD_LONG;
  s := AddSymTo(gUniScope, PoolAddS("MAX"), SK_STD, tyInt); gSyms[s].offset := STD_MAX;
  s := AddSymTo(gUniScope, PoolAddS("MIN"), SK_STD, tyInt); gSyms[s].offset := STD_MIN;
  s := AddSymTo(gUniScope, PoolAddS("ODD"), SK_STD, tyBool); gSyms[s].offset := STD_ODD;
  s := AddSymTo(gUniScope, PoolAddS("ORD"), SK_STD, tyInt); gSyms[s].offset := STD_ORD;
  s := AddSymTo(gUniScope, PoolAddS("SHORT"), SK_STD, tyInt); gSyms[s].offset := STD_SHORT;
  s := AddSymTo(gUniScope, PoolAddS("SIZE"), SK_STD, tyInt); gSyms[s].offset := STD_SIZE;
  s := AddSymTo(gUniScope, PoolAddS("TRUNC"), SK_STD, tyInt); gSyms[s].offset := STD_TRUNC;
  s := AddSymTo(gUniScope, PoolAddS("TRUNCD"), SK_STD, tyLongInt); gSyms[s].offset := STD_TRUNCD;

  (* Built-in SYSTEM module *)
  gSysMod := gModCount;
  gModCount := gModCount + 1;
  gMods[gSysMod].nameOff := PoolAddS("SYSTEM");
  sysSc := PushScope(1);
  gMods[gSysMod].scopeIdx := sysSc;
  gMods[gSysMod].loaded := 2;
  gMods[gSysMod].isExtern := 1;
  gMods[gSysMod].dataSize := 0;

  AddSymTo(sysSc, PoolAddS("BYTE"), SK_TYPE, tyByte);
  AddSymTo(sysSc, PoolAddS("WORD"), SK_TYPE, tyWord);
  AddSymTo(sysSc, PoolAddS("LONGCARD"), SK_TYPE, tyLongCard);
  AddSymTo(sysSc, PoolAddS("ADDRESS"), SK_TYPE, tyAddr);
  s := AddSymTo(sysSc, PoolAddS("ADR"), SK_STD, tyAddr); gSyms[s].offset := STD_ADR;
  s := AddSymTo(sysSc, PoolAddS("TSIZE"), SK_STD, tyInt); gSyms[s].offset := STD_TSIZE;
  s := AddSymTo(sysSc, PoolAddS("VAL"), SK_STD, tyInt); gSyms[s].offset := STD_VAL;
  s := AddSymTo(sysSc, PoolAddS("LONG"), SK_STD, tyLongInt); gSyms[s].offset := STD_LONG;
  s := AddSymTo(sysSc, PoolAddS("SHORT"), SK_STD, tyInt); gSyms[s].offset := STD_SHORT;
  s := AddSymTo(sysSc, PoolAddS("ASH"), SK_STD, tyInt); gSyms[s].offset := STD_ASH;
  s := AddSymTo(sysSc, PoolAddS("LSH"), SK_STD, tyInt); gSyms[s].offset := STD_LSH;
  s := AddSymTo(sysSc, PoolAddS("ROT"), SK_STD, tyInt); gSyms[s].offset := STD_ROT;
  s := AddSymTo(sysSc, PoolAddS("MSK"), SK_STD, tyInt); gSyms[s].offset := STD_MSK;
  s := AddSymTo(sysSc, PoolAddS("Sqrt"), SK_STD, tyReal); gSyms[s].offset := STD_SQRT;
  s := AddSymTo(sysSc, PoolAddS("Entier"), SK_STD, tyLongInt); gSyms[s].offset := STD_ENTIER;
  s := AddSymTo(sysSc, PoolAddS("Round"), SK_STD, tyLongInt); gSyms[s].offset := STD_ROUND;
  PopScope();
END InitUniverse;

(* ========================================================================= *)
(* Forward Declarations                                                      *)
(* ========================================================================= *)

PROCEDURE ParseType(): INTEGER; FORWARD;
PROCEDURE ParseExpr(VAR v: ValRec); FORWARD;
PROCEDURE ParseConstExpr(VAR v: ValRec); FORWARD;
PROCEDURE ParseStmtSeq; FORWARD;
PROCEDURE LoadModule(nameOff: INTEGER): INTEGER; FORWARD;
PROCEDURE ParseBlock(isDef, isProc, isMainMod, procSym: INTEGER; VAR frameOff: INTEGER); FORWARD;

(* ========================================================================= *)
(* PIR Value Loading, Casting, Addressing & Assignment Helpers               *)
(* ========================================================================= *)

PROCEDURE ClearVal(VAR v: ValRec);
BEGIN
  v.kind := VK_NONE;
  v.ty := tyVoid;
  v.reg := 0;
  v.ptrReg := 0;
  v.slotReg := 0;
  v.isDynArr := 0;
  v.cInt := 0;
  v.cFlt := 0.0;
  v.cStrId := -1;
  v.cStrLen := 0;
  v.symIdx := -1;
  v.condSlot := -1;
  v.skipLbl := 0;
END ClearVal;

PROCEDURE EmitProcName(VAR b: OutBuf; symIdx: INTEGER);
  VAR mIdx: INTEGER;
BEGIN
  mIdx := gSyms[symIdx].modIdx;
  BufStr(b, "@M2__");
  BufPool(b, gMods[mIdx].nameOff);
  BufStr(b, "__");
  IF gSyms[symIdx].lev > 0 THEN
    BufCh(b, 'p');
    BufInt(b, LONGINT(gSyms[symIdx].procNum));
    BufCh(b, '_');
  END;
  BufPool(b, gSyms[symIdx].nameOff);
END EmitProcName;

PROCEDURE EProcName(symIdx: INTEGER);
BEGIN
  IF gInEntry # 0 THEN EmitProcName(gEntryBuf, symIdx)
  ELSE EmitProcName(gFuncBuf, symIdx)
  END;
END EProcName;

PROCEDURE EmitStaticLink(calleeLev: INTEGER): INTEGER;
  VAR r, nxt, steps: INTEGER;
BEGIN
  EnsureOpen();
  IF calleeLev = gCurLev THEN
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = ptr_add.iptr %fp, 0 [wrap]\n");
    RETURN r;
  END;
  steps := gCurLev - calleeLev;
  r := NewReg();
  EStr("    "); EReg(r); EStr(" = load.ptr %fp, align "); EInt(LONGINT(gPtrSize)); ELn();
  steps := steps - 1;
  WHILE steps > 0 DO
    nxt := NewReg();
    EStr("    "); EReg(nxt); EStr(" = load.ptr "); EReg(r); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
    r := nxt;
    steps := steps - 1;
  END;
  RETURN r;
END EmitStaticLink;

PROCEDURE EmitCast(reg, srcTy, dstTy: INTEGER): INTEGER;
  VAR sb, db, sk, dk, sw, dw, r, tmp: INTEGER;
      dty: PCHAR;
BEGIN
  EnsureOpen();
  sb := BaseTy(srcTy); db := BaseTy(dstTy);
  sk := gTypes[sb].kind; dk := gTypes[db].kind;
  IF sk = dk THEN RETURN reg END;
  IF IsPtrLike(sb) AND IsPtrLike(db) THEN RETURN reg END;
  dty := PirTyStr(db);

  IF (sk = TY_REAL) AND (dk = TY_LONGREAL) THEN
    r := NewReg(); EStr("    "); EReg(r); EStr(" = fpext.f64 "); EReg(reg); ELn(); RETURN r;
  ELSIF (sk = TY_LONGREAL) AND (dk = TY_REAL) THEN
    r := NewReg(); EStr("    "); EReg(r); EStr(" = fptrunc.f32 "); EReg(reg); ELn(); RETURN r;
  END;

  IF IsPtrLike(sb) AND (NOT IsPtrLike(db)) THEN
    r := NewReg(); EStr("    "); EReg(r); EStr(" = ptrtoint."); EStr(dty); ECh(' '); EReg(reg); ELn(); RETURN r;
  ELSIF (NOT IsPtrLike(sb)) AND IsPtrLike(db) THEN
    sw := BitWidth(sb);
    tmp := reg;
    IF sw < gPtrSize * 8 THEN
      tmp := NewReg();
      IF IsSignedTy(srcTy) THEN EStr("    "); EReg(tmp); EStr(" = sext.iptr "); EReg(reg); ELn();
      ELSE EStr("    "); EReg(tmp); EStr(" = zext.iptr "); EReg(reg); ELn(); END;
    ELSIF sw > gPtrSize * 8 THEN
      tmp := NewReg(); EStr("    "); EReg(tmp); EStr(" = trunc.iptr "); EReg(reg); ELn();
    END;
    r := NewReg(); EStr("    "); EReg(r); EStr(" = inttoptr.ptr "); EReg(tmp); ELn(); RETURN r;
  END;

  IF ((sk = TY_REAL) AND (BitWidth(db) = 32)) OR ((sk = TY_LONGREAL) AND (BitWidth(db) = 64)) OR
     ((dk = TY_REAL) AND (BitWidth(sb) = 32)) OR ((dk = TY_LONGREAL) AND (BitWidth(sb) = 64)) THEN
    r := NewReg(); EStr("    "); EReg(r); EStr(" = bitcast."); EStr(dty); ECh(' '); EReg(reg); ELn(); RETURN r;
  END;

  sw := BitWidth(sb); dw := BitWidth(db);
  IF sw = dw THEN RETURN reg END;
  r := NewReg();
  IF dw < sw THEN
    EStr("    "); EReg(r); EStr(" = trunc."); EStr(dty); ECh(' '); EReg(reg); ELn();
  ELSIF IsSignedTy(srcTy) THEN
    EStr("    "); EReg(r); EStr(" = sext."); EStr(dty); ECh(' '); EReg(reg); ELn();
  ELSE
    EStr("    "); EReg(r); EStr(" = zext."); EStr(dty); ECh(' '); EReg(reg); ELn();
  END;
  RETURN r;
END EmitCast;

PROCEDURE EmitAddr(VAR v: ValRec): INTEGER;
  VAR r: INTEGER;
BEGIN
  EnsureOpen();
  IF v.kind = VK_VAR THEN
    RETURN v.ptrReg;
  ELSIF (v.kind = VK_CONST) AND (gTypes[v.ty].kind = TY_STRING) THEN
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = addr @__str_"); EInt(LONGINT(v.cStrId)); ELn();
    RETURN r;
  ELSIF v.kind = VK_PROC THEN
    IF gMods[gSyms[v.symIdx].modIdx].isExtern # 0 THEN
      EnsureExternProc(v.symIdx);
    END;
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = addr "); EProcName(v.symIdx); ELn();
    RETURN r;
  END;
  RETURN v.reg;
END EmitAddr;

PROCEDURE EmitLoad(VAR v: ValRec): INTEGER;
  VAR r, p, al: INTEGER;
      bt, bk: INTEGER;
      tyS: PCHAR;
BEGIN
  EnsureOpen();
  IF v.kind = VK_REG THEN RETURN v.reg END;
  bt := BaseTy(v.ty);
  bk := gTypes[bt].kind;
  IF v.kind = VK_CONST THEN
    r := NewReg();
    IF bk = TY_STRING THEN
      EStr("    "); EReg(r); EStr(" = addr @__str_"); EInt(LONGINT(v.cStrId)); ELn();
    ELSIF IsPtrLike(bt) THEN
      IF v.cInt = 0 THEN
        EStr("    "); EReg(r); EStr(" = const.ptr null\n");
      ELSE
        p := NewReg();
        EStr("    "); EReg(p); EStr(" = const.iptr "); EInt(v.cInt); ELn();
        EStr("    "); EReg(r); EStr(" = inttoptr.ptr "); EReg(p); ELn();
      END;
    ELSIF bk = TY_REAL THEN
      EStr("    "); EReg(r); EStr(" = const.f32 ");
      IF gInEntry # 0 THEN BufF32Bits(gEntryBuf, v.cFlt) ELSE BufF32Bits(gFuncBuf, v.cFlt) END;
      ELn();
    ELSIF bk = TY_LONGREAL THEN
      EStr("    "); EReg(r); EStr(" = const.f64 ");
      IF gInEntry # 0 THEN BufF64Bits(gEntryBuf, v.cFlt) ELSE BufF64Bits(gFuncBuf, v.cFlt) END;
      ELn();
    ELSE
      tyS := PirTyStr(bt);
      EStr("    "); EReg(r); EStr(" = const."); EStr(tyS); ECh(' '); EInt(v.cInt); ELn();
    END;
    v.kind := VK_REG; v.reg := r;
    RETURN r;
  ELSIF v.kind = VK_PROC THEN
    r := EmitAddr(v);
    v.kind := VK_REG; v.reg := r; v.ty := tyProc;
    RETURN r;
  ELSIF v.kind = VK_VAR THEN
    tyS := PirTyStr(bt);
    al := gTypes[bt].align;
    IF al < 1 THEN al := 1 END;
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = load."); EStr(tyS); ECh(' ');
    EReg(v.ptrReg); EStr(", align "); EInt(LONGINT(al)); ELn();
    v.kind := VK_REG; v.reg := r;
    RETURN r;
  END;
  r := NewReg();
  EStr("    "); EReg(r); EStr(" = const.i32 0\n");
  v.kind := VK_REG; v.reg := r;
  RETURN r;
END EmitLoad;

PROCEDURE EmitLoadI32(VAR v: ValRec): INTEGER;
  VAR r: INTEGER;
BEGIN
  r := EmitLoad(v);
  RETURN EmitCast(r, v.ty, tyLongInt);
END EmitLoadI32;

PROCEDURE EmitLoadIptr(VAR v: ValRec): INTEGER;
  VAR r, r2, sw: INTEGER;
BEGIN
  r := EmitLoad(v);
  IF IsPtrLike(v.ty) THEN
    r2 := NewReg();
    EStr("    "); EReg(r2); EStr(" = ptrtoint.iptr "); EReg(r); ELn();
    RETURN r2;
  END;
  sw := BitWidth(v.ty);
  r2 := NewReg();
  IF sw < gPtrSize * 8 THEN
    IF IsSignedTy(v.ty) THEN EStr("    "); EReg(r2); EStr(" = sext.iptr "); EReg(r); ELn();
    ELSE EStr("    "); EReg(r2); EStr(" = zext.iptr "); EReg(r); ELn(); END;
  ELSIF sw > gPtrSize * 8 THEN
    EStr("    "); EReg(r2); EStr(" = trunc.iptr "); EReg(r); ELn();
  ELSE
    EStr("    "); EReg(r2); EStr(" = sext.iptr "); EReg(r); ELn();
  END;
  RETURN r2;
END EmitLoadIptr;

PROCEDURE EmitLoadBool(VAR v: ValRec): INTEGER;
  VAR r, r2: INTEGER;
BEGIN
  r := EmitLoad(v);
  IF BitWidth(v.ty) = 8 THEN RETURN r END;
  r2 := NewReg();
  EStr("    "); EReg(r2); EStr(" = trunc.i8 "); EReg(r); ELn();
  RETURN r2;
END EmitLoadBool;

PROCEDURE EmitSymAddr(symIdx: INTEGER; VAR outVal: ValRec);
  VAR base, r, nxt, k, mIdx, pty, dptr: INTEGER;
BEGIN
  EnsureOpen();
  ClearVal(outVal);
  outVal.kind := VK_VAR;
  outVal.ty := gSyms[symIdx].ty;
  outVal.symIdx := symIdx;
  mIdx := gSyms[symIdx].modIdx;

  IF gSyms[symIdx].lev = 0 THEN
    base := NewReg();
    EStr("    "); EReg(base); EStr(" = addr @M2__");
    EPool(gMods[mIdx].nameOff); EStr("__G\n");
    IF gSyms[symIdx].offset # 0 THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = ptr_add.iptr "); EReg(base);
      EStr(", "); EInt(LONGINT(gSyms[symIdx].offset)); EStr(" [wrap]\n");
      base := r;
    END;
    outVal.ptrReg := base;
    RETURN;
  END;

  (* Local variable or parameter *)
  IF gSyms[symIdx].lev = gCurLev THEN
    base := NewReg();
    EStr("    "); EReg(base); EStr(" = ptr_add.iptr %fp, ");
    EInt(LONGINT(gSyms[symIdx].offset)); EStr(" [wrap]\n");
  ELSE
    base := NewReg();
    EStr("    "); EReg(base); EStr(" = load.ptr %fp, align "); EInt(LONGINT(gPtrSize)); ELn();
    k := gCurLev - gSyms[symIdx].lev - 1;
    WHILE k > 0 DO
      nxt := NewReg();
      EStr("    "); EReg(nxt); EStr(" = load.ptr "); EReg(base);
      EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
      base := nxt;
      k := k - 1;
    END;
    IF gSyms[symIdx].offset # 0 THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = ptr_add.iptr "); EReg(base);
      EStr(", "); EInt(LONGINT(gSyms[symIdx].offset)); EStr(" [wrap]\n");
      base := r;
    END;
  END;

  pty := gSyms[symIdx].ty;
  IF gTypes[pty].kind = TY_DYNARR THEN
    outVal.isDynArr := 1;
    outVal.slotReg := base;
    dptr := NewReg();
    EStr("    "); EReg(dptr); EStr(" = load.ptr "); EReg(base);
    EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
    outVal.ptrReg := dptr;
  ELSIF gSyms[symIdx].isVar # 0 THEN
    dptr := NewReg();
    EStr("    "); EReg(dptr); EStr(" = load.ptr "); EReg(base);
    EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
    outVal.ptrReg := dptr;
  ELSE
    outVal.ptrReg := base;
  END;
END EmitSymAddr;

PROCEDURE EmitAssign(VAR dst, src: ValRec);
  VAR dt, dk, sk, al, sz, copyLen, vreg, sp, lenR, zp, sid: INTEGER;
      tyS: PCHAR;
BEGIN
  EnsureOpen();
  dt := BaseTy(dst.ty);
  dk := gTypes[dt].kind;
  sk := gTypes[BaseTy(src.ty)].kind;

  IF (dk = TY_RECORD) OR (dk = TY_ARRAY) THEN
    sz := gTypes[dt].size;
    IF (dk = TY_ARRAY) AND (gTypes[gTypes[dt].baseTy].kind = TY_CHAR) AND
       ((sk = TY_STRING) OR ((sk = TY_CHAR) AND (src.kind = VK_CONST))) THEN
      IF sk = TY_CHAR THEN
        sid := InternCharStr(INTEGER(src.cInt));
        src.kind := VK_CONST; src.ty := tyString; src.cStrId := sid; src.cStrLen := 1;
      END;
      sp := EmitAddr(src);
      copyLen := src.cStrLen;
      IF copyLen > sz THEN copyLen := sz END;
      IF copyLen > 0 THEN
        lenR := NewReg();
        EStr("    "); EReg(lenR); EStr(" = const.iptr "); EInt(LONGINT(copyLen)); ELn();
        EStr("    memcpy "); EReg(dst.ptrReg); EStr(", "); EReg(sp);
        EStr(", "); EReg(lenR); EStr(", align 1\n");
      END;
      IF copyLen < sz THEN
        zp := NewReg();
        EStr("    "); EReg(zp); EStr(" = ptr_add.iptr "); EReg(dst.ptrReg);
        EStr(", "); EInt(LONGINT(copyLen)); EStr(" [wrap]\n");
        EStr("    store.i8 0, "); EReg(zp); EStr(", align 1\n");
      END;
    ELSIF sz > 0 THEN
      sp := EmitAddr(src);
      lenR := NewReg();
      EStr("    "); EReg(lenR); EStr(" = const.iptr "); EInt(LONGINT(sz)); ELn();
      EStr("    memcpy "); EReg(dst.ptrReg); EStr(", "); EReg(sp);
      EStr(", "); EReg(lenR); EStr(", align 1\n");
    END;
    RETURN;
  END;

  vreg := EmitLoad(src);
  vreg := EmitCast(vreg, src.ty, dst.ty);
  tyS := PirTyStr(dt);
  al := gTypes[dt].align;
  IF al < 1 THEN al := 1 END;
  EStr("    store."); EStr(tyS); ECh(' '); EReg(vreg); EStr(", ");
  EReg(dst.ptrReg); EStr(", align "); EInt(LONGINT(al)); ELn();
END EmitAssign;

PROCEDURE EmitDynHigh(VAR v: ValRec): INTEGER;
  VAR hp, hr: INTEGER;
BEGIN
  EnsureOpen();
  hp := NewReg();
  EStr("    "); EReg(hp); EStr(" = ptr_add.iptr "); EReg(v.slotReg);
  EStr(", "); EInt(LONGINT(gPtrSize)); EStr(" [wrap]\n");
  hr := NewReg();
  EStr("    "); EReg(hr); EStr(" = load.i32 "); EReg(hp); EStr(", align 4\n");
  RETURN hr;
END EmitDynHigh;

(* ========================================================================= *)
(* Procedure Calls & Standard Procedures                                     *)
(* ========================================================================= *)

PROCEDURE ParseCall(VAR fnVal: ValRec; hasParens: INTEGER);
  VAR argRegs: ARRAY [0..MAX_CALL_ARGS-1] OF INTEGER;
      nArgs, parStart, parCount, retTy, pi, pty, isVar: INTEGER;
      isIndirect, fnReg, procSym, slReg, hasSL, sigId, r, first, i: INTEGER;
      ap, tmp: ValRec;
      hiVal, hiR, ptrR, sid, slot, sp, elSz: INTEGER;
BEGIN
  nArgs := 0;
  isIndirect := 0;
  procSym := -1;
  fnReg := 0;

  IF fnVal.kind = VK_PROC THEN
    procSym := fnVal.symIdx;
    parStart := gSyms[procSym].parStart;
    parCount := gSyms[procSym].parCount;
    retTy := gSyms[procSym].ty;
  ELSIF gTypes[BaseTy(fnVal.ty)].kind = TY_PROC THEN
    isIndirect := 1;
    fnReg := EmitLoad(fnVal);
    parStart := gTypes[BaseTy(fnVal.ty)].parStart;
    parCount := gTypes[BaseTy(fnVal.ty)].parCount;
    retTy := gTypes[BaseTy(fnVal.ty)].baseTy;
  ELSE
    Die("call of non-procedure");
  END;

  IF hasParens # 0 THEN
    Expect(TK_LPAREN);
    pi := 0;
    IF gLex.tok # TK_RPAREN THEN
      LOOP
        ParseExpr(ap);
        IF pi >= parCount THEN Die("too many call arguments") END;
        pty := gParams[parStart + pi].ty;
        isVar := gParams[parStart + pi].isVar;
        IF gTypes[pty].kind = TY_DYNARR THEN
          IF ap.isDynArr # 0 THEN
            argRegs[nArgs] := ap.ptrReg; nArgs := nArgs + 1;
            argRegs[nArgs] := EmitDynHigh(ap); nArgs := nArgs + 1;
          ELSIF gTypes[BaseTy(ap.ty)].kind = TY_ARRAY THEN
            argRegs[nArgs] := EmitAddr(ap); nArgs := nArgs + 1;
            hiVal := gTypes[BaseTy(ap.ty)].hi - gTypes[BaseTy(ap.ty)].lo;
            hiR := NewReg();
            EnsureOpen();
            EStr("    "); EReg(hiR); EStr(" = const.i32 "); EInt(LONGINT(hiVal)); ELn();
            argRegs[nArgs] := hiR; nArgs := nArgs + 1;
          ELSIF gTypes[BaseTy(ap.ty)].kind = TY_STRING THEN
            argRegs[nArgs] := EmitAddr(ap); nArgs := nArgs + 1;
            hiVal := ap.cStrLen;
            hiR := NewReg();
            EnsureOpen();
            EStr("    "); EReg(hiR); EStr(" = const.i32 "); EInt(LONGINT(hiVal)); ELn();
            argRegs[nArgs] := hiR; nArgs := nArgs + 1;
          ELSIF (gTypes[BaseTy(ap.ty)].kind = TY_CHAR) AND (ap.kind = VK_CONST) THEN
            sid := InternCharStr(INTEGER(ap.cInt));
            ap.kind := VK_CONST; ap.ty := tyString; ap.cStrId := sid; ap.cStrLen := 1;
            argRegs[nArgs] := EmitAddr(ap); nArgs := nArgs + 1;
            hiR := NewReg();
            EnsureOpen();
            EStr("    "); EReg(hiR); EStr(" = const.i32 1\n");
            argRegs[nArgs] := hiR; nArgs := nArgs + 1;
          ELSE
            (* ARRAY OF BYTE accepts any variable or value *)
            IF ap.kind = VK_VAR THEN
              ptrR := ap.ptrReg;
            ELSE
              slot := AllocFrame(gTypes[BaseTy(ap.ty)].size, gTypes[BaseTy(ap.ty)].align);
              EnsureOpen();
              sp := NewReg();
              EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
              ClearVal(tmp); tmp.kind := VK_VAR; tmp.ty := ap.ty; tmp.ptrReg := sp;
              EmitAssign(tmp, ap);
              ptrR := sp;
            END;
            argRegs[nArgs] := ptrR; nArgs := nArgs + 1;
            elSz := gTypes[BaseTy(ap.ty)].size - 1;
            IF elSz < 0 THEN elSz := 0 END;
            hiR := NewReg();
            EStr("    "); EReg(hiR); EStr(" = const.i32 "); EInt(LONGINT(elSz)); ELn();
            argRegs[nArgs] := hiR; nArgs := nArgs + 1;
          END;
        ELSIF isVar # 0 THEN
          argRegs[nArgs] := EmitAddr(ap); nArgs := nArgs + 1;
        ELSIF (gTypes[BaseTy(pty)].kind = TY_ARRAY) OR (gTypes[BaseTy(pty)].kind = TY_RECORD) THEN
          IF ap.kind = VK_VAR THEN
            argRegs[nArgs] := ap.ptrReg; nArgs := nArgs + 1;
          ELSE
            slot := AllocFrame(gTypes[BaseTy(pty)].size, gTypes[BaseTy(pty)].align);
            EnsureOpen();
            sp := NewReg();
            EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
            ClearVal(tmp); tmp.kind := VK_VAR; tmp.ty := pty; tmp.ptrReg := sp;
            EmitAssign(tmp, ap);
            argRegs[nArgs] := sp; nArgs := nArgs + 1;
          END;
        ELSE
          r := EmitLoad(ap);
          r := EmitCast(r, ap.ty, pty);
          argRegs[nArgs] := r; nArgs := nArgs + 1;
        END;
        pi := pi + 1;
        IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
      END;
    END;
    Expect(TK_RPAREN);
  END;

  EnsureOpen();
  IF isIndirect # 0 THEN
    sigId := InternSig(parStart, parCount, retTy);
    IF retTy # tyVoid THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = call_indirect @__sig_");
    ELSE
      r := 0;
      EStr("    call_indirect @__sig_");
    END;
    EInt(LONGINT(sigId)); EStr(", "); EReg(fnReg); ECh('(');
    FOR i := 0 TO nArgs - 1 DO
      IF i > 0 THEN EStr(", ") END;
      EReg(argRegs[i]);
    END;
    EStr(")\n");
  ELSE
    IF gMods[gSyms[procSym].modIdx].isExtern # 0 THEN
      EnsureExternProc(procSym);
    END;
    hasSL := 0;
    slReg := 0;
    IF gSyms[procSym].lev > 0 THEN
      hasSL := 1;
      slReg := EmitStaticLink(gSyms[procSym].lev);
    END;
    IF retTy # tyVoid THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = call ");
    ELSE
      r := 0;
      EStr("    call ");
    END;
    EProcName(procSym); ECh('(');
    first := 1;
    IF hasSL # 0 THEN EReg(slReg); first := 0 END;
    FOR i := 0 TO nArgs - 1 DO
      IF first = 0 THEN EStr(", ") END;
      first := 0;
      EReg(argRegs[i]);
    END;
    EStr(")\n");
  END;

  ClearVal(fnVal);
  fnVal.kind := VK_REG;
  fnVal.ty := retTy;
  fnVal.reg := r;
END ParseCall;

PROCEDURE ParseStdCall(stdId: INTEGER; VAR res: ValRec);
  VAR a, b: ValRec;
      has2, r, r2, r3, c1, c2, ir, up, al, bk, cur, nxt, dp, sh: INTEGER;
      tyS: PCHAR;
      bt, k: INTEGER;
      ci: LONGINT;
BEGIN
  ClearVal(res);
  IF (stdId = STD_HALT) AND (gLex.tok # TK_LPAREN) THEN
    EnsureOpen();
    EnsureRtExtern("M2__M2RT__Halt", "(%code: i16) -> void cc \"c\"");
    EStr("    call @M2__M2RT__Halt(0)\n    unreachable\n");
    gBlockTerm := 1;
    res.ty := tyVoid;
    RETURN;
  END;

  Expect(TK_LPAREN);
  has2 := 0;
  IF gLex.tok # TK_RPAREN THEN
    ParseExpr(a);
    IF gLex.tok = TK_COMMA THEN
      NextTok();
      ParseExpr(b);
      has2 := 1;
    END;
  END;
  Expect(TK_RPAREN);

  CASE stdId OF
    STD_HALT:
      EnsureOpen();
      EnsureRtExtern("M2__M2RT__Halt", "(%code: i16) -> void cc \"c\"");
      EStr("    call @M2__M2RT__Halt(0)\n    unreachable\n");
      gBlockTerm := 1;
      res.ty := tyVoid

  | STD_ABS:
      bt := BaseTy(a.ty);
      IF a.kind = VK_CONST THEN
        res := a;
        IF IsFloatTy(bt) THEN
          IF res.cFlt < 0.0 THEN res.cFlt := -res.cFlt END;
        ELSE
          IF res.cInt < 0 THEN res.cInt := -res.cInt END;
        END;
      ELSE
        EnsureOpen();
        r := EmitLoad(a);
        r2 := NewReg();
        IF IsFloatTy(bt) THEN
          EStr("    "); EReg(r2); EStr(" = fabs."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
        ELSE
          EStr("    "); EReg(r2); EStr(" = abs."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
        END;
        res.kind := VK_REG; res.ty := bt; res.reg := r2;
      END

  | STD_ADR:
      res.kind := VK_REG;
      res.ty := tyAddr;
      res.reg := EmitAddr(a)

  | STD_CAP:
      IF a.kind = VK_CONST THEN
        res := a;
        IF (res.cInt >= 97) AND (res.cInt <= 122) THEN res.cInt := res.cInt - 32 END;
      ELSE
        EnsureOpen();
        r := EmitLoad(a);
        c1 := NewReg(); EStr("    "); EReg(c1); EStr(" = cmp_ge_u.i8 "); EReg(r); EStr(", 97\n");
        c2 := NewReg(); EStr("    "); EReg(c2); EStr(" = cmp_le_u.i8 "); EReg(r); EStr(", 122\n");
        ir := NewReg(); EStr("    "); EReg(ir); EStr(" = and.i8 "); EReg(c1); EStr(", "); EReg(c2); ELn();
        up := NewReg(); EStr("    "); EReg(up); EStr(" = sub.i8 "); EReg(r); EStr(", 32 [wrap]\n");
        r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = select.i8 "); EReg(ir); EStr(", "); EReg(up); EStr(", "); EReg(r); ELn();
        res.kind := VK_REG; res.ty := tyChar; res.reg := r2;
      END

  | STD_CHR:
      IF a.kind = VK_CONST THEN
        res.kind := VK_CONST; res.ty := tyChar; res.cInt := a.cInt BAND 255;
      ELSE
        r := EmitLoad(a);
        res.kind := VK_REG; res.ty := tyChar; res.reg := EmitCast(r, a.ty, tyChar);
      END

  | STD_ORD:
      IF a.kind = VK_CONST THEN
        res.kind := VK_CONST; res.ty := tyInt; res.cInt := a.cInt;
      ELSE
        r := EmitLoad(a);
        res.kind := VK_REG; res.ty := tyInt; res.reg := EmitCast(r, a.ty, tyInt);
      END

  | STD_ODD:
      IF a.kind = VK_CONST THEN
        res.kind := VK_CONST; res.ty := tyBool; res.cInt := a.cInt BAND 1;
      ELSE
        EnsureOpen();
        bt := BaseTy(a.ty);
        r := EmitLoad(a);
        r2 := NewReg();
        EStr("    "); EReg(r2); EStr(" = and."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); EStr(", 1\n");
        r3 := EmitCast(r2, bt, tyBool);
        res.kind := VK_REG; res.ty := tyBool; res.reg := r3;
      END

  | STD_LONG:
      IF has2 # 0 THEN
        EnsureOpen();
        r := EmitCast(EmitLoad(a), a.ty, tyLongInt);
        r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = shl.i32 "); EReg(r); EStr(", 16 [mask]\n");
        r := EmitLoad(b);
        r3 := NewReg(); EStr("    "); EReg(r3); EStr(" = zext.i32 "); EReg(r); ELn();
        cur := NewReg(); EStr("    "); EReg(cur); EStr(" = or.i32 "); EReg(r2); EStr(", "); EReg(r3); ELn();
        res.kind := VK_REG; res.ty := tyLongInt; res.reg := cur;
      ELSIF gTypes[BaseTy(a.ty)].kind = TY_REAL THEN
        IF a.kind = VK_CONST THEN
          res := a; res.ty := tyLongReal;
        ELSE
          r := EmitLoad(a);
          res.kind := VK_REG; res.ty := tyLongReal; res.reg := EmitCast(r, a.ty, tyLongReal);
        END;
      ELSE
        IF a.kind = VK_CONST THEN
          res.kind := VK_CONST; res.ty := tyLongInt; res.cInt := a.cInt;
        ELSE
          r := EmitLoad(a);
          res.kind := VK_REG; res.ty := tyLongInt; res.reg := EmitCast(r, a.ty, tyLongInt);
        END;
      END

  | STD_SHORT:
      IF gTypes[BaseTy(a.ty)].kind = TY_LONGREAL THEN
        IF a.kind = VK_CONST THEN
          res := a; res.ty := tyReal;
        ELSE
          r := EmitLoad(a);
          res.kind := VK_REG; res.ty := tyReal; res.reg := EmitCast(r, a.ty, tyReal);
        END;
      ELSE
        IF a.kind = VK_CONST THEN
          res.kind := VK_CONST; res.ty := tyInt; res.cInt := a.cInt;
        ELSE
          r := EmitLoad(a);
          res.kind := VK_REG; res.ty := tyInt; res.reg := EmitCast(r, a.ty, tyInt);
        END;
      END

  | STD_FLOAT:
      IF a.kind = VK_CONST THEN
        res.kind := VK_CONST; res.ty := tyReal; res.cFlt := LONGREAL(a.cInt);
      ELSE
        EnsureOpen();
        r := EmitLoadI32(a);
        r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = sitofp.f32 "); EReg(r); ELn();
        res.kind := VK_REG; res.ty := tyReal; res.reg := r2;
      END

  | STD_FLOATD:
      IF a.kind = VK_CONST THEN
        res.kind := VK_CONST; res.ty := tyLongReal; res.cFlt := LONGREAL(a.cInt);
      ELSE
        EnsureOpen();
        r := EmitLoadI32(a);
        r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = sitofp.f64 "); EReg(r); ELn();
        res.kind := VK_REG; res.ty := tyLongReal; res.reg := r2;
      END

  | STD_TRUNC:
      EnsureOpen();
      r := EmitLoad(a);
      r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = fptosi.i16 "); EReg(r); EStr(" [sat]\n");
      res.kind := VK_REG; res.ty := tyInt; res.reg := r2

  | STD_TRUNCD:
      EnsureOpen();
      r := EmitLoad(a);
      r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = fptosi.i32 "); EReg(r); EStr(" [sat]\n");
      res.kind := VK_REG; res.ty := tyLongInt; res.reg := r2

  | STD_SQRT:
      EnsureOpen();
      bt := BaseTy(a.ty);
      r := EmitLoad(a);
      r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = fsqrt."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
      res.kind := VK_REG; res.ty := bt; res.reg := r2

  | STD_ENTIER:
      EnsureOpen();
      bt := BaseTy(a.ty);
      r := EmitLoad(a);
      r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = floor."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
      r3 := NewReg(); EStr("    "); EReg(r3); EStr(" = fptosi.i32 "); EReg(r2); EStr(" [sat]\n");
      res.kind := VK_REG; res.ty := tyLongInt; res.reg := r3

  | STD_ROUND:
      EnsureOpen();
      bt := BaseTy(a.ty);
      r := EmitLoad(a);
      r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = round."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
      r3 := NewReg(); EStr("    "); EReg(r3); EStr(" = fptosi.i32 "); EReg(r2); EStr(" [sat]\n");
      res.kind := VK_REG; res.ty := tyLongInt; res.reg := r3

  | STD_HIGH:
      IF a.isDynArr # 0 THEN
        r := EmitDynHigh(a);
        r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = trunc.i16 "); EReg(r); ELn();
        res.kind := VK_REG; res.ty := tyInt; res.reg := r2;
      ELSE
        res.kind := VK_CONST; res.ty := tyInt;
        res.cInt := LONGINT(gTypes[BaseTy(a.ty)].hi);
      END

  | STD_SIZE, STD_TSIZE:
      res.kind := VK_CONST; res.ty := tyInt;
      res.cInt := LONGINT(gTypes[a.ty].size)

  | STD_MAX:
      res.kind := VK_CONST; res.ty := a.ty;
      k := gTypes[a.ty].kind;
      IF k = TY_BOOL THEN res.cInt := 1
      ELSIF k = TY_CHAR THEN res.cInt := 255
      ELSIF k = TY_INT THEN res.cInt := 32767
      ELSIF k = TY_LONGINT THEN res.cInt := 2147483647
      ELSIF k = TY_ENUM THEN res.cInt := LONGINT(gTypes[a.ty].hi)
      ELSIF k = TY_RANGE THEN res.cInt := LONGINT(gTypes[a.ty].hi); res.ty := gTypes[a.ty].baseTy
      ELSE res.cInt := 0
      END

  | STD_MIN:
      res.kind := VK_CONST; res.ty := a.ty;
      k := gTypes[a.ty].kind;
      IF k = TY_BOOL THEN res.cInt := 0
      ELSIF k = TY_CHAR THEN res.cInt := 0
      ELSIF k = TY_INT THEN res.cInt := -32768
      ELSIF k = TY_LONGINT THEN res.cInt := -2147483647 - 1
      ELSIF k = TY_ENUM THEN res.cInt := 0
      ELSIF k = TY_RANGE THEN res.cInt := LONGINT(gTypes[a.ty].lo); res.ty := gTypes[a.ty].baseTy
      ELSE res.cInt := 0
      END

  | STD_VAL:
      IF (b.kind = VK_CONST) AND (NOT IsFloatTy(a.ty)) AND (NOT IsFloatTy(b.ty)) AND
         (NOT IsPtrLike(a.ty)) AND (NOT IsPtrLike(b.ty)) THEN
        res.kind := VK_CONST; res.ty := a.ty; res.cInt := b.cInt;
      ELSE
        r := EmitLoad(b);
        res.kind := VK_REG; res.ty := a.ty; res.reg := EmitCast(r, b.ty, a.ty);
      END

  | STD_INC, STD_DEC:
      EnsureOpen();
      bt := BaseTy(a.ty);
      bk := gTypes[bt].kind;
      dp := a.ptrReg;
      IF bk = TY_ADDR THEN
        cur := NewReg(); EStr("    "); EReg(cur); EStr(" = load.ptr "); EReg(dp); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
        r := NewReg(); EStr("    "); EReg(r); EStr(" = ptrtoint.iptr "); EReg(cur); ELn();
        IF has2 # 0 THEN r2 := EmitLoadIptr(b)
        ELSE r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = const.iptr 1\n"); END;
        nxt := NewReg();
        IF stdId = STD_INC THEN
          EStr("    "); EReg(nxt); EStr(" = add.iptr "); EReg(r); EStr(", "); EReg(r2); EStr(" [wrap]\n");
        ELSE
          EStr("    "); EReg(nxt); EStr(" = sub.iptr "); EReg(r); EStr(", "); EReg(r2); EStr(" [wrap]\n");
        END;
        r3 := NewReg(); EStr("    "); EReg(r3); EStr(" = inttoptr.ptr "); EReg(nxt); ELn();
        EStr("    store.ptr "); EReg(r3); EStr(", "); EReg(dp); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
      ELSE
        tyS := PirTyStr(bt);
        al := gTypes[bt].align;
        cur := NewReg(); EStr("    "); EReg(cur); EStr(" = load."); EStr(tyS); ECh(' '); EReg(dp); EStr(", align "); EInt(LONGINT(al)); ELn();
        IF has2 # 0 THEN
          r2 := EmitCast(EmitLoad(b), b.ty, bt);
        ELSE
          r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = const."); EStr(tyS); EStr(" 1\n");
        END;
        nxt := NewReg();
        IF stdId = STD_INC THEN
          EStr("    "); EReg(nxt); EStr(" = add."); EStr(tyS); ECh(' '); EReg(cur); EStr(", "); EReg(r2); EStr(" [wrap]\n");
        ELSE
          EStr("    "); EReg(nxt); EStr(" = sub."); EStr(tyS); ECh(' '); EReg(cur); EStr(", "); EReg(r2); EStr(" [wrap]\n");
        END;
        EStr("    store."); EStr(tyS); ECh(' '); EReg(nxt); EStr(", "); EReg(dp); EStr(", align "); EInt(LONGINT(al)); ELn();
      END;
      res.ty := tyVoid

  | STD_INCL, STD_EXCL:
      EnsureOpen();
      dp := a.ptrReg;
      cur := NewReg(); EStr("    "); EReg(cur); EStr(" = load.i16 "); EReg(dp); EStr(", align 2\n");
      sh := EmitCast(EmitLoad(b), b.ty, tyInt);
      r := NewReg(); EStr("    "); EReg(r); EStr(" = shl.i16 1, "); EReg(sh); EStr(" [mask]\n");
      nxt := NewReg();
      IF stdId = STD_INCL THEN
        EStr("    "); EReg(nxt); EStr(" = or.i16 "); EReg(cur); EStr(", "); EReg(r); ELn();
      ELSE
        r2 := NewReg(); EStr("    "); EReg(r2); EStr(" = not.i16 "); EReg(r); ELn();
        EStr("    "); EReg(nxt); EStr(" = and.i16 "); EReg(cur); EStr(", "); EReg(r2); ELn();
      END;
      EStr("    store.i16 "); EReg(nxt); EStr(", "); EReg(dp); EStr(", align 2\n");
      res.ty := tyVoid

  | STD_ASH, STD_LSH, STD_ROT, STD_MSK:
      EnsureOpen();
      bt := BaseTy(a.ty);
      tyS := PirTyStr(bt);
      r := EmitLoad(a);
      r2 := EmitCast(EmitLoad(b), b.ty, bt);
      IF stdId = STD_MSK THEN
        ci := (LONGINT(1) SHL b.cInt) - 1;
        r3 := NewReg(); EStr("    "); EReg(r3); EStr(" = and."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EInt(ci); ELn();
      ELSE
        c1 := NewReg(); EStr("    "); EReg(c1); EStr(" = cmp_lt_s."); EStr(tyS); ECh(' '); EReg(r2); EStr(", 0\n");
        c2 := NewReg(); EStr("    "); EReg(c2); EStr(" = neg."); EStr(tyS); ECh(' '); EReg(r2); ELn();
        ir := NewReg(); up := NewReg();
        IF stdId = STD_ASH THEN
          EStr("    "); EReg(ir); EStr(" = shl."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EReg(r2); EStr(" [mask]\n");
          EStr("    "); EReg(up); EStr(" = sar."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EReg(c2); EStr(" [mask]\n");
        ELSIF stdId = STD_LSH THEN
          EStr("    "); EReg(ir); EStr(" = shl."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EReg(r2); EStr(" [mask]\n");
          EStr("    "); EReg(up); EStr(" = shr."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EReg(c2); EStr(" [mask]\n");
        ELSE
          EStr("    "); EReg(ir); EStr(" = rotl."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EReg(r2); ELn();
          EStr("    "); EReg(up); EStr(" = rotr."); EStr(tyS); ECh(' '); EReg(r); EStr(", "); EReg(c2); ELn();
        END;
        r3 := NewReg(); EStr("    "); EReg(r3); EStr(" = select."); EStr(tyS); ECh(' '); EReg(c1); EStr(", "); EReg(up); EStr(", "); EReg(ir); ELn();
      END;
      res.kind := VK_REG; res.ty := bt; res.reg := r3
  ELSE
    Die("unknown standard proc");
  END;
END ParseStdCall;

(* ========================================================================= *)
(* Expression Parser & Codegen                                               *)
(* ========================================================================= *)

PROCEDURE ParseDesignator(VAR v: ValRec);
  VAR nameOff, sym, withSlot, fldIdx, mIdx, p, p2, idxR, adjR, byteOff, lo, elSz, bt: INTEGER;
      iv: ValRec;
BEGIN
  IF gLex.tok # TK_IDENT THEN Die("expected identifier in designator") END;
  nameOff := gLex.tokOff;
  NextTok();
  sym := Lookup(nameOff, withSlot, fldIdx);
  IF sym = -1 THEN
    Die2("undeclared identifier", @gStrPool[nameOff]);
  END;

  IF sym = -2 THEN
    (* Field via enclosing WITH *)
    EnsureOpen();
    p := NewReg();
    EStr("    "); EReg(p); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(withSlot)); EStr(" [wrap]\n");
    p2 := NewReg();
    EStr("    "); EReg(p2); EStr(" = load.ptr "); EReg(p); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
    IF gFields[fldIdx].offset # 0 THEN
      p := NewReg();
      EStr("    "); EReg(p); EStr(" = ptr_add.iptr "); EReg(p2); EStr(", ");
      EInt(LONGINT(gFields[fldIdx].offset)); EStr(" [wrap]\n");
      p2 := p;
    END;
    ClearVal(v);
    v.kind := VK_VAR;
    v.ty := gFields[fldIdx].ty;
    v.ptrReg := p2;
  ELSE
    (* Qualified module access M.x *)
    WHILE (gSyms[sym].kind = SK_MOD) AND (gLex.tok = TK_DOT) DO
      mIdx := gSyms[sym].modIdx;
      NextTok();
      IF gLex.tok # TK_IDENT THEN Die("expected identifier after module dot") END;
      nameOff := gLex.tokOff;
      NextTok();
      sym := LookupInScope(gMods[mIdx].scopeIdx, nameOff);
      IF sym < 0 THEN Die2("undeclared exported identifier", @gStrPool[nameOff]) END;
    END;

    ClearVal(v);
    IF gSyms[sym].kind = SK_CONST THEN
      v.kind := VK_CONST;
      v.ty := gSyms[sym].ty;
      v.cInt := gSyms[sym].cInt;
      v.cFlt := gSyms[sym].cFlt;
      v.cStrId := gSyms[sym].cStrId;
      v.cStrLen := gSyms[sym].cStrLen;
    ELSIF gSyms[sym].kind = SK_TYPE THEN
      v.kind := VK_TYPE;
      v.ty := gSyms[sym].ty;
    ELSIF gSyms[sym].kind = SK_PROC THEN
      v.kind := VK_PROC;
      v.ty := gSyms[sym].ty;
      v.symIdx := sym;
    ELSIF gSyms[sym].kind = SK_STD THEN
      v.kind := VK_STD;
      v.ty := gSyms[sym].ty;
      v.symIdx := sym;
    ELSIF (gSyms[sym].kind = SK_VAR) OR (gSyms[sym].kind = SK_PARAM) THEN
      EmitSymAddr(sym, v);
    ELSE
      Die("invalid identifier in expression");
    END;
  END;

  (* Selectors: .field, [idx], ^ *)
  LOOP
    IF gLex.tok = TK_DOT THEN
      NextTok();
      IF gLex.tok # TK_IDENT THEN Die("expected field name") END;
      nameOff := gLex.tokOff;
      NextTok();
      bt := BaseTy(v.ty);
      IF gTypes[bt].kind # TY_RECORD THEN Die("field access on non-record") END;
      fldIdx := LookupField(bt, nameOff);
      IF fldIdx < 0 THEN Die2("unknown record field", @gStrPool[nameOff]) END;
      IF gFields[fldIdx].offset # 0 THEN
        EnsureOpen();
        p := NewReg();
        EStr("    "); EReg(p); EStr(" = ptr_add.iptr "); EReg(v.ptrReg);
        EStr(", "); EInt(LONGINT(gFields[fldIdx].offset)); EStr(" [wrap]\n");
        v.ptrReg := p;
      END;
      v.ty := gFields[fldIdx].ty;
      v.isDynArr := 0;
    ELSIF gLex.tok = TK_LBRACK THEN
      NextTok();
      LOOP
        ParseExpr(iv);
        bt := BaseTy(v.ty);
        IF (gTypes[bt].kind # TY_ARRAY) AND (gTypes[bt].kind # TY_DYNARR) THEN
          Die("index on non-array");
        END;
        elSz := gTypes[gTypes[bt].baseTy].size;
        EnsureOpen();
        idxR := EmitLoadIptr(iv);
        lo := 0;
        IF gTypes[bt].kind = TY_ARRAY THEN lo := gTypes[bt].lo END;
        IF lo # 0 THEN
          adjR := NewReg();
          EStr("    "); EReg(adjR); EStr(" = sub.iptr "); EReg(idxR);
          EStr(", "); EInt(LONGINT(lo)); EStr(" [wrap]\n");
          idxR := adjR;
        END;
        IF elSz # 1 THEN
          byteOff := NewReg();
          EStr("    "); EReg(byteOff); EStr(" = mul.iptr "); EReg(idxR);
          EStr(", "); EInt(LONGINT(elSz)); EStr(" [wrap]\n");
        ELSE
          byteOff := idxR;
        END;
        p := NewReg();
        EStr("    "); EReg(p); EStr(" = ptr_add.iptr "); EReg(v.ptrReg);
        EStr(", "); EReg(byteOff); EStr(" [wrap]\n");
        v.ptrReg := p;
        v.ty := gTypes[bt].baseTy;
        v.isDynArr := 0;
        IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
      END;
      Expect(TK_RBRACK);
    ELSIF gLex.tok = TK_CARET THEN
      NextTok();
      bt := BaseTy(v.ty);
      p := EmitLoad(v);
      ClearVal(v);
      v.kind := VK_VAR;
      IF gTypes[bt].kind = TY_PTR THEN v.ty := gTypes[bt].baseTy
      ELSE v.ty := tyByte END;
      v.ptrReg := p;
    ELSE
      EXIT;
    END;
  END;
END ParseDesignator;

PROCEDURE ParseSetLit(setTy: INTEGER; VAR v: ValRec);
  VAR e1, e2: ValRec;
      accConst, hasDyn, accReg, r1, r2, diff, cnt, m1, m2, sh, ok, nr: INTEGER;
      lo, hi, k: INTEGER;
BEGIN
  Expect(TK_LBRACE);
  accConst := 0;
  hasDyn := 0;
  accReg := 0;
  IF gLex.tok # TK_RBRACE THEN
    LOOP
      ParseExpr(e1);
      IF gLex.tok = TK_DOTDOT THEN
        NextTok();
        ParseExpr(e2);
        IF (e1.kind = VK_CONST) AND (e2.kind = VK_CONST) THEN
          lo := INTEGER(e1.cInt); hi := INTEGER(e2.cInt);
          FOR k := lo TO hi DO
            accConst := accConst BOR (1 SHL k);
          END;
        ELSE
          EnsureOpen();
          r1 := EmitLoadI32(e1);
          r2 := EmitLoadI32(e2);
          ok := NewReg(); EStr("    "); EReg(ok); EStr(" = cmp_le_s.i32 "); EReg(r1); EStr(", "); EReg(r2); ELn();
          diff := NewReg(); EStr("    "); EReg(diff); EStr(" = sub.i32 "); EReg(r2); EStr(", "); EReg(r1); EStr(" [wrap]\n");
          cnt := NewReg(); EStr("    "); EReg(cnt); EStr(" = add.i32 "); EReg(diff); EStr(", 1 [wrap]\n");
          m1 := NewReg(); EStr("    "); EReg(m1); EStr(" = shl.i32 1, "); EReg(cnt); EStr(" [mask]\n");
          m2 := NewReg(); EStr("    "); EReg(m2); EStr(" = sub.i32 "); EReg(m1); EStr(", 1 [wrap]\n");
          sh := NewReg(); EStr("    "); EReg(sh); EStr(" = shl.i32 "); EReg(m2); EStr(", "); EReg(r1); EStr(" [mask]\n");
          m1 := NewReg(); EStr("    "); EReg(m1); EStr(" = select.i32 "); EReg(ok); EStr(", "); EReg(sh); EStr(", 0\n");
          nr := NewReg(); EStr("    "); EReg(nr); EStr(" = trunc.i16 "); EReg(m1); ELn();
          IF hasDyn = 0 THEN accReg := nr; hasDyn := 1
          ELSE
            m2 := NewReg(); EStr("    "); EReg(m2); EStr(" = or.i16 "); EReg(accReg); EStr(", "); EReg(nr); ELn();
            accReg := m2;
          END;
        END;
      ELSE
        IF e1.kind = VK_CONST THEN
          accConst := accConst BOR (1 SHL INTEGER(e1.cInt));
        ELSE
          EnsureOpen();
          r1 := EmitCast(EmitLoad(e1), e1.ty, tyInt);
          nr := NewReg(); EStr("    "); EReg(nr); EStr(" = shl.i16 1, "); EReg(r1); EStr(" [mask]\n");
          IF hasDyn = 0 THEN accReg := nr; hasDyn := 1
          ELSE
            m2 := NewReg(); EStr("    "); EReg(m2); EStr(" = or.i16 "); EReg(accReg); EStr(", "); EReg(nr); ELn();
            accReg := m2;
          END;
        END;
      END;
      IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
    END;
  END;
  Expect(TK_RBRACE);
  ClearVal(v);
  v.ty := setTy;
  IF hasDyn = 0 THEN
    v.kind := VK_CONST;
    IF accConst > 32767 THEN accConst := accConst - 65536 END;
    v.cInt := LONGINT(accConst);
  ELSE
    IF accConst # 0 THEN
      IF accConst > 32767 THEN accConst := accConst - 65536 END;
      nr := NewReg();
      EStr("    "); EReg(nr); EStr(" = or.i16 "); EReg(accReg); EStr(", "); EInt(LONGINT(accConst)); ELn();
      accReg := nr;
    END;
    v.kind := VK_REG;
    v.reg := accReg;
  END;
END ParseSetLit;

PROCEDURE ParseFactor(VAR v: ValRec);
  VAR dstTy, r, r2: INTEGER;
      inner: ValRec;
BEGIN
  ClearVal(v);
  IF gLex.tok = TK_INT THEN
    v.kind := VK_CONST; v.ty := tyInt; v.cInt := gLex.tokInt; NextTok();
  ELSIF gLex.tok = TK_LONGINT THEN
    v.kind := VK_CONST; v.ty := tyLongInt; v.cInt := gLex.tokInt; NextTok();
  ELSIF gLex.tok = TK_CHAR THEN
    v.kind := VK_CONST; v.ty := tyChar; v.cInt := gLex.tokInt; NextTok();
  ELSIF gLex.tok = TK_REAL THEN
    v.kind := VK_CONST; v.ty := tyReal; v.cFlt := gLex.tokFlt; NextTok();
  ELSIF gLex.tok = TK_LONGREAL THEN
    v.kind := VK_CONST; v.ty := tyLongReal; v.cFlt := gLex.tokFlt; NextTok();
  ELSIF gLex.tok = TK_STR THEN
    v.kind := VK_CONST; v.ty := tyString;
    v.cStrId := InternString(gLex.tokOff, gLex.tokLen);
    v.cStrLen := gLex.tokLen;
    NextTok();
  ELSIF gLex.tok = TK_LPAREN THEN
    NextTok(); ParseExpr(v); Expect(TK_RPAREN);
  ELSIF gLex.tok = TK_LBRACE THEN
    ParseSetLit(tyBitset, v);
  ELSIF gLex.tok = TK_NOT THEN
    NextTok(); ParseFactor(v);
    IF v.kind = VK_CONST THEN
      IF v.cInt = 0 THEN v.cInt := 1 ELSE v.cInt := 0 END;
      v.ty := tyBool;
    ELSE
      EnsureOpen();
      r := EmitLoadBool(v);
      r2 := NewReg();
      EStr("    "); EReg(r2); EStr(" = cmp_eq.i8 "); EReg(r); EStr(", 0\n");
      v.kind := VK_REG; v.ty := tyBool; v.reg := r2;
    END;
  ELSIF gLex.tok = TK_IDENT THEN
    ParseDesignator(v);
    IF (v.kind = VK_TYPE) AND (gLex.tok = TK_LBRACE) THEN
      ParseSetLit(v.ty, v);
    ELSIF v.kind = VK_STD THEN
      ParseStdCall(gSyms[v.symIdx].offset, v);
    ELSIF gLex.tok = TK_LPAREN THEN
      IF v.kind = VK_TYPE THEN
        dstTy := v.ty;
        NextTok(); ParseExpr(inner); Expect(TK_RPAREN);
        r := EmitLoad(inner);
        v.kind := VK_REG; v.ty := dstTy; v.reg := EmitCast(r, inner.ty, dstTy);
      ELSE
        ParseCall(v, 1);
      END;
    END;
  ELSE
    Die("unexpected token in factor");
  END;
END ParseFactor;

PROCEDURE PromotePair(VAR a, b: ValRec): INTEGER;
  VAR ta, tb, ka, kb: INTEGER;
BEGIN
  ta := BaseTy(a.ty); tb := BaseTy(b.ty);
  ka := gTypes[ta].kind; kb := gTypes[tb].kind;
  IF ta = tb THEN RETURN ta END;
  IF (ka = TY_LONGREAL) OR (kb = TY_LONGREAL) THEN RETURN tyLongReal END;
  IF (ka = TY_REAL) OR (kb = TY_REAL) THEN RETURN tyReal END;
  IF (ka = TY_ADDR) OR (kb = TY_ADDR) THEN
    IF ka = TY_PTR THEN RETURN ta END;
    IF kb = TY_PTR THEN RETURN tb END;
    RETURN tyAddr;
  END;
  IF (ka = TY_PTR) OR (kb = TY_PTR) THEN
    IF ka = TY_PTR THEN RETURN ta ELSE RETURN tb END;
  END;
  IF (ka = TY_LONGINT) OR (kb = TY_LONGINT) THEN RETURN tyLongInt END;
  IF (ka = TY_LONGCARD) OR (kb = TY_LONGCARD) THEN RETURN tyLongCard END;
  IF (ka = TY_INT) OR (kb = TY_INT) THEN RETURN tyInt END;
  RETURN ta;
END PromotePair;

PROCEDURE EmitBinOp(op: INTEGER; VAR a, b: ValRec);
  VAR resTy, k, rx, ry, r, xi, yi, ri, q, rem, rnz, xb, neg, adj, adjv: INTEGER;
      tyS: PCHAR;
BEGIN
  resTy := PromotePair(a, b);
  k := gTypes[resTy].kind;

  (* Constant folding *)
  IF (a.kind = VK_CONST) AND (b.kind = VK_CONST) AND (NOT IsPtrLike(resTy)) THEN
    IF IsFloatTy(resTy) THEN
      IF op = TK_PLUS THEN a.cFlt := a.cFlt + b.cFlt
      ELSIF op = TK_MINUS THEN a.cFlt := a.cFlt - b.cFlt
      ELSIF op = TK_STAR THEN a.cFlt := a.cFlt * b.cFlt
      ELSIF op = TK_SLASH THEN a.cFlt := a.cFlt / b.cFlt
      END;
      a.ty := resTy; RETURN;
    ELSIF k = TY_SET THEN
      IF op = TK_PLUS THEN a.cInt := a.cInt BOR b.cInt
      ELSIF op = TK_MINUS THEN a.cInt := a.cInt BAND (-1 - b.cInt)
      ELSIF op = TK_STAR THEN a.cInt := a.cInt BAND b.cInt
      ELSIF op = TK_SLASH THEN a.cInt := a.cInt BXOR b.cInt
      END;
      a.ty := resTy; RETURN;
    ELSE
      IF op = TK_PLUS THEN a.cInt := a.cInt + b.cInt
      ELSIF op = TK_MINUS THEN a.cInt := a.cInt - b.cInt
      ELSIF op = TK_STAR THEN a.cInt := a.cInt * b.cInt
      ELSIF op = TK_DIV THEN a.cInt := a.cInt DIV b.cInt
      ELSIF op = TK_MOD THEN a.cInt := a.cInt MOD b.cInt
      END;
      a.ty := resTy; RETURN;
    END;
  END;

  EnsureOpen();
  IF k = TY_ADDR THEN
    xi := EmitLoadIptr(a);
    yi := EmitLoadIptr(b);
    ri := NewReg();
    IF op = TK_PLUS THEN EStr("    "); EReg(ri); EStr(" = add.iptr "); EReg(xi); EStr(", "); EReg(yi); EStr(" [wrap]\n");
    ELSE EStr("    "); EReg(ri); EStr(" = sub.iptr "); EReg(xi); EStr(", "); EReg(yi); EStr(" [wrap]\n"); END;
    r := NewReg(); EStr("    "); EReg(r); EStr(" = inttoptr.ptr "); EReg(ri); ELn();
    a.kind := VK_REG; a.ty := tyAddr; a.reg := r;
    RETURN;
  END;

  rx := EmitCast(EmitLoad(a), a.ty, resTy);
  ry := EmitCast(EmitLoad(b), b.ty, resTy);
  tyS := PirTyStr(resTy);

  IF IsFloatTy(resTy) THEN
    r := NewReg();
    IF op = TK_PLUS THEN EStr("    "); EReg(r); EStr(" = fadd.");
    ELSIF op = TK_MINUS THEN EStr("    "); EReg(r); EStr(" = fsub.");
    ELSIF op = TK_STAR THEN EStr("    "); EReg(r); EStr(" = fmul.");
    ELSE EStr("    "); EReg(r); EStr(" = fdiv."); END;
    EStr(tyS); ECh(' '); EReg(rx); EStr(", "); EReg(ry); ELn();
    a.kind := VK_REG; a.ty := resTy; a.reg := r; RETURN;
  END;

  IF k = TY_SET THEN
    r := NewReg();
    IF op = TK_PLUS THEN
      EStr("    "); EReg(r); EStr(" = or.i16 "); EReg(rx); EStr(", "); EReg(ry); ELn();
    ELSIF op = TK_STAR THEN
      EStr("    "); EReg(r); EStr(" = and.i16 "); EReg(rx); EStr(", "); EReg(ry); ELn();
    ELSIF op = TK_SLASH THEN
      EStr("    "); EReg(r); EStr(" = xor.i16 "); EReg(rx); EStr(", "); EReg(ry); ELn();
    ELSE (* minus *)
      xi := NewReg(); EStr("    "); EReg(xi); EStr(" = not.i16 "); EReg(ry); ELn();
      EStr("    "); EReg(r); EStr(" = and.i16 "); EReg(rx); EStr(", "); EReg(xi); ELn();
    END;
    a.kind := VK_REG; a.ty := resTy; a.reg := r; RETURN;
  END;

  IF (op = TK_DIV) OR (op = TK_MOD) THEN
    IF (k = TY_LONGCARD) OR (k = TY_WORD) OR (k = TY_BYTE) THEN
      r := NewReg();
      IF op = TK_DIV THEN EStr("    "); EReg(r); EStr(" = div_u.");
      ELSE EStr("    "); EReg(r); EStr(" = rem_u."); END;
      EStr(tyS); ECh(' '); EReg(rx); EStr(", "); EReg(ry); EStr(" [trap]\n");
    ELSE
      q := NewReg(); EStr("    "); EReg(q); EStr(" = div_s."); EStr(tyS); ECh(' '); EReg(rx); EStr(", "); EReg(ry); EStr(" [trap]\n");
      rem := NewReg(); EStr("    "); EReg(rem); EStr(" = rem_s."); EStr(tyS); ECh(' '); EReg(rx); EStr(", "); EReg(ry); EStr(" [trap]\n");
      rnz := NewReg(); EStr("    "); EReg(rnz); EStr(" = cmp_ne."); EStr(tyS); ECh(' '); EReg(rem); EStr(", 0\n");
      xb := NewReg(); EStr("    "); EReg(xb); EStr(" = xor."); EStr(tyS); ECh(' '); EReg(rem); EStr(", "); EReg(ry); ELn();
      neg := NewReg(); EStr("    "); EReg(neg); EStr(" = cmp_lt_s."); EStr(tyS); ECh(' '); EReg(xb); EStr(", 0\n");
      adj := NewReg(); EStr("    "); EReg(adj); EStr(" = and.i8 "); EReg(rnz); EStr(", "); EReg(neg); ELn();
      adjv := NewReg(); r := NewReg();
      IF op = TK_DIV THEN
        EStr("    "); EReg(adjv); EStr(" = sub."); EStr(tyS); ECh(' '); EReg(q); EStr(", 1 [wrap]\n");
        EStr("    "); EReg(r); EStr(" = select."); EStr(tyS); ECh(' '); EReg(adj); EStr(", "); EReg(adjv); EStr(", "); EReg(q); ELn();
      ELSE
        EStr("    "); EReg(adjv); EStr(" = add."); EStr(tyS); ECh(' '); EReg(rem); EStr(", "); EReg(ry); EStr(" [wrap]\n");
        EStr("    "); EReg(r); EStr(" = select."); EStr(tyS); ECh(' '); EReg(adj); EStr(", "); EReg(adjv); EStr(", "); EReg(rem); ELn();
      END;
    END;
    a.kind := VK_REG; a.ty := resTy; a.reg := r; RETURN;
  END;

  r := NewReg();
  IF op = TK_PLUS THEN EStr("    "); EReg(r); EStr(" = add.");
  ELSIF op = TK_MINUS THEN EStr("    "); EReg(r); EStr(" = sub.");
  ELSE EStr("    "); EReg(r); EStr(" = mul."); END;
  EStr(tyS); ECh(' '); EReg(rx); EStr(", "); EReg(ry); EStr(" [wrap]\n");
  a.kind := VK_REG; a.ty := resTy; a.reg := r;
END EmitBinOp;

PROCEDURE ParseTerm(VAR v: ValRec);
  VAR op, slot, skipLbl, rhsLbl, c, sp, cy, sp2, resR: INTEGER;
      rhs: ValRec;
BEGIN
  ParseFactor(v);
  WHILE (gLex.tok = TK_STAR) OR (gLex.tok = TK_SLASH) OR
        (gLex.tok = TK_DIV) OR (gLex.tok = TK_MOD) OR (gLex.tok = TK_AND) DO
    op := gLex.tok;
    NextTok();
    IF op = TK_AND THEN
      IF v.kind = VK_CONST THEN
        ParseFactor(rhs);
        IF v.cInt # 0 THEN v := rhs
        ELSE ClearVal(v); v.kind := VK_CONST; v.ty := tyBool; v.cInt := 0 END;
      ELSE
        EnsureOpen();
        c := EmitLoadBool(v);
        slot := AllocFrame(1, 1);
        skipLbl := NewLbl(); rhsLbl := NewLbl();
        sp := NewReg();
        EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
        EStr("    store.i8 0, "); EReg(sp); EStr(", align 1\n");
        EStr("    br "); EReg(c); EStr(", "); ELbl(rhsLbl); EStr(", "); ELbl(skipLbl); ELn();
        gBlockTerm := 1;
        EmitLblDef(rhsLbl);
        ParseFactor(rhs);
        EnsureOpen();
        cy := EmitLoadBool(rhs);
        sp2 := NewReg();
        EStr("    "); EReg(sp2); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
        EStr("    store.i8 "); EReg(cy); EStr(", "); EReg(sp2); EStr(", align 1\n");
        EmitLblDef(skipLbl);
        sp2 := NewReg();
        EStr("    "); EReg(sp2); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
        resR := NewReg();
        EStr("    "); EReg(resR); EStr(" = load.i8 "); EReg(sp2); EStr(", align 1\n");
        ClearVal(v); v.kind := VK_REG; v.ty := tyBool; v.reg := resR;
      END;
    ELSE
      ParseFactor(rhs);
      EmitBinOp(op, v, rhs);
    END;
  END;
END ParseTerm;

PROCEDURE ParseSimpleExpr(VAR v: ValRec);
  VAR neg, op, r, r2, slot, skipLbl, rhsLbl, c, sp, cy, sp2, resR, bt: INTEGER;
      rhs: ValRec;
BEGIN
  neg := 0;
  IF gLex.tok = TK_MINUS THEN neg := 1; NextTok()
  ELSIF gLex.tok = TK_PLUS THEN NextTok() END;
  ParseTerm(v);
  IF neg # 0 THEN
    bt := BaseTy(v.ty);
    IF v.kind = VK_CONST THEN
      IF IsFloatTy(bt) THEN v.cFlt := -v.cFlt
      ELSIF gTypes[bt].kind = TY_SET THEN v.cInt := -1 - v.cInt
      ELSE v.cInt := -v.cInt END;
    ELSE
      EnsureOpen();
      r := EmitLoad(v);
      r2 := NewReg();
      IF IsFloatTy(bt) THEN
        EStr("    "); EReg(r2); EStr(" = fneg."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
      ELSIF gTypes[bt].kind = TY_SET THEN
        EStr("    "); EReg(r2); EStr(" = not.i16 "); EReg(r); ELn();
      ELSE
        EStr("    "); EReg(r2); EStr(" = neg."); EStr(PirTyStr(bt)); ECh(' '); EReg(r); ELn();
      END;
      v.kind := VK_REG; v.reg := r2;
    END;
  END;

  WHILE (gLex.tok = TK_PLUS) OR (gLex.tok = TK_MINUS) OR (gLex.tok = TK_OR) DO
    op := gLex.tok;
    NextTok();
    IF op = TK_OR THEN
      IF v.kind = VK_CONST THEN
        ParseTerm(rhs);
        IF v.cInt = 0 THEN v := rhs
        ELSE ClearVal(v); v.kind := VK_CONST; v.ty := tyBool; v.cInt := 1 END;
      ELSE
        EnsureOpen();
        c := EmitLoadBool(v);
        slot := AllocFrame(1, 1);
        skipLbl := NewLbl(); rhsLbl := NewLbl();
        sp := NewReg();
        EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
        EStr("    store.i8 1, "); EReg(sp); EStr(", align 1\n");
        EStr("    br "); EReg(c); EStr(", "); ELbl(skipLbl); EStr(", "); ELbl(rhsLbl); ELn();
        gBlockTerm := 1;
        EmitLblDef(rhsLbl);
        ParseTerm(rhs);
        EnsureOpen();
        cy := EmitLoadBool(rhs);
        sp2 := NewReg();
        EStr("    "); EReg(sp2); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
        EStr("    store.i8 "); EReg(cy); EStr(", "); EReg(sp2); EStr(", align 1\n");
        EmitLblDef(skipLbl);
        sp2 := NewReg();
        EStr("    "); EReg(sp2); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
        resR := NewReg();
        EStr("    "); EReg(resR); EStr(" = load.i8 "); EReg(sp2); EStr(", align 1\n");
        ClearVal(v); v.kind := VK_REG; v.ty := tyBool; v.reg := resR;
      END;
    ELSE
      ParseTerm(rhs);
      EmitBinOp(op, v, rhs);
    END;
  END;
END ParseSimpleExpr;

PROCEDURE ParseExpr(VAR v: ValRec);
  VAR op, cmpTy, k, rx, ry, r, inlo, inhi, inok, sh, bit, is1, nv, a: INTEGER;
      rhs: ValRec;
      tyS: PCHAR;
      isSig: BOOLEAN;
      bv: BOOLEAN;
BEGIN
  ParseSimpleExpr(v);
  IF (gLex.tok = TK_EQ) OR (gLex.tok = TK_NE) OR (gLex.tok = TK_LT) OR
     (gLex.tok = TK_LE) OR (gLex.tok = TK_GT) OR (gLex.tok = TK_GE) OR
     (gLex.tok = TK_IN) THEN
    op := gLex.tok;
    NextTok();
    ParseSimpleExpr(rhs);
    IF op = TK_IN THEN
      EnsureOpen();
      rx := EmitLoadI32(v);
      ry := EmitLoad(rhs);
      inlo := NewReg(); EStr("    "); EReg(inlo); EStr(" = cmp_ge_s.i32 "); EReg(rx); EStr(", 0\n");
      inhi := NewReg(); EStr("    "); EReg(inhi); EStr(" = cmp_lt_s.i32 "); EReg(rx); EStr(", 16\n");
      inok := NewReg(); EStr("    "); EReg(inok); EStr(" = and.i8 "); EReg(inlo); EStr(", "); EReg(inhi); ELn();
      sh := NewReg(); EStr("    "); EReg(sh); EStr(" = trunc.i16 "); EReg(rx); ELn();
      bit := NewReg(); EStr("    "); EReg(bit); EStr(" = shr.i16 "); EReg(ry); EStr(", "); EReg(sh); EStr(" [mask]\n");
      is1 := NewReg(); EStr("    "); EReg(is1); EStr(" = and.i16 "); EReg(bit); EStr(", 1\n");
      r := NewReg(); EStr("    "); EReg(r); EStr(" = cmp_ne.i16 "); EReg(is1); EStr(", 0\n");
      a := NewReg(); EStr("    "); EReg(a); EStr(" = and.i8 "); EReg(inok); EStr(", "); EReg(r); ELn();
      ClearVal(v); v.kind := VK_REG; v.ty := tyBool; v.reg := a;
      RETURN;
    END;

    cmpTy := PromotePair(v, rhs);
    k := gTypes[cmpTy].kind;
    IF (v.kind = VK_CONST) AND (rhs.kind = VK_CONST) AND (NOT IsPtrLike(cmpTy)) THEN
      bv := FALSE;
      IF IsFloatTy(cmpTy) THEN
        IF op = TK_EQ THEN bv := v.cFlt = rhs.cFlt
        ELSIF op = TK_NE THEN bv := v.cFlt # rhs.cFlt
        ELSIF op = TK_LT THEN bv := v.cFlt < rhs.cFlt
        ELSIF op = TK_LE THEN bv := v.cFlt <= rhs.cFlt
        ELSIF op = TK_GT THEN bv := v.cFlt > rhs.cFlt
        ELSE bv := v.cFlt >= rhs.cFlt END;
      ELSE
        IF op = TK_EQ THEN bv := v.cInt = rhs.cInt
        ELSIF op = TK_NE THEN bv := v.cInt # rhs.cInt
        ELSIF op = TK_LT THEN bv := v.cInt < rhs.cInt
        ELSIF op = TK_LE THEN bv := v.cInt <= rhs.cInt
        ELSIF op = TK_GT THEN bv := v.cInt > rhs.cInt
        ELSE bv := v.cInt >= rhs.cInt END;
      END;
      ClearVal(v); v.kind := VK_CONST; v.ty := tyBool;
      IF bv THEN v.cInt := 1 ELSE v.cInt := 0 END;
      RETURN;
    END;

    EnsureOpen();
    rx := EmitCast(EmitLoad(v), v.ty, cmpTy);
    ry := EmitCast(EmitLoad(rhs), rhs.ty, cmpTy);
    tyS := PirTyStr(cmpTy);

    IF (k = TY_SET) AND ((op = TK_LE) OR (op = TK_GE)) THEN
      nv := NewReg(); a := NewReg(); r := NewReg();
      IF op = TK_LE THEN
        EStr("    "); EReg(nv); EStr(" = not.i16 "); EReg(ry); ELn();
        EStr("    "); EReg(a); EStr(" = and.i16 "); EReg(rx); EStr(", "); EReg(nv); ELn();
      ELSE
        EStr("    "); EReg(nv); EStr(" = not.i16 "); EReg(rx); ELn();
        EStr("    "); EReg(a); EStr(" = and.i16 "); EReg(ry); EStr(", "); EReg(nv); ELn();
      END;
      EStr("    "); EReg(r); EStr(" = cmp_eq.i16 "); EReg(a); EStr(", 0\n");
      ClearVal(v); v.kind := VK_REG; v.ty := tyBool; v.reg := r;
      RETURN;
    END;

    r := NewReg();
    IF IsFloatTy(cmpTy) THEN
      IF op = TK_EQ THEN EStr("    "); EReg(r); EStr(" = fcmp_oeq.");
      ELSIF op = TK_NE THEN EStr("    "); EReg(r); EStr(" = fcmp_une.");
      ELSIF op = TK_LT THEN EStr("    "); EReg(r); EStr(" = fcmp_olt.");
      ELSIF op = TK_LE THEN EStr("    "); EReg(r); EStr(" = fcmp_ole.");
      ELSIF op = TK_GT THEN EStr("    "); EReg(r); EStr(" = fcmp_ogt.");
      ELSE EStr("    "); EReg(r); EStr(" = fcmp_oge."); END;
    ELSE
      isSig := (k = TY_INT) OR (k = TY_LONGINT);
      IF op = TK_EQ THEN EStr("    "); EReg(r); EStr(" = cmp_eq.");
      ELSIF op = TK_NE THEN EStr("    "); EReg(r); EStr(" = cmp_ne.");
      ELSIF op = TK_LT THEN
        IF isSig THEN EStr("    "); EReg(r); EStr(" = cmp_lt_s.");
        ELSE EStr("    "); EReg(r); EStr(" = cmp_lt_u."); END;
      ELSIF op = TK_LE THEN
        IF isSig THEN EStr("    "); EReg(r); EStr(" = cmp_le_s.");
        ELSE EStr("    "); EReg(r); EStr(" = cmp_le_u."); END;
      ELSIF op = TK_GT THEN
        IF isSig THEN EStr("    "); EReg(r); EStr(" = cmp_gt_s.");
        ELSE EStr("    "); EReg(r); EStr(" = cmp_gt_u."); END;
      ELSE
        IF isSig THEN EStr("    "); EReg(r); EStr(" = cmp_ge_s.");
        ELSE EStr("    "); EReg(r); EStr(" = cmp_ge_u."); END;
      END;
    END;
    EStr(tyS); ECh(' '); EReg(rx); EStr(", "); EReg(ry); ELn();
    ClearVal(v); v.kind := VK_REG; v.ty := tyBool; v.reg := r;
  END;
END ParseExpr;

PROCEDURE ParseConstExpr(VAR v: ValRec);
BEGIN
  ParseExpr(v);
  IF v.kind # VK_CONST THEN Die("expected constant expression") END;
END ParseConstExpr;

(* ========================================================================= *)
(* Type Parser & Record Layout                                               *)
(* ========================================================================= *)

PROCEDURE ParseQualType(): INTEGER;
  VAR nameOff, sym, withSlot, fldIdx, mIdx: INTEGER;
BEGIN
  IF gLex.tok # TK_IDENT THEN Die("expected type identifier") END;
  nameOff := gLex.tokOff;
  NextTok();
  sym := Lookup(nameOff, withSlot, fldIdx);
  IF sym < 0 THEN Die2("undeclared type", @gStrPool[nameOff]) END;
  WHILE (gSyms[sym].kind = SK_MOD) AND (gLex.tok = TK_DOT) DO
    mIdx := gSyms[sym].modIdx;
    NextTok();
    IF gLex.tok # TK_IDENT THEN Die("expected type name after dot") END;
    nameOff := gLex.tokOff;
    NextTok();
    sym := LookupInScope(gMods[mIdx].scopeIdx, nameOff);
    IF sym < 0 THEN Die2("undeclared exported type", @gStrPool[nameOff]) END;
  END;
  IF gSyms[sym].kind # SK_TYPE THEN Die2("not a type", @gStrPool[nameOff]) END;
  RETURN gSyms[sym].ty;
END ParseQualType;

PROCEDURE ParseFormalType(): INTEGER;
  VAR elemTy, dt: INTEGER;
BEGIN
  IF gLex.tok = TK_ARRAY THEN
    NextTok();
    Expect(TK_OF);
    elemTy := ParseQualType();
    dt := NewType(TY_DYNARR, gPtrSize + 4, gPtrSize);
    gTypes[dt].baseTy := elemTy;
    RETURN dt;
  END;
  RETURN ParseQualType();
END ParseFormalType;

PROCEDURE ParseFieldListSeq(VAR curOff: INTEGER; VAR maxAl: INTEGER);
  VAR names: ARRAY [0..63] OF INTEGER;
      nNames, i, fty, al, tagName, tagTy, baseOff, armOff, maxOff: INTEGER;
      cv: ValRec;
BEGIN
  LOOP
    IF gLex.tok = TK_IDENT THEN
      nNames := 0;
      LOOP
        names[nNames] := gLex.tokOff; nNames := nNames + 1;
        NextTok();
        IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
      END;
      Expect(TK_COLON);
      fty := ParseType();
      al := gTypes[fty].align;
      IF al < 1 THEN al := 1 END;
      IF al > maxAl THEN maxAl := al END;
      FOR i := 0 TO nNames - 1 DO
        curOff := AlignUp(curOff, al);
        IF gFieldCount >= MAX_FIELDS THEN Die("too many fields") END;
        gFields[gFieldCount].nameOff := names[i];
        gFields[gFieldCount].ty := fty;
        gFields[gFieldCount].offset := curOff;
        gFieldCount := gFieldCount + 1;
        curOff := curOff + gTypes[fty].size;
      END;
    ELSIF gLex.tok = TK_CASE THEN
      NextTok();
      tagName := -1;
      IF gLex.tok = TK_IDENT THEN
        tagName := gLex.tokOff;
        NextTok();
      END;
      Expect(TK_COLON);
      tagTy := ParseQualType();
      IF tagName >= 0 THEN
        al := gTypes[tagTy].align;
        IF al < 1 THEN al := 1 END;
        IF al > maxAl THEN maxAl := al END;
        curOff := AlignUp(curOff, al);
        IF gFieldCount >= MAX_FIELDS THEN Die("too many fields") END;
        gFields[gFieldCount].nameOff := tagName;
        gFields[gFieldCount].ty := tagTy;
        gFields[gFieldCount].offset := curOff;
        gFieldCount := gFieldCount + 1;
        curOff := curOff + gTypes[tagTy].size;
      END;
      Expect(TK_OF);
      baseOff := curOff;
      maxOff := baseOff;
      LOOP
        IF (gLex.tok # TK_BAR) AND (gLex.tok # TK_ELSE) AND (gLex.tok # TK_END) THEN
          (* Variant labels *)
          LOOP
            ParseConstExpr(cv);
            IF gLex.tok = TK_DOTDOT THEN NextTok(); ParseConstExpr(cv) END;
            IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
          END;
          Expect(TK_COLON);
          armOff := baseOff;
          ParseFieldListSeq(armOff, maxAl);
          IF armOff > maxOff THEN maxOff := armOff END;
        END;
        IF gLex.tok = TK_BAR THEN NextTok() ELSE EXIT END;
      END;
      IF gLex.tok = TK_ELSE THEN
        NextTok();
        armOff := baseOff;
        ParseFieldListSeq(armOff, maxAl);
        IF armOff > maxOff THEN maxOff := armOff END;
      END;
      Expect(TK_END);
      curOff := maxOff;
    END;
    IF gLex.tok = TK_SEMI THEN NextTok() ELSE EXIT END;
  END;
END ParseFieldListSeq;

PROCEDURE ParseSubrange(baseOverride: INTEGER): INTEGER;
  VAR loV, hiV: ValRec;
      bt, rt: INTEGER;
BEGIN
  Expect(TK_LBRACK);
  ParseConstExpr(loV);
  Expect(TK_DOTDOT);
  ParseConstExpr(hiV);
  Expect(TK_RBRACK);
  IF baseOverride > 0 THEN bt := BaseTy(baseOverride) ELSE bt := BaseTy(loV.ty) END;
  rt := NewType(TY_RANGE, gTypes[bt].size, gTypes[bt].align);
  gTypes[rt].baseTy := bt;
  gTypes[rt].lo := INTEGER(loV.cInt);
  gTypes[rt].hi := INTEGER(hiV.cInt);
  RETURN rt;
END ParseSubrange;

PROCEDURE ParseArrayTail(idxTy: INTEGER): INTEGER;
  VAR elemTy, at, lo, hi, cnt, ik: INTEGER;
BEGIN
  IF gLex.tok = TK_COMMA THEN
    NextTok();
    elemTy := ParseArrayTail(ParseType());
  ELSE
    Expect(TK_OF);
    elemTy := ParseType();
  END;
  ik := gTypes[idxTy].kind;
  IF ik = TY_RANGE THEN lo := gTypes[idxTy].lo; hi := gTypes[idxTy].hi
  ELSIF ik = TY_ENUM THEN lo := 0; hi := gTypes[idxTy].hi
  ELSIF ik = TY_CHAR THEN lo := 0; hi := 255
  ELSIF ik = TY_BOOL THEN lo := 0; hi := 1
  ELSE lo := 0; hi := 0 END;
  cnt := hi - lo + 1;
  IF cnt < 0 THEN cnt := 0 END;
  at := NewType(TY_ARRAY, cnt * gTypes[elemTy].size, gTypes[elemTy].align);
  gTypes[at].baseTy := elemTy;
  gTypes[at].idxTy := idxTy;
  gTypes[at].lo := lo;
  gTypes[at].hi := hi;
  RETURN at;
END ParseArrayTail;

PROCEDURE ParseType(): INTEGER;
  VAR t, idxTy, fStart, curOff, maxAl, nEnum, eSym, nameOff, sym, withSlot, fldIdx: INTEGER;
      pStart, pCount, isVar, pt: INTEGER;
      mIdx: INTEGER;
BEGIN
  IF gLex.tok = TK_ARRAY THEN
    NextTok();
    idxTy := ParseType();
    RETURN ParseArrayTail(idxTy);
  ELSIF gLex.tok = TK_RECORD THEN
    NextTok();
    fStart := gFieldCount;
    curOff := 0; maxAl := 1;
    ParseFieldListSeq(curOff, maxAl);
    Expect(TK_END);
    curOff := AlignUp(curOff, maxAl);
    t := NewType(TY_RECORD, curOff, maxAl);
    gTypes[t].fldStart := fStart;
    gTypes[t].fldCount := gFieldCount - fStart;
    RETURN t;
  ELSIF gLex.tok = TK_POINTER THEN
    NextTok();
    Expect(TK_TO);
    t := NewType(TY_PTR, gPtrSize, gPtrSize);
    IF gLex.tok = TK_IDENT THEN
      nameOff := gLex.tokOff;
      sym := Lookup(nameOff, withSlot, fldIdx);
      IF sym < 0 THEN
        (* Forward pointer reference *)
        NextTok();
        IF gFwdPtrCnt < MAX_FWD_PTRS THEN
          gFwdPtrs[gFwdPtrCnt].ptrTy := t;
          gFwdPtrs[gFwdPtrCnt].nameOff := nameOff;
          gFwdPtrs[gFwdPtrCnt].scopeIdx := gCurScope;
          gFwdPtrCnt := gFwdPtrCnt + 1;
        END;
        gTypes[t].baseTy := tyVoid;
        RETURN t;
      END;
    END;
    gTypes[t].baseTy := ParseType();
    RETURN t;
  ELSIF gLex.tok = TK_SET THEN
    NextTok();
    Expect(TK_OF);
    idxTy := ParseType();
    t := NewType(TY_SET, 2, 2);
    gTypes[t].baseTy := idxTy;
    RETURN t;
  ELSIF gLex.tok = TK_PROCEDURE THEN
    NextTok();
    t := NewType(TY_PROC, gPtrSize, gPtrSize);
    pStart := gParamCount; pCount := 0;
    IF gLex.tok = TK_LPAREN THEN
      NextTok();
      IF gLex.tok # TK_RPAREN THEN
        LOOP
          isVar := 0;
          IF gLex.tok = TK_VAR THEN isVar := 1; NextTok() END;
          pt := ParseFormalType();
          IF gParamCount >= MAX_PARAMS THEN Die("too many params") END;
          gParams[gParamCount].nameOff := 0;
          gParams[gParamCount].ty := pt;
          gParams[gParamCount].isVar := isVar;
          gParamCount := gParamCount + 1;
          pCount := pCount + 1;
          IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
        END;
      END;
      Expect(TK_RPAREN);
      IF gLex.tok = TK_COLON THEN
        NextTok();
        gTypes[t].baseTy := ParseQualType();
      ELSE
        gTypes[t].baseTy := tyVoid;
      END;
    ELSE
      gTypes[t].baseTy := tyVoid;
    END;
    gTypes[t].parStart := pStart;
    gTypes[t].parCount := pCount;
    RETURN t;
  ELSIF gLex.tok = TK_LPAREN THEN
    NextTok();
    t := NewType(TY_ENUM, 1, 1);
    nEnum := 0;
    LOOP
      IF gLex.tok # TK_IDENT THEN Die("expected enum constant") END;
      eSym := AddSymTo(gCurScope, gLex.tokOff, SK_CONST, t);
      gSyms[eSym].cInt := LONGINT(nEnum);
      nEnum := nEnum + 1;
      NextTok();
      IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
    END;
    Expect(TK_RPAREN);
    gTypes[t].hi := nEnum - 1;
    RETURN t;
  ELSIF gLex.tok = TK_LBRACK THEN
    RETURN ParseSubrange(0);
  ELSIF gLex.tok = TK_IDENT THEN
    t := ParseQualType();
    IF gLex.tok = TK_LBRACK THEN
      RETURN ParseSubrange(t);
    END;
    RETURN t;
  END;
  Die("expected type");
  RETURN tyVoid;
END ParseType;

PROCEDURE ResolveFwdPtrs(startIdx: INTEGER);
  VAR i, sym, withSlot, fldIdx: INTEGER;
BEGIN
  FOR i := startIdx TO gFwdPtrCnt - 1 DO
    sym := LookupInScope(gFwdPtrs[i].scopeIdx, gFwdPtrs[i].nameOff);
    IF sym < 0 THEN sym := Lookup(gFwdPtrs[i].nameOff, withSlot, fldIdx) END;
    IF (sym >= 0) AND (gSyms[sym].kind = SK_TYPE) THEN
      gTypes[gFwdPtrs[i].ptrTy].baseTy := gSyms[sym].ty;
    END;
  END;
  gFwdPtrCnt := startIdx;
END ResolveFwdPtrs;

(* ========================================================================= *)
(* Statement Parser & Codegen                                                *)
(* ========================================================================= *)

PROCEDURE ParseStmtSeq;
  VAR v, rhs, e1, e2, stepV: ValRec;
      c, tLbl, fLbl, endLbl, loopLbl, condLbl, exitLbl: INTEGER;
      dispLbl, elseLbl, armLbl, caseReg, nArms, i: INTEGER;
      arms: ARRAY [0..MAX_CASES-1] OF CaseArmRec;
      loV, hiV: ValRec;
      forVar: ValRec;
      limSlot, limR, sp, curR, condR, bodyLbl, incLbl, threshR, nxtR, castR, al: INTEGER;
      step: LONGINT;
      vt, vk: INTEGER;
      withSlot, withSc: INTEGER;
      retTy, r: INTEGER;
BEGIN
  LOOP
    IF gLex.tok = TK_IDENT THEN
      ParseDesignator(v);
      IF gLex.tok = TK_ASSIGN THEN
        NextTok();
        ParseExpr(rhs);
        EmitAssign(v, rhs);
      ELSIF v.kind = VK_STD THEN
        ParseStdCall(gSyms[v.symIdx].offset, v);
      ELSE
        IF gLex.tok = TK_LPAREN THEN ParseCall(v, 1) ELSE ParseCall(v, 0) END;
      END;
    ELSIF gLex.tok = TK_IF THEN
      NextTok();
      ParseExpr(v);
      Expect(TK_THEN);
      EnsureOpen();
      c := EmitLoadBool(v);
      tLbl := NewLbl(); fLbl := NewLbl(); endLbl := NewLbl();
      EStr("    br "); EReg(c); EStr(", "); ELbl(tLbl); EStr(", "); ELbl(fLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(tLbl);
      ParseStmtSeq();
      IF gBlockTerm = 0 THEN EStr("    jmp "); ELbl(endLbl); ELn(); gBlockTerm := 1 END;
      WHILE gLex.tok = TK_ELSIF DO
        EmitLblDef(fLbl);
        NextTok();
        ParseExpr(v);
        Expect(TK_THEN);
        EnsureOpen();
        c := EmitLoadBool(v);
        tLbl := NewLbl(); fLbl := NewLbl();
        EStr("    br "); EReg(c); EStr(", "); ELbl(tLbl); EStr(", "); ELbl(fLbl); ELn();
        gBlockTerm := 1;
        EmitLblDef(tLbl);
        ParseStmtSeq();
        IF gBlockTerm = 0 THEN EStr("    jmp "); ELbl(endLbl); ELn(); gBlockTerm := 1 END;
      END;
      EmitLblDef(fLbl);
      IF gLex.tok = TK_ELSE THEN
        NextTok();
        ParseStmtSeq();
      END;
      EmitLblDef(endLbl);
      Expect(TK_END);
    ELSIF gLex.tok = TK_WHILE THEN
      NextTok();
      condLbl := NewLbl(); bodyLbl := NewLbl(); exitLbl := NewLbl();
      EmitLblDef(condLbl);
      ParseExpr(v);
      Expect(TK_DO);
      EnsureOpen();
      c := EmitLoadBool(v);
      EStr("    br "); EReg(c); EStr(", "); ELbl(bodyLbl); EStr(", "); ELbl(exitLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(bodyLbl);
      ParseStmtSeq();
      IF gBlockTerm = 0 THEN EStr("    jmp "); ELbl(condLbl); ELn(); gBlockTerm := 1 END;
      EmitLblDef(exitLbl);
      Expect(TK_END);
    ELSIF gLex.tok = TK_REPEAT THEN
      NextTok();
      loopLbl := NewLbl(); exitLbl := NewLbl();
      EmitLblDef(loopLbl);
      ParseStmtSeq();
      Expect(TK_UNTIL);
      ParseExpr(v);
      EnsureOpen();
      c := EmitLoadBool(v);
      EStr("    br "); EReg(c); EStr(", "); ELbl(exitLbl); EStr(", "); ELbl(loopLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(exitLbl);
    ELSIF gLex.tok = TK_LOOP THEN
      NextTok();
      loopLbl := NewLbl(); exitLbl := NewLbl();
      gExitLbls[gLoopDepth] := exitLbl;
      gLoopDepth := gLoopDepth + 1;
      EmitLblDef(loopLbl);
      ParseStmtSeq();
      Expect(TK_END);
      IF gBlockTerm = 0 THEN EStr("    jmp "); ELbl(loopLbl); ELn(); gBlockTerm := 1 END;
      EmitLblDef(exitLbl);
      gLoopDepth := gLoopDepth - 1;
    ELSIF gLex.tok = TK_EXIT THEN
      NextTok();
      IF gLoopDepth <= 0 THEN Die("EXIT outside LOOP") END;
      IF gBlockTerm = 0 THEN
        EStr("    jmp "); ELbl(gExitLbls[gLoopDepth - 1]); ELn();
        gBlockTerm := 1;
      END;
    ELSIF gLex.tok = TK_FOR THEN
      NextTok();
      ParseDesignator(forVar);
      Expect(TK_ASSIGN);
      ParseExpr(e1);
      Expect(TK_TO);
      ParseExpr(e2);
      step := 1;
      IF gLex.tok = TK_BY THEN
        NextTok();
        ParseConstExpr(stepV);
        step := stepV.cInt;
      END;
      Expect(TK_DO);
      EmitAssign(forVar, e1);
      limR := EmitLoadI32(e2);
      limSlot := AllocFrame(4, 4);
      EnsureOpen();
      sp := NewReg();
      EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(limSlot)); EStr(" [wrap]\n");
      EStr("    store.i32 "); EReg(limR); EStr(", "); EReg(sp); EStr(", align 4\n");

      loopLbl := NewLbl(); bodyLbl := NewLbl(); incLbl := NewLbl(); exitLbl := NewLbl();
      EmitLblDef(loopLbl);
      (* Recompute current value of forVar *)
      v := forVar;
      curR := EmitLoadI32(v);
      sp := NewReg();
      EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(limSlot)); EStr(" [wrap]\n");
      limR := NewReg();
      EStr("    "); EReg(limR); EStr(" = load.i32 "); EReg(sp); EStr(", align 4\n");
      condR := NewReg();
      IF step > 0 THEN
        EStr("    "); EReg(condR); EStr(" = cmp_le_s.i32 "); EReg(curR); EStr(", "); EReg(limR); ELn();
      ELSE
        EStr("    "); EReg(condR); EStr(" = cmp_ge_s.i32 "); EReg(curR); EStr(", "); EReg(limR); ELn();
      END;
      EStr("    br "); EReg(condR); EStr(", "); ELbl(bodyLbl); EStr(", "); ELbl(exitLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(bodyLbl);
      ParseStmtSeq();
      Expect(TK_END);
      EnsureOpen();
      v := forVar;
      curR := EmitLoadI32(v);
      sp := NewReg();
      EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(limSlot)); EStr(" [wrap]\n");
      limR := NewReg();
      EStr("    "); EReg(limR); EStr(" = load.i32 "); EReg(sp); EStr(", align 4\n");
      threshR := NewReg();
      EStr("    "); EReg(threshR); EStr(" = sub.i32 "); EReg(limR); EStr(", "); EInt(step); EStr(" [wrap]\n");
      condR := NewReg();
      IF step > 0 THEN
        EStr("    "); EReg(condR); EStr(" = cmp_le_s.i32 "); EReg(curR); EStr(", "); EReg(threshR); ELn();
      ELSE
        EStr("    "); EReg(condR); EStr(" = cmp_ge_s.i32 "); EReg(curR); EStr(", "); EReg(threshR); ELn();
      END;
      EStr("    br "); EReg(condR); EStr(", "); ELbl(incLbl); EStr(", "); ELbl(exitLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(incLbl);
      nxtR := NewReg();
      EStr("    "); EReg(nxtR); EStr(" = add.i32 "); EReg(curR); EStr(", "); EInt(step); EStr(" [wrap]\n");
      vt := BaseTy(forVar.ty);
      castR := EmitCast(nxtR, tyLongInt, vt);
      al := gTypes[vt].align;
      EStr("    store."); EStr(PirTyStr(vt)); ECh(' '); EReg(castR); EStr(", ");
      EReg(forVar.ptrReg); EStr(", align "); EInt(LONGINT(al)); ELn();
      EStr("    jmp "); ELbl(loopLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(exitLbl);
    ELSIF gLex.tok = TK_CASE THEN
      NextTok();
      ParseExpr(v);
      Expect(TK_OF);
      caseReg := EmitLoadI32(v);
      dispLbl := NewLbl();
      endLbl := NewLbl();
      IF gBlockTerm = 0 THEN
        EStr("    jmp "); ELbl(dispLbl); ELn();
        gBlockTerm := 1;
      END;
      nArms := 0;
      LOOP
        IF (gLex.tok # TK_BAR) AND (gLex.tok # TK_ELSE) AND (gLex.tok # TK_END) THEN
          armLbl := NewLbl();
          LOOP
            ParseConstExpr(loV);
            IF gLex.tok = TK_DOTDOT THEN
              NextTok();
              ParseConstExpr(hiV);
            ELSE
              hiV := loV;
            END;
            IF nArms >= MAX_CASES THEN Die("too many case arms") END;
            arms[nArms].lo := INTEGER(loV.cInt);
            arms[nArms].hi := INTEGER(hiV.cInt);
            arms[nArms].lbl := armLbl;
            nArms := nArms + 1;
            IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
          END;
          Expect(TK_COLON);
          EmitLblDef(armLbl);
          ParseStmtSeq();
          IF gBlockTerm = 0 THEN
            EStr("    jmp "); ELbl(endLbl); ELn();
            gBlockTerm := 1;
          END;
        END;
        IF gLex.tok = TK_BAR THEN NextTok() ELSE EXIT END;
      END;
      elseLbl := NewLbl();
      EmitLblDef(elseLbl);
      IF gLex.tok = TK_ELSE THEN
        NextTok();
        ParseStmtSeq();
      END;
      IF gBlockTerm = 0 THEN
        EStr("    jmp "); ELbl(endLbl); ELn();
        gBlockTerm := 1;
      END;
      Expect(TK_END);
      EmitLblDef(dispLbl);
      IF nArms = 0 THEN
        EStr("    jmp "); ELbl(elseLbl); ELn();
      ELSE
        EStr("    switch.i32 "); EReg(caseReg); EStr(", default "); ELbl(elseLbl); EStr(" [\n");
        FOR i := 0 TO nArms - 1 DO
          EStr("        "); EInt(LONGINT(arms[i].lo));
          IF arms[i].hi > arms[i].lo THEN
            EStr(".."); EInt(LONGINT(arms[i].hi));
          END;
          EStr(" -> "); ELbl(arms[i].lbl);
          IF i < nArms - 1 THEN ECh(',') END;
          ELn();
        END;
        EStr("    ]\n");
      END;
      gBlockTerm := 1;
      EmitLblDef(endLbl);
    ELSIF gLex.tok = TK_WITH THEN
      NextTok();
      ParseDesignator(v);
      Expect(TK_DO);
      EnsureOpen();
      withSlot := AllocFrame(gPtrSize, gPtrSize);
      sp := NewReg();
      EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(withSlot)); EStr(" [wrap]\n");
      EStr("    store.ptr "); EReg(v.ptrReg); EStr(", "); EReg(sp); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
      withSc := PushScope(0);
      gScopes[withSc].withSlot := withSlot;
      gScopes[withSc].withTy := BaseTy(v.ty);
      ParseStmtSeq();
      PopScope();
      Expect(TK_END);
    ELSIF gLex.tok = TK_RETURN THEN
      NextTok();
      IF (gLex.tok # TK_SEMI) AND (gLex.tok # TK_END) AND
         (gLex.tok # TK_ELSE) AND (gLex.tok # TK_ELSIF) AND
         (gLex.tok # TK_UNTIL) AND (gLex.tok # TK_BAR) THEN
        ParseExpr(v);
        EnsureOpen();
        retTy := gSyms[gCurProc].ty;
        r := EmitCast(EmitLoad(v), v.ty, retTy);
        EStr("    ret "); EReg(r); ELn();
        gBlockTerm := 1;
      ELSE
        EnsureOpen();
        EStr("    ret\n");
        gBlockTerm := 1;
      END;
    END;
    IF gLex.tok = TK_SEMI THEN NextTok() ELSE EXIT END;
  END;
END ParseStmtSeq;

(* ========================================================================= *)
(* Function Emission, Procedures & Blocks                                    *)
(* ========================================================================= *)

PROCEDURE BeginPirFunc(procSym, isInit, locIdx: INTEGER);
  VAR retTy: INTEGER;
BEGIN
  BufReset(gHdrBuf);
  BufReset(gEntryBuf);
  BufReset(gFuncBuf);
  gNextReg := 0;
  gNextLbl := 1;
  gFrameSize := gPtrSize;
  gBlockTerm := 0;
  gInFunc := 1;
  gInEntry := 0;

  IF isInit # 0 THEN
    gCurIsNest := 0;
    IF locIdx < 0 THEN
      BufStr(gHdrBuf, "export func @M2__");
      BufPool(gHdrBuf, gMods[gCurMod].nameOff);
      BufStr(gHdrBuf, "__init() -> void cc \"c\" {\n");
    ELSE
      BufStr(gHdrBuf, "func @M2__");
      BufPool(gHdrBuf, gMods[gCurMod].nameOff);
      BufStr(gHdrBuf, "__locinit_"); BufInt(gHdrBuf, LONGINT(locIdx));
      BufStr(gHdrBuf, "() -> void cc \"internal\" {\n");
    END;
  ELSE
    gCurIsNest := 0;
    IF gSyms[procSym].lev > 0 THEN gCurIsNest := 1 END;
    IF (gSyms[procSym].isExp # 0) AND (gCurIsNest = 0) THEN
      BufStr(gHdrBuf, "export ");
    END;
    BufStr(gHdrBuf, "func ");
    EmitProcName(gHdrBuf, procSym);
    BufCh(gHdrBuf, '(');
    FormatParamTypes(gHdrBuf, gSyms[procSym].parStart, gSyms[procSym].parCount, 1, gCurIsNest);
    retTy := gSyms[procSym].ty;
    BufStr(gHdrBuf, ") -> "); BufStr(gHdrBuf, PirTyStr(retTy));
    IF gCurIsNest # 0 THEN BufStr(gHdrBuf, " cc \"internal\" {\n")
    ELSE BufStr(gHdrBuf, " cc \"c\" {\n") END;
  END;
END BeginPirFunc;

PROCEDURE EndPirFunc(retTy: INTEGER);
  VAR fsz: INTEGER;
      rty: PCHAR;
BEGIN
  IF gInFunc = 0 THEN RETURN END;
  IF gBlockTerm = 0 THEN
    IF retTy # tyVoid THEN
      rty := PirTyStr(retTy);
      IF c_strcmp(rty, "ptr") = 0 THEN BufStr(gFuncBuf, "    ret null\n")
      ELSIF (c_strcmp(rty, "f32") = 0) OR (c_strcmp(rty, "f64") = 0) THEN BufStr(gFuncBuf, "    ret 0.0\n")
      ELSE BufStr(gFuncBuf, "    ret 0\n") END;
    ELSE
      BufStr(gFuncBuf, "    ret\n");
    END;
  END;
  fsz := AlignUp(gFrameSize, 8);
  IF fsz < 8 THEN fsz := 8 END;
  BufAppend(gCodeBuf, gHdrBuf);
  BufStr(gCodeBuf, ".entry:\n");
  BufStr(gCodeBuf, "    %fp = alloca.ptr "); BufInt(gCodeBuf, LONGINT(fsz)); BufStr(gCodeBuf, ", align 8\n");
  IF gCurIsNest # 0 THEN
    BufStr(gCodeBuf, "    store.ptr %sl, %fp, align "); BufInt(gCodeBuf, LONGINT(gPtrSize)); BufCh(gCodeBuf, CHAR(10));
  END;
  BufAppend(gCodeBuf, gEntryBuf);
  BufAppend(gCodeBuf, gFuncBuf);
  BufStr(gCodeBuf, "}\n\n");
  gInFunc := 0;
END EndPirFunc;

PROCEDURE EmitProcParamsPrologue(procSym: INTEGER; nPars: INTEGER);
  (* Copy incoming params %p0..%pN into local frame slots *)
  VAR i, symIdx, pty, slot, sp, hiP, esz, cnt, bytes, ge1, one, safeB, copyP, al: INTEGER;
BEGIN
  gInEntry := 1;
  FOR i := 0 TO nPars - 1 DO
    symIdx := gParSyms[i];
    pty := gSyms[symIdx].ty;
    slot := gSyms[symIdx].offset;
    sp := NewReg();
    EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(LONGINT(slot)); EStr(" [wrap]\n");
    IF gTypes[pty].kind = TY_DYNARR THEN
      IF gSyms[symIdx].isVar # 0 THEN
        EStr("    store.ptr %p"); EInt(LONGINT(i)); EStr(", "); EReg(sp);
        EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
      ELSE
        esz := gTypes[gTypes[pty].baseTy].size;
        IF esz < 1 THEN esz := 1 END;
        cnt := NewReg(); EStr("    "); EReg(cnt); EStr(" = add.i32 %p"); EInt(LONGINT(i)); EStr("_hi, 1 [wrap]\n");
        bytes := NewReg(); EStr("    "); EReg(bytes); EStr(" = mul.i32 "); EReg(cnt); EStr(", "); EInt(LONGINT(esz)); EStr(" [wrap]\n");
        ge1 := NewReg(); EStr("    "); EReg(ge1); EStr(" = cmp_gt_s.i32 "); EReg(bytes); EStr(", 0\n");
        one := NewReg(); EStr("    "); EReg(one); EStr(" = select.i32 "); EReg(ge1); EStr(", "); EReg(bytes); EStr(", 1\n");
        safeB := NewReg(); EStr("    "); EReg(safeB); EStr(" = sext.iptr "); EReg(one); ELn();
        copyP := NewReg(); EStr("    "); EReg(copyP); EStr(" = alloca_dyn "); EReg(safeB); EStr(", align 8\n");
        EStr("    memcpy "); EReg(copyP); EStr(", %p"); EInt(LONGINT(i)); EStr(", "); EReg(safeB); EStr(", align 1\n");
        EStr("    store.ptr "); EReg(copyP); EStr(", "); EReg(sp); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
      END;
      hiP := NewReg(); EStr("    "); EReg(hiP); EStr(" = ptr_add.iptr "); EReg(sp); EStr(", "); EInt(LONGINT(gPtrSize)); EStr(" [wrap]\n");
      EStr("    store.i32 %p"); EInt(LONGINT(i)); EStr("_hi, "); EReg(hiP); EStr(", align 4\n");
    ELSIF gSyms[symIdx].isVar # 0 THEN
      EStr("    store.ptr %p"); EInt(LONGINT(i)); EStr(", "); EReg(sp); EStr(", align "); EInt(LONGINT(gPtrSize)); ELn();
    ELSIF (gTypes[BaseTy(pty)].kind = TY_ARRAY) OR (gTypes[BaseTy(pty)].kind = TY_RECORD) THEN
      IF gTypes[BaseTy(pty)].size > 0 THEN
        bytes := NewReg(); EStr("    "); EReg(bytes); EStr(" = const.iptr "); EInt(LONGINT(gTypes[BaseTy(pty)].size)); ELn();
        EStr("    memcpy "); EReg(sp); EStr(", %p"); EInt(LONGINT(i)); EStr(", "); EReg(bytes); EStr(", align 1\n");
      END;
    ELSE
      al := gTypes[BaseTy(pty)].align;
      IF al < 1 THEN al := 1 END;
      EStr("    store."); EStr(PirTyStr(pty)); EStr(" %p"); EInt(LONGINT(i));
      EStr(", "); EReg(sp); EStr(", align "); EInt(LONGINT(al)); ELn();
    END;
  END;
  gInEntry := 0;
END EmitProcParamsPrologue;

PROCEDURE ParseFormalParams(VAR outStart, outCount, outRetTy: INTEGER);
  VAR names: ARRAY [0..63] OF INTEGER;
      nNames, isVar, pt, i: INTEGER;
BEGIN
  outStart := gParamCount;
  outCount := 0;
  outRetTy := tyVoid;
  IF gLex.tok = TK_LPAREN THEN
    NextTok();
    IF gLex.tok # TK_RPAREN THEN
      LOOP
        isVar := 0;
        IF gLex.tok = TK_VAR THEN isVar := 1; NextTok() END;
        nNames := 0;
        LOOP
          IF gLex.tok # TK_IDENT THEN Die("expected param name") END;
          names[nNames] := gLex.tokOff; nNames := nNames + 1;
          NextTok();
          IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
        END;
        Expect(TK_COLON);
        pt := ParseFormalType();
        FOR i := 0 TO nNames - 1 DO
          IF gParamCount >= MAX_PARAMS THEN Die("too many params") END;
          gParams[gParamCount].nameOff := names[i];
          gParams[gParamCount].ty := pt;
          gParams[gParamCount].isVar := isVar;
          gParamCount := gParamCount + 1;
          outCount := outCount + 1;
        END;
        IF gLex.tok = TK_SEMI THEN NextTok() ELSE EXIT END;
      END;
    END;
    Expect(TK_RPAREN);
    IF gLex.tok = TK_COLON THEN
      NextTok();
      outRetTy := ParseQualType();
    END;
  END;
END ParseFormalParams;

PROCEDURE ParseBlock(isDef, isProc, isMainMod, procSym: INTEGER; VAR frameOff: INTEGER);
  VAR nameOff, sym, i, nNames, vty, al, sz, pStart, pCount, retTy, pSym: INTEGER;
      names: ARRAY [0..63] OF INTEGER;
      parSyms: ARRAY [0..63] OF INTEGER;
      cv: ValRec;
      fwdStart, pFrame, savedProc, myLocIdx: INTEGER;
      gp, fv, cond, retLbl, runLbl, impIdx, impM: INTEGER;
      pSc, pIdx, pty, isVar: INTEGER;
BEGIN
  LOOP
    IF gLex.tok = TK_CONST THEN
      NextTok();
      WHILE gLex.tok = TK_IDENT DO
        nameOff := gLex.tokOff; NextTok();
        Expect(TK_EQ);
        ParseConstExpr(cv);
        sym := AddSymTo(gCurScope, nameOff, SK_CONST, cv.ty);
        gSyms[sym].cInt := cv.cInt;
        gSyms[sym].cFlt := cv.cFlt;
        gSyms[sym].cStrId := cv.cStrId;
        gSyms[sym].cStrLen := cv.cStrLen;
        IF isDef # 0 THEN gSyms[sym].isExp := 1 END;
        Expect(TK_SEMI);
      END;
    ELSIF gLex.tok = TK_TYPE THEN
      NextTok();
      fwdStart := gFwdPtrCnt;
      WHILE gLex.tok = TK_IDENT DO
        nameOff := gLex.tokOff; NextTok();
        sym := LookupInScope(gCurScope, nameOff);
        IF gLex.tok = TK_EQ THEN
          NextTok();
          vty := ParseType();
        ELSE
          vty := NewType(TY_OPAQUE, gPtrSize, gPtrSize);
        END;
        IF (sym >= 0) AND (gSyms[sym].kind = SK_TYPE) AND (gTypes[gSyms[sym].ty].kind = TY_OPAQUE) THEN
          (* Resolve opaque type in IMPLEMENTATION MODULE *)
          gTypes[gSyms[sym].ty] := gTypes[vty];
        ELSE
          sym := AddSymTo(gCurScope, nameOff, SK_TYPE, vty);
          IF isDef # 0 THEN gSyms[sym].isExp := 1 END;
        END;
        Expect(TK_SEMI);
      END;
      ResolveFwdPtrs(fwdStart);
    ELSIF gLex.tok = TK_VAR THEN
      NextTok();
      WHILE gLex.tok = TK_IDENT DO
        nNames := 0;
        LOOP
          names[nNames] := gLex.tokOff; nNames := nNames + 1;
          NextTok();
          IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
        END;
        Expect(TK_COLON);
        vty := ParseType();
        al := gTypes[vty].align;
        sz := gTypes[vty].size;
        IF al < 1 THEN al := 1 END;
        IF sz < 1 THEN sz := 1 END;
        FOR i := 0 TO nNames - 1 DO
          frameOff := AlignUp(frameOff, al);
          sym := AddSymTo(gCurScope, names[i], SK_VAR, vty);
          gSyms[sym].offset := frameOff;
          gSyms[sym].lev := gCurLev;
          gSyms[sym].modIdx := gCurMod;
          IF isDef # 0 THEN gSyms[sym].isExp := 1 END;
          frameOff := frameOff + sz;
        END;
        Expect(TK_SEMI);
      END;
    ELSIF gLex.tok = TK_PROCEDURE THEN
      NextTok();
      IF gLex.tok # TK_IDENT THEN Die("expected procedure name") END;
      nameOff := gLex.tokOff; NextTok();
      ParseFormalParams(pStart, pCount, retTy);
      Expect(TK_SEMI);

      pSym := LookupInScope(gCurScope, nameOff);
      IF (pSym >= 0) AND (gSyms[pSym].kind = SK_PROC) AND
         ((gSyms[pSym].isDef # 0) OR (gSyms[pSym].isFwd # 0)) THEN
        (* Implementation of DEF or FORWARD procedure: update parameter names *)
        gSyms[pSym].parStart := pStart;
        gSyms[pSym].parCount := pCount;
        gSyms[pSym].ty := retTy;
        IF gSyms[pSym].isDef # 0 THEN gSyms[pSym].isExp := 1 END;
      ELSE
        pSym := AddSymTo(gCurScope, nameOff, SK_PROC, retTy);
        gSyms[pSym].parStart := pStart;
        gSyms[pSym].parCount := pCount;
        gSyms[pSym].lev := gCurLev;
        gSyms[pSym].modIdx := gCurMod;
        gCurProcNum := gCurProcNum + 1;
        gSyms[pSym].procNum := gCurProcNum;
        IF isDef # 0 THEN
          gSyms[pSym].isExp := 1;
          gSyms[pSym].isDef := 1;
        END;
      END;

      IF isDef = 0 THEN
        IF gLex.tok = TK_FORWARD THEN
          NextTok();
          gSyms[pSym].isFwd := 1;
          Expect(TK_SEMI);
        ELSE
          gSyms[pSym].isFwd := 0;
          gSyms[pSym].isDef := 0;
          pSc := PushScope(0);
          gCurLev := gCurLev + 1;
          pFrame := gPtrSize; (* offset 0 = static link *)
          FOR pIdx := 0 TO pCount - 1 DO
            pty := gParams[pStart + pIdx].ty;
            isVar := gParams[pStart + pIdx].isVar;
            IF gTypes[pty].kind = TY_DYNARR THEN
              al := gPtrSize; sz := gPtrSize + 4;
            ELSIF isVar # 0 THEN
              al := gPtrSize; sz := gPtrSize;
            ELSE
              al := gTypes[pty].align; sz := gTypes[pty].size;
              IF al < 1 THEN al := 1 END;
              IF sz < 1 THEN sz := 1 END;
            END;
            pFrame := AlignUp(pFrame, al);
            sym := AddSymTo(pSc, gParams[pStart + pIdx].nameOff, SK_PARAM, pty);
            gSyms[sym].offset := pFrame;
            gSyms[sym].lev := gCurLev;
            gSyms[sym].isVar := isVar;
            parSyms[pIdx] := sym;
            pFrame := pFrame + sz;
          END;

          savedProc := gCurProc;
          gCurProc := pSym;
          (* Parse nested decls FIRST, then open PIR func & emit prologue & body *)
          (* To support nested procs cleanly: ParseBlock handles decls, then opens func! *)
          (* Pass parSyms via a tiny helper: allocate local vars in ParseBlock *)
          (* Wait: we parse nested decls right here using ParseBlock? Let's pass param info cleanly! *)
          ParseBlock(0, 1, 0, pSym, pFrame);
          gCurProc := savedProc;
          gCurLev := gCurLev - 1;
          PopScope();
          Expect(TK_SEMI);
        END;
      END;
    ELSE
      EXIT;
    END;
  END;

  (* Now ALL nested procedures are already emitted! Open PIR func for THIS block *)
  myLocIdx := -1;
  IF isDef = 0 THEN
    IF isProc # 0 THEN
      BeginPirFunc(procSym, 0, -1);
      gFrameSize := frameOff;
      (* Re-collect param symbols (first parCount syms in gCurScope) *)
      pCount := gSyms[procSym].parCount;
      sym := gScopes[gCurScope].firstSym;
      FOR i := 0 TO pCount - 1 DO
        gParSyms[i] := sym;
        sym := gSyms[sym].next;
      END;
      EmitProcParamsPrologue(procSym, pCount);
    ELSIF isMainMod # 0 THEN
      BeginPirFunc(-1, 1, -1);
      (* Init guard *)
      gp := NewReg();
      EStr("    "); EReg(gp); EStr(" = addr @M2__"); EPool(gMods[gCurMod].nameOff); EStr("__inited\n");
      fv := NewReg();
      EStr("    "); EReg(fv); EStr(" = load.i8 "); EReg(gp); EStr(", align 1\n");
      cond := NewReg();
      EStr("    "); EReg(cond); EStr(" = cmp_ne.i8 "); EReg(fv); EStr(", 0\n");
      retLbl := NewLbl(); runLbl := NewLbl();
      EStr("    br "); EReg(cond); EStr(", "); ELbl(retLbl); EStr(", "); ELbl(runLbl); ELn();
      gBlockTerm := 1;
      EmitLblDef(retLbl);
      EStr("    ret\n");
      gBlockTerm := 1;
      EmitLblDef(runLbl);
      EStr("    store.i8 1, "); EReg(gp); EStr(", align 1\n");
      (* Call init of imported modules *)
      FOR impIdx := 0 TO gMods[gCurMod].impCount - 1 DO
        impM := gModImps[gCurMod * 64 + impIdx];
        IF (impM # gSysMod) AND (gMods[impM].isExtern = 0) THEN
          EStr("    call @M2__"); EPool(gMods[impM].nameOff); EStr("__init()\n");
        END;
      END;
    END;
  END;

  IF gLex.tok = TK_BEGIN THEN
    NextTok();
    ParseStmtSeq();
  END;

  IF isDef = 0 THEN
    IF isProc # 0 THEN
      EndPirFunc(gSyms[procSym].ty);
    ELSIF isMainMod # 0 THEN
      EndPirFunc(tyVoid);
    END;
  END;

  Expect(TK_END);
  IF gLex.tok = TK_IDENT THEN NextTok() END;
END ParseBlock;

(* ========================================================================= *)
(* Module Loader & Compilation Unit Parser                                   *)
(* ========================================================================= *)

PROCEDURE RecordModImp(mIdx, depMod: INTEGER);
  VAR i, cnt: INTEGER;
BEGIN
  IF (depMod = gSysMod) OR (depMod = mIdx) THEN RETURN END;
  cnt := gMods[mIdx].impCount;
  FOR i := 0 TO cnt - 1 DO
    IF gModImps[mIdx * 64 + i] = depMod THEN RETURN END;
  END;
  IF cnt < 64 THEN
    gModImps[mIdx * 64 + cnt] := depMod;
    gMods[mIdx].impCount := cnt + 1;
  END;
END RecordModImp;

PROCEDURE CopySymIntoScope(dstSc, srcSym: INTEGER);
  VAR ns, eSym, bt: INTEGER;
BEGIN
  ns := AddSymTo(dstSc, gSyms[srcSym].nameOff, gSyms[srcSym].kind, gSyms[srcSym].ty);
  gSyms[ns].modIdx := gSyms[srcSym].modIdx;
  gSyms[ns].lev := gSyms[srcSym].lev;
  gSyms[ns].offset := gSyms[srcSym].offset;
  gSyms[ns].isVar := gSyms[srcSym].isVar;
  gSyms[ns].isExp := 0;
  gSyms[ns].procNum := gSyms[srcSym].procNum;
  gSyms[ns].cInt := gSyms[srcSym].cInt;
  gSyms[ns].cFlt := gSyms[srcSym].cFlt;
  gSyms[ns].cStrId := gSyms[srcSym].cStrId;
  gSyms[ns].cStrLen := gSyms[srcSym].cStrLen;
  gSyms[ns].parStart := gSyms[srcSym].parStart;
  gSyms[ns].parCount := gSyms[srcSym].parCount;

  (* Also import enum constants when importing an enum type *)
  IF gSyms[srcSym].kind = SK_TYPE THEN
    bt := gSyms[srcSym].ty;
    IF gTypes[bt].kind = TY_ENUM THEN
      eSym := gScopes[gMods[gSyms[srcSym].modIdx].scopeIdx].firstSym;
      WHILE eSym >= 0 DO
        IF (gSyms[eSym].kind = SK_CONST) AND (gSyms[eSym].ty = bt) THEN
          IF LookupInScope(dstSc, gSyms[eSym].nameOff) < 0 THEN
            CopySymIntoScope(dstSc, eSym);
          END;
        END;
        eSym := gSyms[eSym].next;
      END;
    END;
  END;
END CopySymIntoScope;

PROCEDURE ParseImports(curModIdx, curSc: INTEGER);
  VAR mNameOff, depMod, sym, sNameOff, ms: INTEGER;
BEGIN
  WHILE (gLex.tok = TK_FROM) OR (gLex.tok = TK_IMPORT) DO
    IF gLex.tok = TK_FROM THEN
      NextTok();
      IF gLex.tok # TK_IDENT THEN Die("expected module name after FROM") END;
      mNameOff := gLex.tokOff; NextTok();
      depMod := LoadModule(mNameOff);
      RecordModImp(curModIdx, depMod);
      Expect(TK_IMPORT);
      LOOP
        IF gLex.tok # TK_IDENT THEN Die("expected imported identifier") END;
        sNameOff := gLex.tokOff; NextTok();
        sym := LookupInScope(gMods[depMod].scopeIdx, sNameOff);
        IF sym < 0 THEN Die2("symbol not found in module", @gStrPool[sNameOff]) END;
        IF LookupInScope(curSc, sNameOff) < 0 THEN
          CopySymIntoScope(curSc, sym);
        END;
        IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
      END;
      Expect(TK_SEMI);
    ELSE
      NextTok();
      LOOP
        IF gLex.tok # TK_IDENT THEN Die("expected module name after IMPORT") END;
        mNameOff := gLex.tokOff; NextTok();
        depMod := LoadModule(mNameOff);
        RecordModImp(curModIdx, depMod);
        IF LookupInScope(curSc, mNameOff) < 0 THEN
          ms := AddSymTo(curSc, mNameOff, SK_MOD, tyVoid);
          gSyms[ms].modIdx := depMod;
        END;
        IF gLex.tok = TK_COMMA THEN NextTok() ELSE EXIT END;
      END;
      Expect(TK_SEMI);
    END;
  END;
END ParseImports;

PROCEDURE ParseUnitSource(src: PCHAR; srcLen: LONGINT; pathOff, modIdx, expectDef: INTEGER);
  VAR savedLex: LexState;
      savedSc, savedMod, savedLev, savedProc, isDef, isImp, frameOff: INTEGER;
BEGIN
  savedLex := gLex;
  savedSc := gCurScope;
  savedMod := gCurMod;
  savedLev := gCurLev;
  savedProc := gCurProc;

  gLex.src := src;
  gLex.srcLen := srcLen;
  gLex.pos := 0;
  gLex.line := 1;
  gLex.col := 1;
  gLex.fileOff := pathOff;
  NextTok();

  isDef := 0; isImp := 0;
  IF gLex.tok = TK_DEFINITION THEN isDef := 1; NextTok()
  ELSIF gLex.tok = TK_IMPLEMENTATION THEN isImp := 1; NextTok() END;
  Expect(TK_MODULE);
  IF gLex.tok # TK_IDENT THEN Die("expected module name") END;
  NextTok();
  Expect(TK_SEMI);

  gCurMod := modIdx;
  gCurScope := gMods[modIdx].scopeIdx;
  gCurLev := 0;
  gCurProc := -1;

  ParseImports(modIdx, gMods[modIdx].scopeIdx);

  frameOff := gMods[modIdx].dataSize;
  IF isDef # 0 THEN
    ParseBlock(1, 0, 0, -1, frameOff);
    gMods[modIdx].dataSize := frameOff;
  ELSE
    ParseBlock(0, 0, 1, -1, frameOff);
    gMods[modIdx].dataSize := frameOff;
  END;
  Expect(TK_DOT);

  gLex := savedLex;
  gCurScope := savedSc;
  gCurMod := savedMod;
  gCurLev := savedLev;
  gCurProc := savedProc;
END ParseUnitSource;

PROCEDURE LoadModule(nameOff: INTEGER): INTEGER;
  VAR i, mIdx, sc, defPathOff, modPathOff: INTEGER;
      defSrc, modSrc: PCHAR;
      defLen, modLen: LONGINT;
BEGIN
  FOR i := 0 TO gModCount - 1 DO
    IF PoolEq(gMods[i].nameOff, nameOff) THEN
      RETURN i;
    END;
  END;

  IF gModCount >= MAX_MODS THEN Die("too many modules") END;
  mIdx := gModCount;
  gModCount := gModCount + 1;
  gMods[mIdx].nameOff := nameOff;
  sc := gCurScope;
  gCurScope := gUniScope;
  gMods[mIdx].scopeIdx := PushScope(1);
  gCurScope := sc;
  gMods[mIdx].dataSize := 0;
  gMods[mIdx].loaded := 1;
  gMods[mIdx].hasImpl := 0;
  gMods[mIdx].isMain := 0;
  gMods[mIdx].isExtern := 0;
  gMods[mIdx].impStart := gModImpCnt;
  gMods[mIdx].impCount := 0;

  (* Parse .DEF first *)
  defSrc := FindModFile(nameOff, ".DEF", defPathOff, defLen);
  IF defSrc = PCHAR(NIL) THEN
    Die2("cannot find .DEF for module", @gStrPool[nameOff]);
  END;
  ParseUnitSource(defSrc, defLen, defPathOff, mIdx, 1);

  (* Check if matching .MOD exists (if absent, e.g. M2RT, mark extern!) *)
  modSrc := FindModFile(nameOff, ".MOD", modPathOff, modLen);
  IF modSrc = PCHAR(NIL) THEN
    gMods[mIdx].isExtern := 1;
  ELSE
    gMods[mIdx].hasImpl := 1;
    ParseUnitSource(modSrc, modLen, modPathOff, mIdx, 0);
  END;

  gMods[mIdx].loaded := 2;
  gModOrder[gModOrdCnt] := mIdx;
  gModOrdCnt := gModOrdCnt + 1;
  RETURN mIdx;
END LoadModule;

(* ========================================================================= *)
(* Target Detection, CLI & Main Driver                                       *)
(* ========================================================================= *)

PROCEDURE StartsWith(s, pref: PCHAR): BOOLEAN;
  VAR i, n: INTEGER;
BEGIN
  n := INTEGER(c_strlen(pref));
  FOR i := 0 TO n - 1 DO
    IF s[i] # pref[i] THEN RETURN FALSE END;
  END;
  RETURN TRUE;
END StartsWith;

PROCEDURE SetTargetTriple(s: PCHAR);
  VAR n, i: INTEGER;
BEGIN
  n := INTEGER(c_strlen(s));
  IF n > 120 THEN n := 120 END;
  FOR i := 0 TO n DO gTarget[i] := s[i] END;
  IF StartsWith(s, "avr") OR StartsWith(s, "msp430") OR
     StartsWith(s, "pic1") OR StartsWith(s, "i8051") THEN
    gPtrSize := 2;
  ELSIF StartsWith(s, "i386") OR StartsWith(s, "armv7") OR
        StartsWith(s, "thumb") OR StartsWith(s, "riscv32") OR
        StartsWith(s, "powerpc-") OR StartsWith(s, "mips-") OR
        StartsWith(s, "mipsel-") OR StartsWith(s, "sparc-") OR
        StartsWith(s, "m68k") OR StartsWith(s, "xtensa") OR
        StartsWith(s, "wasm32") THEN
    gPtrSize := 4;
  ELSE
    gPtrSize := 8;
  END;
END SetTargetTriple;

PROCEDURE CopyCStr(dst, src: PCHAR; cap: INTEGER);
  VAR i: INTEGER;
BEGIN
  i := 0;
  WHILE (i + 1 < cap) AND (src[i] # CHAR(0)) DO
    dst[i] := src[i];
    i := i + 1;
  END;
  dst[i] := CHAR(0);
END CopyCStr;

VAR
  argc, argi, mainMod, i, gsz, mainNameOff, pathOff: INTEGER;
  arg: PCHAR;
  mainSrc: PCHAR;
  mainLen: LONGINT;
  outFp: ADDRESS;
  topBuf: OutBuf;

BEGIN
  gStderr := c_fdopen(2, "w");
  gStrPool := PCHAR(c_malloc(MAX_STR_POOL));
  gStrLen := 1;
  gStrPool[0] := CHAR(0);
  SetTargetTriple("aarch64-apple-darwin");
  gOutPath[0] := CHAR(0);
  gInPath[0] := CHAR(0);
  gPathCount := 0;

  argc := ParamCount();
  argi := 1;
  WHILE argi <= argc DO
    arg := PCHAR(ParamStr(argi));
    IF c_strcmp(arg, "-o") = 0 THEN
      argi := argi + 1;
      IF argi <= argc THEN CopyCStr(@gOutPath[0], PCHAR(ParamStr(argi)), 512) END;
    ELSIF c_strcmp(arg, "-I") = 0 THEN
      argi := argi + 1;
      IF (argi <= argc) AND (gPathCount < MAX_PATHS) THEN
        gPaths[gPathCount] := PoolAddS(PCHAR(ParamStr(argi)));
        gPathCount := gPathCount + 1;
      END;
    ELSIF StartsWith(arg, "-I") AND (arg[2] # CHAR(0)) THEN
      IF gPathCount < MAX_PATHS THEN
        gPaths[gPathCount] := PoolAddS(@arg[2]);
        gPathCount := gPathCount + 1;
      END;
    ELSIF StartsWith(arg, "--target=") THEN
      SetTargetTriple(@arg[9]);
    ELSIF c_strcmp(arg, "--target") = 0 THEN
      argi := argi + 1;
      IF argi <= argc THEN SetTargetTriple(PCHAR(ParamStr(argi))) END;
    ELSE
      CopyCStr(@gInPath[0], arg, 512);
    END;
    argi := argi + 1;
  END;

  IF gInPath[0] = CHAR(0) THEN
    c_fprintf(gStderr, "Usage: m2_s0 [--target=<triple>] [-I <dir>]... <Main.MOD> -o <out.pir>\n");
    c_exit(1);
  END;

  BufInit(gDeclBuf, 16384);
  BufInit(gDataBuf, 32768);
  BufInit(gCodeBuf, 262144);
  BufInit(gHdrBuf, 4096);
  BufInit(gEntryBuf, 16384);
  BufInit(gFuncBuf, 65536);
  BufInit(topBuf, 16384);

  InitUniverse();

  mainSrc := ReadWholeFile(@gInPath[0], mainLen);
  IF mainSrc = PCHAR(NIL) THEN
    c_fprintf(gStderr, "m2_s0: cannot open input file: %s\n", @gInPath[0]);
    c_exit(1);
  END;
  pathOff := PoolAddS(@gInPath[0]);

  (* Peek module name from source *)
  gLex.src := mainSrc;
  gLex.srcLen := mainLen;
  gLex.pos := 0;
  gLex.line := 1;
  gLex.col := 1;
  gLex.fileOff := pathOff;
  NextTok();
  IF (gLex.tok = TK_DEFINITION) OR (gLex.tok = TK_IMPLEMENTATION) THEN NextTok() END;
  Expect(TK_MODULE);
  mainNameOff := gLex.tokOff;

  mainMod := gModCount;
  gModCount := gModCount + 1;
  gMods[mainMod].nameOff := mainNameOff;
  gCurScope := gUniScope;
  gMods[mainMod].scopeIdx := PushScope(1);
  gMods[mainMod].dataSize := 0;
  gMods[mainMod].loaded := 1;
  gMods[mainMod].hasImpl := 1;
  gMods[mainMod].isMain := 1;
  gMods[mainMod].isExtern := 0;
  gMods[mainMod].impStart := gModImpCnt;
  gMods[mainMod].impCount := 0;

  ParseUnitSource(mainSrc, mainLen, pathOff, mainMod, 0);

  gMods[mainMod].loaded := 2;
  gModOrder[gModOrdCnt] := mainMod;
  gModOrdCnt := gModOrdCnt + 1;

  (* Emit final whole-program PIR file *)
  EnsureRtExtern("M2__M2RT__Init", "(%argc: i32, %argv: ptr) -> void cc \"c\"");

  BufStr(topBuf, "target \""); BufStr(topBuf, @gTarget[0]); BufStr(topBuf, "\"\n\n");
  BufAppend(topBuf, gDeclBuf);
  BufCh(topBuf, CHAR(10));
  BufAppend(topBuf, gDataBuf);
  BufCh(topBuf, CHAR(10));

  (* Emit module global data blocks & init guards *)
  FOR i := 0 TO gModOrdCnt - 1 DO
    IF (gModOrder[i] # gSysMod) AND (gMods[gModOrder[i]].isExtern = 0) THEN
      gsz := AlignUp(gMods[gModOrder[i]].dataSize, 8);
      IF gsz < 8 THEN gsz := 8 END;
      BufStr(topBuf, "export @M2__"); BufPool(topBuf, gMods[gModOrder[i]].nameOff);
      BufStr(topBuf, "__G = global ["); BufInt(topBuf, LONGINT(gsz));
      BufStr(topBuf, " x i8] = zeroinit, align 8\n");
      BufStr(topBuf, "@M2__"); BufPool(topBuf, gMods[gModOrder[i]].nameOff);
      BufStr(topBuf, "__inited = global i8 = 0, align 1\n");
    END;
  END;
  BufCh(topBuf, CHAR(10));
  BufAppend(topBuf, gCodeBuf);

  (* Emit @main *)
  BufStr(topBuf, "export func @main(%argc: i32, %argv: ptr) -> i32 cc \"c\" {\n");
  BufStr(topBuf, ".entry:\n");
  BufStr(topBuf, "    call @M2__M2RT__Init(%argc, %argv)\n");
  BufStr(topBuf, "    call @M2__"); BufPool(topBuf, gMods[mainMod].nameOff); BufStr(topBuf, "__init()\n");
  BufStr(topBuf, "    ret 0\n");
  BufStr(topBuf, "}\n");

  IF gOutPath[0] = CHAR(0) THEN
    CopyCStr(@gOutPath[0], "out.pir", 512);
  END;
  outFp := c_fopen(@gOutPath[0], "wb");
  IF outFp = NIL THEN
    c_fprintf(gStderr, "m2_s0: cannot open output file: %s\n", @gOutPath[0]);
    c_exit(1);
  END;
  c_fwrite(ADDRESS(topBuf.data), 1, topBuf.len, outFp);
  c_fclose(outFp);
END M2Stage0.
