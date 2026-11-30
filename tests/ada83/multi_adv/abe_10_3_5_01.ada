-- ABE regression (10_3_5_01): library subprogram ABE with pragma Elaborate
function Abe1_Lib_Fn return Integer;

with Abe1_Lib_Fn;
package Abe1_Client is
   X : Integer := Abe1_Lib_Fn;
end Abe1_Client;

with Abe1_Client;
pragma Elaborate (Abe1_Client);
function Abe1_Lib_Fn return Integer is
begin
   return 42;
end Abe1_Lib_Fn;

with Abe1_Client, Text_IO;
procedure Abe_10_3_5_01 is
begin
   Text_IO.Put_Line ("FAIL: X =" & Integer'Image (Abe1_Client.X));
end Abe_10_3_5_01;
