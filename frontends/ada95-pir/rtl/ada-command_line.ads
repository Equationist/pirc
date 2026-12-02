-- ISO/IEC 8652:1995 A.15
package Ada.Command_Line is
   pragma Preelaborate (Ada.Command_Line);

   function Argument_Count return Natural;
   function Argument (Number : in Positive) return String;
   function Command_Name return String;

   type Exit_Status is new Integer;
   Success : constant Exit_Status := 0;
   Failure : constant Exit_Status := 1;

   procedure Set_Exit_Status (Code : in Exit_Status);
end Ada.Command_Line;
