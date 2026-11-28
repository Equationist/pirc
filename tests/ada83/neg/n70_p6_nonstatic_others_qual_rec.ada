-- W9.7: Named + OTHERS array aggregate for non-static constrained subtype (LRM 4.3.2(6)).
procedure N70_P6_Nonstatic_Others_Qual_Rec is
   N : Integer := 5;
   type Arr is array (Integer range <>) of Integer;
   subtype Dyn is Arr (1 .. N);
   type Rec is record
      A : Dyn;
   end record;
   X : Dyn := Dyn'(1 => 10, others => 0);
   R : Rec := (A => (1 => 10, others => 0));
begin
   null;
end N70_P6_Nonstatic_Others_Qual_Rec;
