-- RM 12.7(6): Formal package with (<>) cannot match formal package with explicit actuals
procedure Neg_92_Formal_Pkg_Box_Explicit_Mismatch is
   generic
      type T is private;
   package Inner is
      X : T;
   end Inner;

   generic
      with package P is new Inner (Integer);
   package Consumer is
      Y : Integer := 0;
   end Consumer;

   generic
      with package Box_P is new Inner (<>);
   package Outer is
      package Bad is new Consumer (Box_P); -- ERROR: RM 12.7(6)
   end Outer;
begin
   null;
end Neg_92_Formal_Pkg_Box_Explicit_Mismatch;
