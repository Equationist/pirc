(* Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
   Cross-platform portability probe for Oberon-07 (o7-pir).
   Returns 42 on full pass, or 1..8 identifying the failing sub-check. *)
MODULE PortO7;

  TYPE
    Rec = RECORD
      tag:  BYTE;
      val:  INTEGER;
      flag: BOOLEAN;
      tail: INTEGER
    END;

    Item = RECORD
      k: INTEGER;
      c: BYTE
    END;

    ItemArr = ARRAY 4 OF Item;

    Pair = RECORD
      a, b: INTEGER;
      tag:  BYTE
    END;

  VAR
    gTab: ARRAY 4 OF INTEGER;
    gAcc: INTEGER;

  PROCEDURE MutateRec(VAR p: Rec);
  BEGIN
    IF (p.tag # 65) OR (p.val # 1193046) OR (~p.flag) OR (p.tail # -77777) THEN
      p.val := -1
    ELSE
      p.tag  := 88;
      p.val  := p.val + 1000;
      p.flag := FALSE;
      p.tail := p.tail - 223
    END
  END MutateRec;

  PROCEDURE SumItems(VAR arr: ItemArr): INTEGER;
    VAR i, total: INTEGER;
  BEGIN
    total := 0;
    FOR i := 0 TO 3 DO
      total := total + arr[i].k + arr[i].c
    END;
    RETURN total
  END SumItems;

  PROCEDURE Sum10(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9: INTEGER): INTEGER;
  BEGIN
    RETURN a0 * 1 + a1 * 2 + a2 * 3 + a3 * 4 + a4 * 5 +
           a5 * 6 + a6 * 7 + a7 * 8 + a8 * 9 + a9 * 10
  END Sum10;

  PROCEDURE ConsumePair(p: Pair): INTEGER;
    VAR q: Pair; res: INTEGER;
  BEGIN
    q := p;
    res := q.a + q.b * 2 + q.tag;
    q.a := 999;
    q.b := -999;
    q.tag := 99;
    RETURN res
  END ConsumePair;

  PROCEDURE RecMix(n, x: INTEGER): INTEGER;
    VAR a, b, c, sub, res: INTEGER;
  BEGIN
    IF n <= 0 THEN
      res := x
    ELSE
      a := x + n * 3;
      b := x - n * 2;
      c := Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
      sub := RecMix(n - 1, x + 1);
      res := sub + a * 2 - b + (c + 55)
    END;
    RETURN res
  END RecMix;

  PROCEDURE BumpGlobal(idx, delta: INTEGER);
  BEGIN
    gAcc := gAcc + gTab[idx] + delta;
    gTab[idx] := gTab[idx] + 1
  END BumpGlobal;

  PROCEDURE Dispatch(k: INTEGER): INTEGER;
    VAR r: INTEGER;
  BEGIN
    IF k = 0 THEN r := 3
    ELSIF k = 1 THEN r := 7
    ELSIF k = 2 THEN r := -5
    ELSIF k = 5 THEN r := 19
    ELSIF k = 10 THEN r := 31
    ELSE r := k * 2
    END;
    RETURN r
  END Dispatch;

  PROCEDURE CheckArith(ub: BYTE; nv, dv: INTEGER): INTEGER;
    VAR ok: INTEGER;
  BEGIN
    ok := 1;
    IF ub # 250 THEN ok := 0 END;
    (* Oberon-07 Euclidean DIV/MOD: -17 DIV 5 = -4, -17 MOD 5 = 3 *)
    IF (nv DIV dv # -4) OR (nv MOD dv # 3) THEN ok := 0 END;
    IF ASR(-16, 2) # -4 THEN ok := 0 END;
    RETURN ok
  END CheckArith;

  PROCEDURE PortTest*(): INTEGER;
    VAR
      r: Rec;
      items: ItemArr;
      p: Pair;
      i, k, sw, res: INTEGER;
  BEGIN
    res := 42;

    r.tag  := 65;
    r.val  := 1193046;
    r.flag := TRUE;
    r.tail := -77777;
    MutateRec(r);
    IF (r.tag # 88) OR (r.val # 1194046) OR r.flag OR (r.tail # -78000) THEN
      res := 1
    END;

    IF res = 42 THEN
      FOR i := 0 TO 3 DO
        items[i].k := (i + 1) * 1000;
        items[i].c := (i + 1) * 10
      END;
      IF SumItems(items) # 10100 THEN res := 2 END
    END;

    IF (res = 42) & (Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) # -55) THEN
      res := 3
    END;

    IF res = 42 THEN
      p.a := 100;
      p.b := -30;
      p.tag := 5;
      IF (ConsumePair(p) # 45) OR (p.a # 100) OR (p.b # -30) OR (p.tag # 5) THEN
        res := 4
      END
    END;

    IF (res = 42) & (RecMix(5, 10) # 195) THEN
      res := 5
    END;

    IF (res = 42) & (CheckArith(250, -17, 5) = 0) THEN
      res := 6
    END;

    IF res = 42 THEN
      gTab[0] := 11; gTab[1] := -22; gTab[2] := 33; gTab[3] := -44;
      gAcc := 100;
      BumpGlobal(0, 5);
      BumpGlobal(1, 10);
      BumpGlobal(3, 44);
      IF (gAcc # 104) OR (gTab[0] + gTab[1] + gTab[2] + gTab[3] # -19) THEN
        res := 7
      END
    END;

    IF res = 42 THEN
      sw := 0;
      FOR k := 0 TO 10 DO
        sw := sw + Dispatch(k)
      END;
      IF sw # 129 THEN res := 8 END
    END;

    RETURN res
  END PortTest;

END PortO7.
