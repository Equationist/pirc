-- LRM 9.9(5) / ACVC B99002C: E'Count is illegal inside a nested subprogram within a task body
procedure Adv_69_Count_Inner_Subp is
   task T is
      entry E;
   end T;
   task body T is
      function Get_Count return Integer is
      begin
         return E'Count;
      end Get_Count;
   begin
      accept E do
         if Get_Count = 0 then
            null;
         end if;
      end E;
   end T;
begin
   T.E;
end Adv_69_Count_Inner_Subp;
