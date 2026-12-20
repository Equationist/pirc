(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: Vrije Universiteit ACK Strings + Conversions (BSD-3-Clause)
 *   Real PIM Modula-2 string manipulation (Assign, Insert, Delete, Pos, Copy,
 *   Concat, CompareStr) paired with decimal/hex/octal formatting (Conversions).
 *)
MODULE BenchAckStringsConv;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM Strings IMPORT Assign, Insert, Delete, Pos, Copy, Concat, Length, CompareStr;
FROM Conversions IMPORT ConvertInteger, ConvertCardinal, ConvertHex, ConvertOctal;

VAR
  s1, s2, s3, numBuf: ARRAY [0 .. 127] OF CHAR;
  round, i: INTEGER;
  p, ln: CARDINAL;
  cmp: INTEGER;
  chk: LONGINT;

BEGIN
  chk := 0;
  FOR round := 1 TO 3200 DO
    Assign ("pirc-modula2-benchmark-token", s1);
    ConvertInteger (VAL (INTEGER, (VAL (LONGINT, round) * 17) MOD 20000 - 10000), 8, numBuf);
    Concat (s1, "::", s2);
    Concat (s2, numBuf, s1);

    ConvertHex (VAL (CARDINAL, (VAL (LONGINT, round) * 313 + 7) MOD 30000), 8, numBuf);
    Insert (numBuf, s1, 5);

    ConvertOctal (VAL (CARDINAL, (VAL (LONGINT, round) * 19 + 3) MOD 30000), 8, numBuf);
    Insert (numBuf, s1, 14);

    p := Pos ("token", s1);
    IF p <= HIGH (s1) THEN
      Delete (s1, p, 3);
    END;

    Copy (s1, 4, 24, s3);
    ConvertCardinal (VAL (CARDINAL, Length (s1)), 4, numBuf);
    Concat (s3, numBuf, s2);

    cmp := CompareStr (s1, s2);
    ln := Length (s2);
    FOR i := 0 TO VAL (INTEGER, ln) - 1 DO
      chk := (chk * 31 + VAL (LONGINT, ORD (s2[VAL (CARDINAL, i)]))) MOD 10000007;
    END;
    chk := (chk + VAL (LONGINT, p) + VAL (LONGINT, cmp + 2)) MOD 10000007;
  END;

  WriteString ("BENCH=m2_ack_strings_conv CHK=");
  WriteInt (VAL (INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchAckStringsConv.
