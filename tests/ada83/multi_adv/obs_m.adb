with Obs_Client, Text_IO;
procedure Obs_Main is
begin
   if Obs_Client.Get = 2 then
      Text_IO.Put_Line ("OBS_OK");
   else
      Text_IO.Put_Line ("OBS_FAIL");
   end if;
end Obs_Main;
