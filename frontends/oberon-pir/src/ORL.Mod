MODULE ORL; (* PIR v1.0.0 HIR Module & Text Emitter for oberon-pir, 2026 *)
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
  IMPORT SYSTEM, Files, ORRT, ORS, ORB;

  CONST
    ChunkSize = 16384;
    MaxChunks = 128;
    MaxExts   = 256;
    MaxSigs   = 128;
    MaxExtTD  = 8;

  TYPE
    Chunk = RECORD
      data: ARRAY ChunkSize OF CHAR
    END ;
    ChunkPtr = POINTER TO Chunk;

    TextBuf = RECORD
      chunks: ARRAY MaxChunks OF ChunkPtr;
      nChunks: INTEGER;
      curLen: INTEGER
    END ;

    NameStr* = ARRAY 96 OF CHAR;
    SigStr   = ARRAY 256 OF CHAR;

  VAR
    targetTriple*: ARRAY 64 OF CHAR;
    curModName*: ORS.Ident;
    blockTerm*: BOOLEAN;
    nextReg*: LONGINT;
    nextLbl*: INTEGER;
    curFrameSz*: LONGINT;

    declBuf, dataBuf, codeBuf, hdrBuf, entryBuf, funcBuf, topBuf: TextBuf;
    inEntry: BOOLEAN;
    nextStr: INTEGER;
    nextSig: INTEGER;
    extSyms: ARRAY MaxExts OF NameStr;
    nExts: INTEGER;
    sigDecls: ARRAY MaxSigs OF SigStr;
    nSigs: INTEGER;

  (* ---- Chunked TextBuf helpers ---- *)

  PROCEDURE BufInit(VAR b: TextBuf);
    VAR i: INTEGER;
  BEGIN
    FOR i := 0 TO MaxChunks - 1 DO b.chunks[i] := NIL END ;
    b.nChunks := 0;
    b.curLen := 0
  END BufInit;

  PROCEDURE BufReset(VAR b: TextBuf);
  BEGIN
    IF b.nChunks > 0 THEN b.nChunks := 1 ELSE b.nChunks := 0 END ;
    b.curLen := 0
  END BufReset;

  PROCEDURE BufCh(VAR b: TextBuf; ch: CHAR);
    VAR p: SYSTEM.ADDRESS;
      ci: INTEGER;
  BEGIN
    IF (b.nChunks = 0) OR (b.curLen >= ChunkSize) THEN
      IF b.nChunks >= MaxChunks THEN
        ORS.Mark("PIR buffer overflow")
      ELSE
        ci := b.nChunks;
        IF b.chunks[ci] = NIL THEN
          p := ORRT.Alloc(ChunkSize);
          b.chunks[ci] := SYSTEM.VAL(ChunkPtr, p)
        END ;
        INC(b.nChunks);
        b.curLen := 0
      END
    END ;
    IF (b.nChunks > 0) & (b.curLen < ChunkSize) THEN
      b.chunks[b.nChunks - 1].data[b.curLen] := ch;
      INC(b.curLen)
    END
  END BufCh;

  PROCEDURE BufStr(VAR b: TextBuf; s: ARRAY OF CHAR);
    VAR i, lim: INTEGER;
  BEGIN lim := LEN(s); i := 0;
    WHILE (i < lim) & (s[i] # 0X) DO
      BufCh(b, s[i]); INC(i)
    END
  END BufStr;

  PROCEDURE BufLong(VAR b: TextBuf; v: LONGINT);
    VAR tmp: ARRAY 16 OF CHAR;
      i, d: INTEGER;
  BEGIN
    IF v = 0 THEN
      BufCh(b, "0")
    ELSIF v = -2147483647 - 1 THEN
      BufStr(b, "-2147483648")
    ELSE
      IF v < 0 THEN BufCh(b, "-"); v := -v END ;
      i := 0;
      WHILE v > 0 DO
        d := v MOD 10;
        tmp[i] := CHR(ORD("0") + d);
        v := v DIV 10;
        INC(i)
      END ;
      WHILE i > 0 DO
        DEC(i); BufCh(b, tmp[i])
      END
    END
  END BufLong;

  PROCEDURE HexDigit(n: INTEGER): CHAR;
    VAR res: CHAR;
  BEGIN
    IF n < 10 THEN res := CHR(ORD("0") + n)
    ELSE res := CHR(ORD("A") + (n - 10))
    END ;
    RETURN res
  END HexDigit;

  PROCEDURE BufAppendBuf(VAR dst, src: TextBuf);
    VAR ci, i, lim: INTEGER;
  BEGIN
    FOR ci := 0 TO src.nChunks - 1 DO
      IF ci = src.nChunks - 1 THEN lim := src.curLen ELSE lim := ChunkSize END ;
      FOR i := 0 TO lim - 1 DO
        BufCh(dst, src.chunks[ci].data[i])
      END
    END
  END BufAppendBuf;

  PROCEDURE BufWriteFile(f: Files.File; VAR b: TextBuf);
    VAR ci, lim: INTEGER;
  BEGIN
    FOR ci := 0 TO b.nChunks - 1 DO
      IF ci = b.nChunks - 1 THEN lim := b.curLen ELSE lim := ChunkSize END ;
      IF lim > 0 THEN
        Files.WriteBuf(f, SYSTEM.ADR(b.chunks[ci].data[0]), lim)
      END
    END
  END BufWriteFile;

  (* ---- String helpers ---- *)

  PROCEDURE CopyStr(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i, lim: INTEGER;
  BEGIN i := 0; lim := LEN(dst) - 1;
    WHILE (i < LEN(src)) & (i < lim) & (src[i] # 0X) DO
      dst[i] := src[i]; INC(i)
    END ;
    IF lim >= 0 THEN dst[i] := 0X END
  END CopyStr;

  PROCEDURE StrEq(a, b: ARRAY OF CHAR): BOOLEAN;
    VAR i: INTEGER; eq: BOOLEAN;
  BEGIN i := 0; eq := TRUE;
    WHILE eq & (i < LEN(a)) & (i < LEN(b)) & (a[i] # 0X) & (b[i] # 0X) DO
      IF a[i] # b[i] THEN eq := FALSE END ;
      INC(i)
    END ;
    IF eq THEN
      IF (i < LEN(a)) & (a[i] # 0X) THEN eq := FALSE END ;
      IF (i < LEN(b)) & (b[i] # 0X) THEN eq := FALSE END
    END ;
    RETURN eq
  END StrEq;

  PROCEDURE StartsWith(s, pfx: ARRAY OF CHAR): BOOLEAN;
    VAR i: INTEGER; ok: BOOLEAN;
  BEGIN i := 0; ok := TRUE;
    WHILE ok & (i < LEN(pfx)) & (pfx[i] # 0X) DO
      IF (i >= LEN(s)) OR (s[i] # pfx[i]) THEN ok := FALSE END ;
      INC(i)
    END ;
    RETURN ok
  END StartsWith;

  PROCEDURE AppendStr(VAR dst: ARRAY OF CHAR; VAR pos: INTEGER; s: ARRAY OF CHAR);
    VAR i, lim: INTEGER;
  BEGIN lim := LEN(dst) - 1; i := 0;
    WHILE (i < LEN(s)) & (s[i] # 0X) & (pos < lim) DO
      dst[pos] := s[i]; INC(pos); INC(i)
    END ;
    IF pos <= lim THEN dst[pos] := 0X END
  END AppendStr;

  PROCEDURE AppendInt(VAR dst: ARRAY OF CHAR; VAR pos: INTEGER; v: LONGINT);
    VAR tmp: ARRAY 16 OF CHAR; i, d, lim: INTEGER;
  BEGIN lim := LEN(dst) - 1;
    IF v = 0 THEN
      IF pos < lim THEN dst[pos] := "0"; INC(pos) END
    ELSIF v = -2147483647 - 1 THEN
      AppendStr(dst, pos, "-2147483648")
    ELSE
      IF v < 0 THEN
        IF pos < lim THEN dst[pos] := "-"; INC(pos) END ;
        v := -v
      END ;
      i := 0;
      WHILE v > 0 DO
        d := v MOD 10; tmp[i] := CHR(ORD("0") + d); v := v DIV 10; INC(i)
      END ;
      WHILE (i > 0) & (pos < lim) DO
        DEC(i); dst[pos] := tmp[i]; INC(pos)
      END
    END ;
    IF pos <= lim THEN dst[pos] := 0X END
  END AppendInt;

  (* ---- Target configuration ---- *)

  PROCEDURE SetTarget*(triple: ARRAY OF CHAR);
  BEGIN CopyStr(triple, targetTriple);
    IF StartsWith(triple, "x86_64") OR StartsWith(triple, "amd64") OR
       StartsWith(triple, "aarch64") OR StartsWith(triple, "arm64") OR
       StartsWith(triple, "riscv64") OR StartsWith(triple, "powerpc64") OR
       StartsWith(triple, "ppc64") OR StartsWith(triple, "s390x") OR
       StartsWith(triple, "loongarch64") OR StartsWith(triple, "sparc64") OR
       StartsWith(triple, "sparcv9") OR StartsWith(triple, "mips64") THEN
      ORB.SetPtrSize(8)
    ELSIF StartsWith(triple, "avr") OR StartsWith(triple, "msp430") OR
          StartsWith(triple, "pic") OR StartsWith(triple, "i8051") OR
          StartsWith(triple, "mcs51") OR StartsWith(triple, "8051") THEN
      ORB.SetPtrSize(2)
    ELSE
      ORB.SetPtrSize(4)
    END
  END SetTarget;

  (* ---- Type & symbol formatting ---- *)

  PROCEDURE PirTypeName*(t: ORB.Type; VAR buf: ARRAY OF CHAR);
  BEGIN
    IF (t = NIL) OR (t.form = ORB.NoTyp) THEN CopyStr("void", buf)
    ELSIF t.form IN {ORB.Byte, ORB.Bool, ORB.Char} THEN CopyStr("i8", buf)
    ELSIF t.form = ORB.Int THEN
      IF t.size = 1 THEN CopyStr("i8", buf) ELSE CopyStr("i32", buf) END
    ELSIF t.form = ORB.Real THEN CopyStr("f32", buf)
    ELSIF t.form = ORB.Set THEN CopyStr("i32", buf)
    ELSIF t.form = ORB.Addr THEN CopyStr("iptr", buf)
    ELSIF t.form IN {ORB.Pointer, ORB.NilTyp, ORB.Proc, ORB.String} THEN CopyStr("ptr", buf)
    ELSE CopyStr("ptr", buf)
    END
  END PirTypeName;

  PROCEDURE PirExtAttr*(t: ORB.Type; VAR buf: ARRAY OF CHAR);
  BEGIN buf[0] := 0X;
    IF (t # NIL) & (t.form # ORB.NoTyp) THEN
      IF t.form IN {ORB.Byte, ORB.Bool, ORB.Char, ORB.Set} THEN
        CopyStr("zeroext", buf)
      ELSIF t.form = ORB.Int THEN
        IF t.size = 1 THEN CopyStr("zeroext", buf) ELSE CopyStr("signext", buf) END
      END
    END
  END PirExtAttr;

  PROCEDURE HasExt(name: NameStr): BOOLEAN;
    VAR i: INTEGER; found: BOOLEAN;
  BEGIN found := FALSE; i := 0;
    WHILE (~found) & (i < nExts) DO
      IF StrEq(extSyms[i], name) THEN found := TRUE END ;
      INC(i)
    END ;
    IF ~found THEN
      IF nExts < MaxExts THEN
        CopyStr(name, extSyms[nExts]); INC(nExts)
      ELSE
        ORS.Mark("too many external symbols");
        found := TRUE
      END
    END ;
    RETURN found
  END HasExt;

  PROCEDURE BufModName(VAR b: TextBuf; mno: INTEGER);
    VAR m: ORB.Module;
  BEGIN
    IF mno <= 0 THEN BufStr(b, curModName)
    ELSE m := ORB.FindModByNo(mno);
      IF m # NIL THEN BufStr(b, m.orgname) ELSE BufStr(b, "UNKNOWN") END
    END
  END BufModName;

  PROCEDURE BufProcSym*(VAR b: TextBuf; mno: INTEGER; name: ARRAY OF CHAR; nestedId: INTEGER);
  BEGIN
    BufStr(b, "@OR__");
    BufModName(b, mno);
    BufStr(b, "__");
    IF nestedId > 0 THEN
      BufCh(b, "p"); BufLong(b, nestedId); BufCh(b, "_")
    END ;
    BufStr(b, name)
  END BufProcSym;

  PROCEDURE BufModGlobalSym*(VAR b: TextBuf; mno: INTEGER);
  BEGIN
    BufStr(b, "@OR__");
    BufModName(b, mno);
    BufStr(b, "__G")
  END BufModGlobalSym;

  PROCEDURE BufModInitSym*(VAR b: TextBuf; mno: INTEGER);
  BEGIN
    BufStr(b, "@OR__");
    BufModName(b, mno);
    BufStr(b, "__init")
  END BufModInitSym;

  PROCEDURE BufTDSym*(VAR b: TextBuf; mno: INTEGER; tdId: LONGINT);
  BEGIN
    BufStr(b, "@OR__");
    BufModName(b, mno);
    BufStr(b, "__TD_");
    BufLong(b, tdId)
  END BufTDSym;

  PROCEDURE EnsureExtGlobal*(mno: INTEGER);
    VAR key: NameStr; pos: INTEGER; m: ORB.Module;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; AppendStr(key, pos, "G:"); AppendStr(key, pos, m.orgname);
        IF ~HasExt(key) THEN
          BufStr(declBuf, ".data extern ");
          BufModGlobalSym(declBuf, mno);
          BufStr(declBuf, ", array(1, i8)");
          BufCh(declBuf, 0AX)
        END
      END
    END
  END EnsureExtGlobal;

  PROCEDURE EnsureExtTD*(mno: INTEGER; tdId: LONGINT);
    VAR key: NameStr; pos: INTEGER; m: ORB.Module;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; AppendStr(key, pos, "TD:"); AppendStr(key, pos, m.orgname);
        AppendStr(key, pos, "_"); AppendInt(key, pos, tdId);
        IF ~HasExt(key) THEN
          BufStr(declBuf, ".rodata extern ");
          BufTDSym(declBuf, mno, tdId);
          BufCh(declBuf, 0AX)
        END
      END
    END
  END EnsureExtTD;

  PROCEDURE BufParamList(VAR b: TextBuf; firstPar: ORB.Object; npar: INTEGER; withNames: BOOLEAN);
    VAR p: ORB.Object; first: BOOLEAN; idx: INTEGER;
      ty, ext: ARRAY 16 OF CHAR;
  BEGIN first := TRUE; idx := 0; p := firstPar;
    WHILE (p # NIL) & (idx < npar) DO
      IF ~first THEN BufStr(b, ", ") END ;
      first := FALSE;
      IF (p.type.form = ORB.Array) & (p.type.len < 0) THEN
        IF withNames THEN
          BufStr(b, "%p"); BufLong(b, idx); BufStr(b, ": ptr, %p");
          BufLong(b, idx); BufStr(b, "_len: i32 signext")
        ELSE
          BufStr(b, "ptr, i32 signext")
        END
      ELSIF p.type.form = ORB.Record THEN
        IF withNames THEN
          BufStr(b, "%p"); BufLong(b, idx); BufStr(b, ": ptr, %p");
          BufLong(b, idx); BufStr(b, "_tag: ptr")
        ELSE
          BufStr(b, "ptr, ptr")
        END
      ELSIF (p.class = ORB.Par) OR (p.type.form = ORB.Array) THEN
        IF withNames THEN BufStr(b, "%p"); BufLong(b, idx); BufStr(b, ": ptr")
        ELSE BufStr(b, "ptr")
        END
      ELSE
        PirTypeName(p.type, ty);
        IF withNames THEN
          BufStr(b, "%p"); BufLong(b, idx); BufStr(b, ": "); BufStr(b, ty)
        ELSE
          BufStr(b, ty)
        END ;
        PirExtAttr(p.type, ext);
        IF ext[0] # 0X THEN BufCh(b, " "); BufStr(b, ext) END
      END ;
      INC(idx); p := p.next
    END
  END BufParamList;

  PROCEDURE BufCcC(VAR b: TextBuf);
  BEGIN
    BufStr(b, ", cc "); BufCh(b, 22X); BufCh(b, "c"); BufCh(b, 22X)
  END BufCcC;

  PROCEDURE EnsureExtFunc*(mno: INTEGER; obj: ORB.Object);
    VAR key: NameStr; pos: INTEGER; m: ORB.Module;
      rty, rext: ARRAY 16 OF CHAR;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; AppendStr(key, pos, "F:"); AppendStr(key, pos, m.orgname);
        AppendStr(key, pos, "__"); AppendStr(key, pos, obj.name);
        IF ~HasExt(key) THEN
          BufStr(declBuf, ".proc extern ");
          BufProcSym(declBuf, mno, obj.name, 0);
          BufStr(declBuf, " (");
          BufParamList(declBuf, obj.type.dsc, obj.type.nofpar, TRUE);
          BufStr(declBuf, ") : ");
          PirTypeName(obj.type.base, rty);
          BufStr(declBuf, rty);
          BufCcC(declBuf);
          PirExtAttr(obj.type.base, rext);
          IF rext[0] # 0X THEN BufStr(declBuf, ", "); BufStr(declBuf, rext) END ;
          BufCh(declBuf, 0AX)
        END
      END
    END
  END EnsureExtFunc;

  PROCEDURE EnsureExtInit*(mno: INTEGER);
    VAR key: NameStr; pos: INTEGER; m: ORB.Module;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; AppendStr(key, pos, "I:"); AppendStr(key, pos, m.orgname);
        IF ~HasExt(key) THEN
          BufStr(declBuf, ".proc extern ");
          BufModInitSym(declBuf, mno);
          BufStr(declBuf, " () : void");
          BufCcC(declBuf);
          BufCh(declBuf, 0AX)
        END
      END
    END
  END EnsureExtInit;

  PROCEDURE EnsureRtFunc*(name, sig: ARRAY OF CHAR);
    VAR key: NameStr; pos: INTEGER;
  BEGIN
    pos := 0; AppendStr(key, pos, "R:"); AppendStr(key, pos, name);
    IF ~HasExt(key) THEN
      BufStr(declBuf, ".proc extern @");
      BufStr(declBuf, name);
      BufCh(declBuf, " ");
      BufStr(declBuf, sig);
      BufCcC(declBuf);
      BufCh(declBuf, 0AX)
    END
  END EnsureRtFunc;

  PROCEDURE InternSig*(firstPar: ORB.Object; npar: INTEGER; resTyp: ORB.Type): INTEGER;
    VAR s: SigStr; pos, i, idx: INTEGER;
      p: ORB.Object; first, found: BOOLEAN;
      ty, ext: ARRAY 16 OF CHAR;
  BEGIN
    pos := 0; AppendStr(s, pos, "("); first := TRUE; p := firstPar; idx := 0;
    WHILE (p # NIL) & (idx < npar) DO
      IF ~first THEN AppendStr(s, pos, ", ") END ;
      first := FALSE;
      IF (p.type.form = ORB.Array) & (p.type.len < 0) THEN
        AppendStr(s, pos, "ptr, i32 signext")
      ELSIF p.type.form = ORB.Record THEN
        AppendStr(s, pos, "ptr, ptr")
      ELSIF (p.class = ORB.Par) OR (p.type.form = ORB.Array) THEN
        AppendStr(s, pos, "ptr")
      ELSE
        PirTypeName(p.type, ty);
        AppendStr(s, pos, ty);
        PirExtAttr(p.type, ext);
        IF ext[0] # 0X THEN AppendStr(s, pos, " "); AppendStr(s, pos, ext) END
      END ;
      INC(idx); p := p.next
    END ;
    AppendStr(s, pos, ") : ");
    PirTypeName(resTyp, ty);
    AppendStr(s, pos, ty);
    AppendStr(s, pos, ", cc ");
    IF pos < LEN(s) - 1 THEN s[pos] := 22X; INC(pos) END ;
    AppendStr(s, pos, "c");
    IF pos < LEN(s) - 1 THEN s[pos] := 22X; INC(pos); s[pos] := 0X END ;
    PirExtAttr(resTyp, ext);
    IF ext[0] # 0X THEN AppendStr(s, pos, ", "); AppendStr(s, pos, ext) END ;

    found := FALSE; i := 0;
    WHILE (~found) & (i < nSigs) DO
      IF StrEq(sigDecls[i], s) THEN found := TRUE ELSE INC(i) END
    END ;
    IF ~found THEN
      IF nSigs < MaxSigs THEN
        i := nSigs;
        CopyStr(s, sigDecls[nSigs]); INC(nSigs);
        BufStr(declBuf, ".sig @__sig_");
        BufLong(declBuf, i);
        BufCh(declBuf, " ");
        BufStr(declBuf, s);
        BufCh(declBuf, 0AX)
      ELSE
        ORS.Mark("too many procedure signatures");
        i := 0
      END
    END ;
    RETURN i
  END InternSig;

  (* ---- Registers, labels, frame slots, string literals, TDs ---- *)

  PROCEDURE NewReg*(): LONGINT;
    VAR r: LONGINT;
  BEGIN r := nextReg; INC(nextReg); RETURN r
  END NewReg;

  PROCEDURE NewLabel*(): INTEGER;
    VAR l: INTEGER;
  BEGIN l := nextLbl; INC(nextLbl); RETURN l
  END NewLabel;

  PROCEDURE AllocFrame*(sz, align: LONGINT): LONGINT;
    VAR off: LONGINT;
  BEGIN
    IF align < 1 THEN align := 1 END ;
    IF sz < 1 THEN sz := 1 END ;
    off := ORB.AlignUp(curFrameSz, align);
    curFrameSz := off + sz;
    RETURN off
  END AllocFrame;

  PROCEDURE EmitEscapedByte(VAR b: TextBuf; ch: CHAR);
    VAR c: INTEGER;
  BEGIN c := ORD(ch);
    IF ch = 22X THEN BufCh(b, "\"); BufCh(b, 22X)
    ELSIF ch = "\" THEN BufStr(b, "\\")
    ELSIF (c >= 32) & (c < 127) THEN BufCh(b, ch)
    ELSE
      BufStr(b, "\x");
      BufCh(b, HexDigit(c DIV 16));
      BufCh(b, HexDigit(c MOD 16))
    END
  END EmitEscapedByte;

  PROCEDURE AllocString*(s: ARRAY OF CHAR; slen: LONGINT): INTEGER;
    VAR id, i: INTEGER;
  BEGIN id := nextStr; INC(nextStr);
    BufStr(dataBuf, ".rodata @__str_");
    BufLong(dataBuf, id);
    BufStr(dataBuf, ", align 1");
    BufCh(dataBuf, 0AX);
    BufStr(dataBuf, "    .bytes ");
    BufCh(dataBuf, 22X);
    i := 0;
    WHILE i < slen DO
      EmitEscapedByte(dataBuf, s[i]);
      INC(i)
    END ;
    BufCh(dataBuf, 22X);
    BufCh(dataBuf, 0AX);
    BufStr(dataBuf, ".enddata");
    BufCh(dataBuf, 0AX);
    RETURN id
  END AllocString;

  PROCEDURE EmitTD*(T: ORB.Type);
    VAR chain: ARRAY MaxExtTD OF ORB.Type;
      cur: ORB.Type;
      k, i: INTEGER;
  BEGIN
    (* Build ancestor chain: chain[0] = root, ..., chain[T.nofpar] = T *)
    k := T.nofpar;
    IF k >= MaxExtTD THEN k := MaxExtTD - 1 END ;
    cur := T;
    i := k;
    WHILE (i >= 0) & (cur # NIL) DO
      chain[i] := cur;
      cur := cur.base;
      DEC(i)
    END ;
    FOR i := 0 TO k DO
      IF (chain[i] # NIL) & (chain[i].mno > 0) THEN
        EnsureExtTD(chain[i].mno, chain[i].len)
      END
    END ;
    BufStr(dataBuf, ".rodata export ");
    BufTDSym(dataBuf, 0, T.len);
    BufStr(dataBuf, ", align ");
    BufLong(dataBuf, ORB.PtrSize);
    BufCh(dataBuf, 0AX);
    FOR i := 0 TO MaxExtTD - 1 DO
      IF (i <= k) & (chain[i] # NIL) THEN
        BufStr(dataBuf, "    .ptr ");
        BufTDSym(dataBuf, chain[i].mno, chain[i].len);
        BufCh(dataBuf, 0AX)
      ELSE
        BufStr(dataBuf, "    .ptr null");
        BufCh(dataBuf, 0AX)
      END
    END ;
    BufStr(dataBuf, ".enddata");
    BufCh(dataBuf, 0AX)
  END EmitTD;

  (* ---- Current-function emission primitives ---- *)

  PROCEDURE SetEntryMode*(on: BOOLEAN);
  BEGIN inEntry := on
  END SetEntryMode;

  PROCEDURE SetBlockTerm*(on: BOOLEAN);
  BEGIN blockTerm := on
  END SetBlockTerm;

  PROCEDURE SetFrameSz*(sz: LONGINT);
  BEGIN curFrameSz := sz
  END SetFrameSz;

  PROCEDURE ECh*(ch: CHAR);
  BEGIN
    IF inEntry THEN BufCh(entryBuf, ch) ELSE BufCh(funcBuf, ch) END
  END ECh;

  PROCEDURE EStr*(s: ARRAY OF CHAR);
  BEGIN
    IF inEntry THEN BufStr(entryBuf, s) ELSE BufStr(funcBuf, s) END
  END EStr;

  PROCEDURE ELong*(v: LONGINT);
  BEGIN
    IF inEntry THEN BufLong(entryBuf, v) ELSE BufLong(funcBuf, v) END
  END ELong;

  PROCEDURE EReg*(r: LONGINT);
  BEGIN EStr("%t"); ELong(r)
  END EReg;

  PROCEDURE ELbl*(l: INTEGER);
  BEGIN EStr("L"); ELong(l)
  END ELbl;

  PROCEDURE ELn*;
  BEGIN ECh(0AX)
  END ELn;

  PROCEDURE EProcSym*(mno: INTEGER; name: ARRAY OF CHAR; nestedId: INTEGER);
  BEGIN
    IF inEntry THEN BufProcSym(entryBuf, mno, name, nestedId)
    ELSE BufProcSym(funcBuf, mno, name, nestedId)
    END
  END EProcSym;

  PROCEDURE EModGlobalSym*(mno: INTEGER);
  BEGIN
    IF inEntry THEN BufModGlobalSym(entryBuf, mno)
    ELSE BufModGlobalSym(funcBuf, mno)
    END
  END EModGlobalSym;

  PROCEDURE ETDSym*(mno: INTEGER; tdId: LONGINT);
  BEGIN
    IF inEntry THEN BufTDSym(entryBuf, mno, tdId)
    ELSE BufTDSym(funcBuf, mno, tdId)
    END
  END ETDSym;

  PROCEDURE EnsureOpenBlock*;
    VAR l: INTEGER;
  BEGIN
    IF blockTerm THEN
      l := NewLabel();
      EStr("L"); ELong(l); EStr(":"); ELn;
      blockTerm := FALSE
    END
  END EnsureOpenBlock;

  PROCEDURE EmitLabelDef*(l: INTEGER);
  BEGIN
    IF ~blockTerm THEN
      EStr("    jmp "); ELbl(l); ELn
    END ;
    ELbl(l); EStr(":"); ELn;
    blockTerm := FALSE
  END EmitLabelDef;

  (* ---- Procedure & Module Lifecycle ---- *)

  PROCEDURE BeginFunc*(proc: ORB.Object; nestedId: INTEGER);
    VAR rty, rext: ARRAY 16 OF CHAR;
  BEGIN
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    nextReg := 0;
    nextLbl := 0;
    curFrameSz := 0;
    blockTerm := FALSE;
    inEntry := FALSE;

    BufStr(hdrBuf, ".proc ");
    IF (nestedId = 0) & proc.expo THEN BufStr(hdrBuf, "export ") END ;
    BufProcSym(hdrBuf, 0, proc.name, nestedId);
    BufStr(hdrBuf, " (");
    BufParamList(hdrBuf, proc.type.dsc, proc.type.nofpar, TRUE);
    BufStr(hdrBuf, ") : ");
    PirTypeName(proc.type.base, rty);
    BufStr(hdrBuf, rty);
    BufCcC(hdrBuf);
    PirExtAttr(proc.type.base, rext);
    IF rext[0] # 0X THEN BufStr(hdrBuf, ", "); BufStr(hdrBuf, rext) END ;
    BufCh(hdrBuf, 0AX)
  END BeginFunc;

  PROCEDURE BeginInitFunc*;
    VAR i, n: INTEGER;
  BEGIN
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    nextReg := 0;
    nextLbl := 0;
    curFrameSz := 0;
    blockTerm := FALSE;
    inEntry := FALSE;

    BufStr(hdrBuf, ".proc export ");
    BufModInitSym(hdrBuf, 0);
    BufStr(hdrBuf, " () : void");
    BufCcC(hdrBuf);
    BufCh(hdrBuf, 0AX);

    (* Guard against duplicate initialization in diamond imports *)
    EStr("    %ig_p = addr @OR__"); EStr(curModName); EStr("__inited"); ELn;
    EStr("    %ig_v = load.i8 %ig_p, align 1"); ELn;
    EStr("    br %ig_v, L_init_done, L_init_run"); ELn;
    EStr("L_init_done:"); ELn;
    EStr("    ret"); ELn;
    EStr("L_init_run:"); ELn;
    EStr("    store.i8 1, %ig_p, align 1"); ELn;

    (* Initialize imported modules in import order *)
    n := ORB.NofMods();
    FOR i := 1 TO n DO
      EnsureExtInit(i);
      EStr("    call ");
      IF inEntry THEN BufModInitSym(entryBuf, i) ELSE BufModInitSym(funcBuf, i) END ;
      EStr("()"); ELn
    END
  END BeginInitFunc;

  PROCEDURE EndFunc*(hasRet: BOOLEAN);
    VAR sz: LONGINT;
  BEGIN
    IF ~blockTerm THEN
      IF hasRet THEN
        EStr("    trap"); ELn
      ELSE
        EStr("    ret"); ELn
      END ;
      blockTerm := TRUE
    END ;
    BufAppendBuf(codeBuf, hdrBuf);
    BufStr(codeBuf, "entry:"); BufCh(codeBuf, 0AX);
    IF curFrameSz > 0 THEN
      sz := ORB.AlignUp(curFrameSz, 8);
      BufStr(codeBuf, "    %fp = alloca.ptr ");
      BufLong(codeBuf, sz);
      BufStr(codeBuf, ", align 8");
      BufCh(codeBuf, 0AX)
    END ;
    BufAppendBuf(codeBuf, entryBuf);
    BufAppendBuf(codeBuf, funcBuf);
    BufStr(codeBuf, ".endproc"); BufCh(codeBuf, 0AX);
    BufCh(codeBuf, 0AX)
  END EndFunc;

  PROCEDURE EmitMainWrapper*;
  BEGIN
    EnsureRtFunc("OR__ORRT__Init", "(%argc: i32 signext, %argv: ptr) : void");
    BufStr(codeBuf, ".proc export @main (%argc: i32 signext, %argv: ptr) : i32");
    BufCcC(codeBuf);
    BufStr(codeBuf, ", signext");
    BufCh(codeBuf, 0AX);
    BufStr(codeBuf, "entry:"); BufCh(codeBuf, 0AX);
    BufStr(codeBuf, "    call @OR__ORRT__Init(%argc, %argv)"); BufCh(codeBuf, 0AX);
    BufStr(codeBuf, "    call "); BufModInitSym(codeBuf, 0); BufStr(codeBuf, "()"); BufCh(codeBuf, 0AX);
    BufStr(codeBuf, "    ret 0"); BufCh(codeBuf, 0AX);
    BufStr(codeBuf, ".endproc"); BufCh(codeBuf, 0AX);
    BufCh(codeBuf, 0AX)
  END EmitMainWrapper;

  PROCEDURE Init*(modName: ARRAY OF CHAR);
  BEGIN
    CopyStr(modName, curModName);
    BufReset(declBuf);
    BufReset(dataBuf);
    BufReset(codeBuf);
    BufReset(hdrBuf);
    BufReset(entryBuf);
    BufReset(funcBuf);
    BufReset(topBuf);
    nextStr := 0;
    nextSig := 0;
    nExts := 0;
    nSigs := 0;
    nextReg := 0;
    nextLbl := 0;
    curFrameSz := 0;
    blockTerm := FALSE;
    inEntry := FALSE
  END Init;

  PROCEDURE OutPirFile*(outPath: ARRAY OF CHAR; glbSize: LONGINT; emitMain: BOOLEAN);
    VAR f: Files.File; sz: LONGINT;
  BEGIN
    BufReset(topBuf);
    BufStr(topBuf, "; Generated by oberon-pir (Project Oberon-07 -> PIR v1.0.0)");
    BufCh(topBuf, 0AX);
    IF targetTriple[0] # 0X THEN
      BufStr(topBuf, ".target ");
      BufCh(topBuf, 22X);
      BufStr(topBuf, targetTriple);
      BufCh(topBuf, 22X);
      BufCh(topBuf, 0AX)
    END ;
    BufCh(topBuf, 0AX);

    (* Module global storage block *)
    sz := glbSize;
    IF sz <= 0 THEN sz := 1 END ;
    BufStr(topBuf, ".data export ");
    BufModGlobalSym(topBuf, 0);
    BufStr(topBuf, ", array(");
    BufLong(topBuf, sz);
    BufStr(topBuf, ", i8), align 8");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, "    .zero");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, ".enddata");
    BufCh(topBuf, 0AX);

    (* Module init guard *)
    BufStr(topBuf, ".data @OR__");
    BufStr(topBuf, curModName);
    BufStr(topBuf, "__inited, i8, align 1");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, "    .i8 0");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, ".enddata");
    BufCh(topBuf, 0AX);
    BufCh(topBuf, 0AX);

    IF emitMain THEN EmitMainWrapper END ;

    f := Files.NewDirect(outPath);
    IF f = NIL THEN ORS.Mark("cannot create output PIR file")
    ELSE
      BufWriteFile(f, topBuf);
      BufWriteFile(f, declBuf);
      BufWriteFile(f, dataBuf);
      BufWriteFile(f, codeBuf);
      Files.Register(f)
    END
  END OutPirFile;

BEGIN
  targetTriple[0] := 0X;
  curModName[0] := 0X;
  BufInit(declBuf);
  BufInit(dataBuf);
  BufInit(codeBuf);
  BufInit(hdrBuf);
  BufInit(entryBuf);
  BufInit(funcBuf);
  BufInit(topBuf);
  nextStr := 0;
  nextSig := 0;
  nExts := 0;
  nSigs := 0
END ORL.
