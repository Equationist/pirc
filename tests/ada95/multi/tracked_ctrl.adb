with Ada.Text_IO; use Ada.Text_IO;

package body Tracked_Ctrl is
   procedure Initialize (Obj : in out Box) is
   begin
      Obj.Id := 10;
      Put_Line ("INIT");
   end Initialize;

   procedure Adjust (Obj : in out Box) is
   begin
      Obj.Id := Obj.Id + 1;
      Put_Line ("ADJ" & Integer'Image (Obj.Id));
   end Adjust;

   procedure Finalize (Obj : in out Box) is
   begin
      Put_Line ("FIN" & Integer'Image (Obj.Id));
   end Finalize;
end Tracked_Ctrl;
