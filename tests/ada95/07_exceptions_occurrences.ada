with Ada.Text_IO;    use Ada.Text_IO;
with Ada.Exceptions; use Ada.Exceptions;

procedure Test_07_Exceptions_Occurrences is
   My_Err : exception;

   procedure Throw_With_Msg is
   begin
      Raise_Exception (My_Err'Identity, "boom-95");
   end Throw_With_Msg;

   procedure Catch_And_Reraise is
   begin
      Throw_With_Msg;
   exception
      when E : My_Err =>
         Put_Line ("INNER_MSG=" & Exception_Message (E));
         Reraise_Occurrence (E);
   end Catch_And_Reraise;

   Caught_CE : Boolean := False;
   subtype Tiny is Integer range 1 .. 10;
   V : Tiny := 5;
begin
   begin
      Catch_And_Reraise;
   exception
      when E : My_Err =>
         Put_Line ("OUTER_MSG=" & Exception_Message (E));
         if Exception_Identity (E) = My_Err'Identity then
            Put_Line ("ID_EQ=TRUE");
         end if;
   end;

   begin
      V := V + 20;
   exception
      when Constraint_Error =>
         Caught_CE := True;
   end;
   if Caught_CE then
      Put_Line ("CE_OK=TRUE");
   end if;
end Test_07_Exceptions_Occurrences;
