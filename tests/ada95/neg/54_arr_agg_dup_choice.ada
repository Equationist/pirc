-- Neg 54: Array aggregate with duplicate discrete choice (RM 4.3.3(17))
procedure Neg_54_Arr_Agg_Dup_Choice is
   type Arr is array (1 .. 4) of Integer;
   A : Arr := (1 .. 3 => 1, 2 => 2, 4 => 4);
begin
   null;
end Neg_54_Arr_Agg_Dup_Choice;
