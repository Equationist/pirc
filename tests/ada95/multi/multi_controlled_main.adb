with Ada.Text_IO;  use Ada.Text_IO;
with Tracked_Ctrl; use Tracked_Ctrl;

procedure Multi_Controlled_Main is
   Boom : exception;
begin
   declare
      A : Box;
      B : Box;
   begin
      A.Id := 100;
      B.Id := 200;
      A := B;
      Put_Line ("AFTER_ASSIGN" & Integer'Image (A.Id));
   end;

   -- Controlled finalization on exception unwind (RM 7.6.1)
   begin
      declare
         U1 : Box;
         U2 : Box;
      begin
         U1.Id := 300;
         U2.Id := 400;
         raise Boom;
      end;
   exception
      when Boom =>
         Put_Line ("CAUGHT_BOOM");
   end;
   Put_Line ("DONE");
end Multi_Controlled_Main;
