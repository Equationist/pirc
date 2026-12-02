package body Reg_Conc_Pkg is
   protected body Store is
      procedure Set (V : Integer) is
      begin
         Val := V;
      end Set;

      function Get return Integer is
      begin
         return Val;
      end Get;
   end Store;

   task body Worker is
      V : Integer := 0;
   begin
      loop
         select
            accept Compute (X : Integer) do
               V := X * 2 + 5;
               Store.Set (V);
            end Compute;
         or
            accept Done;
            exit;
         end select;
      end loop;
   end Worker;

   procedure Run_Job (X : Integer) is
   begin
      Worker.Compute (X);
   end Run_Job;

   procedure Shutdown is
   begin
      Worker.Done;
   end Shutdown;

   function Result return Integer is
   begin
      return Store.Get;
   end Result;
end Reg_Conc_Pkg;
