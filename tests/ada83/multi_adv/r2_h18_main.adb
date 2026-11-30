with R2_H18_Inst, Text_IO; use Text_IO;
procedure R2_H18_Main is
   package My_Inner is new R2_H18_Inst.Inner_G (3);
   Got_Exc : Boolean := False;
   Q : Integer;
begin
   begin
      My_Inner.Raise_Outer_Exc;
   exception
      when others => Got_Exc := True;
   end;
   Q := My_Inner.Query_All;
   if Got_Exc and Q = 59 then
      Put_Line ("R2_H18_H19_OK");
   end if;
end R2_H18_Main;
