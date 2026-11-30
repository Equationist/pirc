-- ABE regression (10_3_5_02): library package subunit ABE with pragma Elaborate
package Abe2_Pkg is
   function Get return Integer;
end Abe2_Pkg;

with Abe2_Pkg;
package Abe2_Client is
   X : Integer := Abe2_Pkg.Get;
end Abe2_Client;

with Abe2_Client;
pragma Elaborate (Abe2_Client);
package body Abe2_Pkg is
   Y : Integer := 77;
   function Get return Integer is separate;
end Abe2_Pkg;

separate (Abe2_Pkg)
function Get return Integer is
begin
   return Y;
end Get;

with Abe2_Client, Text_IO;
procedure Abe_10_3_5_02 is
begin
   Text_IO.Put_Line ("FAIL: X =" & Integer'Image (Abe2_Client.X));
end Abe_10_3_5_02;
