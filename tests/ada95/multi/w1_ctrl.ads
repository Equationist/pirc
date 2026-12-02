with Ada.Finalization;

package W1_Ctrl is
   Init_Cnt : Integer := 0;
   Adj_Cnt  : Integer := 0;
   Fin_Cnt  : Integer := 0;

   type Item is new Ada.Finalization.Controlled with record
      Id : Integer := 0;
   end record;
   procedure Initialize (X : in out Item);
   procedure Adjust     (X : in out Item);
   procedure Finalize   (X : in out Item);

   type Var_Rec (Has_Item : Boolean := False) is record
      case Has_Item is
         when True  => Payload : Item;
         when False => Dummy   : Integer := 0;
      end case;
   end record;

   type Item_Arr is array (Positive range <>) of Item;
end W1_Ctrl;
