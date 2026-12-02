-- Neg 25: Mismatched end name on subprogram body (RM 6.3(3), b63001a)
procedure Neg_25_Mismatched_End_Proc is
   procedure Foo is
   begin
      null;
   end Bar;
begin
   Foo;
end Neg_25_Mismatched_End_Proc;
