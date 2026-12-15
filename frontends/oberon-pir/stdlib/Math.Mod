MODULE Math;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Oakwood Guidelines standard Math module *)
  IMPORT ORRT;

  CONST pi* = 3.14159265;
        e*  = 2.71828183;

  PROCEDURE sqrt*(x: REAL): REAL;
  BEGIN RETURN ORRT.Sqrt(x)
  END sqrt;

  PROCEDURE sin*(x: REAL): REAL;
  BEGIN RETURN ORRT.Sin(x)
  END sin;

  PROCEDURE cos*(x: REAL): REAL;
  BEGIN RETURN ORRT.Cos(x)
  END cos;

  PROCEDURE exp*(x: REAL): REAL;
  BEGIN RETURN ORRT.Exp(x)
  END exp;

  PROCEDURE ln*(x: REAL): REAL;
  BEGIN RETURN ORRT.Ln(x)
  END ln;

END Math.
