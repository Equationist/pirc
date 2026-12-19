(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 05: Wirth B-Tree Index Engine
 *   Classic Niklaus Wirth (Algorithms + Data Structures) B-Tree of order M=4
 *   (up to 8 keys per page): recursive search-and-insert with page splitting,
 *   key lookups, range scans, and full ordered traversals in a static page pool.
 *)
MODULE BenchBTreeIndex;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  M         = 4;
  MM        = 8;     (* 2 * M keys per page *)
  MAX_PAGES = 512;
  NIL_PAGE  = -1;

TYPE
  Item = RECORD
    key: INTEGER;
    val: INTEGER;
  END;

  Page = RECORD
    m:  INTEGER;                        (* number of items in page: 0..MM *)
    p0: INTEGER;                        (* leftmost child page index *)
    e:  ARRAY [1..MM] OF Item;          (* 1-based Wirth convention *)
    p:  ARRAY [1..MM] OF INTEGER;       (* child page index to the right of e[i] *)
  END;

VAR
  pool: ARRAY [0..MAX_PAGES-1] OF Page;
  poolUsed: INTEGER;
  root: INTEGER;
  hFlag: BOOLEAN;
  upItem: Item;
  upRight: INTEGER;
  chk, seed: LONGINT;
  rep, i, key, val, found: INTEGER;

PROCEDURE AllocPage(): INTEGER;
VAR id, k: INTEGER;
BEGIN
  id := poolUsed;
  INC(poolUsed);
  pool[id].m := 0;
  pool[id].p0 := NIL_PAGE;
  FOR k := 1 TO MM DO
    pool[id].p[k] := NIL_PAGE;
  END;
  RETURN id;
END AllocPage;

PROCEDURE SearchInsert(x: INTEGER; v: INTEGER; a: INTEGER);
VAR k, L, R, j, b: INTEGER;
    u: Item;
    uRight: INTEGER;
BEGIN
  IF a = NIL_PAGE THEN
    hFlag := TRUE;
    upItem.key := x;
    upItem.val := v;
    upRight := NIL_PAGE;
    RETURN;
  END;

  (* Binary search in page a *)
  L := 1;
  R := pool[a].m + 1;
  WHILE L < R DO
    k := (L + R) DIV 2;
    IF pool[a].e[k].key <= x THEN
      L := k + 1;
    ELSE
      R := k;
    END;
  END;
  R := R - 1;

  IF (R > 0) AND (pool[a].e[R].key = x) THEN
    (* Update existing key value *)
    pool[a].e[R].val := pool[a].e[R].val + v;
    hFlag := FALSE;
    RETURN;
  END;

  (* Descend to child *)
  IF R = 0 THEN
    SearchInsert(x, v, pool[a].p0);
  ELSE
    SearchInsert(x, v, pool[a].p[R]);
  END;

  IF hFlag THEN
    u := upItem;
    uRight := upRight;
    IF pool[a].m < MM THEN
      hFlag := FALSE;
      INC(pool[a].m);
      FOR j := pool[a].m TO R + 2 BY -1 DO
        pool[a].e[j] := pool[a].e[j - 1];
        pool[a].p[j] := pool[a].p[j - 1];
      END;
      pool[a].e[R + 1] := u;
      pool[a].p[R + 1] := uRight;
    ELSE
      (* Split page a into a (left M items) and b (right M items), promoting median *)
      b := AllocPage();
      IF R <= M THEN
        IF R = M THEN
          upItem := u;
          upRight := b;
          pool[b].p0 := uRight;
          FOR j := 1 TO M DO
            pool[b].e[j] := pool[a].e[j + M];
            pool[b].p[j] := pool[a].p[j + M];
          END;
        ELSE
          upItem := pool[a].e[M];
          upRight := b;
          pool[b].p0 := pool[a].p[M];
          FOR j := 1 TO M DO
            pool[b].e[j] := pool[a].e[j + M];
            pool[b].p[j] := pool[a].p[j + M];
          END;
          FOR j := M TO R + 2 BY -1 DO
            pool[a].e[j] := pool[a].e[j - 1];
            pool[a].p[j] := pool[a].p[j - 1];
          END;
          pool[a].e[R + 1] := u;
          pool[a].p[R + 1] := uRight;
        END;
      ELSE
        R := R - M;
        upItem := pool[a].e[M + 1];
        upRight := b;
        pool[b].p0 := pool[a].p[M + 1];
        FOR j := 1 TO R - 1 DO
          pool[b].e[j] := pool[a].e[j + M + 1];
          pool[b].p[j] := pool[a].p[j + M + 1];
        END;
        pool[b].e[R] := u;
        pool[b].p[R] := uRight;
        FOR j := R + 1 TO M DO
          pool[b].e[j] := pool[a].e[j + M];
          pool[b].p[j] := pool[a].p[j + M];
        END;
      END;
      pool[a].m := M;
      pool[b].m := M;
    END;
  END;
END SearchInsert;

PROCEDURE Insert(x, v: INTEGER);
VAR q: INTEGER;
BEGIN
  hFlag := FALSE;
  SearchInsert(x, v, root);
  IF hFlag THEN
    q := root;
    root := AllocPage();
    pool[root].m := 1;
    pool[root].p0 := q;
    pool[root].e[1] := upItem;
    pool[root].p[1] := upRight;
  END;
END Insert;

PROCEDURE Lookup(x: INTEGER): INTEGER;
VAR a, L, R, k: INTEGER;
BEGIN
  a := root;
  WHILE a # NIL_PAGE DO
    L := 1;
    R := pool[a].m + 1;
    WHILE L < R DO
      k := (L + R) DIV 2;
      IF pool[a].e[k].key <= x THEN
        L := k + 1;
      ELSE
        R := k;
      END;
    END;
    R := R - 1;
    IF (R > 0) AND (pool[a].e[R].key = x) THEN
      RETURN pool[a].e[R].val;
    END;
    IF R = 0 THEN a := pool[a].p0 ELSE a := pool[a].p[R] END;
  END;
  RETURN -1;
END Lookup;

PROCEDURE TraverseSum(a: INTEGER; VAR acc: LONGINT);
VAR j: INTEGER;
BEGIN
  IF a = NIL_PAGE THEN RETURN END;
  TraverseSum(pool[a].p0, acc);
  FOR j := 1 TO pool[a].m DO
    acc := (acc * 31 + VAL(LONGINT, pool[a].e[j].key) + VAL(LONGINT, pool[a].e[j].val)) MOD 10000007;
    TraverseSum(pool[a].p[j], acc);
  END;
END TraverseSum;

BEGIN
  chk := 0;
  FOR rep := 1 TO 36 DO
    poolUsed := 0;
    root := NIL_PAGE;
    seed := VAL(LONGINT, 1357 + rep * 97);

    (* Insert 1500 pseudo-random keys with updates *)
    FOR i := 1 TO 1500 DO
      seed := (seed * 16807 + 12345) MOD 65521;
      key := VAL(INTEGER, (seed * 3 + VAL(LONGINT, i) * 7) MOD 2048);
      val := (i * 13 + rep) MOD 1000;
      Insert(key, val);
    END;

    (* Perform 2500 point lookups *)
    FOR i := 1 TO 2500 DO
      seed := (seed * 16807 + 12345) MOD 65521;
      found := Lookup(VAL(INTEGER, seed MOD 2048));
      IF found >= 0 THEN
        chk := (chk + VAL(LONGINT, found)) MOD 10000007;
      END;
    END;

    TraverseSum(root, chk);
  END;

  WriteString("BENCH=m2_btree CHK=");
  WriteInt(VAL(INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchBTreeIndex.
