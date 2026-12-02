with Ada.Text_IO; use Ada.Text_IO;
with Geometry;
with Geometry.Scaled;

procedure Multi_Child_Main is
   use type Geometry.Point;
   P1 : constant Geometry.Point := Geometry.Make (3, 4);
   P2 : constant Geometry.Point := Geometry.Make (5, 6);
   P3 : constant Geometry.Point := Geometry.Scaled.Scale (P1 + P2, 2);
begin
   Put_Line ("CHILD_SUM=" & Integer'Image (Geometry.Sum (P3)));
end Multi_Child_Main;
