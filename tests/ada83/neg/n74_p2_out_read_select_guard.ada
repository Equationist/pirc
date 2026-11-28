-- Negative test (LRM 6.2(5)): reading OUT parameter in selective wait guard
procedure N74_P2_Out_Read_Select_Guard is
   task T is
      entry E;
   end T;

   procedure Bad (Flag : out Boolean) is
   begin
      Flag := True;
   end Bad;

   task body T is
      procedure Inner (Guard_Out : out Boolean) is
      begin
         select
            when Guard_Out =>
               accept E;
         or
            terminate;
         end select;
      end Inner;
      B : Boolean;
   begin
      Inner (B);
   end T;
begin
   null;
end N74_P2_Out_Read_Select_Guard;
