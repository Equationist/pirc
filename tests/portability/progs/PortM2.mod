(* Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
   Cross-platform portability probe for Modula-2 (m2-pir).
   Returns 42 on full pass, or 1..8 identifying the failing sub-check. *)
IMPLEMENTATION MODULE PortM2;

  TYPE
    Rec = RECORD
      tag:  CHAR;
      val:  LONGINT;
      half: INTEGER;
      flag: BOOLEAN;
      tail: LONGINT;
    END;

    Item = RECORD
      k: LONGINT;
      c: CHAR;
    END;

    ItemArr = ARRAY [0..3] OF Item;

    Pair = RECORD
      a:   LONGINT;
      b:   LONGINT;
      tag: CHAR;
    END;

  VAR
    gTab: ARRAY [0..3] OF LONGINT;
    gAcc: LONGINT;

  PROCEDURE MutateRec(VAR p: Rec);
  BEGIN
    IF (ORD(p.tag) # 65) OR (p.val # 1193046D) OR (p.half # -321) OR
       (NOT p.flag) OR (p.tail # -77777D) THEN
      p.val := -1D;
      RETURN;
    END;
    p.tag  := CHR(88);
    p.val  := p.val + 1000D;
    p.half := 456;
    p.flag := FALSE;
    p.tail := p.tail - 223D;
  END MutateRec;

  PROCEDURE SumItems(VAR arr: ItemArr): LONGINT;
    VAR i: INTEGER; total: LONGINT;
  BEGIN
    total := 0D;
    FOR i := 0 TO 3 DO
      total := total + arr[i].k + LONG(INTEGER(ORD(arr[i].c)));
    END;
    RETURN total;
  END SumItems;

  PROCEDURE Sum10(a0: INTEGER; a1: LONGINT; a2: INTEGER; a3: LONGINT; a4: INTEGER;
                  a5: LONGINT; a6: INTEGER; a7: LONGINT; a8: INTEGER; a9: LONGINT): LONGINT;
  BEGIN
    RETURN LONG(a0) * 1D + a1 * 2D + LONG(a2) * 3D + a3 * 4D + LONG(a4) * 5D +
           a5 * 6D + LONG(a6) * 7D + a7 * 8D + LONG(a8) * 9D + a9 * 10D;
  END Sum10;

  PROCEDURE ConsumePair(p: Pair): LONGINT;
    VAR res: LONGINT;
  BEGIN
    res := p.a + p.b * 2D + LONG(INTEGER(ORD(p.tag)));
    (* Mutate value parameter to test caller copy isolation *)
    p.a := 999D;
    p.b := -999D;
    p.tag := CHR(99);
    RETURN res;
  END ConsumePair;

  PROCEDURE RecMix(n, x: LONGINT): LONGINT;
    VAR a, b, c, sub: LONGINT;
  BEGIN
    IF n <= 0D THEN RETURN x END;
    a := x + n * 3D;
    b := x - n * 2D;
    c := Sum10(1, -2D, 3, -4D, 5, -6D, 7, -8D, 9, -10D);
    sub := RecMix(n - 1D, x + 1D);
    RETURN sub + a * 2D - b + (c + 55D);
  END RecMix;

  PROCEDURE BumpGlobal(idx: INTEGER; delta: LONGINT);
  BEGIN
    gAcc := gAcc + gTab[idx] + delta;
    gTab[idx] := gTab[idx] + 1D;
  END BumpGlobal;

  PROCEDURE Dispatch(k: INTEGER): LONGINT;
  BEGIN
    CASE k OF
      0:  RETURN 3D
    | 1:  RETURN 7D
    | 2:  RETURN -5D
    | 5:  RETURN 19D
    | 10: RETURN 31D
    ELSE
      RETURN LONG(k) * 2D
    END;
  END Dispatch;

  PROCEDURE CheckArith(sh: INTEGER; uh: CARDINAL; nv, dv: LONGINT): LONGINT;
  BEGIN
    IF LONG(sh) + LONG(INTEGER(uh - 30000)) + 30000D # 39700D THEN RETURN 0D END;
    (* PIM4 Modula-2 Euclidean DIV/MOD: -17 DIV 5 = -4, -17 MOD 5 = 3 *)
    IF (nv DIV dv # -4D) OR (nv MOD dv # 3D) THEN RETURN 0D END;
    RETURN 1D;
  END CheckArith;

  PROCEDURE PortTest(): LONGINT;
    VAR
      r: Rec;
      items: ItemArr;
      p: Pair;
      i, k: INTEGER;
      uVal: CARDINAL;
      sw: LONGINT;
  BEGIN
    r.tag  := CHR(65);
    r.val  := 1193046D;
    r.half := -321;
    r.flag := TRUE;
    r.tail := -77777D;
    MutateRec(r);
    IF (ORD(r.tag) # 88) OR (r.val # 1194046D) OR (r.half # 456) OR
       r.flag OR (r.tail # -78000D) THEN
      RETURN 1D;
    END;

    FOR i := 0 TO 3 DO
      items[i].k := LONG(i + 1) * 1000D;
      items[i].c := CHR((i + 1) * 10);
    END;
    IF SumItems(items) # 10100D THEN RETURN 2D END;

    IF Sum10(1, -2D, 3, -4D, 5, -6D, 7, -8D, 9, -10D) # -55D THEN RETURN 3D END;

    p.a := 100D;
    p.b := -30D;
    p.tag := CHR(5);
    IF (ConsumePair(p) # 45D) OR (p.a # 100D) OR (p.b # -30D) OR (ORD(p.tag) # 5) THEN
      RETURN 4D;
    END;

    IF RecMix(5D, 10D) # 195D THEN RETURN 5D END;

    uVal := 20000;
    uVal := uVal + 20000;
    IF CheckArith(-300, uVal, -17D, 5D) = 0D THEN RETURN 6D END;

    gTab[0] := 11D; gTab[1] := -22D; gTab[2] := 33D; gTab[3] := -44D;
    gAcc := 100D;
    BumpGlobal(0, 5D);
    BumpGlobal(1, 10D);
    BumpGlobal(3, 44D);
    IF (gAcc # 104D) OR (gTab[0] + gTab[1] + gTab[2] + gTab[3] # -19D) THEN
      RETURN 7D;
    END;

    sw := 0D;
    FOR k := 0 TO 10 DO
      sw := sw + Dispatch(k);
    END;
    IF sw # 129D THEN RETURN 8D END;

    RETURN 42D;
  END PortTest;

END PortM2.
