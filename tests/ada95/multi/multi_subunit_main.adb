with Ada.Text_IO; use Ada.Text_IO;
with Calc;

procedure Multi_Subunit_Main is
begin
   Put_Line ("DOUBLE=" & Integer'Image (Calc.Double (21)));
   Put_Line ("QUAD="   & Integer'Image (Calc.Quad (11)));
end Multi_Subunit_Main;
