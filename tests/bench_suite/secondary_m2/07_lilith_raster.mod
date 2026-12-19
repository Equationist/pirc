(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 07: ETH Lilith 1-Bit Bitmap Rasterizer
 *   Signature Modula-2 workstation graphics kernel: 1-bit framebuffer stored as
 *   ARRAY OF BITSET, word-aligned horizontal span filling, active-edge scanline
 *   polygon rasterization, Bresenham circles & lines, and BITSET popcount checksum.
 *)
MODULE BenchLilithRaster;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  FB_W     = 256;
  FB_H     = 192;
  WORDS_R  = 16;    (* 256 / 16 bits per PIM4 BITSET — authentic ETH Lilith 16-bit word *)
  MAX_V    = 8;

VAR
  fb: ARRAY [0..FB_H-1], [0..WORDS_R-1] OF BITSET;
  px: ARRAY [0..MAX_V-1] OF INTEGER;
  py: ARRAY [0..MAX_V-1] OF INTEGER;
  xs: ARRAY [0..MAX_V-1] OF INTEGER;
  rep, frame, i, y, w: INTEGER;
  chk: LONGINT;

PROCEDURE ClearFB;
VAR r, c: INTEGER;
BEGIN
  FOR r := 0 TO FB_H - 1 DO
    FOR c := 0 TO WORDS_R - 1 DO
      fb[r, c] := {};
    END;
  END;
END ClearFB;

PROCEDURE SetPixel(x, y: INTEGER);
BEGIN
  IF (x >= 0) AND (x < FB_W) AND (y >= 0) AND (y < FB_H) THEN
    INCL(fb[y, x DIV 16], VAL(CARDINAL, x MOD 16));
  END;
END SetPixel;

PROCEDURE FillSpan(y, x0, x1: INTEGER);
VAR w0, w1, b0, b1, w, b: INTEGER;
    mask: BITSET;
BEGIN
  IF (y < 0) OR (y >= FB_H) THEN RETURN END;
  IF x0 > x1 THEN b := x0; x0 := x1; x1 := b END;
  IF x0 < 0 THEN x0 := 0 END;
  IF x1 >= FB_W THEN x1 := FB_W - 1 END;
  IF x0 > x1 THEN RETURN END;

  w0 := x0 DIV 16;
  b0 := x0 MOD 16;
  w1 := x1 DIV 16;
  b1 := x1 MOD 16;

  IF w0 = w1 THEN
    mask := {};
    FOR b := b0 TO b1 DO INCL(mask, VAL(CARDINAL, b)) END;
    fb[y, w0] := fb[y, w0] + mask;
  ELSE
    mask := {};
    FOR b := b0 TO 15 DO INCL(mask, VAL(CARDINAL, b)) END;
    fb[y, w0] := fb[y, w0] + mask;
    FOR w := w0 + 1 TO w1 - 1 DO
      fb[y, w] := {0..15};
    END;
    mask := {};
    FOR b := 0 TO b1 DO INCL(mask, VAL(CARDINAL, b)) END;
    fb[y, w1] := fb[y, w1] + mask;
  END;
END FillSpan;

PROCEDURE FillPolygon(n: INTEGER);
VAR minY, maxY, y, i, j, cnt, k, tmp, xi: INTEGER;
    y0, y1, x0, x1, dy, dx, span: INTEGER;
BEGIN
  minY := py[0];
  maxY := py[0];
  FOR i := 1 TO n - 1 DO
    IF py[i] < minY THEN minY := py[i] END;
    IF py[i] > maxY THEN maxY := py[i] END;
  END;
  IF minY < 0 THEN minY := 0 END;
  IF maxY >= FB_H THEN maxY := FB_H - 1 END;

  FOR y := minY TO maxY DO
    cnt := 0;
    j := n - 1;
    FOR i := 0 TO n - 1 DO
      y0 := py[i]; y1 := py[j];
      x0 := px[i]; x1 := px[j];
      IF y0 > y1 THEN
        tmp := y0; y0 := y1; y1 := tmp;
        tmp := x0; x0 := x1; x1 := tmp;
      END;
      IF (y0 <= y) AND (y1 > y) THEN
        dy := y - y0;
        span := y1 - y0;
        dx := x1 - x0;
        IF dx >= 0 THEN
          xi := x0 + (dy * dx) DIV span;
        ELSE
          xi := x0 - (dy * (-dx)) DIV span;
        END;
        xs[cnt] := xi;
        INC(cnt);
      END;
      j := i;
    END;
    (* Insertion sort intersections *)
    FOR i := 1 TO cnt - 1 DO
      tmp := xs[i];
      k := i - 1;
      WHILE (k >= 0) AND (xs[k] > tmp) DO
        xs[k + 1] := xs[k];
        DEC(k);
      END;
      xs[k + 1] := tmp;
    END;
    i := 0;
    WHILE i + 1 < cnt DO
      FillSpan(y, xs[i], xs[i + 1]);
      INC(i, 2);
    END;
  END;
END FillPolygon;

PROCEDURE DrawCircle(cx, cy, r: INTEGER);
VAR x, y, d: INTEGER;
BEGIN
  x := r;
  y := 0;
  d := 1 - r;
  WHILE x >= y DO
    SetPixel(cx + x, cy + y); SetPixel(cx + y, cy + x);
    SetPixel(cx - y, cy + x); SetPixel(cx - x, cy + y);
    SetPixel(cx - x, cy - y); SetPixel(cx - y, cy - x);
    SetPixel(cx + y, cy - x); SetPixel(cx + x, cy - y);
    INC(y);
    IF d < 0 THEN
      d := d + 2 * y + 1;
    ELSE
      DEC(x);
      d := d + 2 * (y - x) + 1;
    END;
  END;
END DrawCircle;

PROCEDURE DrawLine(x0, y0, x1, y1: INTEGER);
VAR dx, dy, sx, sy, err, e2: INTEGER;
BEGIN
  IF x1 >= x0 THEN dx := x1 - x0; sx := 1 ELSE dx := x0 - x1; sx := -1 END;
  IF y1 >= y0 THEN dy := y0 - y1; sy := 1 ELSE dy := y1 - y0; sy := -1 END;
  err := dx + dy;
  LOOP
    SetPixel(x0, y0);
    IF (x0 = x1) AND (y0 = y1) THEN EXIT END;
    e2 := err * 2;
    IF e2 >= dy THEN err := err + dy; x0 := x0 + sx END;
    IF e2 <= dx THEN err := err + dx; y0 := y0 + sy END;
  END;
END DrawLine;

PROCEDURE HashFB(): LONGINT;
VAR r, c, b: INTEGER;
    h, wval: LONGINT;
BEGIN
  h := 0;
  FOR r := 0 TO FB_H - 1 DO
    FOR c := 0 TO WORDS_R - 1 DO
      IF fb[r, c] # {} THEN
        wval := 0;
        FOR b := 0 TO 15 DO
          IF VAL(CARDINAL, b) IN fb[r, c] THEN
            wval := wval + VAL(LONGINT, b + 1);
          END;
        END;
        h := (h * 31 + wval + VAL(LONGINT, r * 17 + c)) MOD 10000007;
      END;
    END;
  END;
  RETURN h;
END HashFB;

BEGIN
  chk := 0;
  FOR rep := 1 TO 24 DO
    ClearFB;
    FOR frame := 0 TO 15 DO
      (* Draw shifted 6-vertex concave polygon *)
      px[0] := 20 + (frame * 11 + rep * 3) MOD 120;
      py[0] := 15 + (frame * 7) MOD 80;
      px[1] := px[0] + 65; py[1] := py[0] + 12;
      px[2] := px[0] + 95; py[2] := py[0] + 58;
      px[3] := px[0] + 45; py[3] := py[0] + 40;
      px[4] := px[0] + 55; py[4] := py[0] + 85;
      px[5] := px[0] - 10; py[5] := py[0] + 55;
      FillPolygon(6);

      DrawCircle(40 + (frame * 13) MOD 180, 35 + (frame * 11) MOD 120, 12 + (frame MOD 19));
      DrawLine((frame * 15) MOD FB_W, 0, FB_W - 1 - ((frame * 11) MOD FB_W), FB_H - 1);
    END;
    chk := (chk * 17 + HashFB()) MOD 10000007;
  END;

  WriteString("BENCH=m2_lilith_raster CHK=");
  WriteInt(VAL(INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchLilithRaster.
