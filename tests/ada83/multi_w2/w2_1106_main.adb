with Text_IO; use Text_IO;
with W2_1106_Lib;
procedure W2_1106_Main is
begin
   W2_1106_Lib.Ov (2) := 222;
   Put_Line ("OV4=" & Integer'Image (W2_1106_Lib.Ov (4)) &
             " BUF2=" & Integer'Image (W2_1106_Lib.Buf (2)) &
             " LAST=" & Integer'Image (W2_1106_Lib.Ov'Last));
end W2_1106_Main;
