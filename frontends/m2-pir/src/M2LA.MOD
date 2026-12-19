IMPLEMENTATION MODULE M2LA; (* HS 20.5.85 / 29.2.92 *)
                            (* PIR v1.0.0 HIR Module Emitter, 2026 *)

  FROM SYSTEM IMPORT ADDRESS, ADR, VAL;
  FROM FileSystem IMPORT File, Response, Close, WriteBytes;
  FROM FileUtil IMPORT ExtLookup;
  FROM M2DA IMPORT ObjPtr, StrPtr, ParPtr, StrForm, ObjClass,
                   PtrSize, TargetAlign, notyp, TypeAlign, MaxInt;
  FROM M2SA IMPORT Mark, IdBuf, curLine;
  IMPORT M2RT;

  CONST ChunkSize = 16384;
        MaxChunks = 128;
        MaxExts   = 1024;
        MaxSigs   = 64;
        MaxLocIni = 256;
        MaxPrivGlb = 1024;

  TYPE Chunk = ARRAY [0..ChunkSize-1] OF CHAR;
       ChunkPtr = POINTER TO Chunk;

       TextBuf = RECORD
                   chunks: ARRAY [0..MaxChunks-1] OF ChunkPtr;
                   nChunks: INTEGER;
                   curLen: INTEGER;
                 END;

       NameStr = ARRAY [0..255] OF CHAR;
       NamePtr = POINTER TO NameStr;
       SigStr  = ARRAY [0..1023] OF CHAR;
       SigPtr  = POINTER TO SigStr;

  VAR targetTriple: ARRAY [0..63] OF CHAR;
      srcFile: ARRAY [0..255] OF CHAR;
      dbgEnabled: BOOLEAN;
      ptrSizeExplicit, ptrAlignExplicit: BOOLEAN;
      declBuf, dataBuf, codeBuf, hdrBuf, entryBuf, funcBuf, topBuf, dbgBuf: TextBuf;
      inEntry: BOOLEAN;
      nextStr: INTEGER;
      nextSig: INTEGER;
      extSyms: ARRAY [0..MaxExts-1] OF NamePtr;
      nExts: INTEGER;
      sigDecls: ARRAY [0..MaxSigs-1] OF SigPtr;
      sigIds: ARRAY [0..MaxSigs-1] OF INTEGER;
      nSigs: INTEGER;
      localInits: ARRAY [0..MaxLocIni-1] OF INTEGER;
      nLocalInits: INTEGER;
      privGlbSz: ARRAY [1..MaxPrivGlb] OF INTEGER;
      privGlbAl: ARRAY [1..MaxPrivGlb] OF INTEGER;
      nPrivGlbs: INTEGER;
      curIsNested: BOOLEAN;
      nextDbgProc, nextDbgVar: INTEGER;
      curDbgProc, curProcLine: INTEGER;
      lastLocLine, lastLocCol: INTEGER;

  (* ---- Chunked TextBuf helpers ---- *)

  PROCEDURE BufInit(VAR b: TextBuf);
    VAR i: INTEGER;
  BEGIN
    FOR i := 0 TO MaxChunks - 1 DO b.chunks[i] := NIL END;
    b.nChunks := 0;
    b.curLen := 0;
  END BufInit;

  PROCEDURE BufReset(VAR b: TextBuf);
  BEGIN
    IF b.nChunks > 0 THEN
      b.nChunks := 1;
    ELSE
      b.nChunks := 0;
    END;
    b.curLen := 0;
  END BufReset;

  PROCEDURE BufCh(VAR b: TextBuf; ch: CHAR);
    VAR p: ADDRESS;
        ci: INTEGER;
  BEGIN
    IF (b.nChunks = 0) OR (b.curLen >= ChunkSize) THEN
      IF b.nChunks >= MaxChunks THEN
        Mark(226);
        RETURN
      END;
      ci := b.nChunks;
      IF b.chunks[ci] = NIL THEN
        p := M2RT.Alloc(LONG(ChunkSize));
        b.chunks[ci] := VAL(ChunkPtr, p);
      END;
      INC(b.nChunks);
      b.curLen := 0;
    END;
    b.chunks[b.nChunks - 1]^[b.curLen] := ch;
    INC(b.curLen);
  END BufCh;

  PROCEDURE BufStr(VAR b: TextBuf; s: ARRAY OF CHAR);
    VAR i, hi: INTEGER;
  BEGIN
    hi := HIGH(s);
    i := 0;
    WHILE (i <= hi) & (s[i] # 0C) DO
      BufCh(b, s[i]);
      INC(i);
    END;
  END BufStr;

  PROCEDURE BufId(VAR b: TextBuf; idIdx: INTEGER);
    VAR l, i: INTEGER;
  BEGIN
    IF idIdx <= 0 THEN RETURN END;
    l := ORD(IdBuf[idIdx]) - 1;
    i := idIdx + 1;
    WHILE l > 0 DO
      BufCh(b, IdBuf[i]);
      INC(i);
      DEC(l);
    END;
  END BufId;

  PROCEDURE BufLong(VAR b: TextBuf; v: LONGINT);
    VAR tmp: ARRAY [0..15] OF CHAR;
        i: INTEGER;
        d: INTEGER;
  BEGIN
    IF v = 0D THEN
      BufCh(b, "0");
      RETURN
    END;
    IF v = -2147483647D - 1D THEN
      BufStr(b, "-2147483648");
      RETURN
    END;
    IF v < 0D THEN
      BufCh(b, "-");
      v := -v;
    END;
    i := 0;
    WHILE v > 0D DO
      d := SHORT(v MOD 10D);
      tmp[i] := CHR(ORD("0") + d);
      v := v DIV 10D;
      INC(i);
    END;
    WHILE i > 0 DO
      DEC(i);
      BufCh(b, tmp[i]);
    END;
  END BufLong;

  PROCEDURE BufInt(VAR b: TextBuf; v: INTEGER);
  BEGIN
    BufLong(b, LONG(v));
  END BufInt;

  PROCEDURE HexDigit(n: INTEGER): CHAR;
  BEGIN
    IF n < 10 THEN RETURN CHR(ORD("0") + n)
    ELSE RETURN CHR(ORD("A") + (n - 10))
    END;
  END HexDigit;

  PROCEDURE BufHex32(VAR b: TextBuf; v: LONGINT);
    VAR i, nib: INTEGER;
        u: LONGINT;
        digs: ARRAY [0..7] OF CHAR;
  BEGIN
    (* Extract 8 hex nibbles without relying on unsigned shift *)
    u := v;
    FOR i := 7 TO 0 BY -1 DO
      IF u >= 0D THEN
        nib := SHORT(u MOD 16D);
        u := u DIV 16D;
      ELSE
        (* Handle negative two's complement cleanly by masking low nibble *)
        (* Convert signed 32-bit negative: add 2^31 via two-step split *)
        nib := SHORT((u + 2147483647D + 1D) MOD 16D);
        u := ((u + 2147483647D + 1D) DIV 16D) + 134217728D; (* + 0x08000000 *)
      END;
      digs[i] := HexDigit(nib);
    END;
    FOR i := 0 TO 7 DO
      BufCh(b, digs[i]);
    END;
  END BufHex32;

  PROCEDURE BufAppendBuf(VAR dst, src: TextBuf);
    VAR ci, i, lim: INTEGER;
  BEGIN
    FOR ci := 0 TO src.nChunks - 1 DO
      IF ci = src.nChunks - 1 THEN lim := src.curLen ELSE lim := ChunkSize END;
      FOR i := 0 TO lim - 1 DO
        BufCh(dst, src.chunks[ci]^[i]);
      END;
    END;
  END BufAppendBuf;

  PROCEDURE BufWriteFile(VAR out: File; VAR b: TextBuf);
    VAR ci, lim: INTEGER;
  BEGIN
    FOR ci := 0 TO b.nChunks - 1 DO
      IF ci = b.nChunks - 1 THEN lim := b.curLen ELSE lim := ChunkSize END;
      IF lim > 0 THEN
        WriteBytes(out, ADR(b.chunks[ci]^[0]), LONG(lim));
      END;
    END;
  END BufWriteFile;

  (* ---- Target triple helpers ---- *)

  PROCEDURE StrEq(a, b: ARRAY OF CHAR): BOOLEAN;
    VAR i, ha, hb: INTEGER;
  BEGIN
    ha := HIGH(a); hb := HIGH(b);
    i := 0;
    LOOP
      IF (i > ha) OR (a[i] = 0C) THEN
        RETURN (i > hb) OR (b[i] = 0C)
      END;
      IF (i > hb) OR (b[i] = 0C) THEN RETURN FALSE END;
      IF a[i] # b[i] THEN RETURN FALSE END;
      INC(i);
    END;
  END StrEq;

  PROCEDURE StartsWith(s, pref: ARRAY OF CHAR): BOOLEAN;
    VAR i, hs, hp: INTEGER;
  BEGIN
    hs := HIGH(s); hp := HIGH(pref);
    i := 0;
    WHILE (i <= hp) & (pref[i] # 0C) DO
      IF (i > hs) OR (s[i] # pref[i]) THEN RETURN FALSE END;
      INC(i);
    END;
    RETURN TRUE;
  END StartsWith;

  PROCEDURE CopyName(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i, hs, hd: INTEGER;
  BEGIN
    hs := HIGH(src); hd := HIGH(dst);
    i := 0;
    WHILE (i <= hs) & (i <= hd) & (src[i] # 0C) DO
      dst[i] := src[i];
      INC(i);
    END;
    IF i <= hd THEN dst[i] := 0C END;
  END CopyName;

  PROCEDURE SetPtrSize(bytes: INTEGER);
  BEGIN
    IF (bytes = 2) OR (bytes = 4) OR (bytes = 8) THEN
      PtrSize := bytes;
      ptrSizeExplicit := TRUE;
      IF NOT ptrAlignExplicit THEN
        TargetAlign := bytes;
      END;
    END;
  END SetPtrSize;

  PROCEDURE SetPtrAlign(align: INTEGER);
  BEGIN
    IF (align = 1) OR (align = 2) OR (align = 4) OR (align = 8) THEN
      TargetAlign := align;
      ptrAlignExplicit := TRUE;
    END;
  END SetPtrAlign;

  PROCEDURE SetTarget(triple: ARRAY OF CHAR);
  BEGIN
    CopyName(triple, targetTriple);
    IF (triple[0] = 0C) OR StrEq(triple, "generic") THEN
      (* Keep current/default PtrSize and TargetAlign *)
    ELSIF NOT ptrSizeExplicit THEN
      IF StartsWith(triple, "avr") OR StartsWith(triple, "msp430") OR
         StartsWith(triple, "pic1") OR StartsWith(triple, "i8051") OR
         StartsWith(triple, "mcs51") OR StartsWith(triple, "8051") OR
         StartsWith(triple, "z80") OR StartsWith(triple, "zilog80") OR
         StartsWith(triple, "stm8") OR StartsWith(triple, "mos") OR
         StartsWith(triple, "6502") OR StartsWith(triple, "65c02") OR
         StartsWith(triple, "w65c02") OR StartsWith(triple, "65816") OR
         StartsWith(triple, "w65816") OR StartsWith(triple, "65c816") OR
         StartsWith(triple, "i8086") OR StartsWith(triple, "8086") OR
         StartsWith(triple, "ia16") OR StartsWith(triple, "i8088") OR
         StartsWith(triple, "pic24") OR StartsWith(triple, "dspic") OR
         StartsWith(triple, "pic30") THEN
        PtrSize := 2;
      ELSIF StartsWith(triple, "x86_64") OR StartsWith(triple, "amd64") OR
            StartsWith(triple, "aarch64") OR StartsWith(triple, "arm64") OR
            StartsWith(triple, "riscv64") OR StartsWith(triple, "powerpc64") OR
            StartsWith(triple, "ppc64") OR StartsWith(triple, "s390x") OR
            StartsWith(triple, "loongarch64") OR StartsWith(triple, "sparc64") OR
            StartsWith(triple, "sparcv9") OR StartsWith(triple, "mips64") OR
            StartsWith(triple, "wasm64") THEN
        PtrSize := 8;
      ELSIF StartsWith(triple, "i386") OR StartsWith(triple, "i486") OR
            StartsWith(triple, "i586") OR StartsWith(triple, "i686") OR
            StartsWith(triple, "x86") OR StartsWith(triple, "arm") OR
            StartsWith(triple, "thumb") OR StartsWith(triple, "riscv32") OR
            StartsWith(triple, "rv32") OR StartsWith(triple, "wasm32") OR
            StartsWith(triple, "mips") OR StartsWith(triple, "powerpc") OR
            StartsWith(triple, "ppc") OR StartsWith(triple, "sparc") OR
            StartsWith(triple, "m68k") OR StartsWith(triple, "xtensa") OR
            StartsWith(triple, "loongarch32") THEN
        PtrSize := 4;
      END;
    END;
    IF NOT ptrAlignExplicit THEN
      IF StartsWith(triple, "avr") THEN
        TargetAlign := 1;
      ELSE
        TargetAlign := PtrSize;
      END;
    END;
  END SetTarget;

  PROCEDURE SetDebugInfo(on: BOOLEAN);
  BEGIN
    dbgEnabled := on;
  END SetDebugInfo;

  PROCEDURE SetSourceFile(path: ARRAY OF CHAR);
  BEGIN
    CopyName(path, srcFile);
  END SetSourceFile;

  PROCEDURE DebugEnabled(): BOOLEAN;
  BEGIN
    RETURN dbgEnabled
  END DebugEnabled;

  (* ---- Type & symbol formatting ---- *)

  PROCEDURE PirTypeName(t: StrPtr; VAR buf: ARRAY OF CHAR);
  BEGIN
    IF (t = NIL) OR (t = notyp) THEN
      CopyName("void", buf);
      RETURN
    END;
    WHILE t^.form = Range DO t := t^.RBaseTyp END;
    CASE t^.form OF
      Undef:    CopyName("i32", buf)
    | Byte, Bool, Char, Enum: CopyName("i8", buf)
    | Int, Word, Set:         CopyName("i16", buf)
    | Double, LWord:          CopyName("i32", buf)
    | Real:                   CopyName("f32", buf)
    | LongReal:               CopyName("f64", buf)
    | Pointer, Addr, ProcTyp, Opaque, String, Array, Record:
                              CopyName("ptr", buf)
    END;
  END PirTypeName;

  PROCEDURE PirExtAttr(t: StrPtr; VAR buf: ARRAY OF CHAR);
    (* Unconditional C-ABI signext/zeroext for i8/i16/i32 types *)
    VAR bt: StrPtr;
        isSigned: BOOLEAN;
  BEGIN
    buf[0] := 0C;
    IF (t = NIL) OR (t = notyp) THEN RETURN END;
    bt := t;
    WHILE bt^.form = Range DO bt := bt^.RBaseTyp END;
    CASE bt^.form OF
      Byte, Bool, Char, Enum, Word, Set, LWord:
        CopyName("zeroext", buf)
    | Int, Double:
        isSigned := TRUE;
        IF (t^.form = Range) & (t^.min >= 0) THEN isSigned := FALSE END;
        IF isSigned THEN CopyName("signext", buf)
        ELSE CopyName("zeroext", buf)
        END
    | Undef:
        CopyName("signext", buf)
    ELSE
    END;
  END PirExtAttr;

  PROCEDURE DbgTypeId(t: StrPtr; VAR buf: ARRAY OF CHAR);
    VAR bt: StrPtr;
  BEGIN
    IF (t = NIL) OR (t = notyp) THEN
      CopyName("void", buf);
      RETURN
    END;
    IF (t^.form = Range) & (t^.min >= 0) THEN
      bt := t^.RBaseTyp;
      WHILE bt^.form = Range DO bt := bt^.RBaseTyp END;
      IF bt^.form = Int THEN
        CopyName("!t_card", buf);
        RETURN
      END;
    END;
    bt := t;
    WHILE bt^.form = Range DO bt := bt^.RBaseTyp END;
    CASE bt^.form OF
      Bool:     CopyName("!t_bool", buf)
    | Char:     CopyName("!t_char", buf)
    | Byte, Enum: CopyName("!t_byte", buf)
    | Int:      CopyName("!t_int", buf)
    | Word:     CopyName("!t_word", buf)
    | Set:      CopyName("!t_set", buf)
    | Double, Undef: CopyName("!t_lint", buf)
    | LWord:    CopyName("!t_lcard", buf)
    | Real:     CopyName("!t_real", buf)
    | LongReal: CopyName("!t_lreal", buf)
    ELSE        CopyName("!t_ptr", buf)
    END;
  END DbgTypeId;

  PROCEDURE AppendStr(VAR dst: NameStr; VAR pos: INTEGER; s: ARRAY OF CHAR);
    VAR i, hi: INTEGER;
  BEGIN
    hi := HIGH(s); i := 0;
    WHILE (i <= hi) & (s[i] # 0C) & (pos < 254) DO
      dst[pos] := s[i]; INC(pos); INC(i);
    END;
    dst[pos] := 0C;
  END AppendStr;

  PROCEDURE AppendSigStr(VAR dst: SigStr; VAR pos: INTEGER;
                         s: ARRAY OF CHAR; VAR truncated: BOOLEAN);
    VAR i, hi: INTEGER;
  BEGIN
    hi := HIGH(s); i := 0;
    WHILE (i <= hi) & (s[i] # 0C) DO
      IF pos < 1022 THEN
        dst[pos] := s[i]; INC(pos);
      ELSE
        truncated := TRUE;
      END;
      INC(i);
    END;
    dst[pos] := 0C;
  END AppendSigStr;

  PROCEDURE AppendId(VAR dst: NameStr; VAR pos: INTEGER; idIdx: INTEGER);
    VAR l, i: INTEGER;
  BEGIN
    IF idIdx <= 0 THEN RETURN END;
    l := ORD(IdBuf[idIdx]) - 1;
    i := idIdx + 1;
    WHILE (l > 0) & (pos < 254) DO
      dst[pos] := IdBuf[i]; INC(pos); INC(i); DEC(l);
    END;
    dst[pos] := 0C;
  END AppendId;

  PROCEDURE HasExt(VAR name: NameStr): BOOLEAN;
    VAR i, j: INTEGER;
        eq: BOOLEAN;
        p: NamePtr;
  BEGIN
    FOR i := 0 TO nExts - 1 DO
      p := extSyms[i];
      j := 0; eq := TRUE;
      LOOP
        IF (j > 255) OR (p^[j] = 0C) THEN
          IF (j <= 255) & (name[j] # 0C) THEN eq := FALSE END;
          EXIT
        END;
        IF name[j] # p^[j] THEN eq := FALSE; EXIT END;
        INC(j);
      END;
      IF eq THEN RETURN TRUE END;
    END;
    IF nExts < MaxExts THEN
      IF extSyms[nExts] = NIL THEN
        extSyms[nExts] := VAL(NamePtr, M2RT.Alloc(256D));
      END;
      p := extSyms[nExts];
      j := 0;
      WHILE (j <= 254) & (name[j] # 0C) DO
        p^[j] := name[j];
        INC(j);
      END;
      p^[j] := 0C;
      INC(nExts);
      RETURN FALSE
    ELSE
      Mark(226);
      RETURN TRUE
    END;
  END HasExt;

  PROCEDURE BufProcLinkName(VAR b: TextBuf; modObj, procObj: ObjPtr);
  BEGIN
    BufStr(b, "M2__");
    BufId(b, modObj^.name);
    BufStr(b, "__");
    IF (procObj^.pmod = 0) & (procObj^.pd # NIL) &
       ((NOT procObj^.pd^.exp) OR (procObj^.pd^.lev > 0) OR procObj^.pd^.inLocalMod) THEN
      BufStr(b, "0p");
      BufInt(b, procObj^.pd^.num);
      BufCh(b, "_");
    END;
    BufId(b, procObj^.name);
  END BufProcLinkName;

  PROCEDURE BufProcSym(VAR b: TextBuf; modObj, procObj: ObjPtr);
  BEGIN
    BufCh(b, "@");
    BufProcLinkName(b, modObj, procObj);
  END BufProcSym;

  PROCEDURE BufModGlobalSym(VAR b: TextBuf; modObj: ObjPtr);
  BEGIN
    BufStr(b, "@M2__");
    BufId(b, modObj^.name);
    BufStr(b, "__G");
  END BufModGlobalSym;

  PROCEDURE BufModPrivGlobalSym(VAR b: TextBuf; modObj: ObjPtr; gid: INTEGER);
  BEGIN
    BufStr(b, "@M2__");
    BufId(b, modObj^.name);
    BufStr(b, "__g");
    BufInt(b, gid);
  END BufModPrivGlobalSym;

  PROCEDURE AllocPrivGlobal(sz, align: INTEGER): INTEGER;
  BEGIN
    IF nPrivGlbs >= MaxPrivGlb THEN RETURN 0 END;
    INC(nPrivGlbs);
    IF sz < 1 THEN sz := 1 END;
    IF align < 1 THEN align := 1 END;
    privGlbSz[nPrivGlbs] := sz;
    privGlbAl[nPrivGlbs] := align;
    RETURN nPrivGlbs
  END AllocPrivGlobal;

  PROCEDURE BufModInitSym(VAR b: TextBuf; modObj: ObjPtr);
  BEGIN
    BufStr(b, "@M2__");
    BufId(b, modObj^.name);
    BufStr(b, "__init");
  END BufModInitSym;

  PROCEDURE EnsureExtGlobal(modObj: ObjPtr);
    VAR key: NameStr; pos: INTEGER;
  BEGIN
    pos := 0;
    AppendStr(key, pos, "G:");
    AppendId(key, pos, modObj^.name);
    IF NOT HasExt(key) THEN
      BufStr(declBuf, ".data extern ");
      BufModGlobalSym(declBuf, modObj);
      BufStr(declBuf, ", array(1, i8)");
      BufCh(declBuf, 12C);
    END;
  END EnsureExtGlobal;

  PROCEDURE BufParamList(VAR b: TextBuf; firstPar: ParPtr;
                         withNames, isNested: BOOLEAN);
    VAR p: ParPtr;
        first, isCAbi: BOOLEAN;
        idx: INTEGER;
        ty, ext: ARRAY [0..15] OF CHAR;
  BEGIN
    first := TRUE;
    idx := 0;
    isCAbi := NOT isNested;
    IF isNested THEN
      IF withNames THEN BufStr(b, "%sl: ptr") ELSE BufStr(b, "ptr") END;
      first := FALSE;
    END;
    p := firstPar;
    WHILE p # NIL DO
      IF NOT first THEN BufStr(b, ", ") END;
      first := FALSE;
      IF (p^.typ^.form = Array) & p^.typ^.dyn THEN
        IF withNames THEN
          BufStr(b, "%p"); BufInt(b, idx); BufStr(b, ": ptr, %p");
          BufInt(b, idx);
          IF isCAbi THEN BufStr(b, "_hi: i32 signext")
          ELSE BufStr(b, "_hi: i32")
          END;
        ELSE
          IF isCAbi THEN BufStr(b, "ptr, i32 signext")
          ELSE BufStr(b, "ptr, i32")
          END;
        END;
      ELSIF p^.varpar OR (p^.typ^.form = Array) OR (p^.typ^.form = Record) THEN
        IF withNames THEN
          BufStr(b, "%p"); BufInt(b, idx); BufStr(b, ": ptr");
        ELSE
          BufStr(b, "ptr");
        END;
      ELSE
        PirTypeName(p^.typ, ty);
        IF withNames THEN
          BufStr(b, "%p"); BufInt(b, idx); BufStr(b, ": "); BufStr(b, ty);
        ELSE
          BufStr(b, ty);
        END;
        IF isCAbi THEN
          PirExtAttr(p^.typ, ext);
          IF ext[0] # 0C THEN
            BufCh(b, " "); BufStr(b, ext);
          END;
        END;
      END;
      INC(idx);
      p := p^.next;
    END;
  END BufParamList;

  PROCEDURE EnsureExtFunc(modObj: ObjPtr; procObj: ObjPtr);
    VAR key: NameStr; pos: INTEGER;
        rty, rext: ARRAY [0..15] OF CHAR;
  BEGIN
    pos := 0;
    AppendStr(key, pos, "M2__");
    AppendId(key, pos, modObj^.name);
    AppendStr(key, pos, "__");
    AppendId(key, pos, procObj^.name);
    IF NOT HasExt(key) THEN
      BufStr(declBuf, ".proc extern ");
      BufProcSym(declBuf, modObj, procObj);
      BufStr(declBuf, " (");
      BufParamList(declBuf, procObj^.firstParam, TRUE, FALSE);
      BufStr(declBuf, ") : ");
      PirTypeName(procObj^.typ, rty);
      BufStr(declBuf, rty);
      BufStr(declBuf, ', cc "c", nounwind');
      PirExtAttr(procObj^.typ, rext);
      IF rext[0] # 0C THEN
        BufStr(declBuf, ", "); BufStr(declBuf, rext);
      END;
      BufCh(declBuf, 12C);
    END;
  END EnsureExtFunc;

  PROCEDURE EnsureExtInit(modObj: ObjPtr);
    VAR key: NameStr; pos: INTEGER;
  BEGIN
    pos := 0;
    AppendStr(key, pos, "I:");
    AppendId(key, pos, modObj^.name);
    IF NOT HasExt(key) THEN
      BufStr(declBuf, ".proc extern ");
      BufModInitSym(declBuf, modObj);
      BufStr(declBuf, ' () : void, cc "c", nounwind');
      BufCh(declBuf, 12C);
    END;
  END EnsureExtInit;

  PROCEDURE EnsureRtFunc(name, sig: ARRAY OF CHAR);
    VAR key: NameStr; pos: INTEGER;
  BEGIN
    pos := 0;
    AppendStr(key, pos, name);
    IF NOT HasExt(key) THEN
      BufStr(declBuf, ".proc extern @");
      BufStr(declBuf, name);
      BufCh(declBuf, " ");
      BufStr(declBuf, sig);
      BufCh(declBuf, 12C);
    END;
  END EnsureRtFunc;

  PROCEDURE InternSig(firstPar: ParPtr; resTyp: StrPtr): INTEGER;
    VAR s: SigStr; pos, i, j: INTEGER;
        p: ParPtr;
        first, truncated, eq: BOOLEAN;
        sp: SigPtr;
        ty, ext: ARRAY [0..15] OF CHAR;
  BEGIN
    pos := 0;
    s[0] := 0C;
    truncated := FALSE;
    AppendSigStr(s, pos, "(", truncated);
    first := TRUE;
    p := firstPar;
    WHILE p # NIL DO
      IF NOT first THEN AppendSigStr(s, pos, ", ", truncated) END;
      first := FALSE;
      IF (p^.typ^.form = Array) & p^.typ^.dyn THEN
        AppendSigStr(s, pos, "ptr, i32 signext", truncated);
      ELSIF p^.varpar OR (p^.typ^.form = Array) OR (p^.typ^.form = Record) THEN
        AppendSigStr(s, pos, "ptr", truncated);
      ELSE
        PirTypeName(p^.typ, ty);
        AppendSigStr(s, pos, ty, truncated);
        PirExtAttr(p^.typ, ext);
        IF ext[0] # 0C THEN
          AppendSigStr(s, pos, " ", truncated);
          AppendSigStr(s, pos, ext, truncated);
        END;
      END;
      p := p^.next;
    END;
    AppendSigStr(s, pos, ") : ", truncated);
    PirTypeName(resTyp, ty);
    AppendSigStr(s, pos, ty, truncated);
    AppendSigStr(s, pos, ', cc "c", nounwind', truncated);
    PirExtAttr(resTyp, ext);
    IF ext[0] # 0C THEN
      AppendSigStr(s, pos, ", ", truncated);
      AppendSigStr(s, pos, ext, truncated);
    END;

    IF NOT truncated THEN
      FOR i := 0 TO nSigs - 1 DO
        sp := sigDecls[i];
        j := 0; eq := TRUE;
        LOOP
          IF (j > 1023) OR (sp^[j] = 0C) THEN
            IF (j <= 1023) & (s[j] # 0C) THEN eq := FALSE END;
            EXIT
          END;
          IF s[j] # sp^[j] THEN eq := FALSE; EXIT END;
          INC(j);
        END;
        IF eq THEN RETURN sigIds[i] END;
      END;
    END;
    i := nextSig;
    INC(nextSig);
    IF (NOT truncated) & (nSigs < MaxSigs) THEN
      IF sigDecls[nSigs] = NIL THEN
        sigDecls[nSigs] := VAL(SigPtr, M2RT.Alloc(1024D));
      END;
      sp := sigDecls[nSigs];
      j := 0;
      WHILE (j <= 1022) & (s[j] # 0C) DO
        sp^[j] := s[j];
        INC(j);
      END;
      sp^[j] := 0C;
      sigIds[nSigs] := i;
      INC(nSigs);
    END;
    BufStr(declBuf, ".sig @__sig_");
    BufInt(declBuf, i);
    BufCh(declBuf, " ");
    IF truncated THEN
      BufCh(declBuf, "(");
      BufParamList(declBuf, firstPar, FALSE, FALSE);
      BufStr(declBuf, ") : ");
      PirTypeName(resTyp, ty);
      BufStr(declBuf, ty);
      BufStr(declBuf, ', cc "c", nounwind');
      PirExtAttr(resTyp, ext);
      IF ext[0] # 0C THEN
        BufStr(declBuf, ", ");
        BufStr(declBuf, ext);
      END;
    ELSE
      BufStr(declBuf, s);
    END;
    BufCh(declBuf, 12C);
    RETURN i;
  END InternSig;

  (* ---- Registers, labels, frame slots, string literals ---- *)

  PROCEDURE NewReg(): LONGINT;
    VAR r: LONGINT;
  BEGIN
    r := nextReg;
    INC(nextReg);
    RETURN r;
  END NewReg;

  PROCEDURE NewLabel(): INTEGER;
    VAR l: INTEGER;
  BEGIN
    IF nextLbl >= 32766 THEN
      Mark(226);
      RETURN nextLbl
    END;
    l := nextLbl;
    INC(nextLbl);
    RETURN l;
  END NewLabel;

  PROCEDURE AllocFrame(sz, align: INTEGER): INTEGER;
    VAR off, endOff, a, s: LONGINT;
  BEGIN
    IF (TargetAlign > 0) & (align > TargetAlign) THEN align := TargetAlign END;
    IF align < 1 THEN align := 1 END;
    IF sz < 1 THEN sz := 1 END;
    a := LONG(align);
    s := LONG(sz);
    off := ((curFrameSz + a - 1D) DIV a) * a;
    endOff := off + s;
    IF (off > LONG(MaxInt)) OR (endOff > LONG(MaxInt)) THEN
      Mark(211);
      IF curFrameSz < LONG(MaxInt) THEN curFrameSz := LONG(MaxInt) END;
      RETURN 0
    END;
    curFrameSz := endOff;
    RETURN SHORT(off);
  END AllocFrame;

  PROCEDURE EmitEscapedByte(VAR b: TextBuf; ch: CHAR);
    VAR c: INTEGER;
  BEGIN
    c := ORD(ch);
    IF ch = '"' THEN BufStr(b, '\"')
    ELSIF ch = "\" THEN BufStr(b, "\\")
    ELSIF (c >= 32) & (c < 127) THEN BufCh(b, ch)
    ELSE
      BufStr(b, "\x");
      BufCh(b, HexDigit(c DIV 16));
      BufCh(b, HexDigit(c MOD 16));
    END;
  END EmitEscapedByte;

  PROCEDURE BufEscapedStr(VAR b: TextBuf; s: ARRAY OF CHAR);
    VAR i, hi: INTEGER;
  BEGIN
    BufCh(b, '"');
    hi := HIGH(s); i := 0;
    WHILE (i <= hi) & (s[i] # 0C) DO
      EmitEscapedByte(b, s[i]);
      INC(i);
    END;
    BufCh(b, '"');
  END BufEscapedStr;

  PROCEDURE AllocString(s: INTEGER; VAR strId, length: INTEGER);
    VAR l, i: INTEGER;
  BEGIN
    strId := nextStr;
    INC(nextStr);
    l := ORD(IdBuf[s]) - 1;
    IF l = 1 THEN
      length := 1;
    ELSE
      length := l + 1;
    END;
    BufStr(dataBuf, ".rodata @__str_");
    BufInt(dataBuf, strId);
    BufStr(dataBuf, ", align 1");
    BufCh(dataBuf, 12C);
    BufStr(dataBuf, '    .bytes "');
    i := s + 1;
    WHILE l > 0 DO
      EmitEscapedByte(dataBuf, IdBuf[i]);
      INC(i); DEC(l);
    END;
    BufStr(dataBuf, '", 0');
    BufCh(dataBuf, 12C);
    BufStr(dataBuf, ".enddata");
    BufCh(dataBuf, 12C);
  END AllocString;

  PROCEDURE AllocChar(ch: CHAR; VAR strId: INTEGER);
  BEGIN
    strId := nextStr;
    INC(nextStr);
    BufStr(dataBuf, ".rodata @__str_");
    BufInt(dataBuf, strId);
    BufStr(dataBuf, ", align 1");
    BufCh(dataBuf, 12C);
    BufStr(dataBuf, '    .bytes "');
    EmitEscapedByte(dataBuf, ch);
    BufStr(dataBuf, '", 0');
    BufCh(dataBuf, 12C);
    BufStr(dataBuf, ".enddata");
    BufCh(dataBuf, 12C);
  END AllocChar;

  (* ---- Debug info helpers (-g) ---- *)

  PROCEDURE EmitDbgProcDecl(modObj, procObj: ObjPtr);
    VAR p: ParPtr;
        first: BOOLEAN;
        dt: ARRAY [0..15] OF CHAR;
  BEGIN
    curDbgProc := nextDbgProc;
    INC(nextDbgProc);
    curProcLine := curLine;
    IF curProcLine < 1 THEN curProcLine := 1 END;

    BufStr(dbgBuf, ".dbg_proc_type !pt_");
    BufInt(dbgBuf, curDbgProc);
    BufStr(dbgBuf, ", ret=");
    DbgTypeId(procObj^.typ, dt);
    BufStr(dbgBuf, dt);
    BufStr(dbgBuf, ", params=(");
    first := TRUE;
    p := procObj^.firstParam;
    WHILE p # NIL DO
      IF NOT first THEN BufStr(dbgBuf, ", ") END;
      first := FALSE;
      IF p^.varpar OR (p^.typ^.form = Array) OR (p^.typ^.form = Record) THEN
        BufStr(dbgBuf, "!t_ptr");
      ELSE
        DbgTypeId(p^.typ, dt);
        IF StrEq(dt, "void") THEN CopyName("!t_ptr", dt) END;
        BufStr(dbgBuf, dt);
      END;
      p := p^.next;
    END;
    BufCh(dbgBuf, ")");
    BufCh(dbgBuf, 12C);

    BufStr(dbgBuf, ".dbg_proc !sp_");
    BufInt(dbgBuf, curDbgProc);
    BufStr(dbgBuf, ', name="');
    BufId(dbgBuf, procObj^.name);
    BufStr(dbgBuf, '", link="');
    BufProcLinkName(dbgBuf, modObj, procObj);
    BufStr(dbgBuf, '", file=0, line=');
    BufInt(dbgBuf, curProcLine);
    BufStr(dbgBuf, ", type=!pt_");
    BufInt(dbgBuf, curDbgProc);
    BufStr(dbgBuf, ", scope=!cu0");
    BufCh(dbgBuf, 12C);
  END EmitDbgProcDecl;

  PROCEDURE EmitDbgInitDecl(modObj: ObjPtr; localIdx: INTEGER);
  BEGIN
    curDbgProc := nextDbgProc;
    INC(nextDbgProc);
    curProcLine := curLine;
    IF curProcLine < 1 THEN curProcLine := 1 END;

    BufStr(dbgBuf, ".dbg_proc_type !pt_");
    BufInt(dbgBuf, curDbgProc);
    BufStr(dbgBuf, ", ret=void, params=()");
    BufCh(dbgBuf, 12C);

    BufStr(dbgBuf, ".dbg_proc !sp_");
    BufInt(dbgBuf, curDbgProc);
    BufStr(dbgBuf, ', name="');
    BufId(dbgBuf, modObj^.name);
    IF localIdx >= 0 THEN
      BufStr(dbgBuf, "_locinit_");
      BufInt(dbgBuf, localIdx);
    END;
    BufStr(dbgBuf, '", link="M2__');
    BufId(dbgBuf, modObj^.name);
    IF localIdx < 0 THEN
      BufStr(dbgBuf, '__init"');
    ELSE
      BufStr(dbgBuf, "__0locinit_");
      BufInt(dbgBuf, localIdx);
      BufCh(dbgBuf, '"');
    END;
    BufStr(dbgBuf, ", file=0, line=");
    BufInt(dbgBuf, curProcLine);
    BufStr(dbgBuf, ", type=!pt_");
    BufInt(dbgBuf, curDbgProc);
    BufStr(dbgBuf, ", scope=!cu0");
    BufCh(dbgBuf, 12C);
  END EmitDbgInitDecl;

  PROCEDURE EmitDbgVar(nameIdx: INTEGER; typ: StrPtr;
                       argNo: INTEGER; slotReg: LONGINT);
    VAR vid: INTEGER;
        dt: ARRAY [0..15] OF CHAR;
  BEGIN
    IF (NOT dbgEnabled) OR (NOT inFunc) OR (nameIdx <= 0) THEN RETURN END;
    vid := nextDbgVar;
    INC(nextDbgVar);
    DbgTypeId(typ, dt);
    IF StrEq(dt, "void") THEN CopyName("!t_ptr", dt) END;
    BufStr(dbgBuf, ".dbg_var !v_");
    BufInt(dbgBuf, vid);
    BufStr(dbgBuf, ', name="');
    BufId(dbgBuf, nameIdx);
    BufStr(dbgBuf, '", type=');
    BufStr(dbgBuf, dt);
    BufStr(dbgBuf, ", file=0, line=");
    BufInt(dbgBuf, curProcLine);
    BufStr(dbgBuf, ", scope=!sp_");
    BufInt(dbgBuf, curDbgProc);
    IF argNo > 0 THEN
      BufStr(dbgBuf, ", arg=");
      BufInt(dbgBuf, argNo);
    END;
    BufCh(dbgBuf, 12C);

    EStr("    .dbg_declare !v_");
    EInt(vid);
    EStr(", ");
    EReg(slotReg);
    ELn;
  END EmitDbgVar;

  PROCEDURE EmitLoc(line, col: INTEGER);
  BEGIN
    IF (NOT dbgEnabled) OR (NOT inFunc) OR blockTerm THEN RETURN END;
    IF line < 1 THEN line := 1 END;
    IF col < 1 THEN col := 1 END;
    IF (line = lastLocLine) & (col = lastLocCol) THEN RETURN END;
    lastLocLine := line;
    lastLocCol := col;
    EStr("    .loc 0, ");
    EInt(line);
    EStr(", ");
    EInt(col);
    EStr(", scope !sp_");
    EInt(curDbgProc);
    ELn;
  END EmitLoc;

  (* ---- Function lifecycle ---- *)

  PROCEDURE BeginFunc(modObj: ObjPtr; procObj: ObjPtr;
                      isExport, isNested: BOOLEAN);
    VAR rty, rext: ARRAY [0..15] OF CHAR;
  BEGIN
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    nextReg := 0;
    nextLbl := 1;
    curFrameSz := LONG(PtrSize); (* offset 0 reserved for static link *)
    blockTerm := FALSE;
    inFunc := TRUE;
    inEntry := FALSE;
    curIsNested := isNested;
    lastLocLine := 0;
    lastLocCol := 0;

    IF dbgEnabled THEN
      EmitDbgProcDecl(modObj, procObj);
    END;

    BufStr(hdrBuf, ".proc ");
    IF isExport & NOT isNested & ((procObj^.pd = NIL) OR NOT procObj^.pd^.inLocalMod) THEN
      BufStr(hdrBuf, "export ");
    END;
    BufProcSym(hdrBuf, modObj, procObj);
    BufStr(hdrBuf, " (");
    BufParamList(hdrBuf, procObj^.firstParam, TRUE, isNested);
    BufStr(hdrBuf, ") : ");
    PirTypeName(procObj^.typ, rty);
    BufStr(hdrBuf, rty);
    IF isNested THEN
      BufStr(hdrBuf, ', cc "internal", nounwind');
    ELSE
      BufStr(hdrBuf, ', cc "c", nounwind');
      PirExtAttr(procObj^.typ, rext);
      IF rext[0] # 0C THEN
        BufStr(hdrBuf, ", "); BufStr(hdrBuf, rext);
      END;
    END;
    IF dbgEnabled THEN
      BufStr(hdrBuf, ", !dbg !sp_");
      BufInt(hdrBuf, curDbgProc);
    END;
    BufCh(hdrBuf, 12C);
  END BeginFunc;

  PROCEDURE BeginInitFunc(modObj: ObjPtr; localIdx: INTEGER);
  BEGIN
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    nextReg := 0;
    nextLbl := 1;
    curFrameSz := LONG(PtrSize);
    blockTerm := FALSE;
    inFunc := TRUE;
    inEntry := FALSE;
    curIsNested := FALSE;
    lastLocLine := 0;
    lastLocCol := 0;

    IF dbgEnabled THEN
      EmitDbgInitDecl(modObj, localIdx);
    END;

    IF localIdx < 0 THEN
      BufStr(hdrBuf, ".proc export ");
      BufModInitSym(hdrBuf, modObj);
      BufStr(hdrBuf, ' () : void, cc "c", nounwind');
    ELSE
      BufStr(hdrBuf, ".proc @M2__");
      BufId(hdrBuf, modObj^.name);
      BufStr(hdrBuf, "__0locinit_");
      BufInt(hdrBuf, localIdx);
      BufStr(hdrBuf, ' () : void, cc "internal", nounwind');
    END;
    IF dbgEnabled THEN
      BufStr(hdrBuf, ", !dbg !sp_");
      BufInt(hdrBuf, curDbgProc);
    END;
    BufCh(hdrBuf, 12C);
  END BeginInitFunc;

  PROCEDURE SetEntryMode(on: BOOLEAN);
  BEGIN
    inEntry := on;
  END SetEntryMode;

  PROCEDURE EnsureOpenBlock;
    VAR dl: INTEGER;
  BEGIN
    IF blockTerm THEN
      dl := NewLabel();
      BufStr(funcBuf, "L");
      BufInt(funcBuf, dl);
      BufCh(funcBuf, ":");
      BufCh(funcBuf, 12C);
      blockTerm := FALSE;
      lastLocLine := 0;
      lastLocCol := 0;
    END;
  END EnsureOpenBlock;

  PROCEDURE EmitLabelDef(lbl: INTEGER);
  BEGIN
    IF NOT blockTerm THEN
      BufStr(funcBuf, "    jmp L");
      BufInt(funcBuf, lbl);
      BufCh(funcBuf, 12C);
    END;
    BufStr(funcBuf, "L");
    BufInt(funcBuf, lbl);
    BufCh(funcBuf, ":");
    BufCh(funcBuf, 12C);
    blockTerm := FALSE;
    lastLocLine := 0;
    lastLocCol := 0;
  END EmitLabelDef;

  PROCEDURE EndFunc(hasRet: BOOLEAN; retTyp: StrPtr);
    VAR rty: ARRAY [0..15] OF CHAR;
        falign, palign: INTEGER;
        fa, fsz: LONGINT;
  BEGIN
    IF NOT inFunc THEN RETURN END;
    IF NOT blockTerm THEN
      IF hasRet & (retTyp # NIL) & (retTyp # notyp) THEN
        PirTypeName(retTyp, rty);
        IF StrEq(rty, "ptr") THEN
          BufStr(funcBuf, "    ret null");
        ELSIF StrEq(rty, "f32") OR StrEq(rty, "f64") THEN
          BufStr(funcBuf, "    ret 0.0");
        ELSE
          BufStr(funcBuf, "    ret 0");
        END;
      ELSE
        BufStr(funcBuf, "    ret");
      END;
      BufCh(funcBuf, 12C);
    END;
    falign := TargetAlign;
    IF falign < 1 THEN falign := 1 END;
    fa := LONG(falign);
    fsz := ((curFrameSz + fa - 1D) DIV fa) * fa;
    IF fsz < fa THEN fsz := fa END;

    BufAppendBuf(codeBuf, hdrBuf);
    BufStr(codeBuf, "entry:"); BufCh(codeBuf, 12C);
    BufStr(codeBuf, "    %fp = alloca.ptr ");
    BufLong(codeBuf, fsz);
    BufStr(codeBuf, ", align ");
    BufInt(codeBuf, falign);
    BufCh(codeBuf, 12C);
    IF curIsNested THEN
      palign := PtrSize;
      IF palign > falign THEN palign := falign END;
      BufStr(codeBuf, "    store.ptr %sl, %fp, align ");
      BufInt(codeBuf, palign);
      BufCh(codeBuf, 12C);
    END;
    IF dbgEnabled THEN
      BufStr(codeBuf, "    .loc 0, ");
      BufInt(codeBuf, curProcLine);
      BufStr(codeBuf, ", 1, scope !sp_");
      BufInt(codeBuf, curDbgProc);
      BufCh(codeBuf, 12C);
    END;
    BufAppendBuf(codeBuf, entryBuf);
    BufAppendBuf(codeBuf, funcBuf);
    BufStr(codeBuf, ".endproc"); BufCh(codeBuf, 12C); BufCh(codeBuf, 12C);
    inFunc := FALSE;
    inEntry := FALSE;
  END EndFunc;

  PROCEDURE RecordLocalInit(idx: INTEGER);
  BEGIN
    IF nLocalInits < MaxLocIni THEN
      localInits[nLocalInits] := idx;
      INC(nLocalInits);
    ELSE
      Mark(226);
    END;
  END RecordLocalInit;

  PROCEDURE GetLocalInitCount(): INTEGER;
  BEGIN RETURN nLocalInits
  END GetLocalInitCount;

  PROCEDURE GetLocalInit(i: INTEGER): INTEGER;
  BEGIN RETURN localInits[i]
  END GetLocalInit;

  (* ---- Low-level emitters ---- *)

  PROCEDURE ECh(ch: CHAR);
  BEGIN
    IF inEntry THEN BufCh(entryBuf, ch) ELSE BufCh(funcBuf, ch) END;
  END ECh;

  PROCEDURE EStr(s: ARRAY OF CHAR);
  BEGIN
    IF inEntry THEN BufStr(entryBuf, s) ELSE BufStr(funcBuf, s) END;
  END EStr;

  PROCEDURE EId(idIdx: INTEGER);
  BEGIN
    IF inEntry THEN BufId(entryBuf, idIdx) ELSE BufId(funcBuf, idIdx) END;
  END EId;

  PROCEDURE EInt(n: INTEGER);
  BEGIN
    IF inEntry THEN BufInt(entryBuf, n) ELSE BufInt(funcBuf, n) END;
  END EInt;

  PROCEDURE ELong(n: LONGINT);
  BEGIN
    IF inEntry THEN BufLong(entryBuf, n) ELSE BufLong(funcBuf, n) END;
  END ELong;

  PROCEDURE EHex32(v: LONGINT);
  BEGIN
    IF inEntry THEN BufHex32(entryBuf, v) ELSE BufHex32(funcBuf, v) END;
  END EHex32;

  PROCEDURE EReg(r: LONGINT);
  BEGIN
    ECh("%");
    ELong(r);
  END EReg;

  PROCEDURE ELbl(l: INTEGER);
  BEGIN
    ECh("L");
    EInt(l);
  END ELbl;

  PROCEDURE EReal(r: REAL);
    VAR bits: LONGINT;
  BEGIN
    bits := M2RT.RealToBits(r);
    EStr("f32:0x");
    EHex32(bits);
  END EReal;

  PROCEDURE ELongReal(x: LONGREAL);
    VAR hi, lo: LONGINT;
  BEGIN
    hi := M2RT.LongRealHi(x);
    lo := M2RT.LongRealLo(x);
    EStr("f64:0x");
    EHex32(hi);
    EHex32(lo);
  END ELongReal;

  PROCEDURE ELn;
  BEGIN
    ECh(12C);
  END ELn;

  PROCEDURE EProcSym(modObj: ObjPtr; procObj: ObjPtr);
  BEGIN
    IF inEntry THEN BufProcSym(entryBuf, modObj, procObj)
    ELSE BufProcSym(funcBuf, modObj, procObj)
    END;
  END EProcSym;

  PROCEDURE EModGlobalSym(modObj: ObjPtr);
  BEGIN
    IF inEntry THEN BufModGlobalSym(entryBuf, modObj)
    ELSE BufModGlobalSym(funcBuf, modObj)
    END;
  END EModGlobalSym;

  PROCEDURE EModPrivGlobalSym(modObj: ObjPtr; gid: INTEGER);
  BEGIN
    IF inEntry THEN BufModPrivGlobalSym(entryBuf, modObj, gid)
    ELSE BufModPrivGlobalSym(funcBuf, modObj, gid)
    END;
  END EModPrivGlobalSym;

  PROCEDURE EModInitSym(modObj: ObjPtr);
  BEGIN
    IF inEntry THEN BufModInitSym(entryBuf, modObj)
    ELSE BufModInitSym(funcBuf, modObj)
    END;
  END EModInitSym;

  (* ---- Module finalization ---- *)

  PROCEDURE InitM2LM;
  BEGIN
    BufReset(declBuf);
    BufReset(dataBuf);
    BufReset(codeBuf);
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    BufReset(dbgBuf);
    nextReg := 0;
    nextLbl := 1;
    nextStr := 0;
    nextSig := 0;
    nExts := 0;
    nSigs := 0;
    nLocalInits := 0;
    nPrivGlbs := 0;
    nextDbgProc := 0;
    nextDbgVar := 0;
    curDbgProc := 0;
    curProcLine := 1;
    lastLocLine := 0;
    lastLocCol := 0;
    blockTerm := FALSE;
    inFunc := FALSE;
    inEntry := FALSE;
    curFrameSz := LONG(PtrSize);
  END InitM2LM;

  PROCEDURE OutPirFile(VAR outPath: ARRAY OF CHAR;
                       datasize: INTEGER;
                       isImp: BOOLEAN;
                       ModList: ObjPtr);
    VAR out: File;
        ok: BOOLEAN;
        mainM: ObjPtr;
        galign, pi, psz, pal: INTEGER;
        ga, gsz: LONGINT;
  BEGIN
    ExtLookup(out, outPath, TRUE, ok);
    IF NOT ok THEN
      Mark(222);
      RETURN
    END;
    BufReset(topBuf);
    mainM := ModList^.next; (* mainmod *)

    (* 1. Target header & optional debug file/base descriptors *)
    IF targetTriple[0] # 0C THEN
      BufStr(topBuf, '.target "');
      BufStr(topBuf, targetTriple);
      BufStr(topBuf, '"');
      BufCh(topBuf, 12C);
    END;
    IF dbgEnabled THEN
      BufStr(topBuf, ".file 0, ");
      IF srcFile[0] # 0C THEN
        BufEscapedStr(topBuf, srcFile);
      ELSE
        BufStr(topBuf, '"<input>"');
      END;
      BufCh(topBuf, 12C);
      BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_cu !cu0, producer="m2-pir 1.0", lang="modula2", dir=".", opt=0');
      BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_bool, name="BOOLEAN", bits=8, enc=bool'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_char, name="CHAR", bits=8, enc=char'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_byte, name="BYTE", bits=8, enc=unsigned'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_int, name="INTEGER", bits=16, enc=signed'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_card, name="CARDINAL", bits=16, enc=unsigned'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_word, name="WORD", bits=16, enc=unsigned'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_set, name="BITSET", bits=16, enc=unsigned'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_lint, name="LONGINT", bits=32, enc=signed'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_lcard, name="LONGCARD", bits=32, enc=unsigned'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_real, name="REAL", bits=32, enc=float'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_lreal, name="LONGREAL", bits=64, enc=float'); BufCh(topBuf, 12C);
      BufStr(topBuf, '.dbg_base !t_ptr, name="ADDRESS", bits=');
      BufInt(topBuf, PtrSize * 8);
      BufStr(topBuf, ", enc=address"); BufCh(topBuf, 12C);
      IF NOT isImp THEN
        BufStr(dbgBuf, ".dbg_proc_type !pt_main, ret=!t_lint, params=(!t_lint, !t_ptr)");
        BufCh(dbgBuf, 12C);
        BufStr(dbgBuf, '.dbg_proc !sp_main, name="main", link="main", file=0, line=1, type=!pt_main, scope=!cu0');
        BufCh(dbgBuf, 12C);
      END;
    END;
    BufCh(topBuf, 12C);

    (* 2. If main program, ensure M2__M2RT__Init extern *)
    IF NOT isImp THEN
      EnsureRtFunc("M2__M2RT__Init", '(%argc: i32 signext, %argv: ptr) : void, cc "c", nounwind');
    END;

    (* 3. Write header, debug records, decls, data *)
    BufWriteFile(out, topBuf);
    IF dbgEnabled THEN
      BufWriteFile(out, dbgBuf);
      BufReset(topBuf);
      BufCh(topBuf, 12C);
      BufWriteFile(out, topBuf);
    END;
    BufWriteFile(out, declBuf);
    BufReset(topBuf);
    BufCh(topBuf, 12C);
    BufWriteFile(out, topBuf);
    BufWriteFile(out, dataBuf);

    (* 4. Module global data block & init guard *)
    BufReset(topBuf);
    BufCh(topBuf, 12C);
    galign := TargetAlign;
    IF galign < 1 THEN galign := 1 END;
    ga := LONG(galign);
    gsz := LONG(datasize);
    IF gsz < ga THEN gsz := ga END;
    gsz := ((gsz + ga - 1D) DIV ga) * ga;
    BufStr(topBuf, ".data export ");
    BufModGlobalSym(topBuf, mainM);
    BufStr(topBuf, ", array(");
    BufLong(topBuf, gsz);
    BufStr(topBuf, ", i8), align ");
    BufInt(topBuf, galign);
    BufCh(topBuf, 12C);
    BufStr(topBuf, "    .zero");
    BufCh(topBuf, 12C);
    BufStr(topBuf, ".enddata");
    BufCh(topBuf, 12C);
    BufStr(topBuf, ".data @M2__");
    BufId(topBuf, mainM^.name);
    BufStr(topBuf, "__0inited, i8, align 1");
    BufCh(topBuf, 12C);
    BufStr(topBuf, "    .i8 0");
    BufCh(topBuf, 12C);
    BufStr(topBuf, ".enddata");
    BufCh(topBuf, 12C);
    FOR pi := 1 TO nPrivGlbs DO
      psz := privGlbSz[pi];
      pal := privGlbAl[pi];
      BufStr(topBuf, ".data ");
      BufModPrivGlobalSym(topBuf, mainM, pi);
      BufStr(topBuf, ", array(");
      BufInt(topBuf, psz);
      BufStr(topBuf, ", i8), align ");
      BufInt(topBuf, pal);
      BufCh(topBuf, 12C);
      BufStr(topBuf, "    .zero");
      BufCh(topBuf, 12C);
      BufStr(topBuf, ".enddata");
      BufCh(topBuf, 12C);
    END;
    BufCh(topBuf, 12C);
    BufWriteFile(out, topBuf);

    (* 5. Emitted procedure & init functions *)
    BufWriteFile(out, codeBuf);

    (* 6. Entry point @main for program modules *)
    IF NOT isImp THEN
      BufReset(topBuf);
      BufStr(topBuf, '.proc export @main (%argc: i32 signext, %argv: ptr) : i32, cc "c", signext, nounwind');
      IF dbgEnabled THEN
        BufStr(topBuf, ", !dbg !sp_main");
      END;
      BufCh(topBuf, 12C);
      BufStr(topBuf, "entry:"); BufCh(topBuf, 12C);
      IF dbgEnabled THEN
        BufStr(topBuf, "    .loc 0, 1, 1, scope !sp_main"); BufCh(topBuf, 12C);
      END;
      BufStr(topBuf, "    call @M2__M2RT__Init(%argc, %argv)"); BufCh(topBuf, 12C);
      BufStr(topBuf, "    call "); BufModInitSym(topBuf, mainM); BufStr(topBuf, "()"); BufCh(topBuf, 12C);
      BufStr(topBuf, "    ret 0"); BufCh(topBuf, 12C);
      BufStr(topBuf, ".endproc"); BufCh(topBuf, 12C);
      BufWriteFile(out, topBuf);
    END;

    Close(out);
    IF out.res # done THEN Mark(223) END;
  END OutPirFile;

  PROCEDURE InitTables;
    VAR i: INTEGER;
  BEGIN
    FOR i := 0 TO MaxExts - 1 DO extSyms[i] := NIL END;
    FOR i := 0 TO MaxSigs - 1 DO
      sigDecls[i] := NIL;
      sigIds[i] := 0;
    END;
  END InitTables;

BEGIN
  BufInit(declBuf);
  BufInit(dataBuf);
  BufInit(codeBuf);
  BufInit(hdrBuf);
  BufInit(entryBuf);
  BufInit(funcBuf);
  BufInit(topBuf);
  BufInit(dbgBuf);
  InitTables;
  dbgEnabled := FALSE;
  ptrSizeExplicit := FALSE;
  ptrAlignExplicit := FALSE;
  srcFile[0] := 0C;
  targetTriple[0] := 0C;
  PtrSize := 8;
  TargetAlign := 8;
  InitM2LM;
END M2LA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
