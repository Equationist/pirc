-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Exact IEEE-754 binary64 <-> decimal conversion in pure Ada 83.
-- Replaces libc strtod(), snprintf("%.*f"/"%.*E"), and libm ldexp().

package Ada_Rt_Flt is

   function Ldexp_F64 (Val : Long_Float; Exp : Integer) return Long_Float;

   -- Formats Val in fixed (Exp_Digits = 0) or scientific (Exp_Digits > 0) notation.
   -- Allocates result buffer via Pir_Os_Alloc; caller must free via Pir_Os_Free.
   procedure Format_F64_Raw
     (Val            : Long_Float;
      Aft            : Integer;
      Exp_Digits     : Integer;
      Out_Buf        : out Long_Integer;
      Out_Len        : out Integer;
      Out_Before_Dot : out Integer);

   -- Exact decimal string (D1[0..N1-1] . D2[0..N2-1] E Tot_Exp) -> IEEE-754 f64.
   -- If Int_Only is True, only D1[0..N1-1] is used (D2 ignored).
   procedure Parse_Dec_F64
     (Neg      : Boolean;
      D1       : Long_Integer;
      N1       : Integer;
      D2       : Long_Integer;
      N2       : Integer;
      Int_Only : Boolean;
      Tot_Exp  : Long_Integer;
      Out_Val  : out Long_Float;
      Out_Ok   : out Boolean);

   -- Exact rational fixed-point formatting: Ticks * Snum / Sden -> decimal string.
   -- Allocates result buffer via Pir_Os_Alloc; caller must free via Pir_Os_Free.
   procedure Format_Fix64_Raw
     (Ticks          : Long_Integer;
      Snum           : Long_Integer;
      Sden           : Long_Integer;
      Aft            : Integer;
      Exp_Digits     : Integer;
      Out_Buf        : out Long_Integer;
      Out_Len        : out Integer;
      Out_Before_Dot : out Integer);

   -- Exact decimal string -> 64-bit fixed-point ticks (Value * Sden / Snum).
   procedure Parse_Dec_Fix64
     (Neg       : Boolean;
      D1        : Long_Integer;
      N1        : Integer;
      D2        : Long_Integer;
      N2        : Integer;
      Int_Only  : Boolean;
      Tot_Exp   : Long_Integer;
      Snum      : Long_Integer;
      Sden      : Long_Integer;
      Lo        : Long_Integer;
      Hi        : Long_Integer;
      Out_Ticks : out Long_Integer;
      Out_Ok    : out Boolean);

end Ada_Rt_Flt;
