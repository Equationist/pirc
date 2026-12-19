(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 06: Dijkstra Shortest-Path & Prim MST Router
 *   Classic Lilith/Ceres network & PCB routing workload: CSR adjacency graph,
 *   binary min-heap priority queue, multi-source Dijkstra shortest paths, and
 *   Prim minimum spanning tree over a 256-node weighted graph.
 *)
MODULE BenchDijkstraMST;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  NV       = 256;
  MAX_E    = 2048;
  INF_DIST = 30000;

TYPE
  HeapNode = RECORD
    dist: INTEGER;
    v:    INTEGER;
  END;

VAR
  head:   ARRAY [0..NV-1] OF INTEGER;
  toNode: ARRAY [0..MAX_E-1] OF INTEGER;
  weight: ARRAY [0..MAX_E-1] OF INTEGER;
  nextE:  ARRAY [0..MAX_E-1] OF INTEGER;
  edgeCnt: INTEGER;

  dist:   ARRAY [0..NV-1] OF INTEGER;
  inTree: ARRAY [0..NV-1] OF BOOLEAN;
  heap:   ARRAY [0..MAX_E-1] OF HeapNode;
  heapSz: INTEGER;

  chk: LONGINT;
  rep, src, i: INTEGER;

PROCEDURE AddEdge(u, v, w: INTEGER);
BEGIN
  IF edgeCnt >= MAX_E THEN RETURN END;
  toNode[edgeCnt] := v;
  weight[edgeCnt] := w;
  nextE[edgeCnt]  := head[u];
  head[u] := edgeCnt;
  INC(edgeCnt);
END AddEdge;

PROCEDURE BuildGraph;
VAR u, v, w, k: INTEGER;
BEGIN
  edgeCnt := 0;
  FOR u := 0 TO NV - 1 DO head[u] := -1 END;
  FOR u := 0 TO NV - 1 DO
    (* Ring + skip + pseudo-random chords *)
    v := (u + 1) MOD NV;
    w := 5 + ((u * 13 + 7) MOD 29);
    AddEdge(u, v, w);
    AddEdge(v, u, w);

    v := (u + 17) MOD NV;
    w := 11 + ((u * 19 + 3) MOD 43);
    AddEdge(u, v, w);
    AddEdge(v, u, w);

    FOR k := 1 TO 2 DO
      v := (u * 37 + k * 71 + 13) MOD NV;
      IF v # u THEN
        w := 7 + ((u * 7 + v * 11) MOD 61);
        AddEdge(u, v, w);
      END;
    END;
  END;
END BuildGraph;

PROCEDURE HeapPush(d, v: INTEGER);
VAR idx, par: INTEGER;
    item: HeapNode;
BEGIN
  IF heapSz >= MAX_E THEN RETURN END;
  item.dist := d;
  item.v := v;
  idx := heapSz;
  INC(heapSz);
  WHILE idx > 0 DO
    par := (idx - 1) DIV 2;
    IF heap[par].dist <= item.dist THEN
      heap[idx] := item;
      RETURN;
    END;
    heap[idx] := heap[par];
    idx := par;
  END;
  heap[0] := item;
END HeapPush;

PROCEDURE HeapPop(VAR out: HeapNode);
VAR idx, c: INTEGER;
    last: HeapNode;
BEGIN
  out := heap[0];
  DEC(heapSz);
  IF heapSz = 0 THEN RETURN END;
  last := heap[heapSz];
  idx := 0;
  LOOP
    c := idx * 2 + 1;
    IF c >= heapSz THEN EXIT END;
    IF (c + 1 < heapSz) AND (heap[c + 1].dist < heap[c].dist) THEN INC(c) END;
    IF heap[c].dist >= last.dist THEN EXIT END;
    heap[idx] := heap[c];
    idx := c;
  END;
  heap[idx] := last;
END HeapPop;

PROCEDURE RunDijkstra(s: INTEGER): LONGINT;
VAR i, u, e, v, nd: INTEGER;
    top: HeapNode;
    sum: LONGINT;
BEGIN
  FOR i := 0 TO NV - 1 DO dist[i] := INF_DIST END;
  dist[s] := 0;
  heapSz := 0;
  HeapPush(0, s);

  WHILE heapSz > 0 DO
    HeapPop(top);
    u := top.v;
    IF top.dist <= dist[u] THEN
      e := head[u];
      WHILE e # -1 DO
        v := toNode[e];
        nd := top.dist + weight[e];
        IF nd < dist[v] THEN
          dist[v] := nd;
          HeapPush(nd, v);
        END;
        e := nextE[e];
      END;
    END;
  END;

  sum := 0;
  FOR i := 0 TO NV - 1 DO
    IF dist[i] < INF_DIST THEN
      sum := (sum + VAL(LONGINT, dist[i]) * VAL(LONGINT, (i MOD 17) + 1)) MOD 10000007;
    END;
  END;
  RETURN sum;
END RunDijkstra;

PROCEDURE RunPrim(s: INTEGER): LONGINT;
VAR i, u, e, v, w: INTEGER;
    top: HeapNode;
    total: LONGINT;
BEGIN
  FOR i := 0 TO NV - 1 DO
    dist[i] := INF_DIST;
    inTree[i] := FALSE;
  END;
  dist[s] := 0;
  heapSz := 0;
  HeapPush(0, s);
  total := 0;

  WHILE heapSz > 0 DO
    HeapPop(top);
    u := top.v;
    IF NOT inTree[u] THEN
      inTree[u] := TRUE;
      total := total + VAL(LONGINT, top.dist);
      e := head[u];
      WHILE e # -1 DO
        v := toNode[e];
        w := weight[e];
        IF (NOT inTree[v]) AND (w < dist[v]) THEN
          dist[v] := w;
          HeapPush(w, v);
        END;
        e := nextE[e];
      END;
    END;
  END;
  RETURN total;
END RunPrim;

BEGIN
  BuildGraph;
  chk := 0;
  FOR rep := 1 TO 6 DO
    FOR src := 0 TO NV - 1 BY 4 DO
      chk := (chk * 7 + RunDijkstra(src)) MOD 10000007;
    END;
    FOR i := 0 TO 7 DO
      chk := (chk * 13 + RunPrim((i * 31) MOD NV)) MOD 10000007;
    END;
  END;

  WriteString("BENCH=m2_dijkstra CHK=");
  WriteInt(VAL(INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchDijkstraMST.
