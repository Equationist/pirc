with Ada.Text_IO; use Ada.Text_IO;

procedure Test_03_Records_Variants_Discrims is
   type Kind_T is (K_Int, K_Pair);

   type Item (K : Kind_T := K_Int) is record
      Tag_Val : Integer := 0;
      case K is
         when K_Int =>
            V : Integer := 42;
         when K_Pair =>
            A : Integer := 1;
            B : Integer := 2;
      end case;
   end record;

   X : Item;
   Y : Item (K_Pair) := (K => K_Pair, Tag_Val => 7, A => 11, B => 22);
begin
   Put_Line ("X_DEF=" & Integer'Image (X.V));
   Put_Line ("Y_SUM=" & Integer'Image (Y.Tag_Val + Y.A + Y.B));
   X := Y; -- mutable unconstrained record changes discriminant!
   Put_Line ("X_MUT=" & Integer'Image (X.A + X.B));
   if X = Y then
      Put_Line ("REC_EQ=TRUE");
   end if;
end Test_03_Records_Variants_Discrims;
