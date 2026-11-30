package body Obs_Client is
   package I is new Obs_G;
   function Get return Integer is
   begin
      return I.V;
   end Get;
end Obs_Client;
