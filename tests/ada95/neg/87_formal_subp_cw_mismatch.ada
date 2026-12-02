-- RM 12.6(6): Formal subprogram specific parameter cannot match class-wide actual
procedure Neg_87_Formal_Subp_Cw_Mismatch is
   package P is
      type Root is tagged null record;
      procedure Act (X : Root'Class);
   end P;
   package body P is
      procedure Act (X : Root'Class) is begin null; end Act;
   end P;

   generic
      type T is tagged private;
      with procedure Op (X : T);
   package G is end G;

   package Bad is new G (P.Root, P.Act);
begin
   null;
end Neg_87_Formal_Subp_Cw_Mismatch;
