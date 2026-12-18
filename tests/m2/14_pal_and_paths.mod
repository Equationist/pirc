MODULE Test14;
  FROM SYSTEM IMPORT ADR, VAL;
  FROM InOut IMPORT WriteString, WriteLn;
  IMPORT FileUtil, M2RT;

  VAR
    buf, out, envv, tmpPath: ARRAY [0..255] OF CHAR;
    n, fd, b0, b1, b2, rc0, rc5: INTEGER;
    pos: LONGINT;
    ch: CHAR;
    okPath, okFile, okEnv, okBusy: BOOLEAN;

  PROCEDURE StrEq(a, b: ARRAY OF CHAR): BOOLEAN;
    VAR i: INTEGER;
  BEGIN
    i := 0;
    WHILE (i <= HIGH(a)) & (i <= HIGH(b)) & (a[i] = b[i]) & (a[i] # 0C) DO
      INC(i);
    END;
    IF (i <= HIGH(a)) & (a[i] # 0C) THEN RETURN FALSE END;
    IF (i <= HIGH(b)) & (b[i] # 0C) THEN RETURN FALSE END;
    RETURN TRUE
  END StrEq;

BEGIN
  (* 1. Portable 64-bit integer/hex/real formatting via PAL PirBufFile *)
  WriteString("fmt=");
  M2RT.WriteInt(-2147483647D - 1D, 0); WriteString(",");
  M2RT.WriteInt(42D, 4); WriteString(",");
  M2RT.WriteCard(-1D, 0); WriteString(",");
  M2RT.WriteHex(-559038737D, 0); WriteString(","); (* 0xDEADBEEF *)
  M2RT.WriteReal(3.5D0, 5);
  WriteLn;

  (* 2. PAL GetEnv *)
  okEnv := TRUE;
  n := M2RT.GetEnv("M2_PAL_TEST_ENV", envv);
  IF (n # 9) OR (NOT StrEq(envv, "hello_pal")) THEN okEnv := FALSE END;
  n := M2RT.GetEnv("M2_PAL_TEST_UNSET_99999", envv);
  IF n # -1 THEN okEnv := FALSE END;
  IF okEnv THEN WriteString("env=ok") ELSE WriteString("env=FAIL") END;
  WriteLn;

  (* 3. PAL File I/O: open/write/seek/tell/read/exists/dir-reject/delete *)
  okFile := TRUE;
  IF M2RT.GetEnv("M2_PAL_TMP_FILE", tmpPath) <= 0 THEN okFile := FALSE END;
  IF M2RT.FileExists(".") # 0 THEN okFile := FALSE END;
  IF M2RT.FileOpenRead(".") >= 0 THEN okFile := FALSE END;

  fd := M2RT.FileOpenWrite(tmpPath);
  IF fd <= 0 THEN okFile := FALSE END;
  IF okFile THEN
    buf := "ABCDEF";
    IF M2RT.FileWriteBuf(fd, ADR(buf), 6D) # 0 THEN okFile := FALSE END;
    IF M2RT.FileWriteByte(fd, ORD("G")) # 0 THEN okFile := FALSE END;
    pos := M2RT.FileGetPos(fd);
    IF pos # 7D THEN okFile := FALSE END;
    IF M2RT.FileClose(fd) # 0 THEN okFile := FALSE END;
  END;

  IF M2RT.FileExists(tmpPath) # 1 THEN okFile := FALSE END;
  fd := M2RT.FileOpenRead(tmpPath);
  IF fd <= 0 THEN okFile := FALSE END;
  IF okFile THEN
    b0 := M2RT.FileReadByte(fd);
    IF b0 # ORD("A") THEN okFile := FALSE END;
    IF M2RT.FileSetPos(fd, 5D) # 0 THEN okFile := FALSE END;
    IF M2RT.FileGetPos(fd) # 5D THEN okFile := FALSE END;
    b1 := M2RT.FileReadByte(fd);
    b2 := M2RT.FileReadByte(fd);
    IF (b1 # ORD("F")) OR (b2 # ORD("G")) THEN okFile := FALSE END;
    IF M2RT.FileReadByte(fd) # -1 THEN okFile := FALSE END;
    IF M2RT.FileDelete(fd) # 0 THEN okFile := FALSE END;
  END;
  IF M2RT.FileExists(tmpPath) # 0 THEN okFile := FALSE END;
  IF okFile THEN WriteString("file=ok") ELSE WriteString("file=FAIL") END;
  WriteLn;

  (* 4. PAL RunCmd via __pir_os_shell *)
  rc0 := M2RT.RunCmd("true");
  rc5 := M2RT.RunCmd("exit 5");
  IF (rc0 = 0) & (rc5 = 5) THEN WriteString("runcmd=ok") ELSE WriteString("runcmd=FAIL") END;
  WriteLn;

  (* 5. PAL BusyReadChar via __pir_os_fd_poll_read + PirBufFile stdin *)
  okBusy := TRUE;
  IF (M2RT.BusyReadChar(ch) # 1) OR (ch # "Z") THEN okBusy := FALSE END;
  IF (M2RT.BusyReadChar(ch) # 1) OR (ch # "!") THEN okBusy := FALSE END;
  IF okBusy THEN WriteString("busy=ok") ELSE WriteString("busy=FAIL") END;
  WriteLn;

  (* 6. FileUtil cross-OS path handling (POSIX '/', Windows '\', drive letters) *)
  okPath := TRUE;
  FileUtil.SetOutDir("/tmp/out");
  FileUtil.MakeOutPath("Foo.pir", out);
  IF NOT StrEq(out, "/tmp/out/Foo.pir") THEN okPath := FALSE END;

  FileUtil.SetOutDir("/tmp/out/");
  FileUtil.MakeOutPath("Foo.pir", out);
  IF NOT StrEq(out, "/tmp/out/Foo.pir") THEN okPath := FALSE END;

  FileUtil.SetOutDir("C:\work\out");
  FileUtil.MakeOutPath("Foo.pir", out);
  IF NOT StrEq(out, "C:\work\out\Foo.pir") THEN okPath := FALSE END;

  FileUtil.SetOutDir("C:\work\out\");
  FileUtil.MakeOutPath("Foo.pir", out);
  IF NOT StrEq(out, "C:\work\out\Foo.pir") THEN okPath := FALSE END;

  FileUtil.SetOutDir("/tmp/out");
  FileUtil.MakeOutPath("/abs/Foo.pir", out);
  IF NOT StrEq(out, "/abs/Foo.pir") THEN okPath := FALSE END;

  FileUtil.MakeOutPath("\win\Foo.pir", out);
  IF NOT StrEq(out, "\win\Foo.pir") THEN okPath := FALSE END;

  FileUtil.MakeOutPath("C:\win\Foo.pir", out);
  IF NOT StrEq(out, "C:\win\Foo.pir") THEN okPath := FALSE END;

  FileUtil.MakeOutPath("d:/win/Foo.pir", out);
  IF NOT StrEq(out, "d:/win/Foo.pir") THEN okPath := FALSE END;

  IF okPath THEN WriteString("paths=ok") ELSE WriteString("paths=FAIL") END;
  WriteLn;
END Test14.
