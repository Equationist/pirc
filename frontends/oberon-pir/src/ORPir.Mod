MODULE ORPir;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Unix CLI driver for oberon-pir (Project Oberon-07 -> PIR v1.0.0 compiler).
   Usage:
     oberon-pir [--target=<triple>] [-I <dir>]... [--out-dir <dir>]
                [--main] [--sym-only] [--no-sym] [-o <out.pir>] [--] <file.Mod>
*)
  IMPORT ORRT, Args, Files, ORL, ORP;

  TYPE Str1024 = ARRAY 1024 OF CHAR;

  VAR
    argc, i: INTEGER;
    arg, val, inFile, outFile: Str1024;
    emitMain, writeSym, symOnly, noSym, hasOut, endOpts, ok: BOOLEAN;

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

  PROCEDURE Fail(msg: ARRAY OF CHAR);
  BEGIN
    ORRT.WriteErrStr("oberon-pir: ");
    ORRT.WriteErrStr(msg); ORRT.WriteErrLn;
    ORRT.Halt(1)
  END Fail;

  PROCEDURE Fail2(msg, detail: ARRAY OF CHAR);
  BEGIN
    ORRT.WriteErrStr("oberon-pir: ");
    ORRT.WriteErrStr(msg);
    ORRT.WriteErrStr(detail); ORRT.WriteErrLn;
    ORRT.Halt(1)
  END Fail2;

  PROCEDURE GetArgChecked(idx: INTEGER; VAR buf: ARRAY OF CHAR);
    VAR rc: INTEGER;
  BEGIN
    rc := ORRT.GetArg(idx, buf);
    IF rc < -1 THEN
      Fail("argument too long")
    ELSIF rc < 0 THEN
      Fail("failed to read argument")
    END
  END GetArgChecked;

  PROCEDURE ApplyTarget(t: ARRAY OF CHAR);
  BEGIN
    IF ~ORL.SetTarget(t) THEN
      Fail2("invalid or unsupported target: ", t)
    END
  END ApplyTarget;

  PROCEDURE SetInputFile(path: ARRAY OF CHAR);
  BEGIN
    IF path[0] = 0X THEN
      Fail("empty input file path")
    ELSIF inFile[0] # 0X THEN
      Fail2("multiple input files: ", path)
    ELSE
      SubStr(path, 0, inFile)
    END
  END SetInputFile;

  PROCEDURE MakeDefaultOut(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR): BOOLEAN;
    VAR k, baseStart, dot, prefixLen: INTEGER;
      res: BOOLEAN;
  BEGIN
    k := 0; baseStart := 0; dot := -1;
    WHILE (k < LEN(src)) & (src[k] # 0X) DO
      IF src[k] = "/" THEN
        baseStart := k + 1;
        dot := -1
      ELSIF (src[k] = ".") & (k > baseStart) THEN
        dot := k
      END ;
      INC(k)
    END ;
    IF dot >= 0 THEN prefixLen := dot ELSE prefixLen := k END ;
    IF prefixLen + 4 >= LEN(dst) THEN
      dst[0] := 0X;
      res := FALSE
    ELSE
      k := 0;
      WHILE k < prefixLen DO
        dst[k] := src[k]; INC(k)
      END ;
      dst[k] := "."; dst[k + 1] := "p"; dst[k + 2] := "i"; dst[k + 3] := "r"; dst[k + 4] := 0X;
      res := TRUE
    END ;
    RETURN res
  END MakeDefaultOut;

  PROCEDURE Usage;
  BEGIN
    ORRT.WriteErrStr("Usage: oberon-pir [--target=<triple>] [-I <dir>]... [--out-dir <dir>]");
    ORRT.WriteErrLn;
    ORRT.WriteErrStr("                  [--main] [--sym-only] [--no-sym] [-o <out.pir>] [--] <file.Mod>");
    ORRT.WriteErrLn
  END Usage;

BEGIN
  inFile[0] := 0X;
  outFile[0] := 0X;
  emitMain := FALSE;
  writeSym := TRUE;
  symOnly := FALSE;
  noSym := FALSE;
  hasOut := FALSE;
  endOpts := FALSE;
  Files.ClearSearchPaths;
  Files.SetOutDir("");

  argc := Args.Count();
  i := 1;
  WHILE i < argc DO
    GetArgChecked(i, arg);
    IF endOpts THEN
      SetInputFile(arg)
    ELSIF StrEq(arg, "--") THEN
      endOpts := TRUE
    ELSIF StrEq(arg, "-h") OR StrEq(arg, "--help") THEN
      Usage; ORRT.Halt(0)
    ELSIF StrEq(arg, "--main") OR StrEq(arg, "-m") THEN
      emitMain := TRUE
    ELSIF StrEq(arg, "--sym-only") THEN
      symOnly := TRUE
    ELSIF StrEq(arg, "--no-sym") THEN
      noSym := TRUE
    ELSIF StrEq(arg, "-I") THEN
      IF i + 1 < argc THEN
        INC(i); GetArgChecked(i, val); Files.AddSearchPath(val)
      ELSE
        Fail("missing argument for -I")
      END
    ELSIF StartsWith(arg, "-I") THEN
      SubStr(arg, 2, val); Files.AddSearchPath(val)
    ELSIF StrEq(arg, "--out-dir") THEN
      IF i + 1 < argc THEN
        INC(i); GetArgChecked(i, val); Files.SetOutDir(val)
      ELSE
        Fail("missing argument for --out-dir")
      END
    ELSIF StartsWith(arg, "--out-dir=") THEN
      SubStr(arg, 10, val); Files.SetOutDir(val)
    ELSIF StrEq(arg, "-o") THEN
      IF i + 1 < argc THEN
        INC(i); GetArgChecked(i, outFile);
        IF outFile[0] = 0X THEN Fail("empty argument for -o") END ;
        hasOut := TRUE
      ELSE
        Fail("missing argument for -o")
      END
    ELSIF StartsWith(arg, "--target=") THEN
      SubStr(arg, 9, val); ApplyTarget(val)
    ELSIF StrEq(arg, "--target") THEN
      IF i + 1 < argc THEN
        INC(i); GetArgChecked(i, val); ApplyTarget(val)
      ELSE
        Fail("missing argument for --target")
      END
    ELSIF arg[0] # "-" THEN
      SetInputFile(arg)
    ELSE
      Fail2("unknown option: ", arg)
    END ;
    INC(i)
  END ;

  IF symOnly & noSym THEN
    Fail("conflicting options: --sym-only and --no-sym")
  END ;
  IF symOnly & emitMain THEN
    Fail("conflicting options: --sym-only and --main")
  END ;
  writeSym := ~noSym;

  IF inFile[0] = 0X THEN
    Usage; ORRT.Halt(1)
  END ;
  IF (~hasOut) & (~symOnly) THEN
    IF ~MakeDefaultOut(inFile, outFile) THEN
      Fail("output path too long")
    END
  END ;

  ok := ORP.CompileFile(inFile, outFile, emitMain, writeSym, symOnly);
  IF ~ok THEN ORRT.Halt(1) END
END ORPir.
