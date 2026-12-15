MODULE ORPir;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Unix CLI driver for oberon-pir (Project Oberon-07 -> PIR v1.0.0 compiler).
   Usage:
     oberon-pir [--target=<triple>] [-I <dir>]... [--out-dir <dir>]
                [--main] [--sym-only] [--no-sym] [-o <out.pir>] <file.Mod>
*)
  IMPORT ORRT, Args, Files, ORL, ORP;

  TYPE Str256 = ARRAY 256 OF CHAR;

  VAR
    argc, i: INTEGER;
    arg, val, inFile, outFile: Str256;
    emitMain, writeSym, symOnly, hasOut, ok: BOOLEAN;

  PROCEDURE StrEq(a, b: ARRAY OF CHAR): BOOLEAN;
    VAR k: INTEGER; eq: BOOLEAN;
  BEGIN k := 0; eq := TRUE;
    WHILE eq & (k < LEN(a)) & (k < LEN(b)) & (a[k] # 0X) & (b[k] # 0X) DO
      IF a[k] # b[k] THEN eq := FALSE END ;
      INC(k)
    END ;
    IF eq THEN
      IF (k < LEN(a)) & (a[k] # 0X) THEN eq := FALSE END ;
      IF (k < LEN(b)) & (b[k] # 0X) THEN eq := FALSE END
    END ;
    RETURN eq
  END StrEq;

  PROCEDURE StartsWith(s, pfx: ARRAY OF CHAR): BOOLEAN;
    VAR k: INTEGER; ok: BOOLEAN;
  BEGIN k := 0; ok := TRUE;
    WHILE ok & (k < LEN(pfx)) & (pfx[k] # 0X) DO
      IF (k >= LEN(s)) OR (s[k] # pfx[k]) THEN ok := FALSE END ;
      INC(k)
    END ;
    RETURN ok
  END StartsWith;

  PROCEDURE SubStr(src: ARRAY OF CHAR; start: INTEGER; VAR dst: ARRAY OF CHAR);
    VAR j, lim: INTEGER;
  BEGIN j := 0; lim := LEN(dst) - 1;
    WHILE (start + j < LEN(src)) & (j < lim) & (src[start + j] # 0X) DO
      dst[j] := src[start + j]; INC(j)
    END ;
    IF lim >= 0 THEN dst[j] := 0X END
  END SubStr;

  PROCEDURE MakeDefaultOut(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR k, dot, lim: INTEGER;
  BEGIN k := 0; dot := -1; lim := LEN(dst) - 5;
    WHILE (k < LEN(src)) & (k < lim) & (src[k] # 0X) DO
      dst[k] := src[k];
      IF src[k] = "." THEN dot := k
      ELSIF src[k] = "/" THEN dot := -1
      END ;
      INC(k)
    END ;
    IF dot >= 0 THEN k := dot END ;
    dst[k] := "."; dst[k + 1] := "p"; dst[k + 2] := "i"; dst[k + 3] := "r"; dst[k + 4] := 0X
  END MakeDefaultOut;

  PROCEDURE Usage;
  BEGIN
    ORRT.WriteErrStr("Usage: oberon-pir [--target=<triple>] [-I <dir>]... [--out-dir <dir>]");
    ORRT.WriteErrLn;
    ORRT.WriteErrStr("                  [--main] [--sym-only] [--no-sym] [-o <out.pir>] <file.Mod>");
    ORRT.WriteErrLn
  END Usage;

BEGIN
  inFile[0] := 0X;
  outFile[0] := 0X;
  emitMain := FALSE;
  writeSym := TRUE;
  symOnly := FALSE;
  hasOut := FALSE;
  Files.ClearSearchPaths;
  Files.SetOutDir("");

  argc := Args.Count();
  i := 1;
  WHILE i < argc DO
    IF Args.Get(i, arg) THEN
      IF StrEq(arg, "-h") OR StrEq(arg, "--help") THEN
        Usage; ORRT.Halt(0)
      ELSIF StrEq(arg, "--main") OR StrEq(arg, "-m") THEN
        emitMain := TRUE
      ELSIF StrEq(arg, "--sym-only") THEN
        symOnly := TRUE; writeSym := TRUE
      ELSIF StrEq(arg, "--no-sym") THEN
        writeSym := FALSE
      ELSIF StrEq(arg, "-I") & (i + 1 < argc) THEN
        INC(i);
        IF Args.Get(i, val) THEN Files.AddSearchPath(val) END
      ELSIF StartsWith(arg, "-I") & (arg[2] # 0X) THEN
        SubStr(arg, 2, val); Files.AddSearchPath(val)
      ELSIF StrEq(arg, "--out-dir") & (i + 1 < argc) THEN
        INC(i);
        IF Args.Get(i, val) THEN Files.SetOutDir(val) END
      ELSIF StartsWith(arg, "--out-dir=") THEN
        SubStr(arg, 10, val); Files.SetOutDir(val)
      ELSIF StrEq(arg, "-o") & (i + 1 < argc) THEN
        INC(i);
        IF Args.Get(i, outFile) THEN hasOut := TRUE END
      ELSIF StartsWith(arg, "--target=") THEN
        SubStr(arg, 9, val); ORL.SetTarget(val)
      ELSIF StrEq(arg, "--target") & (i + 1 < argc) THEN
        INC(i);
        IF Args.Get(i, val) THEN ORL.SetTarget(val) END
      ELSIF arg[0] # "-" THEN
        SubStr(arg, 0, inFile)
      ELSE
        ORRT.WriteErrStr("oberon-pir: unknown option: ");
        ORRT.WriteErrStr(arg); ORRT.WriteErrLn;
        ORRT.Halt(1)
      END
    END ;
    INC(i)
  END ;

  IF inFile[0] = 0X THEN
    Usage; ORRT.Halt(1)
  END ;
  IF (~hasOut) & (~symOnly) THEN
    MakeDefaultOut(inFile, outFile)
  END ;

  ok := ORP.CompileFile(inFile, outFile, emitMain, writeSym, symOnly);
  IF ~ok THEN ORRT.Halt(1) END
END ORPir.
