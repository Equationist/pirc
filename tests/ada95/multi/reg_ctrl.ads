with Ada.Finalization;
with Ada.Unchecked_Deallocation;

package Reg_Ctrl is
   Item_Init : Integer := 0;
   Item_Adj  : Integer := 0;
   Item_Fin  : Integer := 0;

   Big_Init  : Integer := 0;
   Big_Adj   : Integer := 0;
   Big_Fin   : Integer := 0;

   Trace_Fin : Boolean := False;

   -- Event tracking for deterministic cross-compiler checks
   Saw_Fin_Id   : Integer := 0;
   Saw_Adj_Id   : Integer := 0;
   Saw_Fin_Tag  : Integer := 0;
   Saw_Adj_Tag  : Integer := 0;
   Event_Seq    : Integer := 0;
   Last_Item_Init_Seq : Integer := 0;
   Last_Item_Adj_Seq  : Integer := 0;
   Last_Big_Fin_Seq   : Integer := 0;
   Init_Order_OK : Boolean := True;
   Adj_Order_OK  : Boolean := True;
   Fin_Order_OK  : Boolean := True;

   procedure Reset_Counts;
   function Live_Items return Integer;
   function Live_Bigs return Integer;

   type Item is new Ada.Finalization.Controlled with record
      Id    : Integer := 0;
      Alive : Boolean := False;
   end record;

   procedure Initialize (Obj : in out Item);
   procedure Adjust     (Obj : in out Item);
   procedure Finalize   (Obj : in out Item);
   function  Make_Item  (Id : Integer) return Item;

   type Wrap is record
      C : Item;
   end record;

   type Outer is record
      W : Wrap;
   end record;

   type Big is new Ada.Finalization.Controlled with record
      Tag   : Integer := 0;
      Inner : Item;
   end record;

   procedure Initialize (Obj : in out Big);
   procedure Adjust     (Obj : in out Big);
   procedure Finalize   (Obj : in out Big);

   type Item_Arr is array (1 .. 2) of Item;

   type Item_Ptr is access Item;
   procedure Free_Item is new Ada.Unchecked_Deallocation (Item, Item_Ptr);
end Reg_Ctrl;
