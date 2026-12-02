-- RM 8.4(10): Enclosing non-overloadable homograph suppresses use-visible declaration
procedure Neg_88_Use_Homograph_Outer is
   package P is
      X : Integer := 1;
   end P;
   X : Boolean := True;
   procedure Inner is
      use P;
      V : Integer := X;
   begin
      null;
   end Inner;
begin
   Inner;
end Neg_88_Use_Homograph_Outer;
