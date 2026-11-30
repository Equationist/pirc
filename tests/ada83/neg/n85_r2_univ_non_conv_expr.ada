-- [M18] Non-convertible universal_real expression (2.0 ** (-2)) cannot implicitly convert to fixed-point.
procedure N85_R2_Univ_Non_Conv_Expr is
   type Fix is delta 0.125 range -10.0 .. 10.0;
   X : Fix := 2.0 ** (-2);
begin
   null;
end N85_R2_Univ_Non_Conv_Expr;
