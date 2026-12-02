with Ada.Finalization; use Ada.Finalization;

package Tracked_Ctrl is
   type Box is new Controlled with record
      Id : Integer := 0;
   end record;
   procedure Initialize (Obj : in out Box);
   procedure Adjust     (Obj : in out Box);
   procedure Finalize   (Obj : in out Box);
end Tracked_Ctrl;
