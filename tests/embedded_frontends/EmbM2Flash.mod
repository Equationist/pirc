(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded Modula-2 (PIM4) MCU Kernel 3:
 *   NOR-Flash Log-Structured TLV Key-Value Store with Wear-Leveling GC
 *   Exercises compact byte-array serialization, erase/program semantics,
 *   CRC-8 verification, sector compaction, and wear-count tracking. *)
IMPLEMENTATION MODULE EmbM2Flash;

  CONST
    NSEC   = 4;
    SECSZ  = 256;
    NKEYS  = 16;
    MAGIC  = 165; (* 0xA5 *)
    FVALID = 1;
    FDEL   = 2;

  VAR
    flash:    ARRAY [0..NSEC-1], [0..SECSZ-1] OF INTEGER;
    eraseCnt: ARRAY [0..NSEC-1] OF INTEGER;
    actSec:   INTEGER;
    wrOff:    INTEGER;
    s1, s2:   LONGINT;

  PROCEDURE Mix(v: LONGINT);
    VAR m: LONGINT;
  BEGIN
    m := v MOD 65521D;
    IF m < 0D THEN m := m + 65521D END;
    s1 := (s1 + m) MOD 65521D;
    s2 := (s2 + s1) MOD 32749D;
  END Mix;

  PROCEDURE EraseSec(s: INTEGER);
    VAR i: INTEGER;
  BEGIN
    FOR i := 0 TO SECSZ - 1 DO flash[s, i] := 255 END;
    INC(eraseCnt[s]);
  END EraseSec;

  PROCEDURE Crc8Byte(crc, b: INTEGER): INTEGER;
    VAR cs, bs, poly: BITSET;
        bit: INTEGER;
  BEGIN
    cs := VAL(BITSET, VAL(CARDINAL, crc));
    bs := VAL(BITSET, VAL(CARDINAL, b));
    cs := cs / bs;
    crc := VAL(INTEGER, VAL(CARDINAL, cs));
    poly := {0, 1, 2}; (* 0x07 *)
    FOR bit := 0 TO 7 DO
      IF crc >= 128 THEN
        crc := (crc - 128) * 2;
        cs := VAL(BITSET, VAL(CARDINAL, crc));
        cs := cs / poly;
        crc := VAL(INTEGER, VAL(CARDINAL, cs));
      ELSE
        crc := crc * 2;
      END;
    END;
    RETURN crc;
  END Crc8Byte;

  PROCEDURE AppendRaw(sec: INTEGER; VAR off: INTEGER; key, flg: INTEGER;
                      VAR val: ARRAY OF INTEGER; len: INTEGER): BOOLEAN;
    VAR need, c, i: INTEGER;
        cs, ds: BITSET;
  BEGIN
    need := 5 + len;
    IF off + need > SECSZ THEN RETURN FALSE END;
    c := 0;
    c := Crc8Byte(c, MAGIC);
    c := Crc8Byte(c, flg);
    c := Crc8Byte(c, key);
    c := Crc8Byte(c, len);
    FOR i := 0 TO len - 1 DO c := Crc8Byte(c, val[i]) END;

    (* NOR flash bit-clear program via BITSET intersection *)
    cs := VAL(BITSET, VAL(CARDINAL, flash[sec, off]));
    ds := VAL(BITSET, VAL(CARDINAL, MAGIC));
    flash[sec, off] := VAL(INTEGER, VAL(CARDINAL, cs * ds));

    flash[sec, off + 1] := flg;
    flash[sec, off + 2] := key;
    flash[sec, off + 3] := len;
    flash[sec, off + 4] := c;
    FOR i := 0 TO len - 1 DO
      flash[sec, off + 5 + i] := val[i];
    END;
    off := off + need;
    RETURN TRUE;
  END AppendRaw;

  PROCEDURE GetInSec(sec, key: INTEGER; VAR out: ARRAY OF INTEGER; VAR outLen: INTEGER): BOOLEAN;
    VAR off, flg, rkey, rlen, c, i: INTEGER;
        found: BOOLEAN;
  BEGIN
    off := 0;
    found := FALSE;
    outLen := 0;
    WHILE off + 5 <= SECSZ DO
      IF flash[sec, off] = 255 THEN RETURN found END;
      IF flash[sec, off] # MAGIC THEN RETURN found END;
      flg  := flash[sec, off + 1];
      rkey := flash[sec, off + 2];
      rlen := flash[sec, off + 3];
      IF off + 5 + rlen > SECSZ THEN RETURN found END;
      c := 0;
      c := Crc8Byte(c, MAGIC);
      c := Crc8Byte(c, flg);
      c := Crc8Byte(c, rkey);
      c := Crc8Byte(c, rlen);
      FOR i := 0 TO rlen - 1 DO c := Crc8Byte(c, flash[sec, off + 5 + i]) END;
      IF (c = flash[sec, off + 4]) AND (rkey = key) THEN
        IF flg = FDEL THEN
          found := FALSE;
          outLen := 0;
        ELSIF flg = FVALID THEN
          FOR i := 0 TO rlen - 1 DO out[i] := flash[sec, off + 5 + i] END;
          outLen := rlen;
          found := TRUE;
        END;
      END;
      off := off + 5 + rlen;
    END;
    RETURN found;
  END GetInSec;

  PROCEDURE CompactGC;
    VAR dst, s, dstOff, k, tlen: INTEGER;
        tmp: ARRAY [0..15] OF INTEGER;
  BEGIN
    dst := (actSec + 1) MOD NSEC;
    FOR s := 0 TO NSEC - 1 DO
      IF (s # actSec) AND (eraseCnt[s] < eraseCnt[dst]) THEN dst := s END;
    END;
    EraseSec(dst);
    dstOff := 0;
    FOR k := 0 TO NKEYS - 1 DO
      IF GetInSec(actSec, k, tmp, tlen) THEN
        IF AppendRaw(dst, dstOff, k, FVALID, tmp, tlen) THEN END;
      END;
    END;
    EraseSec(actSec);
    actSec := dst;
    wrOff  := dstOff;
  END CompactGC;

  PROCEDURE EmbRun(): LONGINT;
    VAR s, op, key, kind, len, i, rlen: INTEGER;
        seed: LONGINT;
        val, rd: ARRAY [0..15] OF INTEGER;
  BEGIN
    FOR s := 0 TO NSEC - 1 DO
      eraseCnt[s] := 0;
      EraseSec(s);
    END;
    actSec := 0;
    wrOff  := 0;
    s1 := 1D;
    s2 := 0D;
    seed := 41233D;

    FOR op := 0 TO 79 DO
      seed := (seed * 16807D + 12345D) MOD 65521D;
      key  := VAL(INTEGER, (seed DIV 16D) MOD VAL(LONGINT, NKEYS));
      kind := VAL(INTEGER, seed MOD 8D);
      IF kind < 5 THEN
        len := 3 + VAL(INTEGER, (seed DIV 256D) MOD 6D);
        FOR i := 0 TO len - 1 DO
          val[i] := VAL(INTEGER, (seed + VAL(LONGINT, op * 13 + i * 29)) MOD 256D);
        END;
        IF NOT AppendRaw(actSec, wrOff, key, FVALID, val, len) THEN
          CompactGC;
          IF AppendRaw(actSec, wrOff, key, FVALID, val, len) THEN END;
        END;
      ELSIF kind = 5 THEN
        IF NOT AppendRaw(actSec, wrOff, key, FDEL, val, 0) THEN
          CompactGC;
        END;
      ELSE
        IF GetInSec(actSec, key, rd, rlen) THEN
          FOR i := 0 TO rlen - 1 DO Mix(VAL(LONGINT, rd[i])) END;
        ELSE
          Mix(VAL(LONGINT, key + 85));
        END;
      END;
    END;

    FOR key := 0 TO NKEYS - 1 DO
      IF GetInSec(actSec, key, rd, rlen) THEN
        FOR i := 0 TO rlen - 1 DO Mix(VAL(LONGINT, rd[i])) END;
      END;
    END;
    FOR s := 0 TO NSEC - 1 DO Mix(VAL(LONGINT, eraseCnt[s])) END;
    RETURN s2 * 65536D + s1;
  END EmbRun;

END EmbM2Flash.
