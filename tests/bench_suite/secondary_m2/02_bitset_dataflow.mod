(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 02: BITSET CFG Dataflow Liveness Solver
 *   Exercises Modula-2 BITSET union, difference, intersection,
 *   membership (IN), and fixed-point backward dataflow iteration over 256 CFG blocks
 *   and 128 virtual registers (8 x 16-bit BITSET words per block).
 *)
MODULE BenchBitsetDataflow;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  NBLK  = 256;
  NW    = 8;     (* 8 * 16 = 128 virtual registers *)

TYPE
  WordVec = ARRAY [0..NW-1] OF BITSET;
  Block = RECORD
    useSet, defSet, liveIn, liveOut: WordVec;
    succ0, succ1: INTEGER;
  END;

VAR
  cfg: ARRAY [0..NBLK-1] OF Block;
  rep, b, w, iters: INTEGER;
  bit: CARDINAL;
  changed: BOOLEAN;
  newIn, newOut: BITSET;
  chk: LONGINT;

PROCEDURE InitCFG(seed: LONGINT);
VAR i, k: INTEGER;
    r: CARDINAL;
BEGIN
  FOR i := 0 TO NBLK - 1 DO
    FOR k := 0 TO NW - 1 DO
      cfg[i].useSet[k]  := {};
      cfg[i].defSet[k]  := {};
      cfg[i].liveIn[k]  := {};
      cfg[i].liveOut[k] := {};
    END;
    FOR k := 0 TO 3 DO
      seed := (seed * 16807 + 12345) MOD 65521;
      r := VAL(CARDINAL, seed MOD 128);
      INCL(cfg[i].useSet[r DIV 16], r MOD 16);
      seed := (seed * 16807 + 12345) MOD 65521;
      r := VAL(CARDINAL, seed MOD 128);
      INCL(cfg[i].defSet[r DIV 16], r MOD 16);
    END;
    IF i < NBLK - 1 THEN
      cfg[i].succ0 := i + 1;
    ELSE
      cfg[i].succ0 := -1;
    END;
    IF (i MOD 7 = 0) AND (i >= 5) THEN
      cfg[i].succ1 := i - 5; (* back-edge loop *)
    ELSIF (i MOD 5 = 0) AND (i + 3 < NBLK) THEN
      cfg[i].succ1 := i + 3; (* diamond branch *)
    ELSE
      cfg[i].succ1 := -1;
    END;
  END;
END InitCFG;

BEGIN
  chk := 0;
  FOR rep := 1 TO 450 DO
    InitCFG(VAL(LONGINT, rep) * 97 + 13);
    iters := 0;
    REPEAT
      changed := FALSE;
      INC(iters);
      FOR b := NBLK - 1 TO 0 BY -1 DO
        FOR w := 0 TO NW - 1 DO
          newOut := {};
          IF cfg[b].succ0 >= 0 THEN
            newOut := newOut + cfg[cfg[b].succ0].liveIn[w];
          END;
          IF cfg[b].succ1 >= 0 THEN
            newOut := newOut + cfg[cfg[b].succ1].liveIn[w];
          END;
          newIn := cfg[b].useSet[w] + (newOut - cfg[b].defSet[w]);
          IF (newOut # cfg[b].liveOut[w]) OR (newIn # cfg[b].liveIn[w]) THEN
            cfg[b].liveOut[w] := newOut;
            cfg[b].liveIn[w]  := newIn;
            changed := TRUE;
          END;
        END;
      END;
    UNTIL (NOT changed) OR (iters >= 64);

    FOR b := 0 TO NBLK - 1 BY 8 DO
      FOR w := 0 TO NW - 1 DO
        FOR bit := 0 TO 15 DO
          IF bit IN cfg[b].liveIn[w] THEN
            chk := (chk + VAL(LONGINT, b + w * 17) + VAL(LONGINT, bit)) MOD 10000007;
          END;
        END;
      END;
    END;
  END;
  WriteString("BENCH=m2_bitset CHK=");
  WriteInt(VAL(INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchBitsetDataflow.
