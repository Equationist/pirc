MODULE Files;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Portable Project Oberon Files implementation backed by ORRT *)
  IMPORT SYSTEM, ORRT;

  CONST MaxPaths = 32;
        PathLen  = 256;

  TYPE
    PathStr = ARRAY PathLen OF CHAR;
    File* = POINTER TO FileDesc;
    FileDesc* = RECORD
      fd: INTEGER;
      len: INTEGER;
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

  PROCEDURE CopyStr(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i, lim: INTEGER;
  BEGIN i := 0; lim := LEN(dst) - 1;
    WHILE (i < LEN(src)) & (i < lim) & (src[i] # 0X) DO
      dst[i] := src[i]; INC(i)
    END ;
    IF lim >= 0 THEN dst[i] := 0X END
  END CopyStr;

  PROCEDURE HasSlash(s: ARRAY OF CHAR): BOOLEAN;
    VAR i: INTEGER; res: BOOLEAN;
  BEGIN i := 0; res := FALSE;
    WHILE (i < LEN(s)) & (s[i] # 0X) DO
      IF s[i] = "/" THEN res := TRUE END ;
      INC(i)
    END ;
    RETURN res
  END HasSlash;

  PROCEDURE JoinPath(dir, name: ARRAY OF CHAR; VAR out: ARRAY OF CHAR);
    VAR i, j, lim: INTEGER;
  BEGIN i := 0; lim := LEN(out) - 1;
    WHILE (i < LEN(dir)) & (i < lim) & (dir[i] # 0X) DO
      out[i] := dir[i]; INC(i)
    END ;
    IF (i > 0) & (out[i - 1] # "/") & (i < lim) THEN
      out[i] := "/"; INC(i)
    END ;
    j := 0;
    WHILE (j < LEN(name)) & (i < lim) & (name[j] # 0X) DO
      out[i] := name[j]; INC(i); INC(j)
    END ;
    IF lim >= 0 THEN out[i] := 0X END
  END JoinPath;

  PROCEDURE ClearSearchPaths*;
  BEGIN nPaths := 0
  END ClearSearchPaths;

  PROCEDURE AddSearchPath*(dir: ARRAY OF CHAR);
  BEGIN
    IF nPaths < MaxPaths THEN
      CopyStr(dir, searchPaths[nPaths]);
      INC(nPaths)
    END
  END AddSearchPath;

  PROCEDURE SetOutDir*(dir: ARRAY OF CHAR);
  BEGIN CopyStr(dir, outDir)
  END SetOutDir;

  PROCEDURE Old*(name: ARRAY OF CHAR): File;
    VAR f: File; fd, i: INTEGER; full: PathStr;
  BEGIN f := NIL; fd := -1;
    IF HasSlash(name) THEN
      fd := ORRT.FileOpenRead(name);
      CopyStr(name, full)
    ELSE
      IF outDir[0] # 0X THEN
        JoinPath(outDir, name, full);
        fd := ORRT.FileOpenRead(full)
      END ;
      i := 0;
      WHILE (fd < 0) & (i < nPaths) DO
        JoinPath(searchPaths[i], name, full);
        fd := ORRT.FileOpenRead(full);
        INC(i)
      END ;
      IF fd < 0 THEN
        CopyStr(name, full);
        fd := ORRT.FileOpenRead(full)
      END
    END ;
    IF fd >= 0 THEN
      NEW(f); f.fd := fd; f.len := ORRT.FileLength(fd);
      CopyStr(full, f.name); f.isNew := FALSE
    END ;
    RETURN f
  END Old;

  PROCEDURE New*(name: ARRAY OF CHAR): File;
    VAR f: File; fd: INTEGER; full: PathStr;
  BEGIN f := NIL;
    IF (~HasSlash(name)) & (outDir[0] # 0X) THEN
      JoinPath(outDir, name, full)
    ELSE
      CopyStr(name, full)
    END ;
    fd := ORRT.FileOpenWrite(full);
    IF fd >= 0 THEN
      NEW(f); f.fd := fd; f.len := 0;
      CopyStr(full, f.name); f.isNew := TRUE
    END ;
    RETURN f
  END New;

  PROCEDURE NewDirect*(name: ARRAY OF CHAR): File;
    VAR f: File; fd: INTEGER;
  BEGIN f := NIL;
    fd := ORRT.FileOpenWrite(name);
    IF fd >= 0 THEN
      NEW(f); f.fd := fd; f.len := 0;
      CopyStr(name, f.name); f.isNew := TRUE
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
    IF (f # NIL) & (f.fd >= 0) THEN n := ORRT.FileLength(f.fd); f.len := n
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
      rc := ORRT.FileSetPos(f.fd, pos)
    END
  END Set;

  PROCEDURE ReadByte*(VAR r: Rider; VAR x: BYTE);
    VAR b: INTEGER;
  BEGIN
    IF (r.f # NIL) & (r.f.fd >= 0) THEN
      b := ORRT.FileReadByte(r.f.fd);
      IF b < 0 THEN r.eof := TRUE; x := 0
      ELSE x := b; INC(r.pos)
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
    IF (r.f # NIL) & (r.f.fd >= 0) THEN
      rc := ORRT.FileWriteByte(r.f.fd, x);
      INC(r.pos);
      IF r.pos > r.f.len THEN r.f.len := r.pos END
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
    VAR i: INTEGER; ch: CHAR;
  BEGIN i := 0;
    REPEAT ch := x[i]; Write(r, ch); INC(i) UNTIL (ch = 0X) OR (i >= LEN(x));
    IF ch # 0X THEN Write(r, 0X) END
  END WriteString;

  PROCEDURE WriteBuf*(f: File; addr: SYSTEM.ADDRESS; len: INTEGER);
    VAR rc: INTEGER;
  BEGIN
    IF (f # NIL) & (f.fd >= 0) & (len > 0) THEN
      rc := ORRT.FileWriteBuf(f.fd, addr, len);
      INC(f.len, len)
    END
  END WriteBuf;

BEGIN nPaths := 0; outDir[0] := 0X
END Files.
