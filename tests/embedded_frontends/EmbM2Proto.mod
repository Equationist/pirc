(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded Modula-2 (PIM4) MCU Kernel 2:
 *   UART Ring Buffer + COBS Byte-Stuffing + Modbus-RTU CRC-16 Dispatcher
 *   Exercises byte-level ring FIFO wrap-around, COBS encode/decode, reflected
 *   CRC-16/Modbus, and register bank read/write command dispatch on bare-metal MCUs. *)
IMPLEMENTATION MODULE EmbM2Proto;

  CONST
    RING_SZ = 64;
    NREGS   = 32;

  VAR
    ringBuf: ARRAY [0..RING_SZ-1] OF INTEGER;
    rHead, rTail: INTEGER;
    regs:    ARRAY [0..NREGS-1] OF INTEGER;
    rawBuf:  ARRAY [0..31] OF INTEGER;
    cobsBuf: ARRAY [0..39] OF INTEGER;
    decBuf:  ARRAY [0..31] OF INTEGER;
    s1, s2:  LONGINT;

  PROCEDURE Mix(v: LONGINT);
    VAR m: LONGINT;
  BEGIN
    m := v MOD 65521D;
    IF m < 0D THEN m := m + 65521D END;
    s1 := (s1 + m) MOD 65521D;
    s2 := (s2 + s1) MOD 32749D;
  END Mix;

  PROCEDURE RingPush(b: INTEGER);
    VAR next: INTEGER;
  BEGIN
    next := (rHead + 1) MOD RING_SZ;
    IF next # rTail THEN
      ringBuf[rHead] := b;
      rHead := next;
    END;
  END RingPush;

  PROCEDURE RingPop(VAR out: INTEGER): BOOLEAN;
  BEGIN
    IF rTail = rHead THEN RETURN FALSE END;
    out := ringBuf[rTail];
    rTail := (rTail + 1) MOD RING_SZ;
    RETURN TRUE;
  END RingPop;

  PROCEDURE CobsEncode(len: INTEGER): INTEGER;
    VAR codeIdx, writeIdx, i, code: INTEGER;
  BEGIN
    codeIdx := 0;
    writeIdx := 1;
    code := 1;
    FOR i := 0 TO len - 1 DO
      IF rawBuf[i] = 0 THEN
        cobsBuf[codeIdx] := code;
        codeIdx := writeIdx;
        INC(writeIdx);
        code := 1;
      ELSE
        cobsBuf[writeIdx] := rawBuf[i];
        INC(writeIdx);
        INC(code);
        IF code = 255 THEN
          cobsBuf[codeIdx] := code;
          codeIdx := writeIdx;
          INC(writeIdx);
          code := 1;
        END;
      END;
    END;
    cobsBuf[codeIdx] := code;
    cobsBuf[writeIdx] := 0;
    INC(writeIdx);
    RETURN writeIdx;
  END CobsEncode;

  PROCEDURE CobsDecode(len: INTEGER): INTEGER;
    VAR rIdx, wIdx, code, i: INTEGER;
  BEGIN
    rIdx := 0;
    wIdx := 0;
    WHILE rIdx < len DO
      code := cobsBuf[rIdx];
      INC(rIdx);
      IF code = 0 THEN RETURN wIdx END;
      i := 1;
      WHILE (i < code) AND (rIdx < len) DO
        decBuf[wIdx] := cobsBuf[rIdx];
        INC(wIdx);
        INC(rIdx);
        INC(i);
      END;
      IF (code < 255) AND (rIdx < len) AND (cobsBuf[rIdx] # 0) THEN
        decBuf[wIdx] := 0;
        INC(wIdx);
      END;
    END;
    RETURN wIdx;
  END CobsDecode;

  (* Reflected Modbus CRC-16 (poly 0xA001) using 8-bit BITSET XOR on (crcLo, crcHi) *)
  PROCEDURE ModbusCRC(VAR buf: ARRAY OF INTEGER; len: INTEGER): LONGINT;
    VAR crcLo, crcHi, i, bit, lsb, carry: INTEGER;
        s1b, s2b, pLo, pHi: BITSET;
  BEGIN
    crcLo := 255;
    crcHi := 255;
    pLo := {0};      (* 0x01 *)
    pHi := {5, 7};   (* 0xA0 *)
    FOR i := 0 TO len - 1 DO
      s1b := VAL(BITSET, VAL(CARDINAL, crcLo));
      s2b := VAL(BITSET, VAL(CARDINAL, buf[i] MOD 256));
      crcLo := VAL(INTEGER, VAL(CARDINAL, s1b / s2b));
      FOR bit := 0 TO 7 DO
        lsb := crcLo MOD 2;
        carry := crcHi MOD 2;
        crcLo := (crcLo DIV 2) + carry * 128;
        crcHi := crcHi DIV 2;
        IF lsb = 1 THEN
          s1b := VAL(BITSET, VAL(CARDINAL, crcLo));
          crcLo := VAL(INTEGER, VAL(CARDINAL, s1b / pLo));
          s2b := VAL(BITSET, VAL(CARDINAL, crcHi));
          crcHi := VAL(INTEGER, VAL(CARDINAL, s2b / pHi));
        END;
      END;
    END;
    RETURN VAL(LONGINT, crcHi) * 256D + VAL(LONGINT, crcLo);
  END ModbusCRC;

  PROCEDURE HandleModbus(len: INTEGER): LONGINT;
    VAR rxCrc, calcCrc, acc: LONGINT;
        func, addr, param, k, idx, v: INTEGER;
  BEGIN
    IF len < 6 THEN RETURN 0D END;
    rxCrc := VAL(LONGINT, decBuf[len - 2]) + VAL(LONGINT, decBuf[len - 1]) * 256D;
    calcCrc := ModbusCRC(decBuf, len - 2);
    IF calcCrc # rxCrc THEN RETURN 9999D END;

    func  := decBuf[1];
    addr  := decBuf[2] * 256 + decBuf[3];
    param := decBuf[4] * 256 + decBuf[5];
    acc := 0D;

    IF func = 3 THEN
      FOR k := 0 TO param - 1 DO
        idx := (addr + k) MOD NREGS;
        acc := (acc * 17D + VAL(LONGINT, regs[idx])) MOD 65521D;
      END;
    ELSIF func = 6 THEN
      idx := addr MOD NREGS;
      regs[idx] := param;
      acc := VAL(LONGINT, idx) * 257D + VAL(LONGINT, param);
    ELSIF func = 16 THEN
      FOR k := 0 TO param - 1 DO
        IF 7 + k * 2 + 1 < len - 2 THEN
          v := decBuf[7 + k * 2] * 256 + decBuf[8 + k * 2];
          regs[(addr + k) MOD NREGS] := v;
          acc := (acc + VAL(LONGINT, v)) MOD 65521D;
        END;
      END;
    END;
    RETURN acc;
  END HandleModbus;

  PROCEDURE EmbRun(): LONGINT;
    VAR f, i, mlen, clen, rlen, dlen, b: INTEGER;
        seed, crc, res: LONGINT;
  BEGIN
    rHead := 0;
    rTail := 0;
    FOR i := 0 TO NREGS - 1 DO
      regs[i] := 1000 + i * 73;
    END;
    s1 := 1D;
    s2 := 0D;
    seed := 21937D;

    FOR f := 0 TO 47 DO
      seed := (seed * 16807D + 12345D) MOD 65521D;
      rawBuf[0] := 1;
      IF f MOD 3 = 0 THEN
        rawBuf[1] := 6;
        rawBuf[2] := 0;
        rawBuf[3] := f MOD NREGS;
        rawBuf[4] := VAL(INTEGER, (seed DIV 256D) MOD 128D);
        rawBuf[5] := VAL(INTEGER, seed MOD 256D);
        mlen := 6;
      ELSIF f MOD 3 = 1 THEN
        rawBuf[1] := 16;
        rawBuf[2] := 0;
        rawBuf[3] := f MOD NREGS;
        rawBuf[4] := 0;
        rawBuf[5] := 3;
        rawBuf[6] := 6;
        FOR i := 0 TO 5 DO
          rawBuf[7 + i] := VAL(INTEGER, (seed + VAL(LONGINT, i * 37)) MOD 128D);
        END;
        mlen := 13;
      ELSE
        rawBuf[1] := 3;
        rawBuf[2] := 0;
        rawBuf[3] := f MOD NREGS;
        rawBuf[4] := 0;
        rawBuf[5] := 5;
        mlen := 6;
      END;

      crc := ModbusCRC(rawBuf, mlen);
      rawBuf[mlen] := VAL(INTEGER, crc MOD 256D);
      INC(mlen);
      rawBuf[mlen] := VAL(INTEGER, (crc DIV 256D) MOD 256D);
      INC(mlen);

      clen := CobsEncode(mlen);
      FOR i := 0 TO clen - 1 DO RingPush(cobsBuf[i]) END;

      rlen := 0;
      WHILE RingPop(b) DO
        cobsBuf[rlen] := b;
        INC(rlen);
        IF b = 0 THEN
          (* End of COBS frame *)
          rTail := rHead;
        END;
      END;

      dlen := CobsDecode(rlen);
      res := HandleModbus(dlen);
      Mix(res + crc);
    END;

    FOR i := 0 TO NREGS - 1 DO Mix(VAL(LONGINT, regs[i])) END;
    RETURN s2 * 65536D + s1;
  END EmbRun;

END EmbM2Proto.
