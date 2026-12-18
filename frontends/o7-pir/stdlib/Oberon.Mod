MODULE Oberon;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Minimal Project Oberon compatibility shim for CLI diagnostics *)
  IMPORT Texts;

  VAR Log*: Texts.Text;

  PROCEDURE Collect*(count: INTEGER);
  BEGIN
  END Collect;

BEGIN NEW(Log); Log.len := 0
END Oberon.
