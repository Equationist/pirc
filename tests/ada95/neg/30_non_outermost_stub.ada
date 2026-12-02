-- Neg 30: Body stub not directly in outermost declarative part (RM 10.1.3(3), ba2001a)
procedure Neg_30_Non_Outermost_Stub is
   procedure Outer is
      procedure Inner is separate;
   begin
      Inner;
   end Outer;
begin
   Outer;
end Neg_30_Non_Outermost_Stub;
