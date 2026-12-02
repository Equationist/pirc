-- RM 12.5.4(4): Formal general access-to-variable cannot match access-to-constant actual
procedure Neg_86_Formal_Access_All_Const is
   generic
      type T is private;
      type P is access all T;
   package G is end G;

   type Const_Acc is access constant Integer;
   package Bad is new G (Integer, Const_Acc);
begin
   null;
end Neg_86_Formal_Access_All_Const;
