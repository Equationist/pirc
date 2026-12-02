-- Neg 31: Overloaded subprogram body stubs in same declarative part (RM 10.1.3(14), ba2001c)
procedure Neg_31_Overloaded_Stubs is
   procedure P (X : Integer) is separate;
   procedure P (X : Float) is separate;
begin
   null;
end Neg_31_Overloaded_Stubs;
