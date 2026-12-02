-- Neg 50: Variant record aggregate with non-static discriminant (RM 4.3.1(17))
procedure Neg_50_Variant_Agg_Nonstatic_Disc is
   type R (Flag : Boolean := False) is record
      case Flag is
         when True  => A : Integer;
         when False => B : Integer;
      end case;
   end record;
   F : Boolean := True;
   X : R := (Flag => F, A => 1);
begin
   null;
end Neg_50_Variant_Agg_Nonstatic_Disc;
