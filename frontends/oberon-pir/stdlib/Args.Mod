MODULE Args;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
  IMPORT ORRT;

  PROCEDURE Count*(): INTEGER;
  BEGIN RETURN ORRT.ArgCount()
  END Count;

  PROCEDURE Get*(idx: INTEGER; VAR buf: ARRAY OF CHAR): BOOLEAN;
  BEGIN RETURN ORRT.GetArg(idx, buf) >= 0
  END Get;

END Args.
