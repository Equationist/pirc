-- Neg 01: Abstract type cannot have object declared (RM 3.9.3(8))
procedure Neg_01_Abstract_Obj is
   type T is abstract tagged null record;
   X : T;
begin
   null;
end Neg_01_Abstract_Obj;
