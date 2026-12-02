package body W1_Ctrl is
   procedure Initialize (X : in out Item) is
   begin
      Init_Cnt := Init_Cnt + 1;
      X.Id := 10;
   end Initialize;

   procedure Adjust (X : in out Item) is
   begin
      Adj_Cnt := Adj_Cnt + 1;
      X.Id := X.Id + 1;
   end Adjust;

   procedure Finalize (X : in out Item) is
   begin
      Fin_Cnt := Fin_Cnt + 1;
   end Finalize;
end W1_Ctrl;
