-- Neg 51: Variant record aggregate supplies inactive variant component (RM 4.3.1(16))
procedure Neg_51_Variant_Agg_Inactive_Comp is
   type R (Flag : Boolean := False) is record
      case Flag is
         when True  => A : Integer;
         when False => B : Integer;
      end case;
   end record;
   X : R := (Flag => True, B => 1);
begin
   null;
end Neg_51_Variant_Agg_Inactive_Comp;
