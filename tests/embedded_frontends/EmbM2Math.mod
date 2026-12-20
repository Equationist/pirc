(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded Modula-2 (PIM4) MCU Benchmark: Vrije Universiteit ACK Mathlib (BSD-3-Clause)
 *   Zero-heap, zero-I/O bare-metal 15-KB pure Modula-2 polynomial transcendental
 *   math library (Ceriel Jacobs 1988).
 *)
IMPLEMENTATION MODULE EmbM2Math;

FROM Mathlib IMPORT longsqrt, longexp, longln, longsin, longcos, longtan,
                    longarctan, longarcsin, longarccos, longsinh, longcosh, longtanh;

PROCEDURE EmbRun (): LONGINT;
VAR
  round, i: INTEGER;
  x, u, acc: LONGREAL;
  s1, s2, q: LONGINT;
BEGIN
  s1 := 1D;
  s2 := 0D;
  FOR round := 1 TO 6 DO
    acc := 0.0;
    FOR i := 1 TO 32 DO
      x := 0.05 + FLOAT(i) * 0.04 + FLOAT(round) * 0.01;
      u := 0.02 + FLOAT(i MOD 25) * 0.025;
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
    q := LONG(TRUNC(acc * 10.0));
    IF q < 0D THEN q := -q END;
    s1 := (s1 + (q MOD 65521D)) MOD 65521D;
    s2 := (s2 + s1) MOD 32749D;
  END;
  RETURN s2 * 65536D + s1;
END EmbRun;

END EmbM2Math.
