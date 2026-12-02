-- Neg 53: Array aggregate with others in unconstrained context (RM 4.3.3(10))
procedure Neg_53_Arr_Agg_Others_Uncon is
   type Int_Arr is array (Positive range <>) of Integer;
   A : Int_Arr := (1 => 10, others => 0);
begin
   null;
end Neg_53_Arr_Agg_Others_Uncon;
