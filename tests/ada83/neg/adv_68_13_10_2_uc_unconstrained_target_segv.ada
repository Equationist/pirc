-- Adversarial regression: 13_6_10_sys_unchecked / 13_10_2_uc_unconstrained_target_segv
with Unchecked_Conversion;
with Text_IO;
procedure Bug8_UC_Uncon_Target is
   type Uncon_Rec (D : Integer) is record
      A : String (1 .. D);
   end record;
   function I2R is new Unchecked_Conversion (Integer, Uncon_Rec);
   R : constant Uncon_Rec := I2R (4);
begin
   Text_IO.Put_Line ("D=" & Integer'Image (R.D));
end Bug8_UC_Uncon_Target;
