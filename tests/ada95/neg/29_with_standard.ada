-- Neg 29: Standard cannot be named in a with_clause (RM 10.1.2(4), ba1101d)
with Standard;
procedure Neg_29_With_Standard is
begin
   null;
end Neg_29_With_Standard;
