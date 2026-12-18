MODULE Files;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Portable Project Oberon Files implementation backed by ORRT *)
  IMPORT SYSTEM, ORRT;

  CONST MaxPaths = 32;
        PathLen  = 1024;

  TYPE
    PathStr = ARRAY PathLen OF CHAR;
    File* = POINTER TO FileDesc;
    FileDesc* = RECORD
      fd: INTEGER;
      len: INTEGER;
      curPos: INTEGER;
      name: PathStr;
      isNew: BOOLEAN
    END ;
    Rider* = RECORD
      eof*: BOOLEAN;
      res*: INTEGER;
      f: File;
      pos: INTEGER
    END ;

  VAR
    searchPaths: ARRAY MaxPaths OF PathStr;
    nPaths: INTEGER;
    outDir: PathStr;
    outDirInvalid: BOOLEAN;

  PROCEDURE CopyStr(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR): BOOLEAN;
    VAR i, lim: INTEGER; ok: BOOLEAN;
  BEGIN i := 0; lim := LEN(dst) - 1;
    WHILE (i < LEN(src)) & (i < lim) & (src[i] # 0X) DO
      dst[i] := src[i]; INC(i)
    END ;
    ok := (lim >= 0) & ((i >= LEN(src)) OR (src[i] = 0X));
    IF lim >= 0 THEN dst[i] := 0X END ;
    RETURN ok
  END CopyStr;

  PROCEDURE IsPathSep(ch: CHAR): BOOLEAN;
  BEGIN
    RETURN (ch = "/") OR (ch = "\")
  END IsPathSep;

  PROCEDURE HasDrivePrefix(s: ARRAY OF CHAR): BOOLEAN;
    VAR ch: CHAR; res: BOOLEAN;
  BEGIN res := FALSE;
    IF (LEN(s) >= 2) & (s[0] # 0X) & (s[1] = ":") THEN
      ch := s[0];
      IF ((ch >= "A") & (ch <= "Z")) OR ((ch >= "a") & (ch <= "z")) THEN
        res := TRUE
      END
    END ;
    RETURN res
  END HasDrivePrefix;

  PROCEDURE HasDirPart(s: ARRAY OF CHAR): BOOLEAN;
    VAR i: INTEGER; res: BOOLEAN;
  BEGIN res := HasDrivePrefix(s);
    i := 0;
    WHILE (~res) & (i < LEN(s)) & (s[i] # 0X) DO
      IF IsPathSep(s[i]) THEN res := TRUE END ;
      INC(i)
    END ;
    RETURN res
  END HasDirPart;

  PROCEDURE JoinPath(dir, name: ARRAY OF CHAR; VAR out: ARRAY OF CHAR): BOOLEAN;
    VAR i, j, lim: INTEGER; ok, hasBack, hasFwd: BOOLEAN; sep: CHAR;
  BEGIN i := 0; lim := LEN(out) - 1; ok := lim >= 0;
    hasBack := FALSE; hasFwd := FALSE;
    WHILE (i < LEN(dir)) & (i < lim) & (dir[i] # 0X) DO
      out[i] := dir[i];
      IF dir[i] = "\" THEN hasBack := TRUE
      ELSIF dir[i] = "/" THEN hasFwd := TRUE
      END ;
      INC(i)
    END ;
    IF ok & (i < LEN(dir)) & (dir[i] # 0X) THEN ok := FALSE END ;
    IF ok & (i > 0) & (~IsPathSep(out[i - 1])) &
       ~((i = 2) & (out[1] = ":") &
         (((out[0] >= "A") & (out[0] <= "Z")) OR ((out[0] >= "a") & (out[0] <= "z")))) THEN
      IF hasBack & (~hasFwd) THEN sep := "\" ELSE sep := "/" END ;
      IF i < lim THEN out[i] := sep; INC(i) ELSE ok := FALSE END
    END ;
    j := 0;
    WHILE ok & (j < LEN(name)) & (i < lim) & (name[j] # 0X) DO
      out[i] := name[j]; INC(i); INC(j)
    END ;
    IF ok & (j < LEN(name)) & (name[j] # 0X) THEN ok := FALSE END ;
    IF lim >= 0 THEN
      IF ok THEN out[i] := 0X ELSE out[0] := 0X END
    END ;
    RETURN ok
  END JoinPath;

  PROCEDURE ClearSearchPaths*;
  BEGIN nPaths := 0
  END ClearSearchPaths;

  PROCEDURE AddSearchPath*(dir: ARRAY OF CHAR);
  BEGIN
    IF nPaths < MaxPaths THEN
      IF CopyStr(dir, searchPaths[nPaths]) THEN
        INC(nPaths)
      END
    END
  END AddSearchPath;

  PROCEDURE SetOutDir*(dir: ARRAY OF CHAR);
  BEGIN
    outDirInvalid := ~CopyStr(dir, outDir);
    IF outDirInvalid THEN outDir[0] := 0X END
  END SetOutDir;

  PROCEDURE Old*(name: ARRAY OF CHAR): File;
    VAR f: File; fd, i: INTEGER; full: PathStr; ok: BOOLEAN;
  BEGIN f := NIL; fd := -1;
    IF HasDirPart(name) THEN
      IF CopyStr(name, full) THEN
        fd := ORRT.FileOpenRead(full)
      END
    ELSE
      IF (~outDirInvalid) & (outDir[0] # 0X) THEN
        IF JoinPath(outDir, name, full) THEN
          fd := ORRT.FileOpenRead(full)
        END
      END ;
      i := 0;
      WHILE (fd < 0) & (i < nPaths) DO
        IF JoinPath(searchPaths[i], name, full) THEN
          fd := ORRT.FileOpenRead(full)
        END ;
        INC(i)
      END ;
      IF fd < 0 THEN
        IF CopyStr(name, full) THEN
          fd := ORRT.FileOpenRead(full)
        END
      END
    END ;
    IF fd >= 0 THEN
      NEW(f); f.fd := fd; f.curPos := 0; f.len := ORRT.FileLength(fd);
      IF f.len < 0 THEN f.len := 0 END ;
      ok := CopyStr(full, f.name); f.isNew := FALSE
    END ;
    RETURN f
  END Old;

  PROCEDURE New*(name: ARRAY OF CHAR): File;
    VAR f: File; fd: INTEGER; full: PathStr; ok: BOOLEAN;
  BEGIN f := NIL; fd := -1; ok := FALSE;
    IF ~HasDirPart(name) THEN
      IF ~outDirInvalid THEN
        IF outDir[0] # 0X THEN
          ok := JoinPath(outDir, name, full)
        ELSE
          ok := CopyStr(name, full)
        END
      END
    ELSE
      ok := CopyStr(name, full)
    END ;
    IF ok THEN fd := ORRT.FileOpenWrite(full) END ;
    IF fd >= 0 THEN
      NEW(f); f.fd := fd; f.curPos := 0; f.len := 0;
      ok := CopyStr(full, f.name); f.isNew := TRUE
    END ;
    RETURN f
  END New;

  PROCEDURE NewDirect*(name: ARRAY OF CHAR): File;
    VAR f: File; fd: INTEGER; full: PathStr; ok: BOOLEAN;
  BEGIN f := NIL; fd := -1;
    IF CopyStr(name, full) THEN
      fd := ORRT.FileOpenWrite(full)
    END ;
    IF fd >= 0 THEN
      NEW(f); f.fd := fd; f.curPos := 0; f.len := 0;
      ok := CopyStr(full, f.name); f.isNew := TRUE
    END ;
    RETURN f
  END NewDirect;

  PROCEDURE Close*(f: File);
    VAR rc: INTEGER;
  BEGIN
    IF (f # NIL) & (f.fd >= 0) THEN
      rc := ORRT.FileClose(f.fd);
      f.fd := -1
    END
  END Close;

  PROCEDURE Register*(f: File);
  BEGIN Close(f)
  END Register;

  PROCEDURE Length*(f: File): INTEGER;
    VAR n: INTEGER;
  BEGIN n := 0;
    IF (f # NIL) & (f.fd >= 0) THEN
      n := ORRT.FileLength(f.fd);
      IF n >= 0 THEN f.len := n ELSE n := f.len END
    ELSIF f # NIL THEN n := f.len
    END ;
    RETURN n
  END Length;

  PROCEDURE Base*(VAR r: Rider): File;
  BEGIN RETURN r.f
  END Base;

  PROCEDURE Pos*(VAR r: Rider): INTEGER;
  BEGIN RETURN r.pos
  END Pos;

  PROCEDURE Set*(VAR r: Rider; f: File; pos: INTEGER);
    VAR rc: INTEGER;
  BEGIN r.f := f; r.eof := FALSE; r.res := 0;
    IF pos < 0 THEN pos := 0 END ;
    r.pos := pos;
    IF (f # NIL) & (f.fd >= 0) THEN
      rc := ORRT.FileSetPos(f.fd, pos);
      IF rc = 0 THEN f.curPos := pos ELSE f.curPos := -1 END
    END
  END Set;

  PROCEDURE ReadByte*(VAR r: Rider; VAR x: BYTE);
    VAR b, rc: INTEGER;
  BEGIN
    IF (r.f # NIL) & (r.f.fd >= 0) THEN
      rc := 0;
      IF r.f.curPos # r.pos THEN
        rc := ORRT.FileSetPos(r.f.fd, r.pos);
        IF rc = 0 THEN r.f.curPos := r.pos ELSE r.f.curPos := -1 END
      END ;
      IF rc = 0 THEN
        b := ORRT.FileReadByte(r.f.fd);
        IF b < 0 THEN r.eof := TRUE; x := 0
        ELSE x := b; INC(r.pos); r.f.curPos := r.pos
        END
      ELSE r.eof := TRUE; x := 0
      END
    ELSE r.eof := TRUE; x := 0
    END
  END ReadByte;

  PROCEDURE Read*(VAR r: Rider; VAR ch: CHAR);
    VAR b: BYTE;
  BEGIN ReadByte(r, b); ch := CHR(b)
  END Read;

  PROCEDURE ReadInt*(VAR r: Rider; VAR x: INTEGER);
    VAR b0, b1, b2, b3: BYTE;
  BEGIN
    ReadByte(r, b0); ReadByte(r, b1); ReadByte(r, b2); ReadByte(r, b3);
    IF r.eof THEN x := 0
    ELSE x := LSL(b3, 24) + LSL(b2, 16) + LSL(b1, 8) + b0
    END
  END ReadInt;

  PROCEDURE ReadNum*(VAR r: Rider; VAR x: INTEGER);
    VAR y, n: INTEGER; b: BYTE;
  BEGIN n := 32; y := 0; ReadByte(r, b);
    WHILE b >= 80H DO
      y := ROR(y + (b - 80H), 7); DEC(n, 7); ReadByte(r, b)
    END ;
    IF n <= 4 THEN x := ROR(y + (b MOD 10H), 4)
    ELSE x := ASR(ROR(y + b, 7), n - 7)
    END
  END ReadNum;

  PROCEDURE ReadString*(VAR r: Rider; VAR x: ARRAY OF CHAR);
    VAR i, lim: INTEGER; ch: CHAR;
  BEGIN i := 0; lim := LEN(x) - 1; Read(r, ch);
    WHILE (~r.eof) & (ch # 0X) DO
      IF i < lim THEN x[i] := ch; INC(i) END ;
      Read(r, ch)
    END ;
    IF lim >= 0 THEN x[i] := 0X END
  END ReadString;

  PROCEDURE WriteByte*(VAR r: Rider; x: BYTE);
    VAR rc: INTEGER;
  BEGIN
    IF (r.f = NIL) OR (r.f.fd < 0) THEN
      r.res := 1
    ELSE
      rc := 0;
      IF r.f.curPos # r.pos THEN
        rc := ORRT.FileSetPos(r.f.fd, r.pos);
        IF rc = 0 THEN r.f.curPos := r.pos ELSE r.f.curPos := -1 END
      END ;
      IF rc = 0 THEN
        rc := ORRT.FileWriteByte(r.f.fd, x)
      END ;
      IF rc < 0 THEN
        r.res := 1
      ELSE
        INC(r.pos); r.f.curPos := r.pos;
        IF r.pos > r.f.len THEN r.f.len := r.pos END
      END
    END
  END WriteByte;

  PROCEDURE Write*(VAR r: Rider; ch: CHAR);
  BEGIN WriteByte(r, ORD(ch))
  END Write;

  PROCEDURE WriteInt*(VAR r: Rider; x: INTEGER);
  BEGIN
    WriteByte(r, x MOD 100H);
    WriteByte(r, ASR(x, 8) MOD 100H);
    WriteByte(r, ASR(x, 16) MOD 100H);
    WriteByte(r, ASR(x, 24) MOD 100H)
  END WriteInt;

  PROCEDURE WriteNum*(VAR r: Rider; x: INTEGER);
  BEGIN
    WHILE (x < -40H) OR (x >= 40H) DO
      WriteByte(r, x MOD 80H + 80H); x := ASR(x, 7)
    END ;
    WriteByte(r, x MOD 80H)
  END WriteNum;

  PROCEDURE WriteString*(VAR r: Rider; x: ARRAY OF CHAR);
    VAR i: INTEGER;
  BEGIN i := 0;
    WHILE (i < LEN(x)) & (x[i] # 0X) DO Write(r, x[i]); INC(i) END ;
    Write(r, 0X)
  END WriteString;

  PROCEDURE WriteBuf*(f: File; addr: SYSTEM.ADDRESS; len: INTEGER): BOOLEAN;
    VAR rc: INTEGER; ok: BOOLEAN;
  BEGIN ok := FALSE;
    IF (f # NIL) & (f.fd >= 0) THEN
      rc := ORRT.FileWriteBuf(f.fd, addr, len);
      IF rc = 0 THEN
        IF f.curPos >= 0 THEN INC(f.curPos, len)
        ELSE f.curPos := ORRT.FileGetPos(f.fd)
        END ;
        IF f.curPos > f.len THEN f.len := f.curPos END ;
        ok := TRUE
      ELSE
        f.curPos := -1
      END
    END ;
    RETURN ok
  END WriteBuf;

BEGIN nPaths := 0; outDir[0] := 0X; outDirInvalid := FALSE
END Files.
