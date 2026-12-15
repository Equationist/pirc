MODULE Out;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Oakwood Guidelines standard Out module *)
  IMPORT ORRT;

  PROCEDURE Open*;
  BEGIN
  END Open;

  PROCEDURE Char*(ch: CHAR);
  BEGIN ORRT.WriteChar(ch)
  END Char;

  PROCEDURE String*(s: ARRAY OF CHAR);
  BEGIN ORRT.WriteStr(s)
  END String;

  PROCEDURE Int*(i, n: INTEGER);
  BEGIN ORRT.WriteInt(i, n)
  END Int;

  PROCEDURE Hex*(i: INTEGER);
  BEGIN ORRT.WriteHex(i)
  END Hex;

  PROCEDURE Real*(x: REAL; n: INTEGER);
  BEGIN ORRT.WriteReal(x, n)
  END Real;

  PROCEDURE RealFix*(x: REAL; n, k: INTEGER);
  BEGIN ORRT.WriteRealFix(x, n, k)
  END RealFix;

  PROCEDURE Ln*;
  BEGIN ORRT.WriteLn
  END Ln;

END Out.
