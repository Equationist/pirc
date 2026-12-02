-- ISO/IEC 8652:1995 C.7.1
package Ada.Task_Identification is
   pragma Preelaborate (Ada.Task_Identification);

   type Task_Id is private;
   Null_Task_Id : constant Task_Id;

   function "=" (Left, Right : Task_Id) return Boolean;
   function Image (T : Task_Id) return String;
   function Current_Task return Task_Id;
   procedure Abort_Task (T : in Task_Id);
   function Is_Terminated (T : Task_Id) return Boolean;
   function Is_Callable (T : Task_Id) return Boolean;

private
   type Task_Id is new Long_Integer;
   Null_Task_Id : constant Task_Id := 0;
end Ada.Task_Identification;
