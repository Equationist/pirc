procedure W2_0806_A is
   procedure Sub is separate;
begin
   Sub;
end W2_0806_A;

with W2_0806_A;
package W2_0806_B is
   X : Integer := 1;
end W2_0806_B;

with W2_0806_B;
separate (W2_0806_A)
procedure Sub is
begin
   null;
end Sub;

with W2_0806_B;
procedure W2_0806_Circ_Main is
begin
   null;
end W2_0806_Circ_Main;
