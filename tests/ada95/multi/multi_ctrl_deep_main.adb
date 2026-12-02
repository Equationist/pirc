with Ada.Text_IO; use Ada.Text_IO;
with Reg_Ctrl;    use Reg_Ctrl;

procedure Multi_Ctrl_Deep_Main is
   Fin_At_Got : Integer := 0;
begin
   -- 1. Explicit init B : Item := A; (exact FIN count, no double finalize)
   Reset_Counts;
   declare
      A : Item;
   begin
      A.Id := 11;
      declare
         B : Item := A;
      begin
         Put_Line ("INIT_COPY_IN=" & Integer'Image (B.Id) & ","
                   & Boolean'Image (B.Alive) & ","
                   & Integer'Image (Item_Init) & ","
                   & Integer'Image (Item_Adj) & ","
                   & Integer'Image (Item_Fin) & ","
                   & Integer'Image (Live_Items));
      end;
      Put_Line ("INIT_COPY_MID=" & Integer'Image (Item_Fin) & ","
                & Integer'Image (Live_Items));
   end;
   Put_Line ("INIT_COPY_END=" & Integer'Image (Item_Init) & ","
             & Integer'Image (Item_Adj) & ","
             & Integer'Image (Item_Fin) & ","
             & Integer'Image (Live_Items));

   -- 2. Function return X : Item := Make_Item (7); (no premature finalize)
   Reset_Counts;
   declare
      X : Item := Make_Item (7);
   begin
      Fin_At_Got := Item_Fin;
      Put_Line ("RET_GOT=" & Integer'Image (X.Id) & ","
                & Boolean'Image (X.Alive) & ","
                & Integer'Image (Fin_At_Got));
   end;
   Put_Line ("RET_END=" & Boolean'Image (Item_Fin > Fin_At_Got) & ","
             & Integer'Image (Item_Fin));

   -- 3. Nested record assignment O2 := O1;
   Reset_Counts;
   declare
      O1 : Outer;
      O2 : Outer;
   begin
      O1.W.C.Id := 21;
      O2.W.C.Id := 22;
      O2 := O1;
      Put_Line ("NESTED_IN=" & Integer'Image (O2.W.C.Id) & ","
                & Boolean'Image (O2.W.C.Alive) & ","
                & Integer'Image (Saw_Fin_Id) & ","
                & Integer'Image (Saw_Adj_Id) & ","
                & Integer'Image (Live_Items));
   end;
   Put_Line ("NESTED_END=" & Boolean'Image (Item_Fin >= 3) & ","
             & Integer'Image (Live_Items));

   -- 4. Controlled-in-controlled assignment B2 := B1;
   Reset_Counts;
   declare
      B1 : Big;
      B2 : Big;
   begin
      B1.Tag := 31;
      B1.Inner.Id := 301;
      B2.Tag := 32;
      B2.Inner.Id := 302;
      B2 := B1;
      Put_Line ("BIG_IN=" & Integer'Image (B2.Tag) & ","
                & Integer'Image (B2.Inner.Id) & ","
                & Boolean'Image (B2.Inner.Alive) & ","
                & Integer'Image (Saw_Fin_Tag) & ","
                & Integer'Image (Saw_Fin_Id) & ","
                & Integer'Image (Saw_Adj_Tag) & ","
                & Integer'Image (Saw_Adj_Id) & ","
                & Boolean'Image (Init_Order_OK) & ","
                & Boolean'Image (Adj_Order_OK) & ","
                & Boolean'Image (Fin_Order_OK) & ","
                & Integer'Image (Live_Bigs) & ","
                & Integer'Image (Live_Items));
   end;
   Put_Line ("BIG_END=" & Boolean'Image (Big_Fin >= 3) & ","
             & Boolean'Image (Item_Fin >= 3) & ","
             & Integer'Image (Live_Bigs) & ","
             & Integer'Image (Live_Items));

   -- 5. Array of controlled init & assignment + reverse finalization on block exit
   Reset_Counts;
   declare
      Arr1 : Item_Arr;
   begin
      Arr1 (1).Id := 41;
      Arr1 (2).Id := 42;
      declare
         Arr2 : Item_Arr := Arr1;
      begin
         Put_Line ("ARR_INIT=" & Integer'Image (Arr2 (1).Id) & ","
                   & Integer'Image (Arr2 (2).Id) & ","
                   & Integer'Image (Item_Init) & ","
                   & Integer'Image (Item_Adj) & ","
                   & Integer'Image (Live_Items));
         Arr1 (1).Id := 51;
         Arr1 (2).Id := 52;
         Arr2 := Arr1;
         Put_Line ("ARR_ASSIGN=" & Integer'Image (Arr2 (1).Id) & ","
                   & Integer'Image (Arr2 (2).Id) & ","
                   & Boolean'Image (Item_Fin >= 2) & ","
                   & Integer'Image (Live_Items));
         Trace_Fin := True;
      end;
      Trace_Fin := False;
      Put_Line ("ARR_MID=" & Integer'Image (Live_Items));
   end;
   Put_Line ("ARR_END=" & Integer'Image (Live_Items));

   -- 6. Heap new Item inside inner block, saved to outer P, still alive after block, then Free_Item
   Reset_Counts;
   Trace_Fin := True;
   declare
      P : Item_Ptr := null;
   begin
      declare
         Local : Item;
      begin
         Local.Id := 61;
         P := new Item;
         P.Id := 62;
         Put_Line ("LEAVING_INNER");
      end;
      Put_Line ("STILL_ALIVE=" & Integer'Image (P.Id) & ","
                & Boolean'Image (P.Alive) & ","
                & Integer'Image (Live_Items));
      Free_Item (P);
      Put_Line ("AFTER_FREE=" & Boolean'Image (P = null) & ","
                & Integer'Image (Live_Items));
   end;
   Trace_Fin := False;

   -- 7. goto out of declare block containing Item -> finalizes BEFORE "AFTER_GOTO"
   Reset_Counts;
   Trace_Fin := True;
   declare
      G : Item;
   begin
      G.Id := 71;
      Put_Line ("BEFORE_GOTO");
      if G.Id = 71 then
         goto Done_Goto;
      end if;
      Put_Line ("UNREACHABLE");
   end;
<<Done_Goto>>
   Trace_Fin := False;
   Put_Line ("AFTER_GOTO=" & Integer'Image (Item_Fin) & ","
             & Integer'Image (Live_Items));
end Multi_Ctrl_Deep_Main;
