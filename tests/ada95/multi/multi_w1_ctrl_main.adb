with Ada.Text_IO; use Ada.Text_IO;
with W1_Ctrl;     use W1_Ctrl;

procedure Multi_W1_Ctrl_Main is
   F_Before, A_Before : Integer;
begin
   -- 1. Class-wide assignment Finalize & Adjust (RM 5.2(14), 7.6.1(12))
   Init_Cnt := 0; Adj_Cnt := 0; Fin_Cnt := 0;
   declare
      A : Item;
      B : Item;
      CA : Item'Class := A;
      CB : Item'Class := B;
   begin
      F_Before := Fin_Cnt;
      A_Before := Adj_Cnt;
      CA := CB;
      Put_Line ("CW_FIN_INC=" & Boolean'Image (Fin_Cnt > F_Before)
              & " CW_ADJ_INC=" & Boolean'Image (Adj_Cnt > A_Before));
   end;

   -- 2. Variant controlled record components
   Init_Cnt := 0; Adj_Cnt := 0; Fin_Cnt := 0;
   declare
      V1 : Var_Rec (True);
      V2 : Var_Rec (False);
   begin
      Put_Line ("VAR_INIT=" & Integer'Image (Init_Cnt));
      if V1.Payload.Id > 0 and then V2.Dummy = 0 then null; end if;
   end;
   Put_Line ("VAR_FIN=" & Integer'Image (Fin_Cnt));

   -- 3. Overlapping controlled array slice assignment
   declare
      Arr : Item_Arr (1 .. 4);
   begin
      for I in Arr'Range loop
         Arr (I).Id := I * 10;
      end loop;
      Arr (2 .. 4) := Arr (1 .. 3);
      Put_Line ("SLICE=" & Integer'Image (Arr (1).Id) & ","
                         & Integer'Image (Arr (2).Id) & ","
                         & Integer'Image (Arr (3).Id) & ","
                         & Integer'Image (Arr (4).Id));
   end;
end Multi_W1_Ctrl_Main;
