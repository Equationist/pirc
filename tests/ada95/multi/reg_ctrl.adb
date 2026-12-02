with Ada.Text_IO; use Ada.Text_IO;

package body Reg_Ctrl is
   procedure Reset_Counts is
   begin
      Item_Init          := 0;
      Item_Adj           := 0;
      Item_Fin           := 0;
      Big_Init           := 0;
      Big_Adj            := 0;
      Big_Fin            := 0;
      Trace_Fin          := False;
      Saw_Fin_Id         := 0;
      Saw_Adj_Id         := 0;
      Saw_Fin_Tag        := 0;
      Saw_Adj_Tag        := 0;
      Event_Seq          := 0;
      Last_Item_Init_Seq := 0;
      Last_Item_Adj_Seq  := 0;
      Last_Big_Fin_Seq   := 0;
      Init_Order_OK      := True;
      Adj_Order_OK       := True;
      Fin_Order_OK       := True;
   end Reset_Counts;

   function Live_Items return Integer is
   begin
      return Item_Init + Item_Adj - Item_Fin;
   end Live_Items;

   function Live_Bigs return Integer is
   begin
      return Big_Init + Big_Adj - Big_Fin;
   end Live_Bigs;

   procedure Initialize (Obj : in out Item) is
   begin
      Event_Seq := Event_Seq + 1;
      Last_Item_Init_Seq := Event_Seq;
      Obj.Id := 0;
      Obj.Alive := True;
      Item_Init := Item_Init + 1;
   end Initialize;

   procedure Adjust (Obj : in out Item) is
   begin
      Event_Seq := Event_Seq + 1;
      Last_Item_Adj_Seq := Event_Seq;
      Obj.Alive := True;
      Item_Adj := Item_Adj + 1;
      if Obj.Id > 0 then
         Saw_Adj_Id := Obj.Id;
      end if;
   end Adjust;

   procedure Finalize (Obj : in out Item) is
   begin
      Event_Seq := Event_Seq + 1;
      if Last_Big_Fin_Seq > 0 and then Event_Seq < Last_Big_Fin_Seq then
         Fin_Order_OK := False;
      end if;
      Obj.Alive := False;
      Item_Fin := Item_Fin + 1;
      if Obj.Id > 0 and then Saw_Fin_Id = 0 then
         Saw_Fin_Id := Obj.Id;
      end if;
      if Trace_Fin then
         Put_Line ("FIN_ITEM" & Integer'Image (Obj.Id));
      end if;
   end Finalize;

   procedure Initialize (Obj : in out Big) is
   begin
      Event_Seq := Event_Seq + 1;
      if Last_Item_Init_Seq = 0 or else Last_Item_Init_Seq >= Event_Seq then
         Init_Order_OK := False;
      end if;
      Obj.Tag := 0;
      Big_Init := Big_Init + 1;
   end Initialize;

   procedure Adjust (Obj : in out Big) is
   begin
      Event_Seq := Event_Seq + 1;
      if Last_Item_Adj_Seq = 0 or else Last_Item_Adj_Seq >= Event_Seq then
         Adj_Order_OK := False;
      end if;
      Big_Adj := Big_Adj + 1;
      if Obj.Tag > 0 then
         Saw_Adj_Tag := Obj.Tag;
      end if;
   end Adjust;

   procedure Finalize (Obj : in out Big) is
   begin
      Event_Seq := Event_Seq + 1;
      Last_Big_Fin_Seq := Event_Seq;
      Big_Fin := Big_Fin + 1;
      if Obj.Tag > 0 and then Saw_Fin_Tag = 0 then
         Saw_Fin_Tag := Obj.Tag;
      end if;
   end Finalize;

   function Make_Item (Id : Integer) return Item is
      R : Item;
   begin
      R.Id := Id;
      return R;
   end Make_Item;
end Reg_Ctrl;
