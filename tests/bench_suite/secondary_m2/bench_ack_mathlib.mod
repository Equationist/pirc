(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: Vrije Universiteit ACK Mathlib (BSD-3-Clause)
 *   Real 15-KB pure Modula-2 polynomial transcendental math library (Ceriel Jacobs 1988):
 *   longsqrt, longexp, longln, longsin, longcos, longtan, longarctan,
 *   longarcsin, longarccos, longsinh, longcosh, longtanh.
 *)
MODULE BenchAckMathlib;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM Mathlib IMPORT longsqrt, longexp, longln, longsin, longcos, longtan,
                    longarctan, longarcsin, longarccos, longsinh, longcosh, longtanh;

VAR
  round, i: INTEGER;
  x, u, acc: LONGREAL;
  chk: LONGINT;

BEGIN
  chk := 0;
  FOR round := 1 TO 70 DO
    acc := 0.0;
    FOR i := 1 TO 600 DO
      x := 0.05 + VAL (LONGREAL, i) * 0.004 + VAL (LONGREAL, round) * 0.001;
      u := 0.01 + VAL (LONGREAL, i MOD 75) * 0.01;
      acc := acc + longsqrt (x)
                 + longexp (u * 0.5)
                 + longln (1.0 + x)
                 + longsin (x)
                 + longcos (x)
                 + longtan (u)
                 + longarctan (x)
                 + longarcsin (u)
                 + longarccos (u)
                 + longsinh (u)
                 + longcosh (u)
                 + longtanh (x);
    END;
    chk := (chk + VAL (LONGINT, TRUNC (acc))) MOD 30000;
  END;

  IF chk < 0 THEN chk := -chk END;
  WriteString ("BENCH=m2_ack_mathlib CHK=");
  WriteInt (VAL (INTEGER, chk), 1);
  WriteLn;
END BenchAckMathlib.
