-- Adversarial regression: 03_3_4_types_derived / ADV-3.3-07
procedure P23_Ice is
   package P is
      type K_T is (A, B);
      type R (K : K_T := A) is record
         V : Integer := 0;
      end record;
   end P;
   type DR is new P.R;
   X : DR (B);
begin
   null;
end P23_Ice;
