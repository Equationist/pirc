with Ada.Text_IO; use Ada.Text_IO;

procedure Test_01_Scalars_Modular_Decimal is
   type Byte is mod 256;
   type Mod100 is mod 100;
   type Color is (Red, Green, Blue, Yellow);
   type Small_Int is range -50 .. 50;
   type Money is delta 0.01 digits 9;

   B1 : Byte := 200;
   B2 : Byte := 100;
   M1 : Mod100 := 85;
   M2 : Mod100 := 30;
   C  : Color := Green;
   S  : Small_Int := -12;
   D1 : Money := 12.34;
   D2 : Money := 7.66;
   F  : Long_Float := 3.7;
begin
   -- Modular power-of-2 wrap-around and bitwise ops
   Put_Line ("B_ADD=" & Byte'Image (B1 + B2));
   Put_Line ("B_SUB=" & Byte'Image (Byte (10) - Byte (20)));
   Put_Line ("B_AND=" & Byte'Image (Byte (16#F0#) and Byte (16#3C#)));
   Put_Line ("B_OR="  & Byte'Image (Byte (16#A0#) or  Byte (16#05#)));
   Put_Line ("B_XOR=" & Byte'Image (Byte (16#FF#) xor Byte (16#0F#)));
   Put_Line ("B_NOT=" & Byte'Image (not Byte (16#F0#)));

   -- Non-power-of-2 modular wrap-around
   Put_Line ("M_ADD=" & Mod100'Image (M1 + M2));
   Put_Line ("M_SUB=" & Mod100'Image (Mod100 (10) - Mod100 (25)));
   Put_Line ("M_MUL=" & Mod100'Image (Mod100 (17) * Mod100 (13)));

   -- Enum & discrete attributes
   Put_Line ("C_SUCC=" & Color'Image (Color'Succ (C)));
   Put_Line ("C_POS="  & Integer'Image (Color'Pos (Yellow)));
   Put_Line ("C_VAL="  & Color'Image (Color'Val (0)));
   Put_Line ("MIN="    & Small_Int'Image (Small_Int'Min (S, 5)));
   Put_Line ("MAX="    & Small_Int'Image (Small_Int'Max (S, 5)));

   -- Float attributes
   Put_Line ("FLOOR=" & Integer'Image (Integer (Long_Float'Floor (F))));
   Put_Line ("CEIL="  & Integer'Image (Integer (Long_Float'Ceiling (F))));
   Put_Line ("TRUNC=" & Integer'Image (Integer (Long_Float'Truncation (-3.9))));
   Put_Line ("ROUND=" & Integer'Image (Integer (Long_Float'Rounding (2.5))));

   -- Decimal fixed point
   if D1 + D2 = 20.00 then
      Put_Line ("DEC_OK=TRUE");
   else
      Put_Line ("DEC_OK=FALSE");
   end if;

   -- Static universal arithmetic (exceeds 64-bit intermediate!)
   declare
      Big_Ratio : constant := (2**100) / (2**90);
   begin
      Put_Line ("UNIV=" & Integer'Image (Big_Ratio));
   end;
end Test_01_Scalars_Modular_Decimal;
