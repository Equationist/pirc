MODULE ORRT;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Runtime bridge interface backed by runtime/or_pir_rt.c *)
  IMPORT SYSTEM;

  PROCEDURE Halt*(code: INTEGER);
  BEGIN
  END Halt;

  PROCEDURE Trap*(trapno, pos: INTEGER);
  BEGIN
  END Trap;

  PROCEDURE ArgCount*(): INTEGER;
  BEGIN RETURN 0
  END ArgCount;

  PROCEDURE GetArg*(idx: INTEGER; VAR buf: ARRAY OF CHAR): INTEGER;
  BEGIN RETURN 0
  END GetArg;

  PROCEDURE Alloc*(size: INTEGER): SYSTEM.ADDRESS;
  BEGIN RETURN SYSTEM.VAL(SYSTEM.ADDRESS, 0)
  END Alloc;

  PROCEDURE Free*(p: SYSTEM.ADDRESS);
  BEGIN
  END Free;

  PROCEDURE WriteChar*(ch: CHAR);
  BEGIN
  END WriteChar;

  PROCEDURE WriteErrChar*(ch: CHAR);
  BEGIN
  END WriteErrChar;

  PROCEDURE WriteLn*;
  BEGIN
  END WriteLn;

  PROCEDURE WriteErrLn*;
  BEGIN
  END WriteErrLn;

  PROCEDURE WriteStr*(s: ARRAY OF CHAR);
  BEGIN
  END WriteStr;

  PROCEDURE WriteErrStr*(s: ARRAY OF CHAR);
  BEGIN
  END WriteErrStr;

  PROCEDURE WriteInt*(v, width: INTEGER);
  BEGIN
  END WriteInt;

  PROCEDURE WriteHex*(v: INTEGER);
  BEGIN
  END WriteHex;

  PROCEDURE WriteReal*(v: REAL; width: INTEGER);
  BEGIN
  END WriteReal;

  PROCEDURE WriteRealFix*(v: REAL; width, frac: INTEGER);
  BEGIN
  END WriteRealFix;

  PROCEDURE ReadChar*(VAR ch: CHAR): INTEGER;
  BEGIN RETURN 0
  END ReadChar;

  PROCEDURE ReadInt*(VAR v: INTEGER): INTEGER;
  BEGIN RETURN 0
  END ReadInt;

  PROCEDURE FileOpenRead*(name: ARRAY OF CHAR): INTEGER;
  BEGIN RETURN -1
  END FileOpenRead;

  PROCEDURE FileOpenWrite*(name: ARRAY OF CHAR): INTEGER;
  BEGIN RETURN -1
  END FileOpenWrite;

  PROCEDURE FileClose*(fd: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileClose;

  PROCEDURE FileDelete*(name: ARRAY OF CHAR): INTEGER;
  BEGIN RETURN -1
  END FileDelete;

  PROCEDURE FileReadByte*(fd: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileReadByte;

  PROCEDURE FileWriteByte*(fd, b: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileWriteByte;

  PROCEDURE FileWriteBuf*(fd: INTEGER; buf: SYSTEM.ADDRESS; len: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileWriteBuf;

  PROCEDURE FileGetPos*(fd: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileGetPos;

  PROCEDURE FileSetPos*(fd, pos: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileSetPos;

  PROCEDURE FileLength*(fd: INTEGER): INTEGER;
  BEGIN RETURN -1
  END FileLength;

  PROCEDURE FileExists*(name: ARRAY OF CHAR): INTEGER;
  BEGIN RETURN 0
  END FileExists;

  PROCEDURE FileRename*(oldn, newn: ARRAY OF CHAR): INTEGER;
  BEGIN RETURN -1
  END FileRename;

  PROCEDURE RealToBits*(r: REAL): INTEGER;
  BEGIN RETURN 0
  END RealToBits;

  PROCEDURE BitsToReal*(b: INTEGER): REAL;
  BEGIN RETURN 0.0
  END BitsToReal;

  PROCEDURE Sqrt*(x: REAL): REAL;
  BEGIN RETURN 0.0
  END Sqrt;

  PROCEDURE Sin*(x: REAL): REAL;
  BEGIN RETURN 0.0
  END Sin;

  PROCEDURE Cos*(x: REAL): REAL;
  BEGIN RETURN 0.0
  END Cos;

  PROCEDURE Exp*(x: REAL): REAL;
  BEGIN RETURN 0.0
  END Exp;

  PROCEDURE Ln*(x: REAL): REAL;
  BEGIN RETURN 0.0
  END Ln;

END ORRT.
