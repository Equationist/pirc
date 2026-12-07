IMPLEMENTATION MODULE FileUtil;

  IMPORT FileSystem;
  FROM FileSystem IMPORT File, Response, Lookup;
  IMPORT M2RT;

  CONST MaxPaths = 32;
        MaxPathLen = 255;

  TYPE PathStr = ARRAY [0..MaxPathLen] OF CHAR;

  VAR paths: ARRAY [0..MaxPaths-1] OF PathStr;
      nPaths: INTEGER;
      outDir: PathStr;

  PROCEDURE CopyStr(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i, srchi, dsthi: INTEGER;
  BEGIN
    srchi := HIGH(src);
    dsthi := HIGH(dst);
    i := 0;
    WHILE (i <= srchi) & (i <= dsthi) & (src[i] # 0C) DO
      dst[i] := src[i];
      INC(i);
    END;
    IF i <= dsthi THEN dst[i] := 0C END;
  END CopyStr;

  PROCEDURE JoinPath(dir, name: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i, j, dhi, nhi, dsthi: INTEGER;
  BEGIN
    dhi := HIGH(dir);
    nhi := HIGH(name);
    dsthi := HIGH(dst);
    i := 0;
    WHILE (i <= dhi) & (i < dsthi) & (dir[i] # 0C) DO
      dst[i] := dir[i];
      INC(i);
    END;
    IF (i > 0) & (dst[i - 1] # "/") & (i < dsthi) THEN
      dst[i] := "/";
      INC(i);
    END;
    j := 0;
    WHILE (j <= nhi) & (i < dsthi) & (name[j] # 0C) DO
      dst[i] := name[j];
      INC(i);
      INC(j);
    END;
    dst[i] := 0C;
  END JoinPath;

  PROCEDURE ClearSearchPaths;
  BEGIN
    nPaths := 0;
    outDir[0] := 0C;
  END ClearSearchPaths;

  PROCEDURE AddSearchPath(dir: ARRAY OF CHAR);
  BEGIN
    IF nPaths < MaxPaths THEN
      CopyStr(dir, paths[nPaths]);
      INC(nPaths);
    END;
  END AddSearchPath;

  PROCEDURE SetOutDir(dir: ARRAY OF CHAR);
  BEGIN
    CopyStr(dir, outDir);
  END SetOutDir;

  PROCEDURE MakeOutPath(name: ARRAY OF CHAR; VAR full: ARRAY OF CHAR);
  BEGIN
    IF outDir[0] # 0C THEN
      JoinPath(outDir, name, full);
    ELSE
      CopyStr(name, full);
    END;
  END MakeOutPath;

  PROCEDURE ExtLookup(VAR f: File; filename: ARRAY OF CHAR;
                      new: BOOLEAN; VAR ok: BOOLEAN);
    VAR i: INTEGER;
        cand: PathStr;
  BEGIN
    IF new THEN
      Lookup(f, filename, TRUE);
      ok := f.res = done;
      RETURN;
    END;
    IF M2RT.FileExists(filename) # 0 THEN
      Lookup(f, filename, FALSE);
      ok := f.res = done;
      RETURN;
    END;
    i := 0;
    WHILE i < nPaths DO
      JoinPath(paths[i], filename, cand);
      IF M2RT.FileExists(cand) # 0 THEN
        Lookup(f, cand, FALSE);
        ok := f.res = done;
        RETURN;
      END;
      INC(i);
    END;
    f.fd := -1;
    f.res := notdone;
    ok := FALSE;
  END ExtLookup;

  PROCEDURE GetPos(VAR f: File; VAR pos: LONGINT);
  BEGIN
    FileSystem.GetPos(f, pos);
  END GetPos;

  PROCEDURE SetPos(VAR f: File; pos: LONGINT);
  BEGIN
    FileSystem.SetPos(f, pos);
  END SetPos;

BEGIN
  nPaths := 0;
  outDir[0] := 0C;
END FileUtil.
