MODULE Test16;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Regression tests for PAL migration (runtime/pir_os.h + runtime/pir_rt_bufio.h):
   - FileExists rejects directories (returns 0, not 1)
   - FileRename & FileDelete via __pir_os_path_*
   - Multi-buffer (> 4096B) read/write/seek/length via PirBufFile
   - Out formatting (WriteInt incl. INT_MIN & width, WriteHex, WriteReal, WriteRealFix)
*)
  IMPORT ORRT, Files, Out;

  VAR
    f: Files.File;
    r: Files.Rider;
    i, rc, len: INTEGER;
    b: BYTE;
    buf: ARRAY 5000 OF BYTE;
    ok: BOOLEAN;
BEGIN
  (* 1. FileExists must return 0 for directories and missing paths *)
  ASSERT(ORRT.FileExists("/tmp") = 0);
  ASSERT(ORRT.FileExists("/tmp/or_pir_test16_nonexistent_xyz.dat") = 0);
  Out.String("exists_dir=ok"); Out.Ln;

  (* 2. Large (> 4096B PirBufFile buffer) write, size, seek, read, mixed update *)
  f := Files.New("/tmp/or_pir_test16_a.dat");
  ASSERT(f # NIL);
  FOR i := 0 TO 4999 DO
    buf[i] := (i * 37 + 13) MOD 256
  END ;
  Files.Set(r, f, 0);
  FOR i := 0 TO 4999 DO
    Files.WriteByte(r, buf[i])
  END ;
  ASSERT(r.res = 0);
  len := Files.Length(f);
  ASSERT(len = 5000);

  (* Random seeks across buffer boundaries without closing *)
  Files.Set(r, f, 4095); Files.ReadByte(r, b); ASSERT(b = buf[4095]);
  Files.Set(r, f, 4096); Files.ReadByte(r, b); ASSERT(b = buf[4096]);
  Files.Set(r, f, 4999); Files.ReadByte(r, b); ASSERT(b = buf[4999]);
  Files.ReadByte(r, b); ASSERT(r.eof);

  (* Overwrite single byte across buffer boundary and verify *)
  Files.Set(r, f, 4096);
  Files.WriteByte(r, 99);
  ASSERT(r.res = 0);
  buf[4096] := 99;
  Files.Set(r, f, 0);
  ok := TRUE;
  FOR i := 0 TO 4999 DO
    Files.ReadByte(r, b);
    IF r.eof OR (b # buf[i]) THEN ok := FALSE END
  END ;
  ASSERT(ok);
  ASSERT(Files.Length(f) = 5000);
  Files.Register(f);
  Out.String("bufio_large=ok"); Out.Ln;

  (* 3. FileExists (regular file), FileRename, FileDelete *)
  ASSERT(ORRT.FileExists("/tmp/or_pir_test16_a.dat") = 1);
  rc := ORRT.FileRename("/tmp/or_pir_test16_a.dat", "/tmp/or_pir_test16_b.dat");
  ASSERT(rc = 0);
  ASSERT(ORRT.FileExists("/tmp/or_pir_test16_a.dat") = 0);
  ASSERT(ORRT.FileExists("/tmp/or_pir_test16_b.dat") = 1);
  ASSERT(ORRT.FileRename("/tmp/or_pir_test16_a.dat", "/tmp/or_pir_test16_c.dat") # 0);

  f := Files.Old("/tmp/or_pir_test16_b.dat");
  ASSERT(f # NIL);
  ASSERT(Files.Length(f) = 5000);
  Files.Set(r, f, 4096);
  Files.ReadByte(r, b);
  ASSERT(b = 99);
  Files.Close(f);

  rc := ORRT.FileDelete("/tmp/or_pir_test16_b.dat");
  ASSERT(rc = 0);
  ASSERT(ORRT.FileExists("/tmp/or_pir_test16_b.dat") = 0);
  ASSERT(ORRT.FileDelete("/tmp/or_pir_test16_b.dat") # 0);
  Out.String("rename_del=ok"); Out.Ln;

  (* 4. Out formatting via PirBufFile stdout *)
  Out.String("int=["); Out.Int(-2147483647 - 1, 13); Out.String("][");
  Out.Int(0, 3); Out.String("]["); Out.Int(42, 0); Out.String("]"); Out.Ln;
  Out.String("hex="); Out.Hex(01234ABCDH); Out.Ln;
  Out.String("real="); Out.Real(1.5, 0);
  Out.String(" fix=["); Out.RealFix(3.125, 7, 3); Out.String("]"); Out.Ln
END Test16.
