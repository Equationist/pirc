function W2_0806_F return Integer;
function W2_0806_F return Integer is
begin
   return 99;
end W2_0806_F;

with W2_0806_F;
package W2_0806_Q is
   X : Integer := W2_0806_F;
end W2_0806_Q;

with W2_0806_Q, Text_IO;
procedure W2_0806_Abe_Main is
begin
   Text_IO.Put_Line (Integer'Image (W2_0806_Q.X));
end W2_0806_Abe_Main;
