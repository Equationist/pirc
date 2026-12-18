IMPLEMENTATION MODULE FileUtil;

  IMPORT FileSystem;
  FROM FileSystem IMPORT File, Response, Lookup;
  IMPORT M2RT;

  CONST MaxPaths = 24;
        MaxPathLen = 1023;

  TYPE PathStr = ARRAY [0..MaxPathLen] OF CHAR;

  VAR paths: ARRAY [0..MaxPaths-1] OF PathStr;
      nPaths: INTEGER;
      outDir: PathStr;

  PROCEDURE CopyStr(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i, hi1, hi2: LONGINT;
  BEGIN
    hi1 := LONG(HIGH(src));
    hi2 := LONG(HIGH(dst));
    i := 0D;
    WHILE (i <= hi1) & (i <= hi2) & (src[i] # 0C) DO
      dst[i] := src[i];
      INC(i);
    END;
    IF i <= hi2 THEN dst[i] := 0C END;
  END CopyStr;

  PROCEDURE IsSep(ch: CHAR): BOOLEAN;
  BEGIN
    RETURN (ch = "/") OR (ch = "\")
  END IsSep;

  PROCEDURE IsDriveLetter(ch: CHAR): BOOLEAN;
  BEGIN
    RETURN ((ch >= "A") & (ch <= "Z")) OR ((ch >= "a") & (ch <= "z"))
  END IsDriveLetter;

  PROCEDURE IsAbsPath(p: ARRAY OF CHAR): BOOLEAN;
    VAR hi: LONGINT;
  BEGIN
    hi := LONG(HIGH(p));
    IF (hi < 0D) OR (p[0] = 0C) THEN RETURN FALSE END;
    IF IsSep(p[0]) THEN RETURN TRUE END;
    IF (hi >= 1D) & IsDriveLetter(p[0]) & (p[1] = ":") THEN
      RETURN TRUE
    END;
    RETURN FALSE
  END IsAbsPath;

  PROCEDURE JoinPath(dir, name: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR): BOOLEAN;
    VAR i, j, dhi, nhi, dsthi: LONGINT;
        ok, hasBackslash, hasSlash: BOOLEAN;
        sep: CHAR;
  BEGIN
    dhi := LONG(HIGH(dir));
    nhi := LONG(HIGH(name));
    dsthi := LONG(HIGH(dst));
    ok := TRUE;
    hasBackslash := FALSE;
    hasSlash := FALSE;
    i := 0D;
    WHILE (i <= dhi) & (i < dsthi) & (dir[i] # 0C) DO
      dst[i] := dir[i];
      IF dir[i] = "\" THEN hasBackslash := TRUE
      ELSIF dir[i] = "/" THEN hasSlash := TRUE
      END;
      INC(i);
    END;
    IF (i <= dhi) & (dir[i] # 0C) THEN ok := FALSE END;
    IF ok & (i > 0D) & (NOT IsSep(dst[i - 1D])) THEN
      IF hasBackslash & (NOT hasSlash) THEN sep := "\" ELSE sep := "/" END;
      IF i < dsthi THEN
        dst[i] := sep;
        INC(i);
      ELSE
        ok := FALSE;
      END;
    END;
    IF ok THEN
      j := 0D;
      WHILE (j <= nhi) & (i < dsthi) & (name[j] # 0C) DO
        dst[i] := name[j];
        INC(i);
        INC(j);
      END;
      IF (j <= nhi) & (name[j] # 0C) THEN ok := FALSE END;
    END;
    IF i <= dsthi THEN dst[i] := 0C END;
    RETURN ok;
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
    VAR joined: BOOLEAN;
  BEGIN
    IF (outDir[0] # 0C) & (NOT IsAbsPath(name)) THEN
      joined := JoinPath(outDir, name, full);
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
    IF NOT IsAbsPath(filename) THEN
      i := 0;
      WHILE i < nPaths DO
        IF JoinPath(paths[i], filename, cand) THEN
          IF M2RT.FileExists(cand) # 0 THEN
            Lookup(f, cand, FALSE);
            ok := f.res = done;
            RETURN;
          END;
        END;
        INC(i);
      END;
    END;
    f.fd := 0;
    f.eof := FALSE;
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
