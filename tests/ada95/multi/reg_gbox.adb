package body Reg_Gbox is
   Slot : Elem := Init;

   procedure Put (V : Elem) is
   begin
      Slot := V;
   end Put;

   function Get return Elem is
   begin
      return Slot;
   end Get;
end Reg_Gbox;
