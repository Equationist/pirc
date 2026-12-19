(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 04: ETH NumLib-Style Dense LU + Radix-2 FFT
 *   Exercises floating-point REAL arithmetic, open array parameters (ARRAY OF REAL),
 *   matrix elimination with partial pivoting, and iterative Cooley-Tukey FFT.
 *)
MODULE BenchNumLib;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  NMAT = 80;
  NFFT = 512;

VAR
  a: ARRAY [0..NMAT*NMAT-1] OF REAL;
  b: ARRAY [0..NMAT-1] OF REAL;
  re, im: ARRAY [0..NFFT-1] OF REAL;
  rep, i, j: INTEGER;
  acc: REAL;

PROCEDURE SinApprox(x: REAL): REAL;
VAR x2, term, sum: REAL;
    k: INTEGER;
BEGIN
  (* Reduce x into [-pi, pi] using 2*pi = 6.2831853 *)
  WHILE x > 3.14159265 DO x := x - 6.2831853 END;
  WHILE x < -3.14159265 DO x := x + 6.2831853 END;
  x2 := x * x;
  term := x;
  sum := x;
  FOR k := 1 TO 6 DO
    term := -term * x2 / FLOAT(2 * k * (2 * k + 1));
    sum := sum + term;
  END;
  RETURN sum;
END SinApprox;

PROCEDURE CosApprox(x: REAL): REAL;
BEGIN
  RETURN SinApprox(x + 1.57079632);
END CosApprox;

PROCEDURE LUSolve(VAR m: ARRAY OF REAL; VAR rhs: ARRAY OF REAL; n: INTEGER);
VAR k, i, j, piv: INTEGER;
    maxV, v, fac, t: REAL;
BEGIN
  FOR k := 0 TO n - 2 DO
    piv := k;
    maxV := ABS(m[k * n + k]);
    FOR i := k + 1 TO n - 1 DO
      v := ABS(m[i * n + k]);
      IF v > maxV THEN maxV := v; piv := i END;
    END;
    IF piv # k THEN
      FOR j := 0 TO n - 1 DO
        t := m[k * n + j]; m[k * n + j] := m[piv * n + j]; m[piv * n + j] := t;
      END;
      t := rhs[k]; rhs[k] := rhs[piv]; rhs[piv] := t;
    END;
    FOR i := k + 1 TO n - 1 DO
      fac := m[i * n + k] / m[k * n + k];
      m[i * n + k] := fac;
      FOR j := k + 1 TO n - 1 DO
        m[i * n + j] := m[i * n + j] - fac * m[k * n + j];
      END;
    END;
  END;
  FOR i := 1 TO n - 1 DO
    t := rhs[i];
    FOR j := 0 TO i - 1 DO t := t - m[i * n + j] * rhs[j] END;
    rhs[i] := t;
  END;
  FOR i := n - 1 TO 0 BY -1 DO
    t := rhs[i];
    FOR j := i + 1 TO n - 1 DO t := t - m[i * n + j] * rhs[j] END;
    rhs[i] := t / m[i * n + i];
  END;
END LUSolve;

PROCEDURE Radix2FFT(VAR xr, xi: ARRAY OF REAL; n: INTEGER);
VAR i, j, bit, len, half, k: INTEGER;
    t, ang, wLenR, wLenI, wR, wI, uR, uI, vR, vI, nwR: REAL;
BEGIN
  j := 0;
  FOR i := 1 TO n - 1 DO
    bit := n DIV 2;
    WHILE j >= bit DO j := j - bit; bit := bit DIV 2 END;
    j := j + bit;
    IF i < j THEN
      t := xr[i]; xr[i] := xr[j]; xr[j] := t;
      t := xi[i]; xi[i] := xi[j]; xi[j] := t;
    END;
  END;
  len := 2;
  WHILE len <= n DO
    half := len DIV 2;
    ang := -6.2831853 / FLOAT(len);
    wLenR := CosApprox(ang);
    wLenI := SinApprox(ang);
    i := 0;
    WHILE i < n DO
      wR := 1.0; wI := 0.0;
      FOR k := 0 TO half - 1 DO
        uR := xr[i + k]; uI := xi[i + k];
        vR := xr[i + k + half] * wR - xi[i + k + half] * wI;
        vI := xr[i + k + half] * wI + xi[i + k + half] * wR;
        xr[i + k] := uR + vR;
        xi[i + k] := uI + vI;
        xr[i + k + half] := uR - vR;
        xi[i + k + half] := uI - vI;
        nwR := wR * wLenR - wI * wLenI;
        wI  := wR * wLenI + wI * wLenR;
        wR  := nwR;
      END;
      i := i + len;
    END;
    len := len * 2;
  END;
END Radix2FFT;

BEGIN
  acc := 0.0;
  FOR rep := 1 TO 50 DO
    FOR i := 0 TO NMAT - 1 DO
      FOR j := 0 TO NMAT - 1 DO
        a[i * NMAT + j] := FLOAT(((i * 13 + j * 7 + rep) MOD 97) - 48) / 100.0;
        IF i = j THEN a[i * NMAT + j] := a[i * NMAT + j] + 12.0 END;
      END;
      b[i] := FLOAT(i + 1) * 0.05;
    END;
    LUSolve(a, b, NMAT);
    FOR i := 0 TO NMAT - 1 DO acc := acc + b[i] END;

    FOR i := 0 TO NFFT - 1 DO
      re[i] := FLOAT((i * 7 + rep) MOD 31 - 15) * 0.05;
      im[i] := FLOAT((i * 11) MOD 23 - 11) * 0.05;
    END;
    FOR j := 1 TO 6 DO
      Radix2FFT(re, im, NFFT);
      FOR i := 0 TO NFFT - 1 DO
        re[i] := re[i] / FLOAT(NFFT);
        im[i] := im[i] / FLOAT(NFFT);
      END;
    END;
    acc := acc + re[0] + im[1];
  END;
  WriteString("BENCH=m2_numlib CHK=");
  WriteInt(TRUNC(acc * 10.0) MOD 30000, 1);
  WriteLn;
END BenchNumLib.
