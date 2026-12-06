with Text_IO, W2_1004_Inst; use Text_IO;
procedure W2_1004_Main is
   package I is new W2_1004_Inst.Inner;
begin
   Put_Line ("CALC=" & Integer'Image (I.Calc) & " BUMP=" & Integer'Image (I.Bump_Ren));
end W2_1004_Main;
