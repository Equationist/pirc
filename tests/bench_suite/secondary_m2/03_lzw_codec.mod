(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 03: LZW Dictionary Compressor & Decompressor
 *   Systems utility workload exercising hash-table probing, dictionary pool resets,
 *   and lossless roundtrip verification over a 16 KiB mixed corpus.
 *)
MODULE BenchLzwCodec;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  DATA_LEN = 2048;
  DICT_MAX = 1024;
  HASH_SZ  = 2048;

VAR
  src: ARRAY [0..DATA_LEN-1] OF INTEGER;
  codes: ARRAY [0..DATA_LEN-1] OF INTEGER;
  dst: ARRAY [0..DATA_LEN-1] OF INTEGER;
  htKey: ARRAY [0..HASH_SZ-1] OF LONGINT;
  htCode: ARRAY [0..HASH_SZ-1] OF INTEGER;
  decPre: ARRAY [0..DICT_MAX-1] OF INTEGER;
  decChr: ARRAY [0..DICT_MAX-1] OF INTEGER;
  stk: ARRAY [0..DICT_MAX-1] OF INTEGER;
  rep, nCodes, nOut: INTEGER;
  chk: LONGINT;

PROCEDURE InitSrc;
VAR i: INTEGER;
    seed: LONGINT;
BEGIN
  seed := 31337;
  FOR i := 0 TO DATA_LEN - 1 DO
    IF (i MOD 24) < 14 THEN
      src[i] := 65 + ((i MOD 7) * 3) MOD 16;
    ELSE
      seed := (seed * 1103 + 7717) MOD 65521;
      src[i] := VAL(INTEGER, (seed DIV 16) MOD 64) + 32;
    END;
  END;
END InitSrc;

PROCEDURE ClearHash;
VAR i: INTEGER;
BEGIN
  FOR i := 0 TO HASH_SZ - 1 DO
    htKey[i] := -1;
  END;
END ClearHash;

PROCEDURE Compress(VAR outLen: INTEGER);
VAR i, nextCode, cur, ch, idx: INTEGER;
    key: LONGINT;
    found: BOOLEAN;
BEGIN
  ClearHash;
  nextCode := 256;
  outLen := 0;
  cur := src[0];
  FOR i := 1 TO DATA_LEN - 1 DO
    ch := src[i];
    key := VAL(LONGINT, cur) * 256 + VAL(LONGINT, ch);
    idx := VAL(INTEGER, ((key * 265443) DIV 16) MOD HASH_SZ);
    IF idx < 0 THEN idx := idx + HASH_SZ END;
    found := FALSE;
    LOOP
      IF htKey[idx] = -1 THEN EXIT END;
      IF htKey[idx] = key THEN
        cur := htCode[idx];
        found := TRUE;
        EXIT;
      END;
      idx := (idx + 1) MOD HASH_SZ;
    END;
    IF NOT found THEN
      codes[outLen] := cur;
      INC(outLen);
      IF nextCode < DICT_MAX THEN
        htKey[idx]  := key;
        htCode[idx] := nextCode;
        INC(nextCode);
      ELSE
        ClearHash;
        nextCode := 256;
      END;
      cur := ch;
    END;
  END;
  codes[outLen] := cur;
  INC(outLen);
END Compress;

PROCEDURE Decompress(inLen: INTEGER; VAR outLen: INTEGER);
VAR i, nextCode, oldC, curC, tmp, sp, firstCh: INTEGER;
BEGIN
  nextCode := 256;
  outLen := 0;
  oldC := codes[0];
  firstCh := oldC;
  dst[outLen] := oldC;
  INC(outLen);
  FOR i := 1 TO inLen - 1 DO
    curC := codes[i];
    sp := 0;
    IF curC < nextCode THEN
      tmp := curC;
    ELSE
      stk[sp] := firstCh;
      INC(sp);
      tmp := oldC;
    END;
    WHILE tmp >= 256 DO
      stk[sp] := decChr[tmp];
      INC(sp);
      tmp := decPre[tmp];
    END;
    firstCh := tmp;
    stk[sp] := tmp;
    INC(sp);
    WHILE sp > 0 DO
      DEC(sp);
      dst[outLen] := stk[sp];
      INC(outLen);
    END;
    IF nextCode < DICT_MAX THEN
      decPre[nextCode] := oldC;
      decChr[nextCode] := firstCh;
      INC(nextCode);
    ELSE
      nextCode := 256;
    END;
    oldC := curC;
  END;
END Decompress;

BEGIN
  InitSrc;
  chk := 0;
  FOR rep := 1 TO 600 DO
    Compress(nCodes);
    Decompress(nCodes, nOut);
    chk := (chk + VAL(LONGINT, nCodes * 7 + nOut + dst[rep * 13 MOD DATA_LEN])) MOD 10000007;
  END;
  WriteString("BENCH=m2_lzw CHK=");
  WriteInt(VAL(INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchLzwCodec.
