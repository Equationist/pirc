-- Neg 02: Non-abstract derived type must override abstract primitive (RM 3.9.3(4))
procedure Neg_02_Unoverridden_Abstract is
   package P is
      type Root is abstract tagged null record;
      procedure Act (X : Root) is abstract;
      type Bad is new Root with null record;
   end P;
begin
   null;
end Neg_02_Unoverridden_Abstract;
