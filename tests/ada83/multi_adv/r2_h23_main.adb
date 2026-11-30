with R2_H23_Tasks, Text_IO; use Text_IO;
procedure R2_H23_Main is
   T : R2_H23_Tasks.Der_T;
   X : Integer := 0;
begin
   T.Ping (X);
   if X = 55 then
      Put_Line ("R2_H23_OK");
   end if;
end R2_H23_Main;
