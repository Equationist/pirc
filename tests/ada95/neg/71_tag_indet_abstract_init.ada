-- RM 3.9.3(7), 3.9.2(18): Tag-indeterminate abstract call in class-wide init
procedure Neg_71_Tag_Indet_Abstract_Init is
   package P is
      type T is abstract tagged null record;
      function Make return T is abstract;
   end P;
   X : P.T'Class := P.Make;
begin
   null;
end Neg_71_Tag_Indet_Abstract_Init;
