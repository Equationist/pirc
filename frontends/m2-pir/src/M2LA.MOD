IMPLEMENTATION MODULE M2LA; (* HS 20.5.85 / 29.2.92 *)
                            (* PIR v1.0.0 HIR Module Emitter, 2026 *)

  FROM SYSTEM IMPORT ADDRESS, ADR, VAL;
  FROM FileSystem IMPORT File, Response, Close, WriteBytes;
  FROM FileUtil IMPORT ExtLookup;
  FROM M2DA IMPORT ObjPtr, StrPtr, ParPtr, StrForm, ObjClass,
                   PtrSize, notyp, TypeAlign;
  FROM M2SA IMPORT Mark, IdBuf;
  IMPORT M2RT;

  CONST ChunkSize = 16384;
        MaxChunks = 128;
        MaxExts   = 128;
        MaxSigs   = 64;
        MaxLocIni = 64;

  TYPE Chunk = ARRAY [0..ChunkSize-1] OF CHAR;
       ChunkPtr = POINTER TO Chunk;

       TextBuf = RECORD
                   chunks: ARRAY [0..MaxChunks-1] OF ChunkPtr;
                   nChunks: INTEGER;
                   curLen: INTEGER;
                 END;

       NameStr = ARRAY [0..63] OF CHAR;

  VAR targetTriple: ARRAY [0..63] OF CHAR;
      declBuf, dataBuf, codeBuf, hdrBuf, entryBuf, funcBuf, topBuf: TextBuf;
      inEntry: BOOLEAN;
      nextStr: INTEGER;
      nextSig: INTEGER;
      extSyms: ARRAY [0..MaxExts-1] OF NameStr;
      nExts: INTEGER;
      sigDecls: ARRAY [0..MaxSigs-1] OF NameStr;
      nSigs: INTEGER;
      localInits: ARRAY [0..MaxLocIni-1] OF INTEGER;
      nLocalInits: INTEGER;
      curIsNested: BOOLEAN;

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

  PROCEDURE SetTarget(triple: ARRAY OF CHAR);
  BEGIN
    CopyName(triple, targetTriple);
    IF StartsWith(triple, "avr") OR StartsWith(triple, "msp430") OR
       StartsWith(triple, "pic1") OR StartsWith(triple, "i8051") THEN
      PtrSize := 2;
    ELSIF StartsWith(triple, "i386") OR StartsWith(triple, "armv7") OR
          StartsWith(triple, "thumb") OR StartsWith(triple, "riscv32") OR
          StartsWith(triple, "powerpc-") OR StartsWith(triple, "mips-") OR
          StartsWith(triple, "mipsel-") OR StartsWith(triple, "sparc-") OR
          StartsWith(triple, "m68k") OR StartsWith(triple, "xtensa") OR
          StartsWith(triple, "wasm32") THEN
      PtrSize := 4;
    ELSE
      PtrSize := 8;
    END;
  END SetTarget;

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

  PROCEDURE AppendStr(VAR dst: NameStr; VAR pos: INTEGER; s: ARRAY OF CHAR);
    VAR i, hi: INTEGER;
  BEGIN
    hi := HIGH(s); i := 0;
    WHILE (i <= hi) & (s[i] # 0C) & (pos < 62) DO
      dst[pos] := s[i]; INC(pos); INC(i);
    END;
    dst[pos] := 0C;
  END AppendStr;

  PROCEDURE AppendId(VAR dst: NameStr; VAR pos: INTEGER; idIdx: INTEGER);
    VAR l, i: INTEGER;
  BEGIN
    IF idIdx <= 0 THEN RETURN END;
    l := ORD(IdBuf[idIdx]) - 1;
    i := idIdx + 1;
    WHILE (l > 0) & (pos < 62) DO
      dst[pos] := IdBuf[i]; INC(pos); INC(i); DEC(l);
    END;
    dst[pos] := 0C;
  END AppendId;

  PROCEDURE HasExt(name: NameStr): BOOLEAN;
    VAR i: INTEGER;
  BEGIN
    FOR i := 0 TO nExts - 1 DO
      IF StrEq(extSyms[i], name) THEN RETURN TRUE END;
    END;
    IF nExts < MaxExts THEN
      CopyName(name, extSyms[nExts]);
      INC(nExts);
    END;
    RETURN FALSE;
  END HasExt;

  PROCEDURE BufProcSym(VAR b: TextBuf; modObj, procObj: ObjPtr);
  BEGIN
    BufStr(b, "@M2__");
    BufId(b, modObj^.name);
    BufStr(b, "__");
    IF (procObj^.pd # NIL) & (procObj^.pd^.lev > 0) THEN
      BufCh(b, "p");
      BufInt(b, procObj^.pd^.num);
      BufCh(b, "_");
    END;
    BufId(b, procObj^.name);
  END BufProcSym;

  PROCEDURE BufModGlobalSym(VAR b: TextBuf; modObj: ObjPtr);
  BEGIN
    BufStr(b, "@M2__");
    BufId(b, modObj^.name);
    BufStr(b, "__G");
  END BufModGlobalSym;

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
      BufStr(declBuf, "extern ");
      BufModGlobalSym(declBuf, modObj);
      BufStr(declBuf, " = global [1 x i8]");
      BufCh(declBuf, 12C);
    END;
  END EnsureExtGlobal;

  PROCEDURE BufParamList(VAR b: TextBuf; firstPar: ParPtr;
                         withNames, isNested: BOOLEAN);
    VAR p: ParPtr;
        first: BOOLEAN;
        idx: INTEGER;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    first := TRUE;
    idx := 0;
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
          BufInt(b, idx); BufStr(b, "_hi: i32");
        ELSE
          BufStr(b, "ptr, i32");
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
      END;
      INC(idx);
      p := p^.next;
    END;
  END BufParamList;

  PROCEDURE EnsureExtFunc(modObj: ObjPtr; procObj: ObjPtr);
    VAR key: NameStr; pos: INTEGER;
        rty: ARRAY [0..15] OF CHAR;
  BEGIN
    pos := 0;
    AppendStr(key, pos, "M2__");
    AppendId(key, pos, modObj^.name);
    AppendStr(key, pos, "__");
    AppendId(key, pos, procObj^.name);
    IF NOT HasExt(key) THEN
      BufStr(declBuf, "extern func ");
      BufProcSym(declBuf, modObj, procObj);
      BufCh(declBuf, "(");
      BufParamList(declBuf, procObj^.firstParam, TRUE, FALSE);
      BufStr(declBuf, ") -> ");
      PirTypeName(procObj^.typ, rty);
      BufStr(declBuf, rty);
      BufStr(declBuf, ' cc "c"');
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
      BufStr(declBuf, "extern func ");
      BufModInitSym(declBuf, modObj);
      BufStr(declBuf, '() -> void cc "c"');
      BufCh(declBuf, 12C);
    END;
  END EnsureExtInit;

  PROCEDURE EnsureRtFunc(name, sig: ARRAY OF CHAR);
    VAR key: NameStr; pos: INTEGER;
  BEGIN
    pos := 0;
    AppendStr(key, pos, name);
    IF NOT HasExt(key) THEN
      BufStr(declBuf, "extern func @");
      BufStr(declBuf, name);
      BufStr(declBuf, sig);
      BufCh(declBuf, 12C);
    END;
  END EnsureRtFunc;

  PROCEDURE InternSig(firstPar: ParPtr; resTyp: StrPtr): INTEGER;
    VAR s: NameStr; pos, i: INTEGER;
        p: ParPtr;
        first: BOOLEAN;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    pos := 0;
    AppendStr(s, pos, "(");
    first := TRUE;
    p := firstPar;
    WHILE p # NIL DO
      IF NOT first THEN AppendStr(s, pos, ", ") END;
      first := FALSE;
      IF (p^.typ^.form = Array) & p^.typ^.dyn THEN
        AppendStr(s, pos, "ptr, i32");
      ELSIF p^.varpar OR (p^.typ^.form = Array) OR (p^.typ^.form = Record) THEN
        AppendStr(s, pos, "ptr");
      ELSE
        PirTypeName(p^.typ, ty);
        AppendStr(s, pos, ty);
      END;
      p := p^.next;
    END;
    AppendStr(s, pos, ") -> ");
    PirTypeName(resTyp, ty);
    AppendStr(s, pos, ty);
    AppendStr(s, pos, ' cc "c"');

    FOR i := 0 TO nSigs - 1 DO
      IF StrEq(sigDecls[i], s) THEN RETURN i END;
    END;
    i := nSigs;
    IF nSigs < MaxSigs THEN
      CopyName(s, sigDecls[nSigs]);
      INC(nSigs);
    END;
    BufStr(declBuf, "sig @__sig_");
    BufInt(declBuf, i);
    BufStr(declBuf, " = ");
    BufStr(declBuf, s);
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
    l := nextLbl;
    INC(nextLbl);
    RETURN l;
  END NewLabel;

  PROCEDURE AllocFrame(sz, align: INTEGER): INTEGER;
    VAR off: INTEGER;
  BEGIN
    IF align < 1 THEN align := 1 END;
    IF sz < 1 THEN sz := 1 END;
    off := ((curFrameSz + align - 1) DIV align) * align;
    curFrameSz := off + sz;
    RETURN off;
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
    BufStr(dataBuf, "@__str_");
    BufInt(dataBuf, strId);
    BufStr(dataBuf, ' = data align 1 { "');
    i := s + 1;
    WHILE l > 0 DO
      EmitEscapedByte(dataBuf, IdBuf[i]);
      INC(i); DEC(l);
    END;
    BufStr(dataBuf, '", 0 }');
    BufCh(dataBuf, 12C);
  END AllocString;

  PROCEDURE AllocChar(ch: CHAR; VAR strId: INTEGER);
  BEGIN
    strId := nextStr;
    INC(nextStr);
    BufStr(dataBuf, "@__str_");
    BufInt(dataBuf, strId);
    BufStr(dataBuf, ' = data align 1 { "');
    EmitEscapedByte(dataBuf, ch);
    BufStr(dataBuf, '", 0 }');
    BufCh(dataBuf, 12C);
  END AllocChar;

  (* ---- Function lifecycle ---- *)

  PROCEDURE BeginFunc(modObj: ObjPtr; procObj: ObjPtr;
                      isExport, isNested: BOOLEAN);
    VAR rty: ARRAY [0..15] OF CHAR;
  BEGIN
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    nextReg := 0;
    nextLbl := 1;
    curFrameSz := PtrSize; (* offset 0 reserved for static link *)
    blockTerm := FALSE;
    inFunc := TRUE;
    inEntry := FALSE;
    curIsNested := isNested;

    IF isExport & NOT isNested THEN
      BufStr(hdrBuf, "export ");
    END;
    BufStr(hdrBuf, "func ");
    BufProcSym(hdrBuf, modObj, procObj);
    BufCh(hdrBuf, "(");
    BufParamList(hdrBuf, procObj^.firstParam, TRUE, isNested);
    BufStr(hdrBuf, ") -> ");
    PirTypeName(procObj^.typ, rty);
    BufStr(hdrBuf, rty);
    IF isNested THEN
      BufStr(hdrBuf, ' cc "internal" {');
    ELSE
      BufStr(hdrBuf, ' cc "c" {');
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
    curFrameSz := PtrSize;
    blockTerm := FALSE;
    inFunc := TRUE;
    inEntry := FALSE;
    curIsNested := FALSE;

    IF localIdx < 0 THEN
      BufStr(hdrBuf, "export func ");
      BufModInitSym(hdrBuf, modObj);
      BufStr(hdrBuf, '() -> void cc "c" {');
    ELSE
      BufStr(hdrBuf, "func @M2__");
      BufId(hdrBuf, modObj^.name);
      BufStr(hdrBuf, "__locinit_");
      BufInt(hdrBuf, localIdx);
      BufStr(hdrBuf, '() -> void cc "internal" {');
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
      BufStr(funcBuf, ".L");
      BufInt(funcBuf, dl);
      BufCh(funcBuf, ":");
      BufCh(funcBuf, 12C);
      blockTerm := FALSE;
    END;
  END EnsureOpenBlock;

  PROCEDURE EmitLabelDef(lbl: INTEGER);
  BEGIN
    IF NOT blockTerm THEN
      BufStr(funcBuf, "    jmp .L");
      BufInt(funcBuf, lbl);
      BufCh(funcBuf, 12C);
    END;
    BufStr(funcBuf, ".L");
    BufInt(funcBuf, lbl);
    BufCh(funcBuf, ":");
    BufCh(funcBuf, 12C);
    blockTerm := FALSE;
  END EmitLabelDef;

  PROCEDURE EndFunc(hasRet: BOOLEAN; retTyp: StrPtr);
    VAR rty: ARRAY [0..15] OF CHAR;
        falign, fsz: INTEGER;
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
    falign := PtrSize;
    IF falign < 8 THEN falign := 8 END;
    fsz := ((curFrameSz + falign - 1) DIV falign) * falign;
    IF fsz < falign THEN fsz := falign END;

    BufAppendBuf(codeBuf, hdrBuf);
    BufStr(codeBuf, ".entry:"); BufCh(codeBuf, 12C);
    BufStr(codeBuf, "    %fp = alloca.ptr ");
    BufInt(codeBuf, fsz);
    BufStr(codeBuf, ", align ");
    BufInt(codeBuf, falign);
    BufCh(codeBuf, 12C);
    IF curIsNested THEN
      BufStr(codeBuf, "    store.ptr %sl, %fp, align ");
      BufInt(codeBuf, PtrSize);
      BufCh(codeBuf, 12C);
    END;
    BufAppendBuf(codeBuf, entryBuf);
    BufAppendBuf(codeBuf, funcBuf);
    BufCh(codeBuf, "}"); BufCh(codeBuf, 12C); BufCh(codeBuf, 12C);
    inFunc := FALSE;
    inEntry := FALSE;
  END EndFunc;

  PROCEDURE RecordLocalInit(idx: INTEGER);
  BEGIN
    IF nLocalInits < MaxLocIni THEN
      localInits[nLocalInits] := idx;
      INC(nLocalInits);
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
    EStr(".L");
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
    nextReg := 0;
    nextLbl := 1;
    nextStr := 0;
    nextSig := 0;
    nExts := 0;
    nSigs := 0;
    nLocalInits := 0;
    blockTerm := FALSE;
    inFunc := FALSE;
    inEntry := FALSE;
    curFrameSz := PtrSize;
  END InitM2LM;

  PROCEDURE OutPirFile(VAR outPath: ARRAY OF CHAR;
                       datasize: INTEGER;
                       isImp: BOOLEAN;
                       ModList: ObjPtr);
    VAR out: File;
        ok: BOOLEAN;
        mainM: ObjPtr;
        gsz: INTEGER;
  BEGIN
    ExtLookup(out, outPath, TRUE, ok);
    IF NOT ok THEN
      Mark(222);
      RETURN
    END;
    BufReset(topBuf);
    mainM := ModList^.next; (* mainmod *)

    (* 1. Target header *)
    BufStr(topBuf, 'target "');
    BufStr(topBuf, targetTriple);
    BufStr(topBuf, '"');
    BufCh(topBuf, 12C); BufCh(topBuf, 12C);

    (* 2. If main program, ensure M2__M2RT__Init extern *)
    IF NOT isImp THEN
      EnsureRtFunc("M2__M2RT__Init", '(%argc: i32, %argv: ptr) -> void cc "c"');
    END;

    (* 3. Write header, decls, data *)
    BufWriteFile(out, topBuf);
    BufWriteFile(out, declBuf);
    BufReset(topBuf);
    BufCh(topBuf, 12C);
    BufWriteFile(out, topBuf);
    BufWriteFile(out, dataBuf);

    (* 4. Module global data block & init guard *)
    BufReset(topBuf);
    BufCh(topBuf, 12C);
    gsz := datasize;
    IF gsz < 8 THEN gsz := 8 END;
    gsz := ((gsz + 7) DIV 8) * 8;
    BufStr(topBuf, "export ");
    BufModGlobalSym(topBuf, mainM);
    BufStr(topBuf, " = global [");
    BufInt(topBuf, gsz);
    BufStr(topBuf, " x i8] = zeroinit, align 8");
    BufCh(topBuf, 12C);
    BufStr(topBuf, "@M2__");
    BufId(topBuf, mainM^.name);
    BufStr(topBuf, "__inited = global i8 = 0, align 1");
    BufCh(topBuf, 12C); BufCh(topBuf, 12C);
    BufWriteFile(out, topBuf);

    (* 5. Emitted procedure & init functions *)
    BufWriteFile(out, codeBuf);

    (* 6. Entry point @main for program modules *)
    IF NOT isImp THEN
      BufReset(topBuf);
      BufStr(topBuf, 'export func @main(%argc: i32, %argv: ptr) -> i32 cc "c" {');
      BufCh(topBuf, 12C);
      BufStr(topBuf, ".entry:"); BufCh(topBuf, 12C);
      BufStr(topBuf, "    call @M2__M2RT__Init(%argc, %argv)"); BufCh(topBuf, 12C);
      BufStr(topBuf, "    call "); BufModInitSym(topBuf, mainM); BufStr(topBuf, "()"); BufCh(topBuf, 12C);
      BufStr(topBuf, "    ret 0"); BufCh(topBuf, 12C);
      BufStr(topBuf, "}"); BufCh(topBuf, 12C);
      BufWriteFile(out, topBuf);
    END;

    Close(out);
    IF out.res # done THEN Mark(223) END;
  END OutPirFile;

BEGIN
  BufInit(declBuf);
  BufInit(dataBuf);
  BufInit(codeBuf);
  BufInit(hdrBuf);
  BufInit(entryBuf);
  BufInit(funcBuf);
  BufInit(topBuf);
  SetTarget("aarch64-apple-darwin");
  InitM2LM;
END M2LA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
