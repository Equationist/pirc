MODULE ORL; (* PIR v1.0.0 HIR Module & Text Emitter for o7-pir, 2026 *)
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
  IMPORT SYSTEM, Files, ORRT, ORS, ORB;

  CONST
    ChunkSize = 16384;
    MaxChunks = 128;
    MaxExts   = 512;
    MaxSigs   = 256;
    MaxExtTD  = 8;

  TYPE
    Chunk = RECORD
      data: ARRAY ChunkSize OF CHAR
    END ;
    ChunkPtr = POINTER TO Chunk;

    TextBuf = RECORD
      chunks: ARRAY MaxChunks OF ChunkPtr;
      nChunks: INTEGER;
      curLen: INTEGER;
      overflow: BOOLEAN
    END ;

    NameStr* = ARRAY 128 OF CHAR;
    SigStr   = ARRAY 2048 OF CHAR;

  VAR
    targetTriple*: ARRAY 128 OF CHAR;
    curModName*: ORS.Ident;
    blockTerm*: BOOLEAN;
    nextReg*: LONGINT;
    nextLbl*: INTEGER;
    curFrameSz*: LONGINT;

    declBuf, dataBuf, codeBuf, hdrBuf, entryBuf, funcBuf, topBuf: TextBuf;
    inEntry: BOOLEAN;
    nextStr: INTEGER;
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
    b.curLen := 0;
    b.overflow := FALSE
  END BufInit;

  PROCEDURE BufReset(VAR b: TextBuf);
  BEGIN
    IF b.nChunks > 0 THEN b.nChunks := 1 ELSE b.nChunks := 0 END ;
    b.curLen := 0;
    b.overflow := FALSE
  END BufReset;

  PROCEDURE BufCh(VAR b: TextBuf; ch: CHAR);
    VAR p: SYSTEM.ADDRESS;
      ci: INTEGER;
  BEGIN
    IF ~b.overflow THEN
      IF (b.nChunks = 0) OR (b.curLen >= ChunkSize) THEN
        IF b.nChunks >= MaxChunks THEN
          b.overflow := TRUE;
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
      IF (~b.overflow) & (b.nChunks > 0) & (b.curLen < ChunkSize) THEN
        b.chunks[b.nChunks - 1].data[b.curLen] := ch;
        INC(b.curLen)
      END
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

  PROCEDURE BufWriteFile(f: Files.File; VAR b: TextBuf; VAR ok: BOOLEAN);
    VAR ci, lim: INTEGER;
  BEGIN
    ci := 0;
    WHILE ok & (ci < b.nChunks) DO
      IF ci = b.nChunks - 1 THEN lim := b.curLen ELSE lim := ChunkSize END ;
      IF lim > 0 THEN
        IF ~Files.WriteBuf(f, SYSTEM.ADR(b.chunks[ci].data[0]), lim) THEN
          ORS.Mark("cannot write output PIR file");
          ok := FALSE
        END
      END ;
      INC(ci)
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

  PROCEDURE AppendCh(VAR dst: ARRAY OF CHAR; VAR pos: INTEGER; ch: CHAR; VAR overflow: BOOLEAN);
    VAR lim: INTEGER;
  BEGIN lim := LEN(dst) - 1;
    IF pos < lim THEN
      dst[pos] := ch; INC(pos); dst[pos] := 0X
    ELSE
      overflow := TRUE
    END
  END AppendCh;

  PROCEDURE AppendStr(VAR dst: ARRAY OF CHAR; VAR pos: INTEGER; s: ARRAY OF CHAR; VAR overflow: BOOLEAN);
    VAR i, lim: INTEGER;
  BEGIN lim := LEN(dst) - 1; i := 0;
    WHILE (i < LEN(s)) & (s[i] # 0X) DO
      IF pos < lim THEN
        dst[pos] := s[i]; INC(pos)
      ELSE
        overflow := TRUE
      END ;
      INC(i)
    END ;
    IF pos <= lim THEN dst[pos] := 0X END
  END AppendStr;

  PROCEDURE AppendInt(VAR dst: ARRAY OF CHAR; VAR pos: INTEGER; v: LONGINT; VAR overflow: BOOLEAN);
    VAR tmp: ARRAY 16 OF CHAR; i, d: INTEGER;
  BEGIN
    IF v = 0 THEN
      AppendCh(dst, pos, "0", overflow)
    ELSIF v = -2147483647 - 1 THEN
      AppendStr(dst, pos, "-2147483648", overflow)
    ELSE
      IF v < 0 THEN
        AppendCh(dst, pos, "-", overflow);
        v := -v
      END ;
      i := 0;
      WHILE v > 0 DO
        d := v MOD 10; tmp[i] := CHR(ORD("0") + d); v := v DIV 10; INC(i)
      END ;
      WHILE i > 0 DO
        DEC(i); AppendCh(dst, pos, tmp[i], overflow)
      END
    END
  END AppendInt;

  (* ---- Target configuration ---- *)

  PROCEDURE IsTargetChar(ch: CHAR): BOOLEAN;
  BEGIN
    RETURN ((ch >= "A") & (ch <= "Z")) OR
           ((ch >= "a") & (ch <= "z")) OR
           ((ch >= "0") & (ch <= "9")) OR
           (ch = "_") OR (ch = ".") OR (ch = "-")
  END IsTargetChar;

  PROCEDURE LookupArchPtrSize(arch: ARRAY OF CHAR): INTEGER;
    VAR sz: INTEGER;
  BEGIN sz := 0;
    (* 8-byte pointer architectures *)
    IF StrEq(arch, "x86_64") OR StrEq(arch, "amd64") OR
       StrEq(arch, "aarch64") OR StrEq(arch, "arm64") OR
       StrEq(arch, "riscv64") OR StrEq(arch, "wasm64") THEN
      sz := 8
    ELSIF StrEq(arch, "ppc64") OR StrEq(arch, "ppc64le") OR
          StrEq(arch, "powerpc64") OR StrEq(arch, "powerpc64le") OR
          StrEq(arch, "s390x") OR StrEq(arch, "loongarch64") THEN
      sz := 8
    ELSIF StrEq(arch, "sparc64") OR StrEq(arch, "sparcv9") OR
          StrEq(arch, "mips64") OR StrEq(arch, "mips64el") THEN
      sz := 8
    (* 2-byte pointer architectures *)
    ELSIF StrEq(arch, "avr") OR StrEq(arch, "msp430") OR
          StrEq(arch, "pic16") OR StrEq(arch, "pic16f") OR
          StrEq(arch, "pic18") OR StrEq(arch, "pic18f") THEN
      sz := 2
    ELSIF StrEq(arch, "i8051") OR StrEq(arch, "8051") OR StrEq(arch, "mcs51") OR
          StrEq(arch, "z80") OR StrEq(arch, "zilog80") OR StrEq(arch, "z80a") THEN
      sz := 2
    ELSIF StrEq(arch, "stm8") OR StrEq(arch, "stm8s") OR StrEq(arch, "stm8l") OR
          StrEq(arch, "mos6502") OR StrEq(arch, "6502") OR StrEq(arch, "mos") THEN
      sz := 2
    ELSIF StrEq(arch, "mos65c02") OR StrEq(arch, "65c02") OR
          StrEq(arch, "w65c02") OR StrEq(arch, "65c02s") THEN
      sz := 2
    ELSIF StrEq(arch, "mos65816") OR StrEq(arch, "65816") OR
          StrEq(arch, "w65816") OR StrEq(arch, "65c816") THEN
      sz := 2
    ELSIF StrEq(arch, "i8086") OR StrEq(arch, "8086") OR StrEq(arch, "ia16") OR
          StrEq(arch, "i8088") OR StrEq(arch, "8088") THEN
      sz := 2
    ELSIF StrEq(arch, "pic24") OR StrEq(arch, "pic24f") OR StrEq(arch, "pic24h") OR
          StrEq(arch, "pic24e") OR StrEq(arch, "pic24ep") OR
          StrEq(arch, "dspic") OR StrEq(arch, "dspic30") OR StrEq(arch, "dspic30f") OR
          StrEq(arch, "dspic33") OR StrEq(arch, "dspic33f") OR StrEq(arch, "dspic33e") OR
          StrEq(arch, "pic30") THEN
      sz := 2
    (* 4-byte pointer architectures *)
    ELSIF StrEq(arch, "i386") OR StrEq(arch, "i486") OR StrEq(arch, "i586") OR
          StrEq(arch, "i686") OR StrEq(arch, "x86") THEN
      sz := 4
    ELSIF StrEq(arch, "arm") OR StrEq(arch, "armv4t") OR
          StrEq(arch, "armv5t") OR StrEq(arch, "armv5te") OR
          StrEq(arch, "armv6") OR StrEq(arch, "armv6j") OR
          StrEq(arch, "armv6k") OR StrEq(arch, "armv6kz") THEN
      sz := 4
    ELSIF StrEq(arch, "armv7") OR StrEq(arch, "armv7a") OR
          StrEq(arch, "armv7m") OR StrEq(arch, "armv7em") OR
          StrEq(arch, "armv6m") OR StrEq(arch, "armv8m.base") OR
          StrEq(arch, "armv8m.main") THEN
      sz := 4
    ELSIF StrEq(arch, "thumb") OR StrEq(arch, "thumbv6m") OR
          StrEq(arch, "thumbv7") OR StrEq(arch, "thumbv7m") OR
          StrEq(arch, "thumbv7em") OR StrEq(arch, "thumbv8m.base") OR
          StrEq(arch, "thumbv8m.main") THEN
      sz := 4
    ELSIF StrEq(arch, "riscv32") OR StrEq(arch, "riscv32e") OR
          StrEq(arch, "riscv32ec") OR StrEq(arch, "riscv32imac") OR
          StrEq(arch, "riscv32imafc") OR StrEq(arch, "rv32") OR
          StrEq(arch, "rv32i") OR StrEq(arch, "rv32im") OR
          StrEq(arch, "rv32imc") OR StrEq(arch, "rv32imac") OR
          StrEq(arch, "rv32imafc") OR StrEq(arch, "rv32e") OR
          StrEq(arch, "rv32ec") THEN
      sz := 4
    ELSIF StrEq(arch, "ppc") OR StrEq(arch, "ppc32") OR
          StrEq(arch, "powerpc") OR StrEq(arch, "m68k") OR
          StrEq(arch, "xtensa") OR StrEq(arch, "wasm32") THEN
      sz := 4
    ELSIF StrEq(arch, "sparc") OR StrEq(arch, "sparc32") OR
          StrEq(arch, "sparcv8") OR StrEq(arch, "mips") OR
          StrEq(arch, "mipsel") OR StrEq(arch, "mips32") OR
          StrEq(arch, "mips32el") THEN
      sz := 4
    END ;
    RETURN sz
  END LookupArchPtrSize;

  PROCEDURE SetPtrSize*(sz: INTEGER): BOOLEAN;
    VAR ok: BOOLEAN;
  BEGIN
    IF (sz = 2) OR (sz = 4) OR (sz = 8) THEN
      ORB.SetPtrSize(sz);
      ok := TRUE
    ELSE
      ok := FALSE
    END ;
    RETURN ok
  END SetPtrSize;

  PROCEDURE SetTargetWithPtrSize*(triple: ARRAY OF CHAR; ptrSzOverride: INTEGER): BOOLEAN;
    VAR arch: ARRAY 32 OF CHAR;
      i, len, ptrSz: INTEGER;
      ok: BOOLEAN;
  BEGIN
    ok := TRUE;
    len := 0;
    WHILE ok & (len < LEN(triple)) & (triple[len] # 0X) DO
      IF ~IsTargetChar(triple[len]) THEN ok := FALSE
      ELSIF len >= 127 THEN ok := FALSE
      ELSE INC(len)
      END
    END ;
    IF len = 0 THEN ok := FALSE END ;
    ptrSz := 0;
    IF ok THEN
      IF ptrSzOverride # 0 THEN
        IF (ptrSzOverride = 2) OR (ptrSzOverride = 4) OR (ptrSzOverride = 8) THEN
          ptrSz := ptrSzOverride
        ELSE
          ptrSz := 0
        END
      ELSIF StrEq(triple, "cortex-m0") THEN
        ptrSz := 4
      ELSE
        i := 0;
        WHILE (i < len) & (triple[i] # "-") & (i < LEN(arch) - 1) DO
          arch[i] := triple[i]; INC(i)
        END ;
        arch[i] := 0X;
        IF (i < len) & (triple[i] # "-") THEN
          ptrSz := 0
        ELSE
          ptrSz := LookupArchPtrSize(arch)
        END
      END
    END ;
    IF ok & (ptrSz # 0) THEN
      CopyStr(triple, targetTriple);
      ORB.SetPtrSize(ptrSz)
    ELSE
      ok := FALSE
    END ;
    RETURN ok
  END SetTargetWithPtrSize;

  PROCEDURE SetTarget*(triple: ARRAY OF CHAR): BOOLEAN;
  BEGIN
    RETURN SetTargetWithPtrSize(triple, 0)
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

  PROCEDURE HasExt(name: ARRAY OF CHAR): BOOLEAN;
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
    BufStr(b, "___G")
  END BufModGlobalSym;

  PROCEDURE BufModInitSym*(VAR b: TextBuf; mno: INTEGER);
  BEGIN
    BufStr(b, "@OR__");
    BufModName(b, mno);
    BufStr(b, "___init")
  END BufModInitSym;

  PROCEDURE BufTDSym*(VAR b: TextBuf; mno: INTEGER; tdId: LONGINT);
  BEGIN
    BufStr(b, "@OR__");
    BufModName(b, mno);
    BufStr(b, "___TD_");
    BufLong(b, tdId)
  END BufTDSym;

  PROCEDURE EnsureExtGlobal*(mno: INTEGER);
    VAR key: NameStr; pos: INTEGER; m: ORB.Module; ovf: BOOLEAN;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; ovf := FALSE;
        AppendStr(key, pos, "OR__", ovf);
        AppendStr(key, pos, m.orgname, ovf);
        AppendStr(key, pos, "___G", ovf);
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
    VAR key: NameStr; pos: INTEGER; m: ORB.Module; ovf: BOOLEAN;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; ovf := FALSE;
        AppendStr(key, pos, "OR__", ovf);
        AppendStr(key, pos, m.orgname, ovf);
        AppendStr(key, pos, "___TD_", ovf);
        AppendInt(key, pos, tdId, ovf);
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
    VAR key: NameStr; pos: INTEGER; m: ORB.Module; ovf: BOOLEAN;
      rty, rext: ARRAY 16 OF CHAR;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; ovf := FALSE;
        AppendStr(key, pos, "OR__", ovf);
        AppendStr(key, pos, m.orgname, ovf);
        AppendStr(key, pos, "__", ovf);
        AppendStr(key, pos, obj.name, ovf);
        IF ~HasExt(key) THEN
          BufStr(declBuf, ".proc extern ");
          BufProcSym(declBuf, mno, obj.name, 0);
          BufStr(declBuf, " (");
          BufParamList(declBuf, obj.type.dsc, obj.type.nofpar, TRUE);
          BufStr(declBuf, ") : ");
          PirTypeName(obj.type.base, rty);
          BufStr(declBuf, rty);
          BufCcC(declBuf);
          IF StrEq(key, "OR__ORRT__Trap") THEN
            BufStr(declBuf, ", noreturn, nounwind")
          ELSE
            BufStr(declBuf, ", nounwind")
          END ;
          PirExtAttr(obj.type.base, rext);
          IF rext[0] # 0X THEN BufStr(declBuf, ", "); BufStr(declBuf, rext) END ;
          BufCh(declBuf, 0AX)
        END
      END
    END
  END EnsureExtFunc;

  PROCEDURE EnsureExtInit*(mno: INTEGER);
    VAR key: NameStr; pos: INTEGER; m: ORB.Module; ovf: BOOLEAN;
  BEGIN
    IF mno > 0 THEN
      m := ORB.FindModByNo(mno);
      IF m # NIL THEN
        pos := 0; ovf := FALSE;
        AppendStr(key, pos, "OR__", ovf);
        AppendStr(key, pos, m.orgname, ovf);
        AppendStr(key, pos, "___init", ovf);
        IF ~HasExt(key) THEN
          BufStr(declBuf, ".proc extern ");
          BufModInitSym(declBuf, mno);
          BufStr(declBuf, " () : void");
          BufCcC(declBuf);
          BufStr(declBuf, ", nounwind");
          BufCh(declBuf, 0AX)
        END
      END
    END
  END EnsureExtInit;

  PROCEDURE EnsureRtFunc*(name, sig: ARRAY OF CHAR);
  BEGIN
    IF ~HasExt(name) THEN
      BufStr(declBuf, ".proc extern @");
      BufStr(declBuf, name);
      BufCh(declBuf, " ");
      BufStr(declBuf, sig);
      BufCcC(declBuf);
      IF StrEq(name, "OR__ORRT__Trap") THEN
        BufStr(declBuf, ", noreturn, nounwind")
      ELSE
        BufStr(declBuf, ", nounwind")
      END ;
      BufCh(declBuf, 0AX)
    END
  END EnsureRtFunc;

  PROCEDURE InternSig*(firstPar: ORB.Object; npar: INTEGER; resTyp: ORB.Type): INTEGER;
    VAR s: SigStr; pos, i, idx: INTEGER;
      p: ORB.Object; first, found, overflow: BOOLEAN;
      ty, ext: ARRAY 16 OF CHAR;
  BEGIN
    pos := 0; s[0] := 0X; overflow := FALSE;
    AppendStr(s, pos, "(", overflow); first := TRUE; p := firstPar; idx := 0;
    WHILE (p # NIL) & (idx < npar) DO
      IF ~first THEN AppendStr(s, pos, ", ", overflow) END ;
      first := FALSE;
      IF (p.type.form = ORB.Array) & (p.type.len < 0) THEN
        AppendStr(s, pos, "ptr, i32 signext", overflow)
      ELSIF p.type.form = ORB.Record THEN
        AppendStr(s, pos, "ptr, ptr", overflow)
      ELSIF (p.class = ORB.Par) OR (p.type.form = ORB.Array) THEN
        AppendStr(s, pos, "ptr", overflow)
      ELSE
        PirTypeName(p.type, ty);
        AppendStr(s, pos, ty, overflow);
        PirExtAttr(p.type, ext);
        IF ext[0] # 0X THEN
          AppendCh(s, pos, " ", overflow);
          AppendStr(s, pos, ext, overflow)
        END
      END ;
      INC(idx); p := p.next
    END ;
    AppendStr(s, pos, ") : ", overflow);
    PirTypeName(resTyp, ty);
    AppendStr(s, pos, ty, overflow);
    AppendStr(s, pos, ", cc ", overflow);
    AppendCh(s, pos, 22X, overflow);
    AppendCh(s, pos, "c", overflow);
    AppendCh(s, pos, 22X, overflow);
    AppendStr(s, pos, ", nounwind", overflow);
    PirExtAttr(resTyp, ext);
    IF ext[0] # 0X THEN
      AppendStr(s, pos, ", ", overflow);
      AppendStr(s, pos, ext, overflow)
    END ;

    IF overflow THEN
      ORS.Mark("procedure signature too long");
      i := 0
    ELSE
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
    IF align > ORB.PtrSize THEN align := ORB.PtrSize END ;
    IF sz < 1 THEN sz := 1 END ;
    off := ORB.AlignUp(curFrameSz, align);
    curFrameSz := off + sz;
    RETURN off
  END AllocFrame;

  PROCEDURE EnsureFrame*;
  BEGIN
    IF curFrameSz = 0 THEN curFrameSz := ORB.PtrSize END
  END EnsureFrame;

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
    FOR i := 0 TO MaxExtTD - 1 DO chain[i] := NIL END ;
    (* Build ancestor chain: chain[0] = root, ..., chain[T.nofpar] = T *)
    k := T.nofpar;
    IF (k < 0) OR (k >= MaxExtTD) THEN
      ORS.Mark("ext level too large")
    ELSE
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
    END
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
    BufStr(hdrBuf, ", nounwind");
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
    BufStr(hdrBuf, ", nounwind");
    BufCh(hdrBuf, 0AX);

    (* Guard against duplicate initialization in diamond imports *)
    EStr("    %ig_p = addr @OR__"); EStr(curModName); EStr("___inited"); ELn;
    EStr("    %ig_v = load.i8 %ig_p, align 1"); ELn;
    EStr("    br %ig_v, L_init_done, L_init_run"); ELn;
    EStr("L_init_done:"); ELn;
    EStr("    ret"); ELn;
    EStr("L_init_run:"); ELn;
    EStr("    store.i8 1, %ig_p, align 1"); ELn;

    (* Initialize imported modules in import order *)
    n := ORB.NofMods();
    FOR i := 1 TO n DO
      IF ORB.FindModByNo(i) # NIL THEN
        EnsureExtInit(i);
        EStr("    call ");
        IF inEntry THEN BufModInitSym(entryBuf, i) ELSE BufModInitSym(funcBuf, i) END ;
        EStr("()"); ELn
      END
    END
  END BeginInitFunc;

  PROCEDURE EndFunc*(hasRet: BOOLEAN);
    VAR sz, al: LONGINT;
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
      al := ORB.PtrSize;
      sz := ORB.AlignUp(curFrameSz, al);
      BufStr(codeBuf, "    %fp = alloca.ptr ");
      BufLong(codeBuf, sz);
      BufStr(codeBuf, ", align ");
      BufLong(codeBuf, al);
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
    BufStr(codeBuf, ", nounwind, signext");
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
    nExts := 0;
    nSigs := 0;
    nextReg := 0;
    nextLbl := 0;
    curFrameSz := 0;
    blockTerm := FALSE;
    inEntry := FALSE
  END Init;

  PROCEDURE OutPirFile*(outPath: ARRAY OF CHAR; glbSize: LONGINT; emitMain: BOOLEAN);
    VAR f: Files.File; sz: LONGINT; ok: BOOLEAN;
  BEGIN
    BufReset(topBuf);
    BufStr(topBuf, "; Generated by o7-pir (Project Oberon-07 -> PIR v1.0.0)");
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
    BufStr(topBuf, ", i8), align ");
    BufLong(topBuf, ORB.PtrSize);
    BufCh(topBuf, 0AX);
    BufStr(topBuf, "    .zero");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, ".enddata");
    BufCh(topBuf, 0AX);

    (* Module init guard *)
    BufStr(topBuf, ".data @OR__");
    BufStr(topBuf, curModName);
    BufStr(topBuf, "___inited, i8, align 1");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, "    .i8 0");
    BufCh(topBuf, 0AX);
    BufStr(topBuf, ".enddata");
    BufCh(topBuf, 0AX);
    BufCh(topBuf, 0AX);

    IF emitMain THEN EmitMainWrapper END ;

    IF ORS.errcnt = 0 THEN
      f := Files.NewDirect(outPath);
      IF f = NIL THEN ORS.Mark("cannot create output PIR file")
      ELSE
        ok := TRUE;
        BufWriteFile(f, topBuf, ok);
        BufWriteFile(f, declBuf, ok);
        BufWriteFile(f, dataBuf, ok);
        BufWriteFile(f, codeBuf, ok);
        Files.Register(f)
      END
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
  nExts := 0;
  nSigs := 0
END ORL.
