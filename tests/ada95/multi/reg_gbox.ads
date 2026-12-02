generic
   type Elem is private;
   Init : Elem;
package Reg_Gbox is
   procedure Put (V : Elem);
   function Get return Elem;
end Reg_Gbox;
